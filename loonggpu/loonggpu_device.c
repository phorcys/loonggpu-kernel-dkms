#include <linux/power_supply.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include "loonggpu.h"
#include <drm/drm_crtc_helper.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_client_event.h>
#include "loonggpu_drm.h"
#include <linux/vgaarb.h>
#include <linux/vga_switcheroo.h>
#include <linux/efi.h>
#if defined (LG_ASM_LOONGSON_H_PRESENT)
#include <asm/loongson.h>
#else
#include <loongson-pch.h>
#endif
#include "loonggpu_trace.h"
#include "loonggpu_cp.h"
#include "loonggpu_common.h"
#include "loonggpu_xdma.h"
#include <linux/pci.h>
#include <linux/firmware.h>
#include "loonggpu_pm.h"
#include "loonggpu_helper.h"
#include "loonggpu_recovery.h"
#include "loonggpu_lgkcd.h"
#include "loonggpu_cpipe.h"
#include "loonggpu_backlight.h"
#include "loonggpu_gtt_mgr_helper.h"
#include "loonggpu_dc_hdmi.h"
#include "loonggpu_dc_crtc.h"

#define LOONGGPU_RESUME_MS		2000
#define LOONGGPU_CMD_PORT_TIMEOUT_MS	10000

const char *loonggpu_family_name[] = {
	"LoongDC",
	"LG100",
	"LG200",
	"LG210",
};

struct loonggpu_admission_facts loonggpu_admission_facts(
	struct loonggpu_device *adev)
{
	struct loonggpu_admission_facts facts;

	memset(&facts, 0, sizeof(facts));

	if (!adev) {
		/* Fail closed and say the strongest true thing: there is no device
		 * to recover, so a client must stop rather than retry. */
		facts.state = LOONGGPU_ADMISSION_OFFLINE;
		facts.device_failed = true;
		facts.terminal = true;
		facts.ctx_flags = LOONGGPU_CTX_QUERY2_FLAGS_DEVICE_LOST;
		return facts;
	}

	facts.state = atomic_read(&adev->admission_state);
	facts.device_failed = READ_ONCE(adev->device_failed);
	facts.quarantined = loonggpu_cpipe_resources_quarantined(adev);
	facts.recovery_pending = loonggpu_cpipe_recovery_pending(adev);

	/*
	 * Terminal means this device instance will not run work again until the
	 * module is reloaded: admission is offline because a reset could not
	 * prove the previous DMA drained, or the reset chain left the device
	 * failed.  Every other refusal is recoverable and stays retryable, so a
	 * client does not throw its context away for a reset.
	 */
	facts.terminal = facts.device_failed ||
		facts.state == LOONGGPU_ADMISSION_OFFLINE;

	/* A quarantine refuses new work even though admission is still open. */
	facts.can_submit = !facts.terminal && !facts.quarantined &&
		facts.state == LOONGGPU_ADMISSION_OPEN;

	/* Reading the state works in every state: that is how a client learns
	 * which of the two answers above it is looking at. */
	facts.can_query = true;

	if (facts.terminal)
		facts.ctx_flags = LOONGGPU_CTX_QUERY2_FLAGS_DEVICE_LOST;
	else if (facts.state != LOONGGPU_ADMISSION_OPEN || facts.quarantined ||
		 facts.recovery_pending)
		facts.ctx_flags = LOONGGPU_CTX_QUERY2_FLAGS_RECOVERY_PENDING;
	else
		facts.ctx_flags = 0;

	return facts;
}

int loonggpu_admission_read_lock(struct loonggpu_device *adev, u64 *epoch)
{
	/* Producers can arrive with BO reservations held. Never sleep behind
	 * a recovery writer while another reader waits for one of those BOs. */
	if (!down_read_trylock(&adev->admission_lock))
		return -EAGAIN;
	if (!loonggpu_admission_facts(adev).can_submit) {
		up_read(&adev->admission_lock);
		return -EAGAIN;
	}
	if (epoch)
		*epoch = atomic64_read(&adev->admission_epoch);
	return 0;
}

void loonggpu_admission_read_unlock(struct loonggpu_device *adev)
{
	up_read(&adev->admission_lock);
}

void loonggpu_admission_close(struct loonggpu_device *adev,
			      enum loonggpu_admission_state state)
{
	down_write(&adev->admission_lock);
	atomic64_inc(&adev->admission_epoch);
	atomic_set(&adev->admission_state, state);
	up_write(&adev->admission_lock);

	/* Say it in words: from the outside this state looks like a driver that
	 * stopped working, with submissions coming back -EAGAIN and fences that
	 * stop completing.  It is a decision, not a fault, and the only way out
	 * is a reload. */
	if (state == LOONGGPU_ADMISSION_OFFLINE)
		dev_err(adev->dev,
			"device is offline (%s): the reset could not prove the previous DMA drained, so nothing is admitted until the module is reloaded. Teardown (GEM close, VA clear) continues locally; clients see -EAGAIN from cs_submit.\n",
			loonggpu_offline_reason_name(adev->offline_reason));
}

void loonggpu_admission_open(struct loonggpu_device *adev)
{
	down_write(&adev->admission_lock);
	atomic64_inc(&adev->admission_epoch);
	atomic_set(&adev->admission_state, LOONGGPU_ADMISSION_OPEN);
	up_write(&adev->admission_lock);
}

/**
 * loonggpu_device_cannot_submit - can this device still run new GPU work?
 *
 * False only while admission is open.  When it is not, the device is either
 * inside a reset, failed, or - the case that matters - left offline because a
 * reset could not prove the old DMA drained.
 *
 * Every teardown path has to ask this instead of submitting and reading the
 * errno, because the errno those paths get back is -EAGAIN, a *retryable*
 * answer that userspace retries forever, each attempt waiting out its fence
 * timeout for a fence the CP will never write.  Nothing can read those page
 * tables again, so clearing them is not required - freeing the bookkeeping
 * locally is.
 */
bool loonggpu_device_cannot_submit(struct loonggpu_device *adev)
{
	return !loonggpu_admission_facts(adev).can_submit;
}

static void loonggpu_admission_reset_begin(struct loonggpu_device *adev)
{
	/* One coherent boundary for every reader: the epochs and the reset
	 * counter move under the write lock, so a 64-bit execution identity is
	 * read without tearing.  The legacy counter stays diagnostic. */
	down_write(&adev->admission_lock);
	atomic64_inc(&adev->admission_epoch);
	atomic64_inc(&adev->reset_epoch);
	atomic_inc(&adev->gpu_reset_counter);
	atomic_set(&adev->admission_state, LOONGGPU_ADMISSION_CLOSED);
	up_write(&adev->admission_lock);
}

/**
 * loonggpu_cmd_exec
 * XXX while block will taking kernel hang!
 * @adev
 * @cmd
 * @arg0
 * @arg1
 *
 * Return:

 */
int loonggpu_cmd_port_lock(struct loonggpu_device *adev)
{
	long timeout = msecs_to_jiffies(LOONGGPU_CMD_PORT_TIMEOUT_MS);

	if (atomic_cmpxchg(&adev->cmd_port_busy, 0, 1) == 0)
		return 0;
	if (in_atomic() || irqs_disabled())
		return -EBUSY;

	do {
		timeout = wait_event_timeout(adev->cmd_port_wait,
					    !atomic_read(&adev->cmd_port_busy),
					    timeout);
		if (!timeout)
			return -ETIMEDOUT;
	} while (atomic_cmpxchg(&adev->cmd_port_busy, 0, 1) != 0);

	return 0;
}

void loonggpu_cmd_port_unlock(struct loonggpu_device *adev)
{
	smp_mb__before_atomic();
	atomic_set(&adev->cmd_port_busy, 0);
	wake_up_all(&adev->cmd_port_wait);
}

uint64_t loonggpu_cmd_exec_locked(struct loonggpu_device *adev, uint32_t cmd,
				 uint32_t arg0, uint32_t arg1)
{
	uint64_t ret;

	if (loonggpu_cp_wait_done(adev) == false)
		return  ~0ULL;

	writel(GSCMD_STS_NULL, ((void __iomem *)adev->rmmio) + LOONGGPU_STATUS);

	writel(cmd, ((void __iomem *)adev->rmmio) + LOONGGPU_COMMAND);
	writel(arg0, ((void __iomem *)adev->rmmio) + LOONGGPU_ARGUMENT0);
	writel(arg1, ((void __iomem *)adev->rmmio) + LOONGGPU_ARGUMENT1);

	writel(1, ((void __iomem *)adev->rmmio) + LOONGGPU_EC_INT);

	if (loonggpu_cp_wait_done(adev) == false)
		return  ~0ULL;

	ret = readl(((void __iomem *)adev->rmmio) + LOONGGPU_RETURN0);
	ret |= (uint64_t)readl(((void __iomem *)adev->rmmio) + LOONGGPU_RETURN1)<<32;

	return ret;
}

uint64_t loonggpu_cmd_exec(struct loonggpu_device *adev, uint32_t cmd,
			  uint32_t arg0, uint32_t arg1)
{
	uint64_t ret;

	if (loonggpu_cmd_port_lock(adev))
		return ~0ULL;
	ret = loonggpu_cmd_exec_locked(adev, cmd, arg0, arg1);
	loonggpu_cmd_port_unlock(adev);
	return ret;
}

/*
 * MMIO register access helper functions.
 */
/**
 * loonggpu_mm_rreg - read a memory mapped IO register
 *
 * @adev: loonggpu_device pointer
 * @reg: dword aligned register offset
 * @acc_flags: access flags which require special behavior
 *
 * Returns the 32 bit value from the offset specified.
 */
uint32_t loonggpu_mm_rreg(struct loonggpu_device *adev, uint32_t reg,
			uint32_t acc_flags)
{
	uint32_t ret;

	if (reg < adev->rmmio_size && !(acc_flags & LOONGGPU_REGS_IDX))
		ret = readl(((void __iomem *)adev->rmmio) + reg);
	else {
		unsigned long flags;

		spin_lock_irqsave(&adev->mmio_idx_lock, flags);
		ret = 0;
		DRM_DEBUG_DRIVER("%s Not implemented\n", __func__);
		spin_unlock_irqrestore(&adev->mmio_idx_lock, flags);
	}
	trace_loonggpu_mm_rreg(adev->pdev->device, reg, ret);
	return ret;
}

/**
 * loonggpu_mm_rreg8 - read a memory mapped IO register
 *
 * @adev: loonggpu_device pointer
 * @offset: byte aligned register offset
 *
 * Returns the 8 bit value from the offset specified.
 */
uint8_t loonggpu_mm_rreg8(struct loonggpu_device *adev, uint32_t offset)
{
	if (offset < adev->rmmio_size)
		return (readb(adev->rmmio + offset));
	BUG();
}

/**
 * loonggpu_mm_wreg8 - write a memory mapped IO register
 *
 * @adev: loonggpu_device pointer
 * @offset: byte aligned register offset
 * @value: 8 bit value to write
 *
 * Writes the value specified to the offset specified.
 */
void loonggpu_mm_wreg8(struct loonggpu_device *adev, uint32_t offset, uint8_t value)
{
	if (offset < adev->rmmio_size)
		writeb(value, adev->rmmio + offset);
	else
		BUG();
}

/**
 * loonggpu_mm_wreg - write to a memory mapped IO register
 *
 * @adev: loonggpu_device pointer
 * @reg: dword aligned register offset
 * @v: 32 bit value to write to the register
 * @acc_flags: access flags which require special behavior
 *
 * Writes the value specified to the offset specified.
 */
void loonggpu_mm_wreg(struct loonggpu_device *adev, uint32_t reg, uint32_t v)
{
	trace_loonggpu_mm_wreg(adev->pdev->device, reg, v);

	if ((reg) < adev->rmmio_size) {
		writel(v, ((void __iomem *)adev->rmmio) + reg);
	} else
		BUG();
}

/**
 * loonggpu_device_vram_scratch_init - allocate the VRAM scratch page
 *
 * @adev: loonggpu device pointer
 *
 * Allocates a scratch page of VRAM for use by various things in the
 * driver.
 */
static int loonggpu_device_vram_scratch_init(struct loonggpu_device *adev)
{
	return loonggpu_bo_create_kernel(adev, LOONGGPU_GPU_PAGE_SIZE,
				       PAGE_SIZE, LOONGGPU_GEM_DOMAIN_VRAM,
				       &adev->vram_scratch.robj,
				       &adev->vram_scratch.gpu_addr,
				       (void **)&adev->vram_scratch.ptr);
}

/**
 * loonggpu_device_vram_scratch_fini - Free the VRAM scratch page
 *
 * @adev: loonggpu device pointer
 *
 * Frees the VRAM scratch page.
 */
static void loonggpu_device_vram_scratch_fini(struct loonggpu_device *adev)
{
	loonggpu_bo_free_kernel(&adev->vram_scratch.robj, NULL, NULL);
}

/**
 * loonggpu_device_program_register_sequence - program an array of registers.
 *
 * @adev: loonggpu_device pointer
 * @registers: pointer to the register array
 * @array_size: size of the register array
 *
 * Programs an array or registers with and and or masks.
 * This is a helper for setting golden registers.
 */
void loonggpu_device_program_register_sequence(struct loonggpu_device *adev,
					     const u32 *registers,
					     const u32 array_size)
{
	u32 tmp, reg, and_mask, or_mask;
	int i;

	if (array_size % 3)
		return;

	for (i = 0; i < array_size; i += 3) {
		reg = registers[i + 0];
		and_mask = registers[i + 1];
		or_mask = registers[i + 2];

		if (and_mask == 0xffffffff) {
			tmp = or_mask;
		} else {
			tmp = RREG32(reg);
			tmp &= ~and_mask;
			tmp |= or_mask;
		}
		WREG32(reg, tmp);
	}
}

/**
 * loonggpu_device_pci_config_reset - reset the GPU
 *
 * @adev: loonggpu_device pointer
 *
 * Resets the GPU using the pci config reset sequence.
 */
void loonggpu_device_pci_config_reset(struct loonggpu_device *adev)
{
	pci_write_config_dword(adev->pdev, 0x7c, LOONGGPU_ASIC_RESET_DATA);
}

/*
 * loonggpu_device_wb_*()
 * Writeback is the method by which the GPU updates special pages in memory
 * with the status of certain GPU events (fences, ring pointers,etc.).
 */

/**
 * loonggpu_device_wb_fini - Disable Writeback and free memory
 *
 * @adev: loonggpu_device pointer
 *
 * Disables Writeback and frees the Writeback memory (all asics).
 * Used at driver shutdown.
 */
static void loonggpu_device_wb_fini(struct loonggpu_device *adev)
{
	if (adev->wb.wb_obj) {
		loonggpu_bo_free_kernel(&adev->wb.wb_obj,
				      &adev->wb.gpu_addr,
				      (void **)&adev->wb.wb);
		adev->wb.wb_obj = NULL;
	}
}

/**
 * loonggpu_device_wb_init- Init Writeback driver info and allocate memory
 *
 * @adev: loonggpu_device pointer
 *
 * Initializes writeback and allocates writeback memory (all asics).
 * Used at driver startup.
 * Returns 0 on success or an -error on failure.
 */
static int loonggpu_device_wb_init(struct loonggpu_device *adev)
{
	int r;

	if (adev->wb.wb_obj == NULL) {
		/* LOONGGPU_MAX_WB * sizeof(uint32_t) * 8 = LOONGGPU_MAX_WB 256bit slots */
		r = loonggpu_bo_create_kernel(adev, LOONGGPU_MAX_WB * sizeof(uint32_t) * 8,
					    PAGE_SIZE, LOONGGPU_GEM_DOMAIN_GTT,
					    &adev->wb.wb_obj, &adev->wb.gpu_addr,
					    (void **)&adev->wb.wb);
		if (r) {
			dev_warn(adev->dev, "(%d) create WB bo failed\n", r);
			return r;
		}

		adev->wb.num_wb = LOONGGPU_MAX_WB;
		memset(&adev->wb.used, 0, sizeof(adev->wb.used));

		/* clear wb memory */
		memset((char *)adev->wb.wb, 0, LOONGGPU_MAX_WB * sizeof(uint32_t) * 8);
	}

	return 0;
}

/**
 * loonggpu_device_wb_get - Allocate a wb entry
 *
 * @adev: loonggpu_device pointer
 * @wb: wb index
 *
 * Allocate a wb slot for use by the driver (all asics).
 * Returns 0 on success or -EINVAL on failure.
 */
int loonggpu_device_wb_get(struct loonggpu_device *adev, u32 *wb)
{
	unsigned long offset = find_first_zero_bit(adev->wb.used, adev->wb.num_wb);

	if (offset < adev->wb.num_wb) {
		__set_bit(offset, adev->wb.used);
		*wb = offset << 3; /* convert to dw offset */
		return 0;
	} else {
		return -EINVAL;
	}
}

/**
 * loonggpu_device_wb_free - Free a wb entry
 *
 * @adev: loonggpu_device pointer
 * @wb: wb index
 *
 * Free a wb slot allocated for use by the driver (all asics)
 */
void loonggpu_device_wb_free(struct loonggpu_device *adev, u32 wb)
{
	wb >>= 3;
	if (wb < adev->wb.num_wb)
		__clear_bit(wb, adev->wb.used);
}

/**
 * loonggpu_device_vram_location - try to find VRAM location
 *
 * @adev: loonggpu device structure holding all necessary informations
 * @mc: memory controller structure holding memory informations
 * @base: base address at which to put VRAM
 *
 * Function will try to place VRAM at base address provided
 * as parameter.
 */
void loonggpu_device_vram_location(struct loonggpu_device *adev,
				 struct loonggpu_gmc *mc, u64 base)
{
	uint64_t limit = (uint64_t)loonggpu_vram_limit << 20;

	mc->vram_start = base;
	mc->vram_end = mc->vram_start + mc->mc_vram_size - 1;
	if (limit && limit < mc->real_vram_size)
		mc->real_vram_size = limit;
	dev_info(adev->dev, "Video RAM: %lluM 0x%016llX - 0x%016llX (%lluM used)\n",
			mc->mc_vram_size >> 20, mc->vram_start,
			mc->vram_end, mc->real_vram_size >> 20);
}

/**
 * loonggpu_device_gart_location - try to find GART location
 *
 * @adev: loonggpu device structure holding all necessary informations
 * @mc: memory controller structure holding memory informations
 *
 * Function will place try to place GART before or after VRAM.
 *
 * If the GART size is bigger than the space left it is reduced.
 * The function never fails.
 */
void loonggpu_device_gart_location(struct loonggpu_device *adev,
				 struct loonggpu_gmc *mc)
{
	u64 size_af, size_bf;

	size_af = adev->gmc.mc_mask - mc->vram_end;
	size_bf = mc->vram_start;
	if (size_bf > size_af) {
		if (mc->gart_size > size_bf) {
			dev_warn(adev->dev, "limiting GART\n");
			mc->gart_size = size_bf;
		}
		mc->gart_start = 0;
		mc->gart_size = 256 << 20;
	} else {
		if (mc->gart_size > size_af) {
			dev_warn(adev->dev, "limiting GART\n");
			mc->gart_size = size_af;
		}
		/* BOs must not cross a 4GB segment, so align the GART base on a
		 * 4GB boundary as well. */
		mc->gart_start = ALIGN(mc->vram_end + 1, 0x100000000ULL);
	}

	mc->gart_start = 0;

#ifdef LG_VM_PAGE_SIZE_4K
	/* HW limit 128MB virtual address when using 1 level page-table */
	mc->gart_size = 128ULL << 20;
#endif

#ifdef LG_VM_PAGE_SIZE_16K
	mc->gart_size = 256ULL << 20;
#endif

	mc->gart_end = mc->gart_start + mc->gart_size - 1;
	dev_info(adev->dev, "GART: %lluM 0x%016llX - 0x%016llX\n",
			mc->gart_size >> 20, mc->gart_start, mc->gart_end);
}

/**
 * loonggpu_device_resize_fb_bar - try to resize FB BAR
 *
 * @adev: loonggpu_device pointer
 *
 * Try to resize the FB BAR so that all of VRAM is CPU accessible.  If any of
 * the BARs is not accessible after the resize, abort driver loading by
 * returning -ENODEV.
 */
int loonggpu_device_resize_fb_bar(struct loonggpu_device *adev)
{
	u64 space_needed = roundup_pow_of_two(adev->gmc.real_vram_size);
	u32 rbar_size = order_base_2(((space_needed >> 20) | 1)) - 1;
	struct pci_bus *root;
	struct resource *res;
	unsigned i;
	u16 cmd;
	int r;

	/* Check if the root BUS has 64bit memory resources */
	root = adev->pdev->bus;
	while (root->parent)
		root = root->parent;

	pci_bus_for_each_resource(root, res, i) {
		if (res && res->flags & (IORESOURCE_MEM | IORESOURCE_MEM_64) &&
		    res->start > 0x100000000ull)
			break;
	}

	/* Trying to resize is pointless without a root hub window above 4GB */
	if (!res)
		return 0;

	/* Disable memory decoding while the BAR addresses and size change */
	pci_read_config_word(adev->pdev, PCI_COMMAND, &cmd);
	pci_write_config_word(adev->pdev, PCI_COMMAND,
			      cmd & ~PCI_COMMAND_MEMORY);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	/* TODO: whether the BARs have to be preserved through the 4th
	 * argument. */
	r = pci_resize_resource(adev->pdev, 0, rbar_size, 0);
#else
	pci_release_resource(adev->pdev, 3);

	pci_release_resource(adev->pdev, 0);

	r = pci_resize_resource(adev->pdev, 0, rbar_size);
#endif
	if (r == -ENOSPC)
		DRM_INFO("Not enough PCI address space for a large BAR.");
	else if (r && r != -ENOTSUPP)
		DRM_ERROR("Problem resizing BAR0 (%d).", r);

	pci_assign_unassigned_bus_resources(adev->pdev->bus);

	/* Without the fb BAR the device cannot be used. */
	if ((pci_resource_flags(adev->pdev, 0) & IORESOURCE_UNSET))
		return -ENODEV;

	pci_write_config_word(adev->pdev, PCI_COMMAND, cmd);

	return 0;
}

/*
 * GPU helpers function.
 */
/**
 * loonggpu_device_need_post - check if the hw need post or not
 *
 * @adev: loonggpu_device pointer
 *
 * Check if the asic has been initialized (all asics) at driver startup
 * or post is needed if  hw reset is performed.
 * Returns true if need or false if not.
 */
bool loonggpu_device_need_post(struct loonggpu_device *adev)
{
	if (adev->has_hw_reset) {
		adev->has_hw_reset = false;
	}

	return true;
}

/* Check if hw access should be skipped because of hotplug or device error */
bool loonggpu_device_skip_hw_access(struct loonggpu_device *adev)
{
	WARN_ON(!adev->doorbell.is_enabled);

	return adev->doorbell.is_enabled;
}

/**
 * loonggpu_device_vga_set_decode - enable/disable vga decode
 *
 * @cookie: loonggpu_device pointer
 * @state: enable/disable vga decode
 *
 * Enable/disable vga decode (all asics).
 * Returns VGA resource flags.
 */
static unsigned int loonggpu_device_vga_set_decode(lg_vga_set_decode_args)
{
	struct loonggpu_device *adev = lg_vga_set_decode_get_adev;
	loonggpu_asic_set_vga_state(adev, state);
	if (state)
		return VGA_RSRC_LEGACY_IO | VGA_RSRC_LEGACY_MEM |
		       VGA_RSRC_NORMAL_IO | VGA_RSRC_NORMAL_MEM;
	else
		return VGA_RSRC_NORMAL_IO | VGA_RSRC_NORMAL_MEM;
}

/**
 * loonggpu_device_check_block_size - validate the vm block size
 *
 * @adev: loonggpu_device pointer
 *
 * Validates the vm block size specified via module parameter.
 * The vm block size defines number of bits in page table versus page directory:
 * a page is 4KB, leaving 12 bits of offset, at least 9 bits in the page table
 * and the remaining bits in the page directory.
 */
static void loonggpu_device_check_block_size(struct loonggpu_device *adev)
{
	if (loonggpu_vm_block_size == -1)
		return;

	if (loonggpu_vm_block_size < LOONGGPU_PAGE_PTE_SHIFT) {
		dev_warn(adev->dev, "VM page table size (%d) too small\n",
			 loonggpu_vm_block_size);
		loonggpu_vm_block_size = -1;
	}
}

/**
 * loonggpu_device_check_vm_size - validate the vm size
 *
 * @adev: loonggpu_device pointer
 *
 * Validates the vm size in GB specified via module parameter.
 * The VM size is the size of the GPU virtual memory space in GB.
 */
static void loonggpu_device_check_vm_size(struct loonggpu_device *adev)
{
	/* no need to check the default value */
	if (loonggpu_vm_size == -1)
		return;

	if (loonggpu_vm_size < 1) {
		dev_warn(adev->dev, "VM size (%d) too small, min is 1GB\n",
			 loonggpu_vm_size);
		loonggpu_vm_size = -1;
	}
}

/**
 * loonggpu_device_check_arguments - validate module params
 *
 * @adev: loonggpu_device pointer
 *
 * Validates certain module parameters and updates
 * the associated values used by the driver (all asics).
 */
static void loonggpu_device_check_arguments(struct loonggpu_device *adev)
{
	if (loonggpu_sched_jobs < 4) {
		dev_warn(adev->dev, "sched jobs (%d) must be at least 4\n",
			loonggpu_sched_jobs);
		loonggpu_sched_jobs = 4;
	} else if (!is_power_of_2(loonggpu_sched_jobs)) {
		dev_warn(adev->dev, "sched jobs (%d) must be a power of 2\n",
			 loonggpu_sched_jobs);
		loonggpu_sched_jobs = roundup_pow_of_two(loonggpu_sched_jobs);
	}

	if (loonggpu_gart_size != -1 && loonggpu_gart_size < 32) {
		/* gart size must be greater or equal to 32M */
		dev_warn(adev->dev, "gart size (%d) too small\n",
			 loonggpu_gart_size);
		loonggpu_gart_size = -1;
	}

	if (loonggpu_gtt_size != -1 && loonggpu_gtt_size < 32) {
		/* gtt size must be greater or equal to 32M */
		dev_warn(adev->dev, "gtt size (%d) too small\n",
				 loonggpu_gtt_size);
		loonggpu_gtt_size = -1;
	}

	loonggpu_device_check_vm_size(adev);

	loonggpu_device_check_block_size(adev);

	if (loonggpu_vram_page_split != -1 && (loonggpu_vram_page_split < 16 ||
	    !is_power_of_2(loonggpu_vram_page_split))) {
		dev_warn(adev->dev, "invalid VRAM page split (%d)\n",
			 loonggpu_vram_page_split);
		loonggpu_vram_page_split = 2048;
	}

	if (loonggpu_lockup_timeout == 0) {
		dev_warn(adev->dev, "lockup_timeout msut be > 0, adjusting to 10000\n");
		loonggpu_lockup_timeout = 10000;
	}

	if (loonggpu_gfx_lockup_timeout == 0) {
		dev_warn(adev->dev, "gfx_lockup_timeout msut be > 0, adjusting to 2000\n");
		loonggpu_gfx_lockup_timeout = 2000;
	}
}

/**
 * loonggpu_switcheroo_set_state - set switcheroo state
 *
 * @pdev: pci dev pointer
 * @state: vga_switcheroo state
 *
 * Callback for the switcheroo driver.  Suspends or resumes the
 * the asics before or after it is powered up using ACPI methods.
 */
static void loonggpu_switcheroo_set_state(struct pci_dev *pdev, enum vga_switcheroo_state state)
{
	struct drm_device *dev = pci_get_drvdata(pdev);

	if (state == VGA_SWITCHEROO_OFF)
		return;

	if (state == VGA_SWITCHEROO_ON) {
		pr_info("loonggpu: switched on\n");
		/* don't suspend or resume card normally */
		dev->switch_power_state = DRM_SWITCH_POWER_CHANGING;

		loonggpu_device_resume(dev, true, true);

		dev->switch_power_state = DRM_SWITCH_POWER_ON;
		drm_kms_helper_poll_enable(dev);
	} else {
		pr_info("loonggpu: switched off\n");
		drm_kms_helper_poll_disable(dev);
		dev->switch_power_state = DRM_SWITCH_POWER_CHANGING;
		loonggpu_device_suspend(dev, true, true);
		dev->switch_power_state = DRM_SWITCH_POWER_OFF;
	}
}

/**
 * loonggpu_switcheroo_can_switch - see if switcheroo state can change
 *
 * @pdev: pci dev pointer
 *
 * Callback for the switcheroo driver.  Check of the switcheroo
 * state can be changed.
 * Returns true if the state can be changed, false if not.
 */
static bool loonggpu_switcheroo_can_switch(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);

	/*
	* FIXME: open_count is protected by drm_global_mutex but that would lead to
	* locking inversion with the driver load path. And the access here is
	* completely racy anyway. So don't bother with locking for now.
	*/
	return lg_atomic_read_drm_open_count(dev) == 0;
}

static const struct vga_switcheroo_client_ops loonggpu_switcheroo_ops = {
	.set_gpu_state = loonggpu_switcheroo_set_state,
	.reprobe = NULL,
	.can_switch = loonggpu_switcheroo_can_switch,
};

/**
 * loonggpu_device_ip_wait_for_idle - wait for idle
 *
 * @adev: loonggpu_device pointer
 * @block_type: Type of hardware IP (SMU, GFX, UVD, etc.)
 *
 * Waits for the request hardware IP to be idle.
 * Returns 0 for success or a negative error code on failure.
 */
int loonggpu_device_ip_wait_for_idle(struct loonggpu_device *adev,
				   enum loonggpu_ip_block_type block_type)
{
	int i, r;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].version->type == block_type) {
			r = adev->ip_blocks[i].version->funcs->wait_for_idle((void *)adev);
			if (r)
				return r;
			break;
		}
	}
	return 0;

}

/**
 * loonggpu_device_ip_is_idle - is the hardware IP idle
 *
 * @adev: loonggpu_device pointer
 * @block_type: Type of hardware IP (SMU, GFX, UVD, etc.)
 *
 * Check if the hardware IP is idle or not.
 * Returns true if it the IP is idle, false if not.
 */
bool loonggpu_device_ip_is_idle(struct loonggpu_device *adev,
			      enum loonggpu_ip_block_type block_type)
{
	int i;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].version->type == block_type)
			return adev->ip_blocks[i].version->funcs->is_idle((void *)adev);
	}
	return true;

}

/**
 * loonggpu_device_ip_get_ip_block - get a hw IP pointer
 *
 * @adev: loonggpu_device pointer
 * @type: Type of hardware IP (SMU, GFX, UVD, etc.)
 *
 * Returns a pointer to the hardware IP block structure
 * if it exists for the asic, otherwise NULL.
 */
struct loonggpu_ip_block *
loonggpu_device_ip_get_ip_block(struct loonggpu_device *adev,
			      enum loonggpu_ip_block_type type)
{
	int i;

	for (i = 0; i < adev->num_ip_blocks; i++)
		if (adev->ip_blocks[i].version->type == type)
			return &adev->ip_blocks[i];

	return NULL;
}

/**
 * loonggpu_device_ip_block_version_cmp
 *
 * @adev: loonggpu_device pointer
 * @type: enum loonggpu_ip_block_type
 * @major: major version
 * @minor: minor version
 *
 * return 0 if equal or greater
 * return 1 if smaller or the ip_block doesn't exist
 */
int loonggpu_device_ip_block_version_cmp(struct loonggpu_device *adev,
				       enum loonggpu_ip_block_type type,
				       u32 major, u32 minor)
{
	struct loonggpu_ip_block *ip_block = loonggpu_device_ip_get_ip_block(adev, type);

	if (ip_block && ((ip_block->version->major > major) ||
			((ip_block->version->major == major) &&
			(ip_block->version->minor >= minor))))
		return 0;

	return 1;
}

/**
 * loonggpu_device_ip_block_add
 *
 * @adev: loonggpu_device pointer
 * @ip_block_version: pointer to the IP to add
 *
 * Adds the IP block driver information to the collection of IPs
 * on the asic.
 */
int loonggpu_device_ip_block_add(struct loonggpu_device *adev,
			       const struct loonggpu_ip_block_version *ip_block_version)
{
	if (!ip_block_version)
		return -EINVAL;

	DRM_DEBUG_DRIVER("add ip block number %d <%s>\n", adev->num_ip_blocks,
			 ip_block_version->funcs->name);

	adev->ip_blocks[adev->num_ip_blocks++].version = ip_block_version;

	return 0;
}

/**
 * loonggpu_device_ip_early_init - run early init for hardware IPs
 *
 * @adev: loonggpu_device pointer
 *
 * Early initialization pass for hardware IPs.  The hardware IPs that make
 * up each asic are discovered each IP's early_init callback is run.  This
 * is the first stage in initializing the asic.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_early_init(struct loonggpu_device *adev)
{
	int i, r;

	adev->family = LOONGGPU_FAMILY_VI;
	r = loonggpu_set_ip_blocks(adev);
	if (r)
		return r;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (adev->ip_blocks[i].version->funcs->early_init) {
			r = adev->ip_blocks[i].version->funcs->early_init((void *)adev);
			if (r == -ENOENT) {
				adev->ip_blocks[i].status.valid = false;
			} else if (r) {
				DRM_ERROR("early_init of IP block <%s> failed %d\n",
					  adev->ip_blocks[i].version->funcs->name, r);
				return r;
			} else {
				adev->ip_blocks[i].status.valid = true;
			}
		} else {
			adev->ip_blocks[i].status.valid = true;
		}
	}

	loonggpu_lgkcd_device_probe(adev);

	return 0;
}

/**
 * loonggpu_device_ip_init - run init for hardware IPs
 *
 * @adev: loonggpu_device pointer
 *
 * Main initialization pass for hardware IPs.  The list of all the hardware
 * IPs that make up the asic is walked and the sw_init and hw_init callbacks
 * are run.  sw_init initializes the software state associated with each IP
 * and hw_init initializes the hardware associated with each IP.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_init(struct loonggpu_device *adev)
{
	int i, r;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		r = adev->ip_blocks[i].version->funcs->sw_init((void *)adev);
		if (r) {
			DRM_ERROR("sw_init of IP block <%s> failed %d\n",
				  adev->ip_blocks[i].version->funcs->name, r);
			return r;
		}
		adev->ip_blocks[i].status.sw = true;

		/* gmc hw init has to happen early, before gpu memory is
		 * allocated */
		if (adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_GMC) {
			r = loonggpu_device_vram_scratch_init(adev);
			if (r) {
				DRM_ERROR("loonggpu_vram_scratch_init failed %d\n", r);
				return r;
			}
			r = adev->ip_blocks[i].version->funcs->hw_init((void *)adev);
			if (r) {
				DRM_ERROR("hw_init %d failed %d\n", i, r);
				return r;
			}
			r = loonggpu_device_wb_init(adev);
			if (r) {
				DRM_ERROR("loonggpu_device_wb_init failed %d\n", r);
				return r;
			}
			adev->ip_blocks[i].status.hw = true;
		}
	}

	if (adev->family_type != CHIP_NO_GPU)
		r = loonggpu_ib_pool_init(adev);

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.sw)
			continue;
		if (adev->ip_blocks[i].status.hw)
			continue;
		r = adev->ip_blocks[i].version->funcs->hw_init((void *)adev);
		if (r) {
			DRM_ERROR("hw_init of IP block <%s> failed %d\n",
				  adev->ip_blocks[i].version->funcs->name, r);
			return r;
		}
		adev->ip_blocks[i].status.hw = true;
	}

	if (adev->family_type != CHIP_NO_GPU)
		loonggpu_lgkcd_device_init(adev);

	return 0;
}

/**
 * loonggpu_device_fill_reset_magic - writes reset magic to gart pointer
 *
 * @adev: loonggpu_device pointer
 *
 * Writes a reset magic value to the gart pointer in VRAM.  The driver calls
 * this function before a GPU reset.  If the value is retained after a
 * GPU reset, VRAM has not been lost.  Some GPU resets may destry VRAM contents.
 */
static void loonggpu_device_fill_reset_magic(struct loonggpu_device *adev)
{
	memcpy(adev->reset_magic, adev->gart.ptr, LOONGGPU_RESET_MAGIC_NUM);
}

/**
 * loonggpu_device_check_vram_lost - check if vram is valid
 *
 * @adev: loonggpu_device pointer
 *
 * Checks the reset magic value written to the gart pointer in VRAM.
 * The driver calls this after a GPU reset to see if the contents of
 * VRAM is lost or now.
 * returns true if vram is lost, false if not.
 */
static bool loonggpu_device_check_vram_lost(struct loonggpu_device *adev)
{
	return !!memcmp(adev->gart.ptr, adev->reset_magic,
			LOONGGPU_RESET_MAGIC_NUM);
}

/**
 * loonggpu_device_ip_late_init - run late init for hardware IPs
 *
 * @adev: loonggpu_device pointer
 *
 * Late initialization pass for hardware IPs.  The list of all the hardware
 * IPs that make up the asic is walked and the late_init callbacks are run.
 * late_init covers any special initialization that an IP requires
 * after all of the have been initialized or something that needs to happen
 * late in the init process.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_late_init(struct loonggpu_device *adev)
{
	int i = 0, r;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].version->funcs->late_init) {
			r = adev->ip_blocks[i].version->funcs->late_init((void *)adev);
			if (r) {
				DRM_ERROR("late_init of IP block <%s> failed %d\n",
					  adev->ip_blocks[i].version->funcs->name, r);
				return r;
			}
			adev->ip_blocks[i].status.late_initialized = true;
		}
	}

	queue_delayed_work(system_wq, &adev->late_init_work,
			   msecs_to_jiffies(LOONGGPU_RESUME_MS));

	if (adev->family_type != CHIP_NO_GPU)
		loonggpu_device_fill_reset_magic(adev);

	return 0;
}

/**
 * loonggpu_device_ip_fini - run fini for hardware IPs
 *
 * @adev: loonggpu_device pointer
 *
 * Main teardown pass for hardware IPs.  The list of all the hardware
 * IPs that make up the asic is walked and the hw_fini and sw_fini callbacks
 * are run.  hw_fini tears down the hardware associated with each IP
 * and sw_fini tears down any software state associated with each IP.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_fini(struct loonggpu_device *adev)
{
	int i, r;

	loonggpu_lgkcd_device_fini_sw(adev);

	for (i = adev->num_ip_blocks - 1; i >= 0; i--) {
		if (!adev->ip_blocks[i].status.hw)
			continue;

		r = adev->ip_blocks[i].version->funcs->hw_fini((void *)adev);
		/* XXX handle errors */
		if (r) {
			DRM_DEBUG("hw_fini of IP block <%s> failed %d\n",
				  adev->ip_blocks[i].version->funcs->name, r);
		}

		adev->ip_blocks[i].status.hw = false;
	}


	for (i = adev->num_ip_blocks - 1; i >= 0; i--) {
		if (!adev->ip_blocks[i].status.sw)
			continue;

		if (adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_GMC) {
			loonggpu_device_wb_fini(adev);
			loonggpu_device_vram_scratch_fini(adev);
		}

		r = adev->ip_blocks[i].version->funcs->sw_fini((void *)adev);
		/* XXX handle errors */
		if (r) {
			DRM_DEBUG("sw_fini of IP block <%s> failed %d\n",
				  adev->ip_blocks[i].version->funcs->name, r);
		}
		adev->ip_blocks[i].status.sw = false;
		adev->ip_blocks[i].status.valid = false;
	}

	for (i = adev->num_ip_blocks - 1; i >= 0; i--) {
		if (!adev->ip_blocks[i].status.late_initialized)
			continue;
		if (adev->ip_blocks[i].version->funcs->late_fini)
			adev->ip_blocks[i].version->funcs->late_fini((void *)adev);
		adev->ip_blocks[i].status.late_initialized = false;
	}

	return 0;
}

/**
 * loonggpu_device_ip_late_init_func_handler - deferred post-init ring tests
 *
 * @work: work_struct
 *
 * Runs the IB ring test and the XDMA loop test a while after init, so that
 * neither driver load nor resume from suspend waits for them.  The body of
 * the handler is currently compiled out.
 */
static void loonggpu_device_ip_late_init_func_handler(struct work_struct *work)
{
#if 1
	return;
#else
	struct loonggpu_device *adev =
		container_of(work, struct loonggpu_device, late_init_work.work);
	int r;

	r = loonggpu_ib_ring_tests(adev);
	if (r)
		DRM_ERROR("ib ring test failed (%d).\n", r);

	r = loonggpu_ring_test_xdma(&adev->xdma.instance[0].ring, msecs_to_jiffies(5000));
	if (r)
		DRM_ERROR("xdma test failed (%d).\n", r);
#endif
}

/**
 * loonggpu_device_ip_suspend_phase1 - run suspend for hardware IPs (phase 1)
 *
 * @adev: loonggpu_device pointer
 *
 * Main suspend function for hardware IPs.  The list of all the hardware
 * IPs that make up the asic is walked, clockgating is disabled and the
 * suspend callbacks are run.  suspend puts the hardware and software state
 * in each IP into a state suitable for suspend.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_suspend_phase1(struct loonggpu_device *adev)
{
	int i, r;

	for (i = adev->num_ip_blocks - 1; i >= 0; i--) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		/* displays are handled separately */
		if (adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_DCE) {
			/* XXX handle errors */
			r = adev->ip_blocks[i].version->funcs->suspend(adev);
			/* XXX handle errors */
			if (r) {
				DRM_ERROR("suspend of IP block <%s> failed %d\n",
					  adev->ip_blocks[i].version->funcs->name, r);
			}
		}
	}
	return 0;
}

/**
 * loonggpu_device_ip_suspend_phase2 - run suspend for hardware IPs (phase 2)
 *
 * @adev: loonggpu_device pointer
 *
 * Main suspend function for hardware IPs.  The list of all the hardware
 * IPs that make up the asic is walked, clockgating is disabled and the
 * suspend callbacks are run.  suspend puts the hardware and software state
 * in each IP into a state suitable for suspend.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_suspend_phase2(struct loonggpu_device *adev)
{
	int i, r;

	/* call smu to disable gfx off feature first when suspend */

	for (i = adev->num_ip_blocks - 1; i >= 0; i--) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		/* displays are handled in phase1 */
		if (adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_DCE)
			continue;
		/* XXX handle errors */
		r = adev->ip_blocks[i].version->funcs->suspend(adev);
		/* XXX handle errors */
		if (r) {
			DRM_ERROR("suspend of IP block <%s> failed %d\n",
				  adev->ip_blocks[i].version->funcs->name, r);
		}
	}

	return 0;
}

/**
 * loonggpu_device_ip_suspend - run suspend for hardware IPs
 *
 * @adev: loonggpu_device pointer
 *
 * Main suspend function for hardware IPs.  The list of all the hardware
 * IPs that make up the asic is walked, clockgating is disabled and the
 * suspend callbacks are run.  suspend puts the hardware and software state
 * in each IP into a state suitable for suspend.
 * Returns 0 on success, negative error code on failure.
 */
int loonggpu_device_ip_suspend(struct loonggpu_device *adev)
{
	int r;

	r = loonggpu_device_ip_suspend_phase1(adev);
	if (r)
		return r;
	r = loonggpu_device_ip_suspend_phase2(adev);

	return r;
}


/**
 * loonggpu_device_ip_resume_phase1 - run resume for hardware IPs
 *
 * @adev: loonggpu_device pointer
 *
 * First resume function for hardware IPs.  The list of all the hardware
 * IPs that make up the asic is walked and the resume callbacks are run for
 * COMMON, GMC, and IH.  resume puts the hardware into a functional state
 * after a suspend and updates the software state as necessary.  This
 * function is also used for restoring the GPU after a GPU reset.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_resume_phase1(struct loonggpu_device *adev)
{
	int i, r;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_COMMON ||
		    adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_GMC ||
		    adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_IH) {
			r = adev->ip_blocks[i].version->funcs->resume(adev);
			if (r) {
				DRM_ERROR("resume of IP block <%s> failed %d\n",
					  adev->ip_blocks[i].version->funcs->name, r);
				return r;
			}
		}
	}

	return 0;
}

/**
 * loonggpu_device_ip_resume_phase2 - run resume for hardware IPs
 *
 * @adev: loonggpu_device pointer
 *
 * First resume function for hardware IPs.  The list of all the hardware
 * IPs that make up the asic is walked and the resume callbacks are run for
 * all blocks except COMMON, GMC, and IH.  resume puts the hardware into a
 * functional state after a suspend and updates the software state as
 * necessary.  This function is also used for restoring the GPU after a GPU
 * reset.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_resume_phase2(struct loonggpu_device *adev)
{
	int i, r;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_COMMON ||
		    adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_GMC ||
		    adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_IH)
			continue;
		r = adev->ip_blocks[i].version->funcs->resume(adev);
		if (r) {
			DRM_ERROR("resume of IP block <%s> failed %d\n",
				  adev->ip_blocks[i].version->funcs->name, r);
			return r;
		}
	}

	return 0;
}

/**
 * loonggpu_device_ip_resume - run resume for hardware IPs
 *
 * @adev: loonggpu_device pointer
 *
 * Main resume function for hardware IPs.  The hardware IPs
 * are split into two resume functions because they are
 * are also used in in recovering from a GPU reset and some additional
 * steps need to be take between them.  In this case (S3/S4) they are
 * run sequentially.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_resume(struct loonggpu_device *adev)
{
	int r;

	r = loonggpu_device_ip_resume_phase1(adev);
	if (r)
		return r;
	r = loonggpu_device_ip_resume_phase2(adev);

	return r;
}

/**
 * loonggpu_device_prepare_dpm - prepare the dpm func
 *
 * @adev: loonggpu_device pointer
 *
 * get bios gpu dpm suppport state.
 */
static int loonggpu_device_prepare_dpm(struct loonggpu_device *adev)
{
	uint32_t state;

	state = RREG32(LOONGGPU_LG2XX_DPM_STATE);
	if ((state & LG2XX_DPM_STATE_READY) == LG2XX_DPM_STATE_READY) {
		adev->pm.dpm.bios_support = true;
		DRM_INFO("The current BIOS support the GPU DPM function.\n");
		DRM_INFO("The GPU DPM function is %s.\n", loonggpu_dpm? "enabled":"disabled");
		return 0;
	}

	/* The current BIOS does not support the DPM function */
	loonggpu_dpm = 0;
	adev->pm.dpm.bios_support = false;
	DRM_INFO("The current BIOS not support the GPU DPM function.\n");

	return 0;
}

static void loonggpu_device_lg2xx_early_init(struct loonggpu_device *adev)
{
	uint32_t reg_val = 0;

	/* FIXME fpga ddr4 route workaround and switch ejtag to ec132 */
	reg_val = loonggpu_mm_rreg(adev, 0x40, LOONGGPU_REGS_NO_KIQ);
	reg_val = reg_val | 0x10 | 0x001e3c00;
	loonggpu_mm_wreg(adev, 0x40, reg_val);

	/* enable lg210 ec132 uart gpio */
	reg_val = loonggpu_mm_rreg(adev, 0x10, LOONGGPU_REGS_NO_KIQ);
	reg_val = (reg_val&~0xff00) | 0x5500;
	loonggpu_mm_wreg(adev, 0x10, reg_val);
}

extern struct pci_dev *loongson_dc_pdev;

/**
 * loonggpu_device_init - initialize the driver
 *
 * @adev: loonggpu_device pointer
 * @ddev: drm dev pointer
 * @pdev: pci dev pointer
 * @flags: driver flags
 *
 * Initializes the driver info and hw (all asics).
 * Returns 0 for success or an error on failure.
 * Called at driver startup.
 */
int loonggpu_device_init(struct loonggpu_device *adev,
		       struct drm_device *ddev,
		       struct pci_dev *pdev,
		       uint32_t flags)
{
	int r;
	bool runtime = false;
	u32 max_MBps;

	adev->shutdown = false;
	adev->dev = &pdev->dev;
	adev->ddev = ddev;
	adev->pdev = pdev;
	adev->loongson_dc = loongson_dc_pdev;
	adev->flags = flags;
	adev->family_type = flags & GAGPU_ASIC_MASK;
	adev->usec_timeout = LOONGGPU_MAX_USEC_TIMEOUT;
	adev->gmc.gart_size = 512 * 1024 * 1024;
	adev->accel_working = false;
	adev->num_rings = 0;
	adev->mman.buffer_funcs = NULL;
	adev->mman.buffer_funcs_ring = NULL;
	adev->vm_manager.vm_pte_funcs = NULL;
	adev->vm_manager.vm_pte_num_rings = 0;
	adev->gmc.gmc_funcs = NULL;
	adev->fence_context = dma_fence_context_alloc(LOONGGPU_MAX_RINGS);

	/*
	 * Resolve the documented "auto" value of the gpu_recovery parameter.
	 * MODULE_PARM_DESC documents -1 as "leave it to the platform", which on
	 * bare metal means enabled, but both users of the setting treat a
	 * negative value as "recovery disabled".  Unresolved, gpu_recovery=-1
	 * makes the driver refuse to reset a hung GPU, so a timed-out job is
	 * never retired and every fence waiter blocks forever.
	 */
	if (loonggpu_gpu_recovery == -1)
		loonggpu_gpu_recovery = 1;

	DRM_INFO("initializing kernel modesetting (%s 0x%04X:0x%04X 0x%04X:0x%04X 0x%02X).\n",
		 loonggpu_family_name[adev->family_type], pdev->vendor, pdev->device,
		 pdev->subsystem_vendor, pdev->subsystem_device, pdev->revision);

	/* all mutexes are initialised here, so this function can be called
	 * again without locking problems */
	atomic_set(&adev->irq.ih.lock, 0);
	mutex_init(&adev->firmware.mutex);
	mutex_init(&adev->gfx.gpu_clock_mutex);
	mutex_init(&adev->srbm_mutex);
	mutex_init(&adev->grbm_idx_mutex);
	mutex_init(&adev->mn_lock);
	hash_init(adev->mn_hash);
	mutex_init(&adev->lock_reset);
	init_rwsem(&adev->admission_lock);
	atomic64_set(&adev->admission_epoch, 1);
	atomic64_set(&adev->reset_epoch, 0);
	atomic_set(&adev->admission_state, LOONGGPU_ADMISSION_OPEN);
	atomic_set(&adev->cmd_port_busy, 0);
	init_waitqueue_head(&adev->cmd_port_wait);
	spin_lock_init(&adev->dc_mmio_lock);

	loonggpu_device_check_arguments(adev);

	spin_lock_init(&adev->mmio_idx_lock);
	spin_lock_init(&adev->pcie_idx_lock);
	spin_lock_init(&adev->se_cac_idx_lock);
	spin_lock_init(&adev->mm_stats.lock);

	INIT_LIST_HEAD(&adev->shadow_list);
	mutex_init(&adev->shadow_list_lock);

	INIT_LIST_HEAD(&adev->ring_lru_list);
	spin_lock_init(&adev->ring_lru_list_lock);

	INIT_DELAYED_WORK(&adev->late_init_work,
			  loonggpu_device_ip_late_init_func_handler);

	/* pci get dc revision */
	if (adev->family_type != CHIP_LG210) {
		adev->dc_revision = adev->loongson_dc->revision;
		DRM_DEBUG_DRIVER("LOONGGPU dc revision id 0x%x\n", adev->dc_revision);
		if (adev->loongson_dc->device == 0x7a36) {
			if (adev->dc_revision == 0x10) {
				adev->chip = dev_2k2000;
				DRM_INFO("Set 2K2000 device in loonggpu driver\n");
			} else if (adev->dc_revision < 0x10) {
				adev->chip = dev_7a2000;
				DRM_INFO("Set 7A2000 device in loonggpu driver\n");
			}
		} else if (adev->loongson_dc->device == 0x7a46) {
			adev->chip = dev_2k3000;
			DRM_INFO("Set 2K3000 device in loonggpu driver\n");
		} else if (adev->loongson_dc->device == 0x7a06) {
			adev->chip = dev_7a1000;
			DRM_INFO("Set 7A1000 device in loonggpu driver\n");
		}
	} else {
		adev->chip = dev_9a1000;
		DRM_INFO("Set 9A1000 device in loonggpu driver\n");
	}

	if (adev->family_type != CHIP_LG210) {
		adev->rmmio_base = pci_resource_start(adev->pdev, 0);
		adev->rmmio_size = pci_resource_len(adev->pdev, 0);
	} else {
		adev->rmmio_base = pci_resource_start(adev->pdev, 2);
		adev->rmmio_size = pci_resource_len(adev->pdev, 2);
	}

	adev->rmmio = ioremap(adev->rmmio_base, adev->rmmio_size);
	if (adev->rmmio == NULL)
		return -ENOMEM;

	if (adev->family_type == CHIP_LG210) {
		loonggpu_device_lg2xx_early_init(adev);
		adev->rmmio_sc = adev->rmmio;
		adev->rmmio += LG2XX_EC132_OFFSET;
	}

	DRM_INFO("register mmio base: 0x%08X\n", (uint32_t)adev->rmmio_base);
	DRM_INFO("register mmio size: %u\n", (unsigned)adev->rmmio_size);

	if (adev->family_type != CHIP_LG210) {
		/* loongson dc */
		adev->loongson_dc_rmmio_base = pci_resource_start(adev->loongson_dc, 0);
		adev->loongson_dc_rmmio_size = pci_resource_len(adev->loongson_dc, 0);
		adev->loongson_dc_rmmio = pci_iomap(adev->loongson_dc, 0, adev->loongson_dc_rmmio_size);
		if (adev->loongson_dc_rmmio == NULL) {
			return -ENOMEM;
		}
		DRM_INFO("loonggpu dc register mmio base: 0x%08X\n", (uint32_t)adev->loongson_dc_rmmio_base);
		DRM_INFO("loonggpu dc register mmio size: %u\n", (unsigned)adev->loongson_dc_rmmio_size);
		adev->io_base = ioremap(LS7A_CHIPCFG_REG_BASE, 0xf);
		if (adev->io_base == NULL)
			return -ENOMEM;
		DRM_INFO("loonggpu dc io base: 0x%lx\n", (unsigned long)adev->io_base);
	} else { /* 9a1000 dc */
		adev->loongson_dc_rmmio_base = adev->rmmio_base + 0x300000; //9a1000 dc offset
		adev->loongson_dc_rmmio_size = adev->rmmio_size - 0x300000;

		adev->loongson_dc_rmmio = pci_iomap(adev->pdev, 2, adev->rmmio_size);
		if (adev->loongson_dc_rmmio == NULL) {
			return -ENOMEM;
		}

		adev->loongson_dc_rmmio += 0x300000;
		DRM_INFO("loonggpu dc register mmio base: %#llX\n", (uint64_t)adev->loongson_dc_rmmio_base);
		DRM_INFO("loonggpu dc rmmio: %#llX\n", (uint64_t)adev->loongson_dc_rmmio);
		DRM_INFO("loonggpu dc register mmio size: %u\n", (unsigned)adev->loongson_dc_rmmio_size);
 	}
 
	if (adev->family_type == CHIP_LG200)
		loonggpu_device_prepare_dpm(adev);

	/* early init functions */
	r = loonggpu_device_ip_early_init(adev);
	if (r)
		return r;

	if (adev->family_type != CHIP_LG210) {
		/* with more than one VGA card, disable the loonggpu VGA
		 * resources; this fails for cards that are not VGA class
		 * devices, and the failure is ignored */
		lg_vga_client_register(adev->loongson_dc, adev, NULL, loonggpu_device_vga_set_decode);
		vga_switcheroo_register_client(adev->pdev,
					       &loonggpu_switcheroo_ops, runtime);
	}

	/* Fence driver */
	r = loonggpu_fence_driver_init(adev);
	if (r) {
		dev_err(adev->dev, "loonggpu_fence_driver_init failed\n");
		goto failed;
	}

	/* init the mode config */
	drm_mode_config_init(adev->ddev);

	if (adev->family_type != CHIP_NO_GPU) {
		r = loonggpu_cp_init(adev);
		if (r) {
			/* failed in exclusive mode due to timeout */
			dev_err(adev->dev, "loonggpu_cp_init failed\n");
			goto failed;
		}
	}

	r = loonggpu_device_ip_init(adev);
	if (r) {
		/* failed in exclusive mode due to timeout */
		dev_err(adev->dev, "loonggpu_device_ip_init failed\n");
		goto failed;
	}

	adev->accel_working = true;

	/* Initialize the buffer migration limit. */
	if (loonggpu_moverate >= 0)
		max_MBps = loonggpu_moverate;
	else
		max_MBps = 8; /* Allow 8 MB/s. */
	/* Get a log2 for easy divisions. */
	adev->mm_stats.log2_max_MBps = ilog2(max(1u, max_MBps));

	if (adev->family_type != CHIP_NO_GPU) {
		r = loonggpu_ib_pool_init(adev);
		if (r) {
			dev_err(adev->dev, "IB initialization failed (%d).\n", r);
			goto failed;
		}
	}

	loonggpu_dc_scale_init(adev);

	r = loonggpu_pm_sysfs_init(adev);
	if (r)
		DRM_ERROR("registering pm debugfs failed (%d).\n", r);

	r = loonggpu_debugfs_gem_init(adev);
	if (r)
		DRM_ERROR("registering gem debugfs failed (%d).\n", r);

	r = loonggpu_debugfs_sema_init(adev);
	if (r)
		DRM_ERROR("registering sema debugfs failed (%d).\n", r);

	r = loonggpu_debugfs_regs_init(adev);
	if (r)
		DRM_ERROR("registering register debugfs failed (%d).\n", r);

	r = loonggpu_debugfs_firmware_init(adev);
	if (r)
		DRM_ERROR("registering firmware debugfs failed (%d).\n", r);

	r = loonggpu_debugfs_init(adev);
	if (r)
		DRM_ERROR("Creating debugfs files failed (%d).\n", r);

	if ((loonggpu_testing & 1)) {
		if (adev->accel_working)
			loonggpu_test_moves(adev);
		else
			DRM_INFO("loonggpu: acceleration disabled, skipping move tests\n");
	}
	if (loonggpu_benchmarking) {
		if (adev->accel_working)
			loonggpu_benchmark(adev, loonggpu_benchmarking);
		else
			DRM_INFO("loonggpu: acceleration disabled, skipping benchmarks\n");
	}

	/* enable clockgating, etc. after ib tests, etc. since some blocks require
	 * explicit gating rather than handling it automatically.
	 */
	r = loonggpu_device_ip_late_init(adev);
	if (r) {
		dev_err(adev->dev, "loonggpu_device_ip_late_init failed\n");
		goto failed;
	}

	if (adev->family_type != CHIP_NO_GPU)
		xdma_ring_test_xdma_loop(&adev->xdma.instance[0].ring, msecs_to_jiffies(5000));

	return 0;

failed:
	if (runtime)
		vga_switcheroo_fini_domain_pm_ops(adev->dev);

	return r;
}

/**
 * loonggpu_device_fini - tear down the driver
 *
 * @adev: loonggpu_device pointer
 *
 * Tear down the driver info (all asics).
 * Called at driver shutdown.
 */
void loonggpu_device_fini(struct loonggpu_device *adev)
{
	int r;

	adev->shutdown = true;
	/* disable all interrupts */
	loonggpu_irq_disable_all(adev);
	if (adev->mode_info.mode_config_initialized)
		drm_atomic_helper_shutdown(adev->ddev);

	loonggpu_ib_pool_fini(adev);
	loonggpu_fence_driver_fini(adev);
	loonggpu_dc_scale_fini(adev);
	r = loonggpu_device_ip_fini(adev);
	if (adev->firmware.gpu_info_fw) {
		release_firmware(adev->firmware.gpu_info_fw);
		adev->firmware.gpu_info_fw = NULL;
	}
	adev->accel_working = false;
	cancel_delayed_work_sync(&adev->late_init_work);

	loonggpu_cp_fini(adev);

	kfree(adev->bios);
	adev->bios = NULL;

	vga_switcheroo_unregister_client(adev->pdev);

	if (adev->flags & LOONGGPU_IS_PX)
		vga_switcheroo_fini_domain_pm_ops(adev->dev);
	if (adev->family_type != CHIP_LG210)
		lg_vga_client_register(adev->loongson_dc, NULL, NULL, NULL);

	iounmap(adev->rmmio);
	adev->rmmio = NULL;
	adev->rmmio_sc = NULL;

	loonggpu_debugfs_regs_cleanup(adev);
}

static int loonggpu_zip_gem_bo_validate(int id, void *ptr, void *data)
{
	struct drm_gem_object *gobj = ptr;
	struct loonggpu_bo *bo = gem_to_loonggpu_bo(gobj);
	int r, i;
	struct ttm_operation_ctx ctx = { false, false };
	unsigned domain;

	domain = loonggpu_mem_type_to_domain(lg_get_bo_mem_type(bo));

	if (bo->flags & LOONGGPU_GEM_CREATE_COMPRESSED_MASK) {

		loonggpu_bo_reserve(bo, false);

		domain = bo->preferred_domains;

		bo->flags |= LOONGGPU_GEM_CREATE_VRAM_CONTIGUOUS;
		/* force to pin into visible video ram */
		if (!(bo->flags & LOONGGPU_GEM_CREATE_NO_CPU_ACCESS))
			bo->flags |= LOONGGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
		loonggpu_bo_placement_from_domain(bo, domain);
		for (i = 0; i < bo->placement.num_placement; i++) {
			unsigned fpfn, lpfn;

			fpfn = bo->node_offset;
			lpfn = bo->node_offset + lg_tbo_to_num_pages(&bo->tbo);

			if (fpfn > bo->placements[i].fpfn)
				bo->placements[i].fpfn = fpfn;
			if (!bo->placements[i].lpfn ||
				(lpfn && lpfn < bo->placements[i].lpfn))
				bo->placements[i].lpfn = lpfn;
		#if defined(TTM_PL_FLAG_NO_EVICT)
			bo->placements[i].flags |= TTM_PL_FLAG_NO_EVICT;
		#endif
		}

		r = ttm_bo_validate(&bo->tbo, &bo->placement, &ctx);
		if (unlikely(r)) {
			DRM_ERROR("loonggpu zip bo validate failed %d\n", r);
		}

		loonggpu_bo_unreserve(bo);

	}

	return 0;
}

static int loonggpu_zip_gem_bo_evict(int id, void *ptr, void *data)
{
	struct drm_gem_object *gobj = ptr;
	struct loonggpu_bo *bo = gem_to_loonggpu_bo(gobj);
	int r, i;
	struct ttm_operation_ctx ctx = { false, false };
	struct loonggpu_res_cursor __maybe_unused cursor;
	unsigned domain;

	domain = loonggpu_mem_type_to_domain(lg_get_bo_mem_type(bo));

	if (bo->flags & LOONGGPU_GEM_CREATE_COMPRESSED_MASK && domain == LOONGGPU_GEM_DOMAIN_VRAM) {

		loonggpu_bo_reserve(bo, false);

		lg_get_bo_buddy_start
		bo->node_offset = lg_get_bo_start;

		for (i = 0; i < bo->placement.num_placement; i++) {
			bo->placements[i].lpfn = 0;
		#if defined(TTM_PL_FLAG_NO_EVICT)
			bo->placements[i].flags &= ~TTM_PL_FLAG_NO_EVICT;
		#endif
		}

		r = ttm_bo_validate(&bo->tbo, &bo->placement, &ctx);
		if (unlikely(r))
			DRM_ERROR("loonggpu zip bo evict failed %d\n", r);

		loonggpu_bo_unreserve(bo);
	}

	return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0)
#define drm_client_dev_suspend(x) (drm_client_dev_suspend)((x), false)
#define drm_client_dev_resume(x) (drm_client_dev_resume)((x), false)
#endif

/*
 * Suspend & resume.
 */
/**
 * loonggpu_device_suspend - initiate device suspend
 *
 * @dev: drm dev pointer
 * @suspend: suspend state
 * @fbcon : notify the fbdev of suspend
 *
 * Puts the hw in the suspend state (all asics).
 * Returns 0 for success or an error on failure.
 * Called at driver suspend.
 */
int loonggpu_device_suspend(struct drm_device *dev, bool suspend, bool notify_clients)
{
	struct loonggpu_device *adev;
	int r;
	struct drm_file *file;

	if (dev == NULL || dev->dev_private == NULL) {
		return -ENODEV;
	}

	adev = dev->dev_private;

	if (dev->switch_power_state == DRM_SWITCH_POWER_OFF)
		return 0;

	drm_kms_helper_poll_disable(dev);

	if (notify_clients)
		drm_client_dev_suspend(dev);

	loonggpu_lgkcd_suspend(adev, false);

	r = loonggpu_device_ip_suspend_phase1(adev);
	if (r)
		return r;

	r = mutex_lock_interruptible(&dev->filelist_mutex);
	if (r)
		return r;

	list_for_each_entry(file, &dev->filelist, lhead) {
		spin_lock(&file->table_lock);
		idr_for_each(&file->object_idr, loonggpu_zip_gem_bo_evict, NULL);
		spin_unlock(&file->table_lock);
	}

	mutex_unlock(&dev->filelist_mutex);

	/* evict vram memory */
	loonggpu_bo_evict_vram(adev);

	loonggpu_fence_driver_suspend(adev);

	r = loonggpu_device_ip_suspend_phase2(adev);

	/* evict remaining vram memory
	 * This second call to evict vram is to evict the gart page table
	 * using the CPU.
	 */
	loonggpu_bo_evict_vram(adev);

	pci_save_state(adev->pdev);
	if (suspend) {
		/* Shut down the device */
		pci_disable_device(adev->pdev);
		pci_set_power_state(adev->pdev, PCI_D3hot);
	} else {
		r = loonggpu_asic_reset(adev);
		if (r)
			DRM_ERROR("loonggpu asic reset failed\n");
	}

	return 0;
}

/**
 * loonggpu_device_resume - initiate device resume
 *
 * @dev: drm dev pointer
 * @resume: resume state
 * @fbcon : notify the fbdev of resume
 *
 * Bring the hw back to operating state (all asics).
 * Returns 0 for success or an error on failure.
 * Called at driver resume.
 */
int loonggpu_device_resume(struct drm_device *dev, bool resume, bool notify_clients)
{
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_dc *dc = adev->dc;
	int r = 0;
	int i;
	struct drm_file *file;
	struct loonggpu_backlight *ls_bl;
	struct loonggpu_crtc *acrtc;
	struct loonggpu_dc_crtc *dc_crtc;

	if (dev->switch_power_state == DRM_SWITCH_POWER_OFF)
		return 0;

	for (i = 0; i < 2; i++) {
		dc_crtc = adev->dc->link_info[i].crtc;
		if (!dc_crtc)
			continue;
		if (adev->i2c[i]) {
			dc_interface_i2c_set(dc_crtc, adev->i2c[i]->gpio_i2c);
			if (dc->hw_ops->dc_i2c_resume)
				dc->hw_ops->dc_i2c_resume(adev, i);
		}
		ls_bl = adev->mode_info.backlights[i];
		if (ls_bl && ls_bl->power)
			ls_bl->power(ls_bl, false);
		acrtc = adev->mode_info.crtcs[i];
		dc->hw_ops->crtc_enable(dc_crtc, false);
	}

	if (resume) {
		pci_set_power_state(adev->pdev, PCI_D0);
		pci_restore_state(adev->pdev);
		r = pci_enable_device(adev->pdev);
		if (r)
			return r;
	}
	if (adev->family_type != CHIP_NO_GPU) {
		r = loonggpu_cp_gfx_load_microcode(adev);
		if (r) {
			DRM_ERROR(" loonggpu_cp_gfx_load_microcode fail\n");
			return r;
		}

		r = loonggpu_cp_enable(adev, true);
		if (r) {
			DRM_ERROR(" loonggpu_cp_enable fail\n");
			return r;
		}
	}

	r = mutex_lock_interruptible(&dev->filelist_mutex);
	if (r)
		return r;

	list_for_each_entry(file, &dev->filelist, lhead) {
		spin_lock(&file->table_lock);
		idr_for_each(&file->object_idr, loonggpu_zip_gem_bo_validate, NULL);
		spin_unlock(&file->table_lock);
	}

	mutex_unlock(&dev->filelist_mutex);

	r = loonggpu_device_ip_resume(adev);
	if (r) {
		DRM_ERROR("loonggpu_device_ip_resume failed (%d).\n", r);
		return r;
	}
	loonggpu_fence_driver_resume(adev);


	r = loonggpu_device_ip_late_init(adev);
	if (r)
		return r;

	r = loonggpu_lgkcd_resume(adev, false);
	if (r)
		return r;

	/* Make sure IB tests flushed */
	flush_delayed_work(&adev->late_init_work);

	/* blat the mode back in */
	if (notify_clients)
		drm_client_dev_resume(dev);

	drm_kms_helper_poll_enable(dev);

	for (i = 0; i < 2; i++) {
		dc_crtc = adev->dc->link_info[i].crtc;
		ls_bl = adev->mode_info.backlights[i];
		if (ls_bl && ls_bl->power)
			ls_bl->power(ls_bl, true);
		if (!dc_crtc)
			continue;
		acrtc = adev->mode_info.crtcs[i];
		dc->hw_ops->crtc_enable(dc_crtc, true);
	}

	/*
	 * Connector probing acquires runtime pm references to keep the GPU
	 * powered while polling.  Called from a runtime PM callback those
	 * references would deadlock, so the rpm helpers are disabled around
	 * the call: the rpm lock is held here.
	 */
#ifdef CONFIG_PM
	dev->dev->power.disable_depth++;
#endif
	drm_kms_helper_hotplug_event(dev);
#ifdef CONFIG_PM
	dev->dev->power.disable_depth--;
#endif
	return 0;
}

/**
 * loonggpu_device_ip_check_soft_reset - did soft reset succeed
 *
 * @adev: loonggpu_device pointer
 *
 * The list of all the hardware IPs that make up the asic is walked and
 * the check_soft_reset callbacks are run.  check_soft_reset determines
 * if the asic is still hung or not.
 * Returns true if any of the IPs are still in a hung state, false if not.
 */
static bool loonggpu_device_ip_check_soft_reset(struct loonggpu_device *adev)
{
	int i;
	bool asic_hang = false;

	if (loonggpu_asic_need_full_reset(adev))
		return true;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].version->funcs->check_soft_reset)
			adev->ip_blocks[i].status.hang =
				adev->ip_blocks[i].version->funcs->check_soft_reset(adev);
		if (adev->ip_blocks[i].status.hang) {
			DRM_INFO("IP block:%s is hung!\n", adev->ip_blocks[i].version->funcs->name);
			asic_hang = true;
		}
	}
	return asic_hang;
}

/**
 * loonggpu_device_ip_pre_soft_reset - prepare for soft reset
 *
 * @adev: loonggpu_device pointer
 *
 * The list of all the hardware IPs that make up the asic is walked and the
 * pre_soft_reset callbacks are run if the block is hung.  pre_soft_reset
 * handles any IP specific hardware or software state changes that are
 * necessary for a soft reset to succeed.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_pre_soft_reset(struct loonggpu_device *adev)
{
	int i, r = 0;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].status.hang &&
		    adev->ip_blocks[i].version->funcs->pre_soft_reset) {
			r = adev->ip_blocks[i].version->funcs->pre_soft_reset(adev);
			if (r)
				return r;
		}
	}

	return 0;
}

/**
 * loonggpu_device_ip_need_full_reset - check if a full asic reset is needed
 *
 * @adev: loonggpu_device pointer
 *
 * Some hardware IPs cannot be soft reset.  If they are hung, a full gpu
 * reset is necessary to recover.
 * Returns true if a full asic reset is required, false if not.
 */
static bool loonggpu_device_ip_need_full_reset(struct loonggpu_device *adev)
{
	int i;

	if (loonggpu_asic_need_full_reset(adev))
		return true;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if ((adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_GMC) ||
		    (adev->ip_blocks[i].version->type == LOONGGPU_IP_BLOCK_TYPE_DCE)) {
			if (adev->ip_blocks[i].status.hang) {
				DRM_INFO("Some block need full reset!\n");
				return true;
			}
		}
	}
	return false;
}

/**
 * loonggpu_device_ip_soft_reset - do a soft reset
 *
 * @adev: loonggpu_device pointer
 *
 * The list of all the hardware IPs that make up the asic is walked and the
 * soft_reset callbacks are run if the block is hung.  soft_reset handles any
 * IP specific hardware or software state changes that are necessary to soft
 * reset the IP.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_soft_reset(struct loonggpu_device *adev)
{
	int i, r = 0;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].status.hang &&
		    adev->ip_blocks[i].version->funcs->soft_reset) {
			r = adev->ip_blocks[i].version->funcs->soft_reset(adev);
			if (r)
				return r;
		}
	}

	return 0;
}

/**
 * loonggpu_device_ip_post_soft_reset - clean up from soft reset
 *
 * @adev: loonggpu_device pointer
 *
 * The list of all the hardware IPs that make up the asic is walked and the
 * post_soft_reset callbacks are run if the asic was hung.  post_soft_reset
 * handles any IP specific hardware or software state changes that are
 * necessary after the IP has been soft reset.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_ip_post_soft_reset(struct loonggpu_device *adev)
{
	int i, r = 0;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		if (!adev->ip_blocks[i].status.valid)
			continue;
		if (adev->ip_blocks[i].status.hang &&
		    adev->ip_blocks[i].version->funcs->post_soft_reset)
			r = adev->ip_blocks[i].version->funcs->post_soft_reset(adev);
		if (r)
			return r;
	}

	return 0;
}

/**
 * loonggpu_device_recover_vram_from_shadow - restore shadowed VRAM buffers
 *
 * @adev: loonggpu_device pointer
 * @ring: loonggpu_ring for the engine handling the buffer operations
 * @bo: loonggpu_bo buffer whose shadow is being restored
 * @fence: dma_fence associated with the operation
 *
 * Restores the VRAM buffer contents from the shadow in GTT.  Used to
 * restore things like GPUVM page tables after a GPU reset where
 * the contents of VRAM might be lost.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_recover_vram_from_shadow(struct loonggpu_device *adev,
						  struct loonggpu_ring *ring,
						  struct loonggpu_bo *bo,
						  struct dma_fence **fence)
{
	uint32_t domain;
	int r;

	if (!bo->shadow)
		return 0;

	r = loonggpu_bo_reserve(bo, true);
	if (r)
		return r;
	domain = loonggpu_mem_type_to_domain(lg_get_bo_mem_type(bo));
	/* if bo has been evicted, then no need to recover */
	if (domain == LOONGGPU_GEM_DOMAIN_VRAM) {
		r = loonggpu_bo_validate(bo->shadow);
		if (r) {
			DRM_ERROR("bo validate failed!\n");
			goto err;
		}

		r = loonggpu_bo_restore_from_shadow(adev, ring, bo,
						 NULL, fence, true);
		if (r) {
			DRM_ERROR("recover page table failed!\n");
			goto err;
		}
	}
err:
	loonggpu_bo_unreserve(bo);
	return r;
}

/**
 * loonggpu_device_handle_vram_lost - Handle the loss of VRAM contents
 *
 * @adev: loonggpu_device pointer
 *
 * Restores the contents of VRAM buffers from the shadows in GTT.  Used to
 * restore things like GPUVM page tables after a GPU reset where
 * the contents of VRAM might be lost.
 * Returns 0 on success, 1 on failure.
 */
static int loonggpu_device_handle_vram_lost(struct loonggpu_device *adev)
{
	struct loonggpu_ring *ring = adev->mman.buffer_funcs_ring;
	struct loonggpu_bo *bo, *tmp;
	struct dma_fence *fence = NULL, *next = NULL;
	long r = 1;
	int i = 0;
	long tmo;

	tmo = msecs_to_jiffies(100);

	DRM_INFO("recover vram bo from shadow start\n");
	mutex_lock(&adev->shadow_list_lock);
	list_for_each_entry_safe(bo, tmp, &adev->shadow_list, shadow_list) {
		next = NULL;
		loonggpu_device_recover_vram_from_shadow(adev, ring, bo, &next);
		if (fence) {
			r = dma_fence_wait_timeout(fence, false, tmo);
			if (r == 0)
				pr_err("wait fence %p[%d] timeout\n", fence, i);
			else if (r < 0)
				pr_err("wait fence %p[%d] interrupted\n", fence, i);
			if (r < 1) {
				dma_fence_put(fence);
				fence = next;
				break;
			}
			i++;
		}

		dma_fence_put(fence);
		fence = next;
	}
	mutex_unlock(&adev->shadow_list_lock);

	if (fence) {
		r = dma_fence_wait_timeout(fence, false, tmo);
		if (r == 0)
			pr_err("wait fence %p[%d] timeout\n", fence, i);
		else if (r < 0)
			pr_err("wait fence %p[%d] interrupted\n", fence, i);

	}
	dma_fence_put(fence);

	if (r > 0)
		DRM_INFO("recover vram bo from shadow done\n");
	else
		DRM_ERROR("recover vram bo from shadow failed\n");

	return (r > 0) ? 0 : 1;
}

/*
 * Bounds the reset retry loop in loonggpu_device_reset(), so that a device
 * which cannot pass the IB ring test is reported as failed instead of being
 * reset forever.
 */
#define LOONGGPU_MAX_RETRY_LIMIT 2

/*
 * Re-push the GPIPE CP firmware after an asic reset.  A GPIPE reset leaves the
 * CP microcontroller empty: it fetches nothing from the gfx ring afterwards,
 * while the BGQ/GQSZ ring-reload host commands still answer, and no amount of
 * ring reloading brings the fetch back.  Best effort: a firmware image that
 * survived the reset fails the write-pointer verification, which is logged
 * rather than fatal, because the caller's IB test judges the device.
 */
static void loonggpu_device_reload_cp_firmware(struct loonggpu_device *adev)
{
	int r;

	if (adev->family_type == CHIP_NO_GPU)
		return;

	r = loonggpu_cp_gfx_load_microcode(adev);
	if (r) {
		dev_err(adev->dev,
			"CP microcode reload after reset failed (%d); continuing so the IB test can judge\n",
			r);
	} else {
		dev_info(adev->dev, "CP microcode re-pushed after reset\n");
	}

	r = loonggpu_cp_enable(adev, true);
	if (r)
		dev_err(adev->dev, "CP re-enable after reset failed (%d)\n", r);
}

/*
 * Run just the display block's suspend so that its resume has an atomic state
 * to restore.  The full reset path gets this from loonggpu_device_ip_suspend();
 * the CPIPE path resets the pipes alone, and without it the display comes back
 * with no plane programming and the compositor freezes on its next flip.  Best
 * effort: a display that cannot be suspended must not stop a GPU reset.
 */
static void loonggpu_display_suspend_for_reset(struct loonggpu_device *adev)
{
	unsigned int b;

	for (b = 0; b < adev->num_ip_blocks; b++) {
		struct loonggpu_ip_block *block = &adev->ip_blocks[b];
		int dr;

		if (!block->version ||
		    block->version->type != LOONGGPU_IP_BLOCK_TYPE_DCE ||
		    !block->version->funcs || !block->version->funcs->suspend)
			continue;
		dr = block->version->funcs->suspend(adev);
		dev_info(adev->dev, "display suspend before reset returned %d\n",
			 dr);
		/*
		 * The suspend just disabled this block with at least one flip
		 * possibly still queued; the reset that follows guarantees its
		 * completion interrupt never arrives.  Drop that state now, so
		 * the first commit after the resume can arm a new flip instead
		 * of WARNing "already busy" and leaving userspace to wait out
		 * its flip_done timeout.
		 */
		loonggpu_dc_flip_abort_pending(adev);
		break;
	}
}

/**
 * loonggpu_device_reset - reset ASIC/GPU for bare-metal or passthrough
 *
 * @adev: loonggpu device pointer
 *
 * Try a soft reset and fall back to a full one, reinitialising the asic.
 * Returns 0 on success, negative error code on failure.
 */
static int loonggpu_device_reset(struct loonggpu_device *adev)
{
	bool need_full_reset, vram_lost = 0;
	bool flr_attempted = false;
	int retry_limit = LOONGGPU_MAX_RETRY_LIMIT;
	int r;

	need_full_reset = loonggpu_device_ip_need_full_reset(adev);

	/*
	 * A manual recovery request can only choose between the paths this
	 * function already has, and it is one-shot: the request is consumed here
	 * whether or not the chosen path succeeds, so a soft attempt that falls
	 * through to a full reset is logged as such.
	 */
	if (adev->reset_force_path == LOONGGPU_RESET_PATH_FULL)
		need_full_reset = true;
	else if (adev->reset_force_path == LOONGGPU_RESET_PATH_SOFT)
		need_full_reset = false;
	adev->reset_force_path = LOONGGPU_RESET_PATH_NONE;

	if (!need_full_reset) {
		/*
		 * A per-IP soft reset acknowledges and stops nothing this driver
		 * can name (loonggpu_reset_path_mask() returns 0 for it).  The
		 * path is recorded here rather than at the call site so the proof
		 * stays honest when the soft attempt fails and the full reset
		 * follows.
		 */
		adev->reset_proof.path = LOONGGPU_RESET_PATH_SOFT;
		loonggpu_device_ip_pre_soft_reset(adev);
		r = loonggpu_device_ip_soft_reset(adev);
		loonggpu_device_ip_post_soft_reset(adev);
		if (r || loonggpu_device_ip_check_soft_reset(adev)) {
			DRM_INFO("soft reset failed, will fallback to full reset!\n");
			need_full_reset = true;
		}
	}

	if (need_full_reset) {
		adev->reset_proof.path = LOONGGPU_RESET_PATH_FULL;
		r = loonggpu_device_ip_suspend(adev);

retry:
		r = loonggpu_asic_reset(adev);

		if (!r) {
			dev_info(adev->dev, "GPU reset succeeded, trying to resume\n");
			r = loonggpu_device_ip_resume_phase1(adev);
			if (r)
				goto out;

			/*
			 * Re-push the CP firmware between phase1 and phase2,
			 * where amdgpu reloads its firmware after a reset.  The
			 * driver otherwise pushes it only at boot and in the S3
			 * path, and a GPIPE reset leaves the CP microcontroller
			 * empty.  Best effort: the IB test below still judges
			 * the device.
			 */
			loonggpu_device_reload_cp_firmware(adev);

			vram_lost = loonggpu_device_check_vram_lost(adev);
			if (vram_lost) {
				DRM_ERROR("VRAM is lost!\n");
				atomic_inc(&adev->vram_lost_counter);
			}

			r = loonggpu_gtt_mgr_recover(lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_TT));
			if (r)
				goto out;

			r = loonggpu_device_ip_resume_phase2(adev);
			if (r)
				goto out;

			if (vram_lost)
				loonggpu_device_fill_reset_magic(adev);

			/*
			 * Restart KCD before judging the device.  LGKCD is not
			 * an IP block, so the resume phases never bring the DQM
			 * (HIQ, "load kq base") back; without this the IB test
			 * below runs against a CP whose kernel queue was
			 * unmapped by pre_reset and fails forever, and every
			 * retry re-fails the same way.  The pending guard keeps
			 * the pairing with pre_reset exactly once across the
			 * internal retries: post_reset restarts the DQM and must
			 * not run twice back-to-back.
			 */
			r = loonggpu_lgkcd_post_reset_if_pending(adev);
			if (r)
				goto out;
		}
	}

out:
	if (!r) {
		/*
		 * Re-program every registered IRQ source before judging the
		 * device, as amdgpu does immediately before its IB ring tests.
		 * A fault can leave a source masked - the fence source of the
		 * GFX ring, say - and then the IB test's fence never signals
		 * and a healthy GPU is declared failed.
		 */
		loonggpu_irq_gpu_reset_resume_helper(adev);
		r = loonggpu_ib_ring_tests(adev);
		if (r) {
			dev_err(adev->dev, "ib ring test failed (%d).\n", r);
			/*
			 * Bound the retry: a device that cannot pass the IB test
			 * would otherwise be reset every couple of seconds
			 * forever, underneath the running desktop, and no
			 * recovery above it could ever succeed.  When the budget
			 * is gone, report the failure instead of retrying.
			 */
			if (retry_limit-- > 0) {
				r = loonggpu_device_ip_suspend(adev);
				need_full_reset = true;
				goto retry;
			}
			/*
			 * Last resort, once.  After this fault class the GPIPE CP
			 * is alive (FW_VER matches boot, STATUS=GSCMD_STS_DONE,
			 * EC_CTRL enabled) but its pipes report permanently busy
			 * (IP_STATE=0x18, the DVFS load sensor's register) and
			 * never fetch again: GPIPE RESET, a CP firmware re-push,
			 * the UBGQ+BGQ+GQSZ re-bind, MMU/GART re-enable and a
			 * full FTLB flush all execute and none of them revives
			 * the fetch.  A PCI function-level reset cannot help
			 * either, because this SoC-integrated device has no FLR
			 * capability, and a D3 power cycle oopses dc_resume
			 * afterwards, because D3hot invalidates mappings and
			 * display state that only a full S3 suspend/resume pair
			 * rebuilds.  So no escalation is attempted: the CP's
			 * post-fault latch is cleared only by platform power
			 * (S3 or reboot), and the device is declared failed.
			 */
			if (!flr_attempted) {
				flr_attempted = true;
				dev_err(adev->dev,
					"ib ring test still failing after pipe-level resets; the CP latch needs platform power (S3/reboot) - no safe in-driver escalation exists\n");
			}
			adev->device_failed = true;
			dev_err(adev->dev,
				"ib ring test still failing after %d reset retries; leaving the device failed\n",
				LOONGGPU_MAX_RETRY_LIMIT);
		}
	}

	if (!r && ((need_full_reset && !(adev->flags & LOONGGPU_IS_APU)) || vram_lost))
		r = loonggpu_device_handle_vram_lost(adev);

	return r;
}

/*
 * Bring one IP block back the way suspend/resume do, for a recovery that found
 * the block's ring parked.  Returns true when the call reported success, i.e.
 * when re-testing is worth the time.
 */
static bool loonggpu_recover_reinit_ip_block(struct loonggpu_device *adev,
					     int type)
{
	int i;

	for (i = 0; i < adev->num_ip_blocks; i++) {
		int r;

		if (adev->ip_blocks[i].version->type != type)
			continue;

		/*
		 * .resume is the full re-initialisation for the blocks this
		 * helper serves - gfx_resume() calls gfx_hw_init() and
		 * xdma_resume() calls xdma_hw_init() - so calling hw_init
		 * first would run the same init twice, as amdgpu's ip resume
		 * phases avoid.
		 */
		r = adev->ip_blocks[i].version->funcs->resume(adev);
		if (r) {
			dev_err(adev->dev,
				"IP block %d re-init failed (%d); the recovery cannot be trusted\n",
				type, r);
			return false;
		}

		dev_info(adev->dev, "IP block %d re-initialised after reset\n",
			 type);
		return true;
	}

	return false;
}

/**
 * loonggpu_device_gpu_recover - reset the asic and recover the scheduler
 *
 * @adev: loonggpu device pointer
 * @job: which job triggered the hang
 * @force: force a reset regardless of loonggpu_gpu_recovery
 *
 * Attempt to reset the GPU if it has hung (all asics).
 * Returns 0 for success or an error on failure.
 */
int loonggpu_device_gpu_recover(struct loonggpu_device *adev,
			      struct loonggpu_job *job, bool force)
{
	bool manage_cpipe = false;
	bool schedulers_parked = false;
	struct loonggpu_ring *bad_ring = job ?
		(job->ring ? job->ring : to_loonggpu_ring(job->base.sched)) : NULL;
	struct drm_sched_job *bad_job = job ? &job->base : NULL;
	enum loonggpu_ring_type bad_type = bad_ring ?
		bad_ring->funcs->type : LOONGGPU_RING_TYPE_GFX;
	int i, r, resched, kcd_r;
	/*
	 * Sampled before any state change: only work admitted up to this epoch
	 * was in the pipe when the fault happened, so only that work may be
	 * retired when the reset succeeds (loonggpu_job_resources_quiesce()).
	 */
	u64 access_epoch = atomic64_read(&adev->admission_epoch);

	if (!force && !loonggpu_device_ip_check_soft_reset(adev)) {
		DRM_INFO("No hardware hang detected. Did some blocks stall?\n");
		return 0;
	}

	if (!force && (loonggpu_gpu_recovery == 0 || loonggpu_gpu_recovery == -1)) {
		DRM_INFO("GPU recovery disabled.\n");
		return 0;
	}

	/* Join deferred LG200 timeout callbacks before taking lock_reset: a TDR
	 * freezes its borrowed bad job under that mutex. Waiting while holding
	 * it would invert the join and strand the removed pending-list entry. */
	if (adev->family_type == CHIP_LG200 && !job) {
		for (i = 0; i < LOONGGPU_MAX_RINGS; ++i)
			if (adev->rings[i])
				cancel_delayed_work_sync(&adev->rings[i]->sched.work_tdr);
	}

	dev_info(adev->dev, "GPU reset begin!\n");

	mutex_lock(&adev->lock_reset);
	loonggpu_admission_reset_begin(adev);
	adev->in_gpu_reset = 1;
	/*
	 * This attempt's proof starts empty.  Each reset arm below records the
	 * path it took, and only a path with a defined coverage fills
	 * stopped_mask - a soft reset acknowledges and stops nothing.
	 */
	adev->offline_reason = LOONGGPU_OFFLINE_NONE;
	memset(&adev->reset_proof, 0, sizeof(adev->reset_proof));
	adev->reset_proof.epoch = access_epoch;

	/*
	 * The reset is going ahead.  It will not retire the timed-out IB, so
	 * mark the guilty job before touching hardware, so that a signaled
	 * s_fence can never look successful.
	 */
	if (job && job->base.s_fence &&
	    !dma_fence_is_signaled(&job->base.s_fence->finished))
		dma_fence_set_error(&job->base.s_fence->finished, -ETIME);

	/*
	 * A device reset is forced when the manual trigger named the full or the
	 * soft path, even on a chip whose LG200 arms take a per-pipe one.  The
	 * request is one-shot and is consumed by loonggpu_device_reset() itself.
	 */
	const bool force_device_reset =
		adev->reset_force_path == LOONGGPU_RESET_PATH_FULL ||
		adev->reset_force_path == LOONGGPU_RESET_PATH_SOFT;

	if (adev->family_type == CHIP_LG200 &&
	    loonggpu_cpipe_topology_valid(adev)) {
		/*
		 * This arm runs for every reset on this chip, not only the ones
		 * whose primitive the trigger named.  It takes the pipe out of
		 * FAILED, and a quarantined pipe in FAILED refuses the kernel
		 * queue's own programming, because kgd_hiq_mqd_destroy/load take
		 * the control lock - a recovery that skipped it would be refused
		 * by the quarantine it is clearing.  It also owns manage_cpipe,
		 * which runs the recovery gate, loonggpu_cpipe_recovery_finish()
		 * and the display resume.
		 *
		 * The domain only records which primitive this attempt intends
		 * to use; the forced paths go through loonggpu_device_reset(),
		 * whose primitive is the full one (a soft attempt that fails
		 * falls through to it).
		 */
		r = loonggpu_cpipe_recovery_begin(adev, force_device_reset ?
					  LOONGGPU_CPIPE_RESET_FULL :
					  LOONGGPU_CPIPE_RESET_GPIPE);
		if (r) {
			dev_err(adev->dev,
				"CPIPE is not quiesced (state %d); refusing GPU reset: %d\n",
				adev->gfx.mec.cpipe.state, r);
			adev->accel_working = false;
			goto unlock_reset;
		}
		manage_cpipe = true;
	}

	/* Block KCD before changing either pipe's recovery state. */
	kcd_r = loonggpu_lgkcd_pre_reset(adev);
	if (kcd_r) {
		r = kcd_r;
		if (manage_cpipe)
			loonggpu_cpipe_fail(adev);
		goto unlock_reset;
	}
	if (manage_cpipe && loonggpu_cpipe_recovery_mark_resetting(adev)) {
		r = -EINVAL;
		loonggpu_cpipe_fail(adev);
		goto restore_kcd;
	}

	/*
	 * Flip to RECOVERING before the reset attempts, not after them.  The
	 * KCD restart (loonggpu_lgkcd_post_reset_if_pending, both the call
	 * inside loonggpu_device_reset and the restore_kcd release here)
	 * submits on the HIQ, and the CPIPE control gate refuses RESETTING with
	 * -EACCES, so a DQM restart under RESETTING failed every attempt with
	 * "Failed to load HIQ MQD".  RECOVERING is the state the CPIPE path
	 * restarts under (asic_reset -> mark_recovering -> restore_kcd), and
	 * recovery_finish() treats "not RECOVERING" as an error.
	 */
	if (manage_cpipe && loonggpu_cpipe_recovery_mark_recovering(adev)) {
		r = -EINVAL;
		loonggpu_cpipe_fail(adev);
		goto restore_kcd;
	}

	/* block TTM */
	resched = lg_ttm_bo_lock_delayed_workqueue(adev);

	/* Freeze callbacks/run/free workers before completing raw result fences.
	 * Access fences and owning bundles are deliberately not completed here. */
	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		struct loonggpu_ring *ring = adev->rings[i];

		if (!ring || !lg_ring_sched_thread_avai(ring))
			continue;
		loonggpu_fence_process(ring); /* harvest real completion first */
		loonggpu_sched_freeze_for_reset(ring,
			ring == bad_ring ? bad_job : NULL);
		schedulers_parked = true;
	}
	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		struct loonggpu_ring *ring = adev->rings[i];

		if (!ring || !ring->scheduler_frozen)
			continue;
		loonggpu_fence_driver_force_completion(ring, NULL);
		r = loonggpu_sched_finish_canceled(ring, -ECANCELED);
		if (r) {
			lg_ttm_bo_unlock_delayed_workqueue(adev, resched);
			goto restore_kcd;
		}
	}
	/* Controls and recovery copies use the same explicit direct ownership
	 * as runtime selftests. Retained access bundles make this fail closed:
	 * forcing result completion above did not establish DMA quiescence. */
	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		struct loonggpu_ring *ring = adev->rings[i];

		if (!ring || !ring->scheduler_frozen)
			continue;
		/* A refused lease prevents direct copies/controls, but does not
		 * prevent attempting the reset itself. Its ACK still cannot grant
		 * the lease without a proven domain-stop/access transition. */
		loonggpu_ring_direct_enter(ring);
	}

	if (adev->family_type == CHIP_LG200) {
		/*
		 * The XDMA rings qualify for the reset as well.  They only ever
		 * carry kernel work (VM page-table updates), and refusing them
		 * returns -EOPNOTSUPP and leaves the device declared lost with
		 * the ring still stuck.  The schedulers are parked and the
		 * fences retired before this point, so a reset here cannot
		 * strand a waiter.
		 */
		enum loonggpu_ring_type type = bad_type;

		if (READ_ONCE(adev->force_full_reset)) {
			/* one-shot escalation requested by a failed gate */
			WRITE_ONCE(adev->force_full_reset, false);
			dev_info(adev->dev,
				 "full device reset selected by request\n");
			r = loonggpu_device_reset(adev); /* records its own path */
		} else if (force_device_reset) {
			/*
			 * The trigger named the device-reset path.
			 * loonggpu_device_reset() consumes the request and
			 * records the path it actually took (SOFT, or FULL when
			 * the soft attempt fails and falls through), so the
			 * proof line keeps describing hardware, not intent.
			 */
			dev_info(adev->dev, "reset path selected by request\n");
			r = loonggpu_device_reset(adev); /* records its own path */
		} else if (!bad_ring ||
			   type == LOONGGPU_RING_TYPE_GFX ||
			   type == LOONGGPU_RING_TYPE_XDMA) {
			/*
			 * Suspend the display block before the reset and resume it
			 * afterwards, the way the full path does.  dc_resume() only
			 * restores the atomic state it finds in dc->cached_state,
			 * and that is filled by dc_suspend()
			 * (drm_atomic_helper_suspend); the CPIPE path runs neither,
			 * so a resume without this re-initialises the meta table,
			 * the bridge and the CRTC interfaces but leaves the planes
			 * as the reset found them, and the compositor's next commit
			 * never completes.
			 */
			if (manage_cpipe)
				loonggpu_display_suspend_for_reset(adev);
			/* this arm resets the graphics pipe and the command
			 * processor; the other rings stay bound and nothing
			 * rebinds them, so its coverage is gpipe|cpipe. */
			adev->reset_proof.path = LOONGGPU_RESET_PATH_GPIPE;
			r = loonggpu_asic_reset(adev);
			/*
			 * Deliberately no CP firmware reload on this path.  The
			 * reload's cp_enable(false)/(true) toggle around
			 * LOONGGPU_EC_CTRL also stops the fetch of every
			 * already-bound ring (xdma, bpipe), and this path runs
			 * no phase2 that would re-bind them.  When graphics
			 * does not revive, the escalation takes the device
			 * through loonggpu_device_reset(), where the reload sits
			 * between phase1 and phase2 and phase2 re-binds every
			 * ring afterwards.
			 */
		} else {
			r = -EOPNOTSUPP;
		}
	} else {
		r = loonggpu_device_reset(adev); /* records its own path */
	}
	/*
	 * Separate the acknowledgement from the claim.  A successful call is the
	 * whole of the evidence this driver has, so acked_mask fills; what the
	 * path *stops* is its defined coverage, which for a soft reset is
	 * nothing.  The quiesce decision below reads stopped_mask, never r.
	 */
	if (!r) {
		adev->reset_proof.acked_mask =
			loonggpu_reset_path_mask(adev->reset_proof.path);
		adev->reset_proof.stopped_mask = adev->reset_proof.acked_mask;
	}
	lg_ttm_bo_unlock_delayed_workqueue(adev, resched);

	if (!r) {
		unsigned int retired = 0, unproven = 0;

		/*
		 * A successful reset replaces the pipe that was executing the old
		 * epoch, so the bundles the fault path retained may be retired
		 * here.  They have to be: while any ring still holds one,
		 * loonggpu_ring_direct_enter() refuses its lease, so the gate below
		 * cannot run its control test and the admission guard at the end of
		 * this function refuses recovery outright - without this every
		 * fault ends in "device is offline" and a reboot.
		 *
		 * The proof is weaker than a domain-specific stop contract: the
		 * reset ran and reported success, so the command processor state
		 * and the pipes that were executing are gone and nothing can
		 * *start* an access from the old epoch afterwards.  A fault
		 * therefore costs the offending client its submission (-ECANCELED,
		 * carried by the access fence) and costs the device nothing.
		 */
		/*
		 * Retire a bundle only when the path that ran is defined to have
		 * stopped that ring's domain.  "The reset returned 0" is not that
		 * statement - a per-IP soft reset returns 0 and stops nothing this
		 * driver can name - so the set comes from reset_proof, and the
		 * policy decides what happens to the rest.  The counts are collected
		 * first, so the log can name what was not covered even when the
		 * permissive arm retires it anyway: a reader has to be able to tell
		 * "proven" from "assumed".
		 */
		for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
			struct loonggpu_ring *ring = adev->rings[i];
			unsigned domain;

			if (!ring || !loonggpu_job_resources_pending(ring))
				continue;
			domain = loonggpu_ring_domain_bits(ring->funcs->type);
			if (domain & adev->reset_proof.stopped_mask)
				continue;
			unproven++;
			adev->reset_proof.unproven_mask |= domain;
		}
		if (unproven) {
			enum loonggpu_unproven_action action =
				loonggpu_unproven_action(READ_ONCE(loonggpu_domain_stop_policy),
							 false);

			dev_warn(adev->dev,
				 "reset path %d stopped 0x%x, but %u ring(s) in domain(s) 0x%x still hold access bundles; policy %u -> %s%s\n",
				 (int)adev->reset_proof.path,
				 adev->reset_proof.stopped_mask, unproven,
				 adev->reset_proof.unproven_mask,
				 READ_ONCE(loonggpu_domain_stop_policy),
				 action == LOONGGPU_UNPROVEN_RETIRE ? "retire" :
				 action == LOONGGPU_UNPROVEN_ESCALATE ? "escalate" : "latch",
				 action == LOONGGPU_UNPROVEN_RETIRE ?
				 " (every ring is retired: chosen because no stop contract has been observed on this part yet)" : "");
			if (action != LOONGGPU_UNPROVEN_RETIRE) {
				/*
				 * Escalation cannot happen inside this attempt: the
				 * reset has already run, so the only honest thing to do
				 * is end this attempt terminal and let the next recovery
				 * take the full path.  force_full_reset is that
				 * one-shot request, and nothing here retires a bundle it
				 * cannot vouch for.
				 */
				if (action == LOONGGPU_UNPROVEN_ESCALATE)
					WRITE_ONCE(adev->force_full_reset, true);
				adev->offline_reason = LOONGGPU_OFFLINE_UNQUIESCED;
				r = -EIO;
			}
		}
		for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
			struct loonggpu_ring *ring = adev->rings[i];
			unsigned domain;

			if (!ring || !loonggpu_job_resources_pending(ring))
				continue;
			domain = loonggpu_ring_domain_bits(ring->funcs->type);
			if (!r && !(domain & adev->reset_proof.stopped_mask))
				continue;   /* latched: the bundle stays where it is */
			loonggpu_job_resources_quiesce(ring, access_epoch);
			retired++;
		}
		if (retired)
			dev_info(adev->dev,
				 "retired the access bundles of %u ring(s) up to epoch %llu: the reset path covers their domains\n",
				 retired, (unsigned long long)access_epoch);
		/*
		 * The lease attempts further up ran while the retained bundles
		 * were still listed, so a ring that had one kept no lease - and
		 * the gate below needs it: lock_reset is held here, so
		 * loonggpu_ring_test_begin() cannot take it again and its
		 * mutex_trylock() reports -EBUSY, which is what makes the gate's
		 * test fail.  Take the lease now that the bundles are gone; it is
		 * released on the way out of this function either way.
		 */
		for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
			struct loonggpu_ring *ring = adev->rings[i];

			if (ring && ring->scheduler_frozen &&
			    READ_ONCE(ring->direct_owner) != current)
				loonggpu_ring_direct_enter(ring);
		}

		/*
		 * The IB storage of the epoch that was just reset away.  A
		 * submission hands its ring command buffer back against a fence
		 * that only the ring's own progress can signal
		 * (loonggpu_job_free_resources()), and the suballocator cannot
		 * reclaim past the first block whose fence has not signalled, so a
		 * reset leaves the whole pool pinned and the recovery's own control
		 * test then fails with "failed to get ib".
		 *
		 * Released only when the proof covers every engine.  The full
		 * device reset suspends and resumes every IP block, so nothing can
		 * still be reading them; a per-pipe reset leaves the other rings
		 * bound and their storage live, so it keeps it.
		 */
		if (adev->reset_proof.stopped_mask == LOONGGPU_DOMAIN_ENGINES) {
			unsigned unsignaled = 0;
			unsigned freed = loonggpu_ib_pool_retire_epoch(adev, &unsignaled);

			if (freed)
				dev_info(adev->dev,
					 "released %u IB pool block(s) of the reset epoch (%u waited on a fence only the removed position could have signalled)\n",
					 freed, unsignaled);
		}
	}

restore_kcd:
	/*
	 * Release KCD unconditionally, whatever the reset result: pre_reset
	 * incremented kcd_locked and stopped the DQM no matter how the reset
	 * went, so skipping the release would leak the counter and keep every
	 * KCD client evicted.  The pending guard makes this a no-op when the
	 * full-reset path already released inside loonggpu_device_reset().
	 */
	kcd_r = loonggpu_lgkcd_post_reset_if_pending(adev);
	if (kcd_r && !r)
		r = kcd_r;

	/*
	 * A reset that returned success is not a working device.  Ask the
	 * hardware to do something known-good first - the same per-ring IB test
	 * the driver trusts at init, which submits directly and needs no
	 * scheduler - and keep the pipe failed when it cannot, so a broken device
	 * is reported as broken instead of being re-admitted as working.
	 */
	if (!r && manage_cpipe) {
		/*
		 * The CPIPE path never runs loonggpu_device_reset(), so the
		 * IRQ-source re-program done there has to happen here too: this
		 * gate's own IB test depends on the same fence sources.
		 */
		loonggpu_irq_gpu_reset_resume_helper(adev);
		int test_r = loonggpu_ib_ring_tests(adev);

		dev_info(adev->dev,
			 "recovery gate: manage_cpipe=%d test_r=%d gfx_ready=%d xdma_ready=%d\n",
			 manage_cpipe, test_r, adev->gfx.gfx_ring[0].ready,
			 adev->xdma.instance[0].ring.ready);

		/*
		 * -EBUSY is not a hardware verdict; it is an occupied ring.
		 * loonggpu_ring_test_ib() runs under an exclusive lease
		 * (loonggpu_ring_test_begin() refuses while the ring has emitted
		 * fences or pending job resources) and loonggpu_ib_ring_tests()
		 * already declines to disable a ring that refused the lease.  The
		 * case right after a fault is exactly that one: the offending
		 * client's own submissions are still queued, so the gfx ring
		 * cannot be leased, and reading "still failing" as "the reset left
		 * the pipe broken" takes the device offline for a fault the
		 * hardware survived.
		 *
		 * Treat it as "the control test did not run": keep the pipe
		 * admitted, say so, and let the ring's own timeout judge a pipe
		 * that really is wedged (that path re-enters recovery anyway).
		 */
		bool gate_skipped = (test_r == -EBUSY || test_r == -EAGAIN);

		if (gate_skipped)
			dev_warn(adev->dev,
				 "recovery gate: the control IB test could not lease its ring (%d) - occupied, not broken; the pipe stays admitted and the ring's own timeout judges it\n",
				 test_r);

		/*
		 * The test is also what discovers that a ring the reset left
		 * parked did not come back, each such ring staying unready and
		 * every later recovery failing the same way.  Re-initialise the
		 * owning IP block through the calls suspend/resume use, then
		 * judge the device once more.
		 *
		 * Run this whenever a ring is not ready, not only when the test
		 * failed: loonggpu_ib_ring_tests() skips a ring that is not
		 * ready, so gating on test_r alone would declare recovery
		 * successful without having tested graphics at all.
		 */
		{
			bool retried = false;

			if (!adev->xdma.instance[0].ring.ready)
				retried |= loonggpu_recover_reinit_ip_block(
					adev, LOONGGPU_IP_BLOCK_TYPE_XDMA);
			if (!adev->gfx.gfx_ring[0].ready)
				retried |= loonggpu_recover_reinit_ip_block(
					adev, LOONGGPU_IP_BLOCK_TYPE_GFX);
			if (retried) {
				dev_info(adev->dev,
					 "re-testing the device after re-initialising the parked rings\n");
				test_r = loonggpu_ib_ring_tests(adev);
			}
		}

		/*
		 * The per-ring software re-initialisation above does not un-park a
		 * ring after this fault class, with gfx, xdma and bpipe all
		 * parked.  The CPIPE-managed path resets with
		 * loonggpu_asic_reset(), which can return success while leaving
		 * the pipes as they were, so escalate to the full device reset the
		 * non-CPIPE path uses and judge the device once more.
		 */
		if (test_r && !gate_skipped) {
			/*
			 * Escalating inside this recovery deadlocks: the call to
			 * loonggpu_device_reset() (ip_suspend -> asic_reset ->
			 * ip_resume -> loonggpu_gtt_mgr_recover) would run with
			 * lock_reset already held.  Reset handling never nests resets
			 * here.  Set the
			 * flag the reset selection consults and let the deferred
			 * recovery work start the attempt from a workqueue, outside
			 * this critical section.
			 */
			WRITE_ONCE(adev->force_full_reset, true);
			dev_err(adev->dev,
				"gate still failing (%d); requesting a full device reset on the next recovery\n",
				test_r);
			if (loonggpu_cpipe_schedule_recovery(adev))
				dev_info(adev->dev,
					 "a full-reset recovery has been queued\n");
		}

		if (test_r && !gate_skipped) {
			dev_err(adev->dev,
				"post-reset verification failed (%d); keeping the CPIPE failed\n",
				test_r);
			r = test_r;
		} else if (gate_skipped) {
			dev_info(adev->dev,
				 "post-reset verification: the graphics control test did not run (ring occupied); the rest of the gate passed\n");
		} else {
			dev_info(adev->dev, "post-reset verification passed\n");
		}
	}

	/* A GPIPE_RESET response does not establish that old GFX/XDMA/firmware
	 * DMA has drained: new control work passing is a liveness check, not a
	 * proof that old storage is reusable.  Without a domain-specific stop
	 * contract, retain the old bundles and keep admission offline instead of
	 * silently reopening. */
	if (!r && adev->family_type == CHIP_LG200) {
		for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
			if (adev->rings[i] && loonggpu_job_resources_pending(adev->rings[i])) {
				dev_err(adev->dev,
					"ring %s retains unquiesced DMA resources; refusing recovery admission\n",
					adev->rings[i]->name);
				r = -EOPNOTSUPP;
				break;
			}
		}
	}
	if (manage_cpipe)
		r = loonggpu_cpipe_recovery_finish(adev, r);

	/*
	 * Restore the display after a CPIPE-path reset.  That path resets with
	 * loonggpu_asic_reset() alone and never runs the IP suspend/resume pair
	 * that re-initialises every block on the full path, so the display block
	 * is left holding the state the reset destroyed and every page flip
	 * after the reset waits out its timeout - the desktop freeze the user
	 * sees after a fault even though the GPU is working again.  Re-run just
	 * the display block's resume, the single callback the full path would
	 * have called for it, and never let its result change the reset's
	 * verdict: a display that did not come back is worth reporting, not
	 * worth turning a working GPU into a failed one.
	 *
	 * Not after the full device reset, which already resumed every IP block,
	 * display included, in loonggpu_device_ip_resume_phase2().  The per-pipe
	 * and soft paths run no phase2 at all, which is why they need it.
	 */
	if (manage_cpipe && !r &&
	    adev->reset_proof.path != LOONGGPU_RESET_PATH_FULL) {
		unsigned int b;

		for (b = 0; b < adev->num_ip_blocks; b++) {
			struct loonggpu_ip_block *block = &adev->ip_blocks[b];
			int dr;

			if (!block->version ||
			    block->version->type != LOONGGPU_IP_BLOCK_TYPE_DCE ||
			    !block->version->funcs ||
			    !block->version->funcs->resume)
				continue;
			dr = block->version->funcs->resume(adev);
			dev_info(adev->dev,
				 "display resume after reset returned %d\n", dr);
			loonggpu_dc_flip_abort_pending(adev);
			/*
			 * Ask userspace to re-modeset.  The resume above restores
			 * the controller, but whatever commit was in flight when
			 * the fault hit is gone, and a compositor that keeps waiting
			 * on it paints nothing for the whole timeout.  A hotplug
			 * makes it redo the modeset instead.
			 */
			if (adev->ddev)
				drm_kms_helper_hotplug_event(adev->ddev);
			break;
		}
	}

	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		struct loonggpu_ring *ring = adev->rings[i];

		if (ring && READ_ONCE(ring->direct_owner) == current)
			loonggpu_ring_direct_exit(ring);
	}
	for (i = 0; schedulers_parked && !r && i < LOONGGPU_MAX_RINGS; ++i) {
		struct loonggpu_ring *ring = adev->rings[i];

		if (ring && lg_ring_sched_thread_avai(ring))
			r = loonggpu_sched_resume_new_epoch(ring);
	}

	/*
	 * One line that says what the attempt actually established, so a log
	 * reader never has to infer "the reset succeeded" into "every engine
	 * stopped".
	 */
	if (r) {
		/* bad news, how to tell it to userspace ? */
		adev->accel_working = false;
		dev_info(adev->dev,
			 "GPU reset(%d) failed (proof: path=%d acked=0x%x stopped=0x%x unproven=0x%x)\n",
			 atomic_read(&adev->gpu_reset_counter),
			 (int)adev->reset_proof.path,
			 adev->reset_proof.acked_mask,
			 adev->reset_proof.stopped_mask,
			 adev->reset_proof.unproven_mask);
	} else {
		dev_info(adev->dev,
			 "GPU reset(%d) succeeded! (proof: path=%d acked=0x%x stopped=0x%x unproven=0x%x)\n",
			 atomic_read(&adev->gpu_reset_counter),
			 (int)adev->reset_proof.path,
			 adev->reset_proof.acked_mask,
			 adev->reset_proof.stopped_mask,
			 adev->reset_proof.unproven_mask);
	}

	if (!r) {
		adev->accel_working = true;
		/* Everything the recovery ran after the reset, the known-good IB
		 * test included, passed.  This summarises r; it is not separate
		 * evidence, and the field is named accordingly. */
		adev->reset_proof.control_ok = true;
	}

unlock_reset:
	if (!r)
		loonggpu_admission_open(adev);
	else {
		/*
		 * Record the terminal reason rather than inferring it from a
		 * message.  A reset that was acknowledged but still ended here
		 * lost the device later: the known-good test, a resume phase or
		 * the scheduler restart.  One that was never acknowledged failed
		 * in the reset itself, and an unproven domain was latched where it
		 * was found.
		 */
		if (adev->offline_reason == LOONGGPU_OFFLINE_NONE)
			adev->offline_reason = adev->reset_proof.acked_mask ?
				LOONGGPU_OFFLINE_CONTROL_FAILED :
				LOONGGPU_OFFLINE_RESET_FAILED;
		loonggpu_admission_close(adev, LOONGGPU_ADMISSION_OFFLINE);
	}
	adev->in_gpu_reset = 0;
	mutex_unlock(&adev->lock_reset);
	return r;
}
