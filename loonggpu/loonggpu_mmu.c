#include <linux/firmware.h>
#include <drm/drm_cache.h>
#include "loonggpu.h"
#include <linux/delay.h>
#include "loonggpu_mmu.h"
#include "loonggpu_irq.h"
#include "loonggpu_helper.h"
#include "loonggpu_doorbell.h"
#include "loonggpu_vm.h"
#include "loonggpu_gtt_mgr_helper.h"

#define LOONGGPU_NUM_OF_VMIDS			4

static void mmu_set_gmc_funcs(struct loonggpu_device *adev);
static void mmu_set_irq_funcs(struct loonggpu_device *adev);

/**
 * mmu_vram_gtt_location - place VRAM and GART in the address space
 *
 * @adev: loonggpu_device pointer
 * @mc: loonggpu_gmc pointer
 */
static void mmu_vram_gtt_location(struct loonggpu_device *adev,
				       struct loonggpu_gmc *mc)
{
	u64 base = 0;

	/* TODO: read the VRAM base from a generic register. */

	/* Per the LS7A2000 memory map. */
	if (adev->chip == dev_7a2000 || adev->chip == dev_9a1000)
		base = 0x1000000000000;
	else if (adev->chip == dev_2k2000 || adev->chip == dev_2k3000)
		base = adev->gmc.aper_base;

	loonggpu_device_vram_location(adev, &adev->gmc, base);
	loonggpu_device_gart_location(adev, mc);
}

/**
 * mmu_mc_init - initialize the memory controller parameters
 *
 * @adev: loonggpu_device pointer
 *
 * Reads the VRAM aperture, sets the VRAM width and decides where VRAM and GART
 * live in the GPU's physical address space.
 *
 * Return: 0 on success, -ENOMEM if the fault record cannot be allocated.
 */
static int mmu_mc_init(struct loonggpu_device *adev)
{
	adev->gmc.vram_width = 32;

	adev->gmc.mc_mask = 0xffffffffffULL; /* 40 bit MC */

	adev->gmc.is_virtual_apu = !!loonggpu_virtual_apu;

	/* TODO: derive the aperture from pci_resource_start/len(pdev, 0). */

	if (loonggpu_using_ram) {
		adev->gmc.aper_base =  0x460000000;
		adev->gmc.aper_size = 0x10000000;
	} else {
		if (adev->family_type == CHIP_LG100 ||
		    adev->family_type == CHIP_LG200) {
			adev->gmc.aper_base = pci_resource_start(adev->pdev, 2);
			adev->gmc.aper_size = pci_resource_len(adev->pdev, 2);
		} else if (adev->family_type == CHIP_LG210) {
			adev->gmc.aper_base = pci_resource_start(adev->pdev, 0);
			adev->gmc.aper_size = pci_resource_len(adev->pdev, 0);
		}
	}

	adev->gmc.mc_vram_size = adev->gmc.aper_size;
	adev->gmc.real_vram_size = adev->gmc.aper_size;
	DRM_INFO("aper_base %#llx SIZE %#llx bytes \n", adev->gmc.aper_base, adev->gmc.aper_size);
	/* In case the PCI BAR is larger than the actual amount of vram */
	adev->gmc.visible_vram_size = adev->gmc.aper_size;
	if (adev->gmc.visible_vram_size > adev->gmc.real_vram_size)
		adev->gmc.visible_vram_size = adev->gmc.real_vram_size;

	/* set the gart size */
	if (loonggpu_gart_size == -1) {
		adev->gmc.gart_size = 256ULL << 20;
	} else {
		adev->gmc.gart_size = (u64)loonggpu_gart_size << 20;
	}

	adev->gmc.vm_fault_info = kmalloc(sizeof(struct loonggpu_vm_fault_info), GFP_KERNEL);

	if (!adev->gmc.vm_fault_info)
		return -ENOMEM;

	return 0;
}

/*
 * GART
 * VMID 0 addresses physical memory the way the kernel does.
 * VMIDs 1 and above belong to userspace clients and are managed by the loonggpu
 * vm code.
 */

/**
 * mmu_flush_gpu_tlb - gart tlb flush callback
 *
 * @adev: loonggpu_device pointer
 * @vmid: vm instance to flush
 *
 * Flush the TLB entries that belong to @vmid's page directory.
 */
static int mmu_flush_gpu_tlb(struct loonggpu_device *adev, uint32_t vmid)
{
	u64 result;

	if (adev->family_type == CHIP_LG100)
		result = loonggpu_cmd_exec(adev, GSCMD(GSCMD_MMU, MMU_FLUSH),
			LOONGGPU_MMU_FLUSH_PKT(vmid, LOONGGPU_MMU_FLUSH_VMID), 0);
	else if (adev->family_type == CHIP_LG200 ||
		 adev->family_type == CHIP_LG210)
		result = loonggpu_cmd_exec(adev,
			LG2XX_ICMD32(LG2XX_ICMD32_MOP_MMU,
				       LG2XX_ICMD32_SOP_MMU_FTLB),
			LOONGGPU_MMU_FLUSH_PKT(vmid, LOONGGPU_MMU_FLUSH_VMID), 0);
	else {
		DRM_ERROR("%s Illegal Family type %d\n", __FUNCTION__, adev->family_type);
		return -EINVAL;
	}

	return result == ~0ULL ? -ETIMEDOUT : 0;
}


/*
 * Host-command invalidation of every vmid.
 *
 * Same command as mmu_flush_gpu_tlb() but with the ALL selector, for the
 * present-mapping retry: the vmid the fault vector carries is the one the
 * pipeline is bound to now, and a graphics vmid is recycled between clients, so
 * the negative translation that has to go can belong to a different vmid than
 * the one reported.  The call site gates this with loonggpu_fault_flush_all.
 */
int loonggpu_mmu_flush_all_tlb(struct loonggpu_device *adev)
{
	u64 result;

	if (adev->family_type == CHIP_LG100)
		result = loonggpu_cmd_exec(adev, GSCMD(GSCMD_MMU, MMU_FLUSH),
			LOONGGPU_MMU_FLUSH_PKT(0, LOONGGPU_MMU_FLUSH_ALL), 0);
	else if (adev->family_type == CHIP_LG200 ||
		 adev->family_type == CHIP_LG210)
		result = loonggpu_cmd_exec(adev,
			LG2XX_ICMD32(LG2XX_ICMD32_MOP_MMU,
				       LG2XX_ICMD32_SOP_MMU_FTLB),
			LOONGGPU_MMU_FLUSH_PKT(0, LOONGGPU_MMU_FLUSH_ALL), 0);
	else
		return -EINVAL;

	return result == ~0ULL ? -ETIMEDOUT : 0;
}

/**
 * loonggpu_vm_fault_recently_cleared - did a VM remove @addr from its tables?
 *
 * @adev: device
 * @addr: faulting address
 * @pasid: PASID of the faulting VM, 0 if unknown
 *
 * Looks for a recent clear covering @addr in the page-table log, which is what
 * separates a stale access from a broken page table.  Lock free: the log
 * publishes ts_ns last, so this is safe in the fault handler's hard-IRQ
 * context.
 *
 * Return: true when a recent clear covered the address.
 */
bool loonggpu_vm_fault_recently_cleared(struct loonggpu_device *adev, u64 addr,
					u32 pasid)
{
	unsigned int next = (unsigned int)atomic_read(&adev->pte_op_next);
	u64 now = ktime_get_ns();
	u64 window = (u64)max(loonggpu_fault_stale_window_ms, 1) * 1000000ULL;
	unsigned int n;

	if (!addr)
		return false;

	for (n = 0; n < ARRAY_SIZE(adev->pte_op_log); ++n) {
		unsigned int slot = (next - 1 - n) &
				    (ARRAY_SIZE(adev->pte_op_log) - 1);
		typeof(adev->pte_op_log[0]) *op = &adev->pte_op_log[slot];
		u64 ts = READ_ONCE(op->ts_ns);

		if (!ts || op->is_map)
			continue;
		/*
		 * The evidence must belong to the VM that faulted: every client
		 * maps its arena at 0x100000000, so another client's clear in
		 * the same band would otherwise "cover" this address.
		 */
		if (pasid && op->vm_pasid != pasid)
			continue;
		if (addr < op->start_va || addr > op->end_va)
			continue;
		if (now > ts && now - ts > window)
			continue;
		return true;
	}

	return false;
}

/**
 * loonggpu_vm_clear_window_hit - is @addr inside a range this VM cleared?
 *
 * @adev: device
 * @pasid: VM to ask
 * @addr: faulting address
 *
 * The log-independent half of the stale-fault evidence: one wide clear, such as
 * a client dropping an arena, stays visible for the whole window even after a
 * burst of unrelated page-table updates has wrapped the shared log.  Safe in
 * the fault handler's hard-IRQ context: one spinlock, no allocation.
 *
 * Return: true when the VM cleared a range covering @addr within the window.
 */
bool loonggpu_vm_clear_window_hit(struct loonggpu_device *adev, u32 pasid,
				  u64 addr)
{
	struct loonggpu_vm *vm;
	unsigned long flags;
	u64 now = ktime_get_ns();
	u64 window = (u64)max(loonggpu_fault_stale_window_ms, 1) * 1000000ULL;
	bool hit = false;

	if (!addr)
		return false;

	spin_lock_irqsave(&adev->vm_manager.pasid_lock, flags);
	vm = idr_find(&adev->vm_manager.pasid_idr, pasid);
	if (vm && READ_ONCE(vm->clear_win_ts) &&
	    now - READ_ONCE(vm->clear_win_ts) <= window) {
		unsigned int i;

		/* Exact membership, not a bounding box: an address between two
		 * clears was never cleared by this VM. */
		for (i = 0; i < READ_ONCE(vm->clear_win_count); i++) {
			if (addr >= READ_ONCE(vm->clear_win_lo[i]) &&
			    addr <= READ_ONCE(vm->clear_win_hi[i])) {
				hit = true;
				break;
			}
		}
	}
	spin_unlock_irqrestore(&adev->vm_manager.pasid_lock, flags);

	return hit;
}

static void mmu_flush_gpu_retry(struct loonggpu_device *adev,
					uint32_t vmid, u32 port)
{
	if (adev->family_type == CHIP_LG100) 
		;
	else if (adev->family_type == CHIP_LG200 ||
		 adev->family_type == CHIP_LG210)
		loonggpu_cmd_exec(adev, LG2XX_ICMD32(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_RETRY),
				port << 16 | vmid << 8,
				0);
	else
		DRM_ERROR("%s Illegal Family type %d\n", __FUNCTION__, adev->family_type);
}

/* Counters and knobs for the decision below; the knobs are module parameters,
 * so this per-submission path never prints. */
extern unsigned long loonggpu_pgd_writes;
extern unsigned long loonggpu_pgd_skips;
extern int loonggpu_pgd_skip;
extern int loonggpu_pgd_partial_write;
extern int loonggpu_vmid_grace_us;
extern int loonggpu_flush_skip;

static uint64_t mmu_emit_flush_gpu_tlb(struct loonggpu_ring *ring,
					    unsigned vmid, uint64_t pd_addr)
{
	uint32_t reg;
	bool base_moved = true;

	reg = LOONGGPU_MMU_VMID_OF_PGD(vmid);

	/*
	 * Record every page-directory base this driver programs, per vmid: the
	 * per-job flush is conditional, so which base a job actually ran under
	 * is not evident from anywhere else, and a walk that used a null base
	 * faults at an address equal to the page-directory entry offset of the
	 * faulting VA.  This line separates "never programmed" from "programmed
	 * and then clobbered".
	 */
	if (loonggpu_vmid_trace)
		dev_info(ring->adev->dev, "pgd: ring=%s vmid=%u pd=0x%llx\n",
			 ring->name, vmid, (unsigned long long)pd_addr);

	/*
	 * Track what this vmid's page-directory base was programmed to: a fault
	 * on a mapped VA is either a walk with a stale base or a mismatch
	 * between the table contents and what the walker cached.
	 */
	bool pd_changed = true;
	/* A 32-bit write cannot be sampled half way through, so a base that
	 * moves inside its own 4 GiB window needs only its low word and has no
	 * tear window at all. */
	bool write_lo = true, write_hi = true;

	if (vmid < ARRAY_SIZE(ring->adev->vmid_pgd)) {
		struct loonggpu_device *rdev = ring->adev;
		const u64 previous = rdev->vmid_pgd[vmid].pgd;
		const bool have_previous = previous != 0 &&
					   rdev->vmid_pgd[vmid].reset_count ==
					      atomic_read(&rdev->gpu_reset_counter);
		u32 reset_count = atomic_read(&rdev->gpu_reset_counter);
		bool same = rdev->vmid_pgd[vmid].pgd == pd_addr &&
			    rdev->vmid_pgd[vmid].reset_count == reset_count;

		/*
		 * Ask the hardware, not the bookkeeping: the register can be
		 * changed by something else - the firmware's own MMU setup, a
		 * suspend/resume, or a vmid handed to the other pipe - and a
		 * skip based on "already written" would leave the walker with a
		 * base nobody programmed.  MMIO reads are safe here in either
		 * context.
		 *
		 * The readback also keeps a skip honest, except that host reads
		 * of the whole 0x10000 block return 0 on this part.  A
		 * programmed base is never 0, so an all-zero read means "cannot
		 * tell", not "the register holds 0": treating it as a mismatch
		 * would pin pd_changed to true and disable the skip entirely.
		 */
		const u32 hw_lo = loonggpu_mm_rreg(rdev, reg, 0);
		const u32 hw_hi = loonggpu_mm_rreg(rdev, reg + 4, 0);
		const bool hw_valid = hw_lo || hw_hi;

		pd_changed = !same || !loonggpu_pgd_skip ||
			     (hw_valid && (hw_lo != lower_32_bits(pd_addr) ||
					   hw_hi != upper_32_bits(pd_addr)));
		if (!same)
			rdev->vmid_pgd[vmid].real_changes++;
		base_moved = pd_changed;
		/*
		 * Write only the halves that move.
		 *
		 * The base is programmed through two 32-bit WREGs, and a walk
		 * that samples the register between them sees a mixed pair - a
		 * page directory nobody programmed, whose entries produce the
		 * fault this code guards against.  A base change almost always
		 * stays inside the same 4 GiB window, so writing one dword
		 * removes the tear window from it.  When both halves really
		 * move (a base crossing a 4 GiB boundary, or a vmid handed to a
		 * VM whose tables live elsewhere) both writes happen, in the
		 * order that leaves the register pointing at a page directory
		 * that is merely wrong for a moment rather than one that cannot
		 * exist.
		 */
		if (have_previous && loonggpu_pgd_partial_write) {
			write_lo = lower_32_bits(previous) != lower_32_bits(pd_addr);
			write_hi = upper_32_bits(previous) != upper_32_bits(pd_addr);
			/*
			 * Both halves unchanged is the common case: the base
			 * moves only when the VM's root page directory does.
			 * The write halves stay true, so a pd_changed forced by
			 * another term (the knob, or a readback that disagrees)
			 * still writes the whole base; pd_changed itself is
			 * left as computed.
			 */
			if (!write_lo && !write_hi)
				write_lo = write_hi = true;
		}
		rdev->vmid_pgd[vmid].pgd = pd_addr;
		rdev->vmid_pgd[vmid].reset_count = reset_count;
		rdev->vmid_pgd[vmid].ts_ns = ktime_get_ns();
		rdev->vmid_pgd[vmid].pid = current->pid;
		memcpy(rdev->vmid_pgd[vmid].comm, current->comm,
		       sizeof(rdev->vmid_pgd[vmid].comm));
	}

	/*
	 * Program the page-directory base only when it moved.
	 *
	 * A submission whose page directory did not change would otherwise
	 * re-program the value already in the register, and each of those
	 * writes is a window in which a walk already in flight on the other
	 * ring sharing this vmid can read half a base: a protection fault at an
	 * address nothing maps, high address bits zero, reported against the
	 * new owner's PASID.  Not writing the register when nothing changed is
	 * the cheapest way to close that window.
	 *
	 * The invalidation below is still emitted every time: it is the page
	 * tables that may have changed, and their change is what the TLB has to
	 * be told about.  The reset counter in the record covers the one case
	 * where the hardware's copy is gone but the record says otherwise.
	 */
	if (pd_changed) {
		/*
		 * Grace before reprogramming a base that really changes.
		 *
		 * Every fault that could be matched to a trigger has one shape:
		 * the faulting vmid's base was written by the gfx ring shortly
		 * before, the faulting vmid had nothing in flight on that ring,
		 * and the failing access used a translation the new table does
		 * not have.  The waits in loonggpu_vmid_grab() cover every
		 * fence the previous owner left behind and the emission order
		 * here is right (base, then invalidate), so what is left is a
		 * walk that was already in the memory system when the base
		 * moved.
		 *
		 * A real change is rare, so a bounded pause costs almost
		 * nothing over a boot.  It is skipped in interrupt context: the
		 * fault retry path shares this function and must never sleep or
		 * spin there.
		 */
		if (loonggpu_vmid_grace_us > 0 && !in_interrupt())
			udelay(loonggpu_vmid_grace_us);
		if (vmid < ARRAY_SIZE(ring->adev->vmid_pgd))
			ring->adev->vmid_pgd[vmid].changes++;
		if (write_lo) {
			loonggpu_pgd_writes++;
			loonggpu_ring_emit_wreg(ring, reg, lower_32_bits(pd_addr));
		}
		if (write_hi) {
			loonggpu_pgd_writes++;
			loonggpu_ring_emit_wreg(ring, reg + 4,
						upper_32_bits(pd_addr));
		}
	} else {
		loonggpu_pgd_skips++;
	}

	/*
	 * A page-table update job runs with the *kernel's* vmid (0), because a
	 * graphics VM's vmid is assigned dynamically at submission time - so
	 * vmid 0 says nothing about whose translations the PTEs just written
	 * belong to.  A per-vmid invalidate here therefore clears nothing that
	 * matters: the client's vmid keeps whatever it learned the last time it
	 * walked those VAs, including a *negative* entry cached before the
	 * update, and its next access to a freshly mapped page faults.  Flush
	 * every vmid for a kernel job: correctness first, and this only happens
	 * on the page-table update path, never per draw.
	 *
	 * Skipping the invalidate when the base did not move is available as
	 * loonggpu.flush_skip and defaults to off: a page-table update that
	 * leaves the base alone still needs this invalidation, and that is not
	 * visible from here.
	 */
	if (!(loonggpu_flush_skip && !base_moved))
		loonggpu_ring_emit_wreg(ring, LOONGGPU_MMU_FLUSH_CTRL_OFFSET,
					LOONGGPU_MMU_FLUSH_PKT(
						vmid, vmid ? LOONGGPU_MMU_FLUSH_VMID
							   : LOONGGPU_MMU_FLUSH_ALL));

	return pd_addr;
}

/**
 * mmu_set_pte_pde - update the page tables using MMIO
 *
 * @adev: loonggpu_device pointer
 * @cpu_pt_addr: cpu address of the page table
 * @gpu_page_idx: entry in the page table to update
 * @addr: dst addr to write into pte/pde
 * @flags: access flags
 *
 * Update the page tables using the CPU.
 */
static int mmu_set_pte_pde(struct loonggpu_device *adev, void *cpu_pt_addr,
				uint32_t gpu_page_idx, uint64_t addr,
				uint64_t flags)
{
	void __iomem *ptr = (void *)cpu_pt_addr;
	uint64_t value;

	/*
	 * PTE format:
	 * 63:40 reserved
	 * 39:12 physical page base address
	 * 7:4 zinf
	 * 3 writeable
	 * 2 exception
	 * 1 hugepage
	 * 0 present
	 *
	 */
	value = addr & 0xFFFFFFFFFFFFF000ULL;
	value |= flags;

	writeq(value, ptr + (gpu_page_idx * LOONGGPU_MMU_PTE_SIZE));

	return 0;
}

static uint64_t mmu_get_vm_pte_flags(struct loonggpu_device *adev,
					  uint32_t flags)
{
	uint64_t pte_flag = 0;

	if (flags & LOONGGPU_VM_PAGE_READABLE)
		pte_flag |= LOONGGPU_PTE_PRESENT;
	if (flags & LOONGGPU_VM_PAGE_WRITEABLE)
		pte_flag |= LOONGGPU_PTE_WRITEABLE;

	return pte_flag;
}

static void mmu_get_vm_pde(struct loonggpu_device *adev, int level,
				uint64_t *addr, uint64_t *flags)
{
}

/**
 * mmu_gart_enable - enable the GART
 *
 * @adev: loonggpu_device pointer
 *
 * Pins the GART table, then programs the MMU: the GART as a one-level page
 * directory for VMID 0, the three-level geometry for the client VMIDs, the
 * exception vector, the safe address, and the flush that follows the enable.
 *
 * Return: 0 on success, or a negative error code.
 */
static int mmu_gart_enable(struct loonggpu_device *adev)
{
	int r, i;

	if (adev->gart.robj == NULL) {
		dev_err(adev->dev, "No VRAM object for PCIE GART.\n");
		return -EINVAL;
	}
	r = loonggpu_gart_table_vram_pin(adev);
	if (r)
		return r;

	if (adev->family_type == CHIP_LG100) {
		loonggpu_cmd_exec(adev, GSCMD(GSCMD_MMU, MMU_SET_EXC), 3, 0);
		loonggpu_cmd_exec(adev, GSCMDi(GSCMD_MMU, MMU_SET_PGD, 0), \
				lower_32_bits(adev->gart.table_addr), upper_32_bits(adev->gart.table_addr));
		loonggpu_cmd_exec(adev, GSCMD(GSCMD_MMU, MMU_SET_SAFE), \
				lower_32_bits(adev->dummy_page_addr), upper_32_bits(adev->dummy_page_addr));
		loonggpu_cmd_exec(adev, GSCMDi(GSCMD_MMU, MMU_SET_DIR, 0),
				LOONGGPU_MMU_DIR_CTRL_256M_1LVL, 0);

		for (i = 1; i < LOONGGPU_NUM_OF_VMIDS; i++) {
			loonggpu_cmd_exec(adev, GSCMDi(GSCMD_MMU, MMU_SET_DIR, i),
					LOONGGPU_MMU_DIR_CTRL_1T_3LVL, 0);
		}

		loonggpu_cmd_exec(adev, GSCMD(GSCMD_MMU, MMU_ENABLE), MMU_ENABLE, ~1);
		loonggpu_cmd_exec(adev, GSCMD(GSCMD_MMU, MMU_FLUSH), LOONGGPU_MMU_FLUSH_PKT(0, LOONGGPU_MMU_FLUSH_ALL), 0);
	}
	else if (adev->family_type == CHIP_LG200 ||
		 adev->family_type == CHIP_LG210) {
		loonggpu_cmd_exec(adev, LG2XX_ICMD32(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_UEXP), 3, 0);
		loonggpu_cmd_exec(adev, LG2XX_ICMD32i(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_UDIR, 0), \
				lower_32_bits(adev->gart.table_addr), upper_32_bits(adev->gart.table_addr));
		loonggpu_cmd_exec(adev, LG2XX_ICMD32(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_USAFE), \
				lower_32_bits(adev->dummy_page_addr), upper_32_bits(adev->dummy_page_addr));
		loonggpu_cmd_exec(adev, LG2XX_ICMD32i(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_UPG, 0),
				LOONGGPU_MMU_DIR_CTRL_512M_1LVL, 0);

		/*
		 * Every client context gets the three-level 1T geometry: VMIDs
		 * 1..7, the whole client range this part implements
		 * (LOONGGPU_LG2XX_NUM_HW_VMIDS).
		 */
		for (i = 1; i < LOONGGPU_NUM_VMID; i++) {
			loonggpu_cmd_exec(adev, LG2XX_ICMD32i(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_UPG, i),
					LOONGGPU_MMU_DIR_CTRL_1T_3LVL, 0);
		}

		loonggpu_cmd_exec(adev, LG2XX_ICMD32(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_MMUEN), MMU_ENABLE | 
			      (loonggpu_noretry ? LOONGGPU_LG2XX_MMU_EN_FAULT : 0), ~1);
		loonggpu_cmd_exec(adev, LG2XX_ICMD32(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_FTLB), 
				LOONGGPU_MMU_FLUSH_PKT(0, LOONGGPU_MMU_FLUSH_ALL), 0);
	}
	else
		DRM_ERROR("%s Illegal Family type %d\n", __FUNCTION__, adev->family_type);

	DRM_INFO("PCIE GART of %uM enabled (table at 0x%016llX).\n",
		 (unsigned)(adev->gmc.gart_size >> 20),
		 (unsigned long long)adev->gart.table_addr);
	/*
	 * Resolve the tri-state sentinel here, once.  The module parameter is
	 * documented as "0 = retry enabled, 1 = retry disabled, -1 auto", and
	 * nothing resolved the -1: the flag is truthy, so every user of it took
	 * the no-retry branch - the KCD ISR filters MMU page faults out,
	 * loonggpu_lgkcd_gpuvm_fault() returns before doing anything, and a
	 * faulting engine is neither retried nor aborted.
	 *
	 * The auto value keeps what this function already programs into MMUEN
	 * (LOONGGPU_LG2XX_MMU_EN_FAULT, 0x7fff0000, whose exact semantics are
	 * unresolved), so resolving it cannot change hardware behaviour by
	 * itself.
	 */
	if (loonggpu_noretry == -1) {
		/*
		 * With retries enabled (noretry=0) the MMU retries the access
		 * itself: no reports, so no fault lines, but the damage stays
		 * inside the compute queue and graphics keeps working.  With
		 * retries disabled (noretry=1) the fault is reported to the
		 * host and the faulting engine waits for it; this driver has no
		 * working resume, so the wait becomes the XDMA ring timeout,
		 * the reset is refused for a non-gfx ring and the whole device
		 * is lost.
		 *
		 * Containment is the better default: a device that survives a
		 * bad compute submission is worth more than a log line about a
		 * wedge.  Set loonggpu.noretry=1 to get the reports back while
		 * debugging.
		 */
		if (adev->family_type == CHIP_LG200 ||
		    adev->family_type == CHIP_LG210)
			loonggpu_noretry = 0;
		else
			loonggpu_noretry = 1;
	}
	adev->gart.ready = true;
	adev->gmc.noretry = loonggpu_noretry;
	return 0;
}

static int mmu_gart_init(struct loonggpu_device *adev)
{
	int r;

	if (adev->gart.robj) {
		WARN(1, "LOONGGPU PCIE GART already initialized\n");
		return 0;
	}
	/* Initialize common gart structure */
	r = loonggpu_gart_init(adev);
	if (r)
		return r;
	adev->gart.table_size = adev->gart.num_gpu_pages * LOONGGPU_MMU_PTE_SIZE;
	adev->gart.gart_pte_flags = 0;
	return loonggpu_gart_table_vram_alloc(adev);
}

/**
 * mmu_gart_disable - gart disable
 *
 * @adev: loonggpu_device pointer
 *
 * This disables all VM page table ().
 */
static void mmu_gart_disable(struct loonggpu_device *adev)
{
	loonggpu_gart_table_vram_unpin(adev);
}

static int mmu_early_init(void *handle)
{
	struct loonggpu_device *adev = (struct loonggpu_device *)handle;

	mmu_set_gmc_funcs(adev);
	mmu_set_irq_funcs(adev);

	spin_lock_init(&adev->gmc.invalidate_lock);

	return 0;
}

static int mmu_late_init(void *handle)
{
	struct loonggpu_device *adev = (struct loonggpu_device *)handle;

	loonggpu_bo_late_init(adev);

	if (loonggpu_vm_fault_stop != LOONGGPU_VM_FAULT_STOP_ALWAYS)
		return loonggpu_irq_get(adev, &adev->gmc.vm_fault, 0);
	else
		return 0;
}

static inline int mmu_irq_set(struct loonggpu_device *adev)
{
	int r;
	unsigned src_id_mmu_page_fault = 0;
	unsigned src_id_mmu_port_fault = 0;

	switch (adev->family_type)
	{
	case CHIP_LG100:
		src_id_mmu_page_fault = LOONGGPU_SRCID_GFX_PAGE_INV_FAULT;
		src_id_mmu_port_fault = LOONGGPU_SRCID_GFX_MEM_PROT_FAULT;
		break;
	case CHIP_LG200:
	case CHIP_LG210:
		src_id_mmu_page_fault = LOONGGPU_LG200_SRCID_MMU_PAGE_FAULT;
		src_id_mmu_port_fault = LOONGGPU_LG200_SRCID_MMU_PORT_FAULT;
		break;
	default:
		DRM_ERROR("%s Illegal Family type %d\n", __FUNCTION__, adev->family_type);
		break;
	}
	r = loonggpu_irq_add_id(adev, LOONGGPU_IH_CLIENTID_LEGACY, src_id_mmu_page_fault, &adev->gmc.vm_fault);
	if (r)
		return r;

	r = loonggpu_irq_add_id(adev, LOONGGPU_IH_CLIENTID_LEGACY, src_id_mmu_port_fault, &adev->gmc.vm_fault);
	if (r)
		return r;

	return 0;
}

static inline void mmu_set_dma_consistent(struct loonggpu_device *adev)
{
	int r;
	int dma_bits;

	/* set DMA mask + need_dma32 flags.
	 * PCIE - can handle 40-bits.
	 * PCI - dma32 for legacy pci gart, 40 bits on newer asics
	 */
	adev->need_dma32 = false;
	dma_bits = 40;
	r = lg_pci_set_dma_mask(adev->pdev, &adev->pdev->dev, DMA_BIT_MASK(dma_bits));
	if (r) {
		adev->need_dma32 = true;
		dma_bits = 32;
		pr_warn("loonggpu: No suitable DMA available\n");
	}
	r = lg_pci_set_consistent_dma_mask(adev->pdev, &adev->pdev->dev, DMA_BIT_MASK(dma_bits));
	if (r) {
		lg_pci_set_consistent_dma_mask(adev->pdev, &adev->pdev->dev, DMA_BIT_MASK(32));
		pr_warn("loonggpu: No coherent DMA available\n");
	}

	adev->gmc.dma_bits = dma_bits;

	if (adev->family_type != CHIP_LG210) {
		r = lg_pci_set_dma_mask(adev->loongson_dc, &adev->loongson_dc->dev, DMA_BIT_MASK(dma_bits));
		if (r)
			pr_warn("loonggpu dc: No suitable DMA available\n");

		r = lg_pci_set_consistent_dma_mask(adev->loongson_dc, &adev->loongson_dc->dev, DMA_BIT_MASK(dma_bits));
		if (r) {
			lg_pci_set_consistent_dma_mask(adev->loongson_dc, &adev->loongson_dc->dev, DMA_BIT_MASK(32));
			pr_warn("loonggpu dc: No coherent DMA available\n");
		}
	}
}

static inline int mmu_vm_manager_init(struct loonggpu_device *adev)
{

	/*
	 * The VM address space and its page-table depth follow from the single
	 * @max_bits value, not from the amount of system RAM.
	 */
	loonggpu_vm_adjust_size(adev, 64, 2, 40);

	/*
	 * VMID 0 is reserved for the kernel.  The pool this driver draws from
	 * is the DRM half of the vmid partition the firmware was built with,
	 * and it must stay that half.
	 *
	 * loonggpu_cpipe_init() seals ownership as drm=GENMASK(3,1)
	 * kcd=GENMASK(7,4) - VMIDs 1..3 for this pipe, 4..7 for the KCD pipe -
	 * and the two pipes share one set of per-vmid page-directory registers,
	 * so a vmid is not a pool this driver may draw from freely.  A DRM VM
	 * placed above 3 sits outside its own pipe's bitmap and faults on its
	 * own GTT mappings.  Widen this only together with the CPIPE partition.
	 *
	 * Extra clients therefore force a vmid handover between them, which is
	 * what vmid_strict_idle and vmid_handover_idle are for.
	 */
	adev->vm_manager.id_mgr.num_ids = LOONGGPU_NUM_OF_VMIDS;
	adev->vm_manager.first_kcd_vmid = 4;
	loonggpu_vm_manager_init(adev);

	/* base offset of vram pages */
	if (loonggpu_using_ram)
		adev->vm_manager.vram_base_offset = adev->gmc.aper_base;
	else
		adev->vm_manager.vram_base_offset = 0x1000000000000;

	return 0;
}

static int mmu_sw_init(void *handle)
{
	int r;
	struct loonggpu_device *adev = (struct loonggpu_device *)handle;

	r = mmu_irq_set(adev);
	if (r)
		return r;

	mmu_set_dma_consistent(adev);

	adev->need_swiotlb = lg_drm_need_swiotlb(adev->gmc.dma_bits);

	r = mmu_mc_init(adev);
	if (r)
		return r;

	mmu_vram_gtt_location(adev, &adev->gmc);

	/* Memory manager via ttm*/
	r = loonggpu_bo_init(adev);
	if (r)
		return r;

	r = mmu_gart_init(adev);
	if (r)
		return r;

	r = mmu_vm_manager_init(adev);
	if (r)
		return r;

	return 0;
}

static int mmu_sw_fini(void *handle)
{
	struct loonggpu_device *adev = (struct loonggpu_device *)handle;

	loonggpu_gem_force_release(adev);
	loonggpu_vm_manager_fini(adev);
	kfree(adev->gmc.vm_fault_info);
	loonggpu_gart_table_vram_free(adev);
	loonggpu_bo_fini(adev);
	loonggpu_gart_fini(adev);
	release_firmware(adev->gmc.fw);
	adev->gmc.fw = NULL;

	return 0;
}

static int mmu_hw_init(void *handle)
{
	int r;
	struct loonggpu_device *adev = (struct loonggpu_device *)handle;

	r = mmu_gart_enable(adev);
	if (r)
		return r;

	r = loonggpu_doorbell_enable(adev, true);
	if (r)
		return r;

	return r;
}

static int mmu_hw_fini(void *handle)
{
	struct loonggpu_device *adev = (struct loonggpu_device *)handle;

	loonggpu_irq_put(adev, &adev->gmc.vm_fault, 0);
	loonggpu_doorbell_disable(adev);
	mmu_gart_disable(adev);

	return 0;
}

static int mmu_suspend(void *handle)
{
	struct loonggpu_device *adev = (struct loonggpu_device *)handle;

	mmu_hw_fini(adev);

	return 0;
}

static int mmu_resume(void *handle)
{
	int r;
	struct loonggpu_device *adev = (struct loonggpu_device *)handle;

	r = mmu_hw_init(adev);
	if (r)
		return r;

	loonggpu_vmid_reset_all(adev);

	return 0;
}

static bool mmu_is_idle(void *handle)
{
	return true;
}

static bool mmu_check_soft_reset(void *handle)
{
	return false;
}

static int mmu_pre_soft_reset(void *handle)
{
	return 0;
}

static int mmu_soft_reset(void *handle)
{
	return 0;
}

static int mmu_post_soft_reset(void *handle)
{
	return 0;
}

static int mmu_vm_fault_interrupt_state(struct loonggpu_device *adev,
					     struct loonggpu_irq_src *src,
					     unsigned type,
					     enum loonggpu_interrupt_state state)
{
	uint32_t cmd = 0;
	switch (adev->family_type) {
	case CHIP_LG100:
		cmd = GSCMD(GSCMD_MMU, MMU_SET_EXC);
		break;
	case CHIP_LG200:
	case CHIP_LG210:
		cmd = LG2XX_ICMD32(LG2XX_ICMD32_MOP_MMU, LG2XX_ICMD32_SOP_MMU_UEXP);
		break;
	default:
		DRM_ERROR("%s Illegal Family type %d\n", __FUNCTION__, adev->family_type);
		break;
	}

	switch (state) {
	case LOONGGPU_IRQ_STATE_DISABLE:
		loonggpu_cmd_exec(adev, cmd, 0, ~1);
		break;
	case LOONGGPU_IRQ_STATE_ENABLE:
		loonggpu_cmd_exec(adev, cmd, 1, ~1);
		break;
	default:
		break;
	}

	return 0;
}

/*
 * fault_dump_snapshot_ib - print the dwords the submit ledger recorded
 *
 * The ledger keeps a bounded snapshot of the first 32 and the last 16 dwords of
 * a job's first IB (struct loonggpu_ring.submit_log); loonggpu_ib_map_user()
 * supplies the kernel mapping a client IB needs for that.
 *
 * This is where the descriptor values behind an address-less fault become
 * visible.
 */
static void fault_dump_snapshot_ib(struct loonggpu_device *adev,
				   struct loonggpu_ring *ring, int slot)
{
	typeof(ring->submit_log[0]) snap;
	u32 row[8];
	int i, k;

	if (!ring || slot < 0 || slot >= LOONGGPU_RING_SUBMIT_LOG)
		return;
	snap = ring->submit_log[slot];
	if (!snap.ib_head_len && !snap.ib_tail_len) {
		dev_err(adev->dev,
			"    %s ib[slot %d]: no dwords recorded (ib=0x%llx len=%u from_client=%d)\n",
			ring->name, slot, (unsigned long long)snap.ib_addr,
			snap.ib_len, snap.from_client);
		return;
	}
	dev_err(adev->dev,
		"    %s ib[slot %d]: seq=%u ib=0x%llx len=%u dw head=%u tail=%u from_client=%d\n",
		ring->name, slot, snap.seq, (unsigned long long)snap.ib_addr,
		snap.ib_len, snap.ib_head_len, snap.ib_tail_len,
		snap.from_client);
	for (i = 0; i < snap.ib_head_len; i += 8) {
		for (k = 0; k < 8; k++)
			row[k] = (i + k < snap.ib_head_len) ? snap.ib_head[i + k] : 0;
		dev_err(adev->dev,
			"    ib head[%02d]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			i, row[0], row[1], row[2], row[3], row[4], row[5], row[6],
			row[7]);
	}
	for (i = 0; i < snap.ib_tail_len; i += 8) {
		for (k = 0; k < 8; k++)
			row[k] = (i + k < snap.ib_tail_len) ? snap.ib_tail[i + k] : 0;
		dev_err(adev->dev,
			"    ib tail[%02d]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			i, row[0], row[1], row[2], row[3], row[4], row[5], row[6],
			row[7]);
	}
}

/*
 * fault_dump_ib - print the first dwords of a submitted indirect buffer
 *
 * The fault vector on this part carries no usable address for some faults
 * (src_data = 0 / 0x8xxx0000, addr 0x0), so "which access faulted" has to be
 * answered from the commands the hardware was given.  The IB is the only place
 * the descriptor values live, and the ring's own dwords only name its GPU
 * address.
 *
 * Reads the sa pool's permanent kernel mapping: no kmap, no lock, no walk, so
 * it is safe in the hard-IRQ context this dump runs in.  Bounded to the pool,
 * so a recycled or bogus ib_addr prints nothing instead of faulting the host.
 */
static void fault_dump_ib(struct loonggpu_device *adev,
			  struct loonggpu_ring *ring, const char *tag, u64 ib)
{
	struct loonggpu_sa_manager *pool = &adev->ring_tmp_bo;
	const u32 *p;
	int d;

	if (!ib || !pool->cpu_ptr || !pool->size)
		return;
	if (ib < pool->gpu_addr || ib - pool->gpu_addr >= pool->size)
		return;
	if (ib - pool->gpu_addr + 32 * sizeof(u32) > pool->size)
		return;

	p = (const u32 *)((u8 *)pool->cpu_ptr + (ib - pool->gpu_addr));
	for (d = 0; d < 32; d += 8) {
		u32 dw[8];
		int k;

		for (k = 0; k < 8; k++)
			dw[k] = READ_ONCE(p[d + k]);
		dev_err(adev->dev,
			"    %s ib[%02d]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			ring->name, d, dw[0], dw[1], dw[2], dw[3], dw[4], dw[5],
			dw[6], dw[7]);
	}
}

/*
 * What the fault path can safely say about why an access to a VA the VM has
 * mapped still faults.
 *
 * The page tables cannot be walked and the PT BO cannot be kmap()ed here: this
 * runs in hard IRQ context, the page-table tree is mutated concurrently by the
 * process-context update path, and kmap may sleep.  Only IRQ-safe reads are
 * done.
 *
 * Printed: the PGD base the driver last programmed for this vmid (recorded by
 * mmu_emit_flush_gpu_tlb), the PGD base the VM's root BO has now, and the
 * page-table generation against the generation the driver believes it flushed.
 * A matching base with equal generations points at a cached negative
 * translation, a stale base at a walk that used a different page directory.
 * The hardware's own base register completes the picture, because the software
 * state can agree while the register holds something else.
 */
static void mmu_print_fault_pte(struct loonggpu_device *adev, u32 pasid,
				u32 vmid, u64 addr)
{
	struct loonggpu_vm *vm;
	unsigned long flags;
	u64 pgd_now = 0, pt_gen = 0, flushed_gen = 0;
	u64 pt_terminal = 0, pt_pending_gen = 0, pt_evicted = 0;
	enum loonggpu_pt_op pt_pending = LOONGGPU_PT_OP_MAX;
	const char *pt_state;
	bool pt_have_vm;
	char age[32];

	spin_lock_irqsave(&adev->vm_manager.pasid_lock, flags);
	vm = idr_find(&adev->vm_manager.pasid_idr, pasid);
	pt_have_vm = vm != NULL;
	if (vm) {
		pt_gen = READ_ONCE(vm->pt_gen);
		flushed_gen = READ_ONCE(vm->flushed_gen);
		/*
		 * The typed page-table answer, and the only place a fault reads
		 * it: pt_gen says a change was published, terminal says the TLB
		 * invalidation covering it was performed.  A covering clear
		 * whose generation never left the published state is the shape
		 * of a fault on a present mapping walked through a stale entry,
		 * and without this line the dump could only offer pt_gen
		 * against flushed_gen, which moves only when a submission
		 * happened to need a flush.  pt_pending names what is stuck, so
		 * the next dump says which clear is still pending instead of
		 * leaving two numbers to interpret.
		 *
		 * Both queries take flush_lock, which is taken under pasid_lock
		 * here; nothing takes them in the other order.
		 */
		pt_terminal = loonggpu_vm_pt_terminal_gen(vm);
		pt_pending = loonggpu_vm_pt_pending_op(vm, &pt_pending_gen);
		pt_evicted = READ_ONCE(vm->pt_ticket_evicted);
		if (vm->root.base.bo)
			pgd_now = lg_loonggpu_ttm_alloc_gart_get_bo_offset(
				adev, &vm->root.base.bo->tbo);
	}
	spin_unlock_irqrestore(&adev->vm_manager.pasid_lock, flags);

	dev_err(adev->dev,
		"  pte-probe: vmid=%u va=0x%llx vm_found=%d pgd_now=0x%llx pt_gen=%llu flushed_gen=%llu (no page-table walk: hard IRQ context)\n",
		vmid, (unsigned long long)addr, vm ? 1 : 0,
		(unsigned long long)pgd_now,
		(unsigned long long)pt_gen, (unsigned long long)flushed_gen);

	/*
	 * Separate the three outcomes, because they mean different things and
	 * only one of them is safe:
	 *
	 *   - a ticket is still unfinished in the window: the driver published
	 *   a change and has not observed the invalidation covering it;
	 *   - nothing is left in the window but terminal < pt_gen: the
	 *   generations in between were evicted before they completed, so the
	 *   terminal prefix can never be proven again and every consumer stays
	 *   fail-closed;
	 *   - terminal == pt_gen: every published change has had its
	 *   invalidation performed, so a fault on a present mapping is not a
	 *   mistimed clear.
	 */
	if (!pt_have_vm)
		pt_state = "no-vm";
	else if (pt_pending != LOONGGPU_PT_OP_MAX)
		pt_state = "unfinished-change-in-window";
	else if (pt_terminal < pt_gen)
		pt_state = "window-holed-terminal-stalled";
	else
		pt_state = "all-published-changes-invalidated";

	dev_err(adev->dev,
		"  pt-tickets: vmid=%u terminal=%llu of pt_gen=%llu pending=%s@%llu evicted=%llu -> %s\n",
		vmid, (unsigned long long)pt_terminal, (unsigned long long)pt_gen,
		loonggpu_pt_op_name(pt_pending),
		(unsigned long long)pt_pending_gen,
		(unsigned long long)pt_evicted, pt_state);

	/*
	 * What the last recovery established.  A dump that only says "GPU reset
	 * succeeded" leaves the reader to assume every engine stopped: acked is
	 * what the reset call returned, stopped is what the path that ran is
	 * defined to have stopped, and unproven names the domains a ring needed
	 * but the path did not cover.  offline says why this instance is
	 * terminal, if it is.
	 */
	dev_err(adev->dev,
		"  reset-proof: path=%d acked=0x%x stopped=0x%x unproven=0x%x control=%d epoch=%llu offline=%s\n",
		(int)adev->reset_proof.path,
		adev->reset_proof.acked_mask, adev->reset_proof.stopped_mask,
		adev->reset_proof.unproven_mask,
		adev->reset_proof.control_ok ? 1 : 0,
		(unsigned long long)adev->reset_proof.epoch,
		loonggpu_offline_reason_name(adev->offline_reason));

	/*
	 * The hardware's own page-directory base for this vmid.
	 *
	 * Everything else in this block compares software state: what the VM's
	 * root BO is now (pgd_now), what the driver last programmed (pgd-last).
	 * Both can agree while the register the walker actually reads holds
	 * something else - a half-written value (the base is programmed as two
	 * 32-bit WREGs, and a walk already in flight can sample the pair
	 * between them), or a value left by a previous owner of this vmid.
	 * "addr 0x0" is what a walk reports when it read such a base, so the
	 * register read separates "the client asked for VA 0" (a userspace bug)
	 * from "the walker used a page directory nobody meant" (this driver).
	 * MMIO reads are safe here.
	 */
	{
		u32 reg = LOONGGPU_MMU_VMID_OF_PGD(vmid & 15);
		u32 lo = loonggpu_mm_rreg(adev, reg, 0);
		u32 hi = loonggpu_mm_rreg(adev, reg + 4, 0);
		u64 pd_hw = ((u64)hi << 32) | lo;

		dev_err(adev->dev,
			"  pd-hw: vmid=%u reg=0x%x lo=0x%08x hi=0x%08x -> 0x%llx; vm_root=0x%llx %s; pgd_writes=%llu pgd_skips=%llu\n",
			vmid, reg, lo, hi, (unsigned long long)pd_hw,
			(unsigned long long)pgd_now,
			pd_hw == pgd_now ? "match" : "MISMATCH",
			(unsigned long long)loonggpu_pgd_writes,
			(unsigned long long)loonggpu_pgd_skips);
		/*
		 * The probe has to validate itself: if the host aperture for
		 * these registers is not readable, every read returns 0 and the
		 * line above would report a MISMATCH that means nothing.  VMIDs
		 * 0..3 are the ones this driver programs on this part, so print
		 * all four: a column carrying the base the driver wrote (the
		 * ring dump shows which) proves the read path, and four zeros
		 * mean the read path, not the walker, is what is broken.
		 */
		{
			u32 v;
			u64 pd[4];

			for (v = 0; v < 4; v++) {
				u32 r2 = LOONGGPU_MMU_VMID_OF_PGD(v);

				pd[v] = ((u64)loonggpu_mm_rreg(adev, r2 + 4, 0) << 32) |
					loonggpu_mm_rreg(adev, r2, 0);
			}
			dev_err(adev->dev,
				"  pd-hw-all: v0=0x%llx v1=0x%llx v2=0x%llx v3=0x%llx (programmed: v0=0x%llx v1=0x%llx v2=0x%llx v3=0x%llx)\n",
				(unsigned long long)pd[0], (unsigned long long)pd[1],
				(unsigned long long)pd[2], (unsigned long long)pd[3],
				(unsigned long long)adev->vmid_pgd[0].pgd,
				(unsigned long long)adev->vmid_pgd[1].pgd,
				(unsigned long long)adev->vmid_pgd[2].pgd,
				(unsigned long long)adev->vmid_pgd[3].pgd);
		}
	}

	if (!adev->vmid_pgd[vmid & 15].ts_ns)
		snprintf(age, sizeof(age), "never");
	else
		snprintf(age, sizeof(age), "%lldms",
			 (long long)(ktime_get_ns() -
				     adev->vmid_pgd[vmid & 15].ts_ns) / 1000000);
	dev_err(adev->dev,
		"  pgd-last: vmid=%u pgd=0x%llx age=%s pid=%d comm=%s changes=%u real_changes=%u vm_pasid=%u fault_pasid=%u\n",
		vmid, (unsigned long long)adev->vmid_pgd[vmid & 15].pgd, age,
		adev->vmid_pgd[vmid & 15].pid, adev->vmid_pgd[vmid & 15].comm,
		adev->vmid_pgd[vmid & 15].changes,
		adev->vmid_pgd[vmid & 15].real_changes,
		adev->vmid_pgd[vmid & 15].vm_pasid, pasid);
	/*
	 * Did this vmid change hands recently?
	 *
	 * A vmid is handed to whichever client submits next, so "the register
	 * names the faulting pasid" is true for the faulting process either
	 * way.  What separates "its own translation is stale" from "a walk from
	 * the previous owner is still in flight through this register" is the
	 * handover: when it happened, and who held the vmid before.
	 */
	{
		const char *handover_age = "never";

		if (adev->vmid_pgd[vmid & 15].prev_ts_ns) {
			static char buf[24];

			snprintf(buf, sizeof(buf), "%lldms",
				 (long long)(ktime_get_ns() -
					     adev->vmid_pgd[vmid & 15].prev_ts_ns) / 1000000);
			handover_age = buf;
		}
		dev_err(adev->dev,
			"  pgd-handover: vmid=%u handovers=%u prev_pasid=%u prev_age=%s (fault_pasid=%u)\n",
			vmid, adev->vmid_pgd[vmid & 15].handovers,
			adev->vmid_pgd[vmid & 15].prev_vm_pasid, handover_age,
			pasid);
	}

	/*
	 * The handovers themselves, and whether each one waited.
	 *
	 * "The vmid changed owner T ms ago" is only half the question; the
	 * other half is whether the driver let the previous owner's work finish
	 * before reusing the vmid.  waited=1 says the peek found unfinished
	 * work and the submission added it as a dependency, waited=0 says there
	 * was none to wait for - so a fault can say which window it landed in.
	 */
	{
		unsigned int pos = READ_ONCE(adev->vmid_handover_pos);
		unsigned int i;

		for (i = 1; i <= 3 && i <= pos; i++) {
			const typeof(adev->vmid_handover[0]) *entry =
				&adev->vmid_handover[(pos - i) %
						     ARRAY_SIZE(adev->vmid_handover)];

			dev_err(adev->dev,
				"  vmid-handover[-%u]: vmid=%u owner %u->%u pasid %u->%u waited=%u all_rings=%u age=%lldms\n",
				i - 1, entry->vmid, entry->prev_owner, entry->new_owner,
				entry->prev_pasid, entry->new_pasid,
				entry->waited ? 1 : 0, entry->all_rings ? 1 : 0,
				div_s64(ktime_get_ns() - entry->ts_ns, 1000000));
		}
	}

	/*
	 * The page-table updates just before this fault: a walk that started
	 * before an update and finished after it faults on tables the VM no
	 * longer has, and belongs to no live submission.
	 */
	{
		const u32 next = READ_ONCE(adev->pt_flush_next);
		int i;

		for (i = 1; i <= 6; ++i) {
			const u32 slot = (next - i) & 15;
			const u64 ts = adev->pt_flush_log[slot].ts_ns;

			if (!ts)
				continue;
			dev_err(adev->dev,
				"  pt-flush[-%d]: vmid=%u pasid=%u age=%lldms pid=%d comm=%s\n",
				i, adev->pt_flush_log[slot].vmid,
				adev->pt_flush_log[slot].pasid,
				(long long)(ktime_get_ns() - ts) / 1000000,
				adev->pt_flush_log[slot].pid,
				adev->pt_flush_log[slot].comm);
		}
	}
	/*
	 * The unmaps that happened just before this fault.  An access that
	 * outlived its submission shows up here as a range freed a few
	 * milliseconds ago in this VM; an address the client never had mapped
	 * shows nothing.
	 */
	{
		const u32 next = READ_ONCE(adev->va_free_next);
		int i;

		for (i = 1; i <= 6; ++i) {
			const u32 slot = (next - i) & 31;
			const u64 ts = adev->va_free_log[slot].ts_ns;

			if (!ts)
				continue;
			dev_err(adev->dev,
				"  va-free[-%d]: 0x%llx..0x%llx pasid=%u age=%lldms pid=%d comm=%s\n",
				i, (unsigned long long)adev->va_free_log[slot].start,
				(unsigned long long)adev->va_free_log[slot].last,
				adev->va_free_log[slot].pasid,
				(long long)(ktime_get_ns() - ts) / 1000000,
				adev->va_free_log[slot].pid,
				adev->va_free_log[slot].comm);
		}
	}
	/*
	 * Which of the two faults this is.
	 *
	 * An access at an address nothing maps is either a client that asked
	 * for memory it never had (the address was never in the VM's range) or
	 * work that outlived the buffer it reads (the range was handed back and
	 * its PTEs cleared while the pipe was still running).  Both look
	 * identical in the vector; the difference is whether the faulting page
	 * is one this VM recently gave back, which the ledger above already
	 * records.  Comparing against it answers the question at the fault
	 * itself, in IRQ-safe code.
	 */
	{
		const u64 page = addr >> PAGE_SHIFT;
		const u32 next = READ_ONCE(adev->va_free_next);
		int i;

		for (i = 1; i <= 32; ++i) {
			const u32 slot = (next - i) & 31;
			const u64 ts = adev->va_free_log[slot].ts_ns;

			if (!ts)
				break;
			if (page < adev->va_free_log[slot].start ||
			    page > adev->va_free_log[slot].last)
				continue;
			dev_err(adev->dev,
				"  va-free-match: faulting page 0x%llx was unmapped %lldms ago by pasid=%u pid=%d comm=%s (range 0x%llx..0x%llx)\n",
				(unsigned long long)page,
				(long long)(ktime_get_ns() - ts) / 1000000,
				adev->va_free_log[slot].pasid,
				adev->va_free_log[slot].pid,
				adev->va_free_log[slot].comm,
				(unsigned long long)adev->va_free_log[slot].start,
				(unsigned long long)adev->va_free_log[slot].last);
			break;
		}
	}
}

/**
 * mmu_process_interrupt - handle an MMU page or protection fault
 *
 * @adev: loonggpu_device pointer
 * @source: interrupt source the fault arrived on
 * @entry: decoded interrupt vector
 *
 * Decodes the fault, keeps the record the KCD side polls, prints the diagnosis,
 * and reports the fault as unresolvable when no retry can clear it.
 *
 * Return: 0, always: the interrupt is handled here.
 */
static int mmu_process_interrupt(struct loonggpu_device *adev,
				      struct loonggpu_irq_src *source,
				      struct loonggpu_iv_entry *entry)
{
	u32 addr_hi, addr_lo, status, pasid;

	/*
	 * First statement in the handler, before any decoding or printing: the
	 * only timestamp that can say whether the report was prompt.
	 */
	WRITE_ONCE(adev->fault_ih_ts, ktime_get_ns());
	WRITE_ONCE(adev->fault_ih_flushed, READ_ONCE(adev->tlb_flushed_seq));

	addr_lo = entry->src_data[0];
	/*
	 * The fault vector packs the status in the upper 16 bits of the second
	 * word and the faulting address's high 16 bits in its lower half.
	 * Using the whole word would make the logged protection-fault address
	 * meaningless and feed a bogus 64-bit page address into the fault-info
	 * record.
	 */
	addr_hi = entry->src_data[1] & 0xFFFF;
	status =  (entry->src_data[1] >> 16);

	/*
	 * The LG200 MMU fault vector carries the vmid but not the PASID, so a
	 * fault from a queue with a nonzero PASID arrives with pasid 0.
	 * Recovery is keyed on the PASID - the fault credit check and
	 * loonggpu_vm_handle_fault() both look the VM up by it - so a zero
	 * PASID means the graceful path cannot find the VM and the report
	 * cannot name the owner.  Recover it from the vmid the driver last
	 * bound to it, so the log says whose fault it is.
	 */
	pasid = entry->pasid;
	if (!pasid)
		pasid = loonggpu_vmid_to_pasid(adev, entry->vmid);

	/*
	 * Faults from KCD-owned work belong to KCD; the DRM side must not
	 * report them, and that decision must not depend on the printk rate
	 * limit, so it is taken before the printing block.
	 *
	 * A vmid threshold cannot answer this: the DRM client pool is the whole
	 * hardware range (VMIDs 1..7), so "vmid >= 4" would silently swallow a
	 * graphics fault and the client would keep drawing through a
	 * translation the MMU already rejected.  Ask the VM that owns the PASID
	 * instead, and fall back to the vmid partition only once that VM is
	 * gone.
	 */
	if (!loonggpu_noretry &&
	    loonggpu_vm_fault_is_compute(adev, pasid, entry->vmid))
		return 0;

	/*
	 * Keep the VM fault record the KCD side reads through
	 * loonggpu_lgkcd_gpuvm_get_vm_fault_info().  Deliberately outside the
	 * ratelimited block: consumers poll the record, so a fault must not
	 * disappear because the log was busy.
	 */
	if (adev->gmc.vm_fault_info) {
		struct loonggpu_vm_fault_info *fi = adev->gmc.vm_fault_info;

		fi->page_addr = ((u64)addr_hi << 32) | addr_lo;
		fi->vmid = entry->vmid;
		fi->mc_id = entry->src_id;
		fi->status = status;
		fi->prot_valid = true;
		atomic_set(&adev->gmc.vm_fault_info_updated, 1);
	}

	if (printk_ratelimit()) {
		struct loonggpu_task_info task_info;

		loonggpu_vm_get_task_info(adev, pasid, &task_info);

		/*
		 * The parenthesised side is the classification, not the vmid
		 * half: loonggpu_lgkcd_is_kcd_vmid() only says which half of
		 * the vmid range a number falls in, and a graphics client can
		 * be handed any vmid, so printing it would call a live graphics
		 * process "KCD side" while the same fault is handled as a
		 * graphics one.  Print the question that decides the handling
		 * and keep the raw vmid in the line.
		 */
		dev_err(adev->dev, "GPU fault detected: %d  vmid %d pasid %d (%s side) for process %s pid %d thread %s pid %d\n",
			entry->src_id, entry->vmid, pasid,
			loonggpu_vm_fault_is_compute(adev, pasid, entry->vmid) ? "KCD"
									     : "DRM",
			task_info.process_name,
			task_info.tgid, task_info.task_name, task_info.pid);
		dev_err(adev->dev, "  VM_CONTEXT1_PROTECTION_FAULT_ADDR   0x%08x%08x\n",
			addr_hi, addr_lo);
		dev_err(adev->dev, "  VM_CONTEXT1_PROTECTION_FAULT_STATUS 0x%04X\n",
			status);

			/*
			 * The raw vector words, the PASID the vector carried
			 * against the one the driver has bound to that vmid,
			 * and whether the faulting address is mapped in the VM
			 * the PASID names.  A graphics fault on a VA the named
			 * VM has never mapped cannot come from that client's
			 * own draws: it is either stale work running under a
			 * recycled vmid (the vector then shows this client's
			 * PASID because the hardware has already been
			 * reprogrammed with it) or a page-table update running
			 * in the client's address space.
			 */
		{
			unsigned long flags;
			struct loonggpu_vm *fvm;
			struct loonggpu_bo_va_mapping *fmap = NULL;

			spin_lock_irqsave(&adev->vm_manager.pasid_lock, flags);
			fvm = idr_find(&adev->vm_manager.pasid_idr, pasid);
			if (fvm)
				fmap = loonggpu_vm_bo_lookup_mapping(
					fvm,
					(((u64)addr_hi << 32) | addr_lo) /
						LOONGGPU_GPU_PAGE_SIZE);
			spin_unlock_irqrestore(&adev->vm_manager.pasid_lock, flags);

			dev_err(adev->dev,
				"  vector: src_id=%u vmid=%u raw_pasid=%u bound_pasid=%u src_data=%08x %08x vm_found=%d addr_mapped=%s\n",
				entry->src_id, entry->vmid, entry->pasid,
				loonggpu_vmid_to_pasid(adev, entry->vmid),
				entry->src_data[0], entry->src_data[1],
				fvm ? 1 : 0, fmap ? "yes" : "no");
				/*
				 * The complete 16-byte IV: src_data[2] is
				 * dw[1], the word the vendor SDK leaves
				 * undocumented, and src_data[3] is dw[0], the
				 * raw header.  The fault address above is
				 * decoded from dw[2]/dw[3], so printing the
				 * whole vector is what decides whether that
				 * packing is right.
				 */
			dev_err(adev->dev,
				"  vector raw: dw0=%08x dw1=%08x dw2=%08x dw3=%08x\n",
				entry->src_data[3], entry->src_data[2],
				entry->src_data[0], entry->src_data[1]);
				/*
				 * Ask the MMU itself.  The register map has an
				 * exception block at 0x10000 (GEN_CTRL,
				 * EXC_CTRL, EXADDR_LO/HI, SAFE_LO/HI) that this
				 * driver never reads; the address used above is
				 * decoded from the IH vector instead.  Reading
				 * the hardware's own copy at fault time is what
				 * decides whether that decode is right: neither
				 * the Mesa state nor the IB of a faulting test
				 * has explained the value, so a mis-decode and
				 * a hardware-internal access are the two
				 * remaining readings.  Read-only: no driver
				 * decision consults these registers, so even a
				 * read-to-clear latch cannot change the
				 * outcome.  The offsets are inside the PCI BAR.
				 */
			dev_err(adev->dev,
				"  mmu regs: gen_ctrl=%08x exc_ctrl=%08x exaddr=%08x%08x safe=%08x%08x\n",
				loonggpu_mm_rreg(adev, LOONGGPU_MMU_GEN_CTRL_OFFSET, 0),
				loonggpu_mm_rreg(adev, LOONGGPU_MMU_EXC_CTRL_OFFSET, 0),
				loonggpu_mm_rreg(adev, LOONGGPU_MMU_EXADDR_HI_OFFSET, 0),
				loonggpu_mm_rreg(adev, LOONGGPU_MMU_EXADDR_LO_OFFSET, 0),
				loonggpu_mm_rreg(adev, LOONGGPU_MMU_SAFE_HI_OFFSET, 0),
				loonggpu_mm_rreg(adev, LOONGGPU_MMU_SAFE_LO_OFFSET, 0));

			mmu_print_fault_pte(adev, pasid, entry->vmid,
					    ((u64)addr_hi << 32) | addr_lo);
		}
		/*
		 * Attribute the fault to work that is actually in flight.  A
		 * protection fault on a VA the named VM never mapped is either
		 * its own submission or work left behind by the VM that held
		 * this vmid before it: the vector carries the *current* PASID
		 * either way, so the PASID alone cannot tell them apart.  Every
		 * submission is logged by loonggpu_ib_schedule(); a slot whose
		 * fence sequence has not been retired (seq - last_seq > 0) is
		 * work the engine may still be running.  Not inferred from
		 * timestamps: dmesg local_clock() and userspace CLOCK_MONOTONIC
		 * differ by a per-boot offset of tens of milliseconds.
		 */
		{
			unsigned int ri;

			dev_err(adev->dev,
				"  last_pte_job: va=0x%llx..0x%llx map=%d vmid=%u pasid=%u submitter_pid=%d comm=%s age=%lldms\n",
				adev->last_pte_job.start_va,
				adev->last_pte_job.end_va,
				adev->last_pte_job.is_map,
				adev->last_pte_job.vmid,
				adev->last_pte_job.pasid,
				adev->last_pte_job.pid,
				adev->last_pte_job.comm,
				(long long)(ktime_get_ns() -
					adev->last_pte_job.ts_ns) / 1000000);

			/*
			 * Which page-table updates covered the faulting
			 * address.  "last_pte_job" says what happened last;
			 * this says whether the address was taken away (and
			 * from which call site, and how long ago) or was never
			 * mapped at all.  Those are different bugs in different
			 * layers.
			 */
			{
				u64 fault_va = ((u64)addr_hi << 32) | addr_lo;
				unsigned int n;
				unsigned int next = (unsigned int)atomic_read(
					&adev->pte_op_next);

				bool cover_seen = false, cover_acked = false;
				u64 cover_seq = 0;

				for (n = 0;
				     n < min_t(unsigned int,
					       ARRAY_SIZE(adev->pte_op_log), 32);
				     ++n) {
					unsigned int slot =
						(next - 1 - n) &
						(ARRAY_SIZE(adev->pte_op_log) - 1);
					typeof(adev->pte_op_log[0]) *op =
						&adev->pte_op_log[slot];
					u64 ts = READ_ONCE(op->ts_ns);
					u64 op_seq = READ_ONCE(op->tlb_seq);
					u64 flushed = READ_ONCE(adev->tlb_flushed_seq);
					bool covers = fault_va >= op->start_va &&
						      fault_va <= op->end_va;
					/*
					 * The exact answer first.  The maximum
					 * only says that a flush at or after
					 * this generation completed; when only
					 * that covers it, say so rather than
					 * reporting this update as
					 * acknowledged.
					 */
					bool acked = op_seq &&
						     READ_ONCE(op->flush_acked);
					bool later_only = op_seq && !acked &&
							  flushed > op_seq;

					if (!ts)
						continue;
					/*
					 * "acked" answers the question that
					 * could not be answered from the
					 * outside: an acknowledged FLUSH_ALL
					 * completed after this update's
					 * page-table job retired, so the walker
					 * could not still be using the old
					 * entry.
					 */
					dev_err(adev->dev,
						"  pte-op[-%u]: %s va=0x%llx..0x%llx%s vmid=%u pasid=%u pid=%d comm=%s caller=%pS tlb=%llu%s age=%lldms\n",
						n + 1,
						op->is_map ? "map  " : "clear",
						op->start_va, op->end_va,
						covers ? " COVERS-FAULT" : "",
						op->vmid, op->pasid,
						op->pid, op->comm, op->caller,
						(unsigned long long)op_seq,
						op_seq ? (acked ? " ACKED-FLUSH-AFTER"
							: later_only ?
							  " NO-ACKED-FLUSH (a later generation flushed, not this one)"
							: " NO-ACKED-FLUSH") : "",
						(long long)(ktime_get_ns() - ts) / 1000000);
					if (covers && !op->is_map && !cover_seen) {
						cover_seen = true;
						cover_acked = acked;
						cover_seq = op_seq;
					}
				}
				/*
				 * The snapshots taken at handler entry, next to
				 * the same numbers at print time.  When they
				 * differ the flush completed *while* this dump
				 * was being printed, i.e. the fault was handled
				 * before the invalidation, and then the "0 in
				 * flight" reading above says nothing about the
				 * moment the access was issued.
				 */
				{
					u64 at = READ_ONCE(adev->fault_ih_flushed);
					u64 now = READ_ONCE(adev->tlb_flushed_seq);
					u64 ts = READ_ONCE(adev->fault_ih_ts);

					dev_err(adev->dev,
						"  ih: flushed_at_entry=%llu flushed_now=%llu print_delay=%lldms%s\n",
						(unsigned long long)at,
						(unsigned long long)now,
						(long long)(ktime_get_ns() - ts) / 1000000,
						cover_seq && at < cover_seq ?
						" (the covering clear's invalidation was NOT yet acknowledged when this handler started)" : "");
				}
				if (cover_seen) {
					dev_err(adev->dev,
						"  attribution: the newest clear covering the fault address was followed by %s\n",
						cover_acked ?
						"an acknowledged FLUSH_ALL -> the entry was gone and the invalidation had been executed, so this walk belongs to an access that outlived its submission (class B) or to a stale PD base, not to a mistimed clear (class A)" :
						"no acknowledged FLUSH_ALL -> class A (the clear landed before the walker was done, with nothing forcing an invalidation in between) cannot be excluded");
				}
			}

			for (ri = 0; ri < LOONGGPU_MAX_RINGS; ++ri) {
				struct loonggpu_ring *fring = adev->rings[ri];
				u32 emitted, done;
				int s, last;

				if (!fring || !fring->fence_drv.initialized)
					continue;

				emitted = READ_ONCE(fring->fence_drv.sync_seq);
				done = atomic_read(&fring->fence_drv.last_seq);
				last = (atomic_read(&fring->submit_log_next) - 1) &
				       (LOONGGPU_RING_SUBMIT_LOG - 1);

				dev_err(adev->dev,
					"  ring %s: fault_pasid=%u fault_vmid=%u last_submit_pasid=%u last_submit_vmid=%u last_submit_pid=%d emitted=%u done=%u\n",
					fring->name, pasid, entry->vmid,
					fring->submit_log[last].pasid,
					fring->submit_log[last].vmid,
					fring->submit_log[last].pid,
					emitted, done);

				/*
				 * The last three submissions on this ring, with
				 * the GPU address of each one's first indirect
				 * buffer.  An IB fetched at address 0 faults at
				 * address 0, and the address decides whether
				 * that is the shape here.
				 */
				{
					int k;

					for (k = 0; k < 3; k++) {
						int s2 = (last - k) &
							 (LOONGGPU_RING_SUBMIT_LOG - 1);

						if (!fring->submit_log[s2].seq)
							continue;
						dev_err(adev->dev,
							"  %s submit[-%d]: seq=%u vmid=%u pasid=%u pid=%d ib=0x%llx%s age=%lldms comm=%s\n",
							fring->name, k,
							fring->submit_log[s2].seq,
							fring->submit_log[s2].vmid,
							fring->submit_log[s2].pasid,
							fring->submit_log[s2].pid,
							(unsigned long long)fring->submit_log[s2].ib_addr,
							fring->submit_log[s2].ib_addr ? "" : " ZERO-IB",
							(long long)(ktime_get_ns() - fring->submit_log[s2].ts_ns) / 1000000,
							fring->submit_log[s2].comm);
					}
					/*
					 * And the ring's most recent submission
					 * whatever vmid it names: the
					 * vmid-scoped entry above can be old (a
					 * vmid that changed hands), and the
					 * access that faulted may well have
					 * been issued by the newest work on the
					 * ring.
					 */
					if (fring->submit_log[last].seq)
						fault_dump_snapshot_ib(adev, fring, last);
				}

				/*
				 * The command stream the front end had in hand
				 * when the fault arrived.  "addr 0x0" is only
				 * the symptom: the address is computed by
				 * whatever packet or state record ran last, and
				 * nothing else in this dump says which one.
				 * Print the dwords behind wptr - reads only,
				 * from the ring's permanent CPU mapping, so
				 * this is safe in hard IRQ context (no walk, no
				 * kmap, no lock).
				 */
				if (fring->ring) {
					u32 w = READ_ONCE(fring->wptr);
					int d;

					for (d = 48; d > 0; d -= 8) {
						u32 b = w - (u32)d;
						u32 m = fring->buf_mask;

						dev_err(adev->dev,
							"  %s cmd[-%d]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
							fring->name, d,
							fring->ring[(b + 0) & m],
							fring->ring[(b + 1) & m],
							fring->ring[(b + 2) & m],
							fring->ring[(b + 3) & m],
							fring->ring[(b + 4) & m],
							fring->ring[(b + 5) & m],
							fring->ring[(b + 6) & m],
							fring->ring[(b + 7) & m]);
					}
				}

				/*
				 * Does the faulting vmid have anything in
				 * flight?  An access cannot come from a
				 * pipeline that is not running, so a zero here
				 * separates "the work in flight touched an
				 * unmapped address" from "a late access, or an
				 * interrupt nobody cleared".
				 */
				unsigned fault_vmid_inflight = 0;

				for (s = 0; s < LOONGGPU_RING_SUBMIT_LOG; ++s) {
					if (!fring->submit_log[s].seq)
						continue;
					if ((s32)(fring->submit_log[s].seq - done) <= 0)
						continue;
					if (fring->submit_log[s].vmid == (entry->vmid & 15))
						fault_vmid_inflight++;
					dev_err(adev->dev,
						"    inflight: pasid=%u vmid=%u client=%d submitter_pid=%d comm=%s seq=%u age=%lldms\n",
						fring->submit_log[s].pasid,
						fring->submit_log[s].vmid,
						fring->submit_log[s].from_client,
						fring->submit_log[s].pid,
						fring->submit_log[s].comm,
						fring->submit_log[s].seq,
						(long long)(ktime_get_ns() -
							fring->submit_log[s].ts_ns) / 1000000);
				}
				/*
				 * The faulting vmid's newest submission on this
				 * ring, retired or not.
				 *
				 * "0 in flight" says the access outlived its
				 * submission but not by how much: the offender
				 * was not among the last three submissions, so
				 * the log could not say whether its work
				 * retired a millisecond or a second before the
				 * fault.  That interval separates "a late
				 * access from a pipeline that is still
				 * draining" from "the interrupt is stale", and
				 * the two have opposite fixes - a resource
				 * lifetime bug in the client, or this driver's
				 * interrupt handling.
				 */
				{
					int s3, newest = -1;
					u64 ts = 0;

					for (s3 = 0; s3 < LOONGGPU_RING_SUBMIT_LOG; ++s3) {
						if (!fring->submit_log[s3].seq)
							continue;
						if ((fring->submit_log[s3].vmid & 15) !=
						    (entry->vmid & 15))
							continue;
						if (fring->submit_log[s3].ts_ns < ts)
							continue;
						ts = fring->submit_log[s3].ts_ns;
						newest = s3;
					}
					if (newest >= 0) {
						dev_err(adev->dev,
							"    fault vmid %u newest submit: seq=%u pasid=%u pid=%d ib=0x%llx age=%lldms retired=%d\n",
							entry->vmid & 15,
							fring->submit_log[newest].seq,
							fring->submit_log[newest].pasid,
							fring->submit_log[newest].pid,
							(unsigned long long)fring->submit_log[newest].ib_addr,
							(long long)(ktime_get_ns() -
								fring->submit_log[newest].ts_ns) / 1000000,
							(s32)(fring->submit_log[newest].seq - done) <= 0);
						fault_dump_snapshot_ib(adev, fring, newest);
					} else
						dev_err(adev->dev,
							"    fault vmid %u has no submission in this ring's log\n",
							entry->vmid & 15);
				}
				dev_err(adev->dev,
					"    fault vmid %u has %u in-flight submission(s) on this ring%s\n",
					entry->vmid & 15, fault_vmid_inflight,
					fault_vmid_inflight ? "" :
					" -> the access outlived its submission, or the interrupt is stale");
			}
		}
		if (!entry->pasid)
			dev_err(adev->dev, "  (the vector carried no PASID; the one above was recovered from vmid %d)\n",
				entry->vmid);
	}

	return 0;
}

static void mmu_emit_pasid_mapping(struct loonggpu_ring *ring, unsigned vmid,
					unsigned pasid)
{
	/*
	 * Let the firmware record the vmid/pasid mapping in DRAM by simulating
	 * a command stream; programming the registers directly would be the
	 * real way to do this.
	 */
	if (ring->adev->family_type == CHIP_LG100) 
		loonggpu_ring_write(ring, GSPKT(GSPKT_VM_BIND, 3));
	else if (ring->adev->family_type == CHIP_LG200 ||
		 ring->adev->family_type == CHIP_LG210)
		loonggpu_ring_write(ring, LG2XX_SCMD32(LG2XX_SCMD32_OP_VM_BIND, 0));
	else
		DRM_ERROR("%s Illegal Family type %d\n", __FUNCTION__, ring->adev->family_type);

	loonggpu_ring_write(ring, ring->funcs->type);
	loonggpu_ring_write(ring, vmid);
	loonggpu_ring_write(ring, pasid);
}

static const struct loonggpu_ip_funcs mmu_ip_funcs = {
	.name = "mmu",
	.early_init = mmu_early_init,
	.late_init = mmu_late_init,
	.sw_init = mmu_sw_init,
	.sw_fini = mmu_sw_fini,
	.hw_init = mmu_hw_init,
	.hw_fini = mmu_hw_fini,
	.suspend = mmu_suspend,
	.resume = mmu_resume,
	.is_idle = mmu_is_idle,
	.wait_for_idle = NULL,
	.check_soft_reset = mmu_check_soft_reset,
	.pre_soft_reset = mmu_pre_soft_reset,
	.soft_reset = mmu_soft_reset,
	.post_soft_reset = mmu_post_soft_reset,
};

static const struct loonggpu_gmc_funcs mmu_gmc_funcs = {
	.flush_gpu_tlb = mmu_flush_gpu_tlb,
	.emit_flush_gpu_tlb = mmu_emit_flush_gpu_tlb,
	.emit_pasid_mapping = mmu_emit_pasid_mapping,
	.set_pte_pde = mmu_set_pte_pde,
	.get_vm_pte_flags = mmu_get_vm_pte_flags,
	.get_vm_pde = mmu_get_vm_pde,
	.flush_gpu_retry = mmu_flush_gpu_retry
};

static const struct loonggpu_irq_src_funcs mmu_irq_funcs = {
	.set = mmu_vm_fault_interrupt_state,
	.process = mmu_process_interrupt,
};

static void mmu_set_gmc_funcs(struct loonggpu_device *adev)
{
	if (adev->gmc.gmc_funcs == NULL)
		adev->gmc.gmc_funcs = &mmu_gmc_funcs;
}

static void mmu_set_irq_funcs(struct loonggpu_device *adev)
{
	adev->gmc.vm_fault.num_types = 1;
	adev->gmc.vm_fault.funcs = &mmu_irq_funcs;
}
const struct loonggpu_ip_block_version mmu_ip_block = {
	.type = LOONGGPU_IP_BLOCK_TYPE_GMC,
	.major = 1,
	.minor = 0,
	.rev = 0,
	.funcs = &mmu_ip_funcs,
};
