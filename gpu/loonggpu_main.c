// SPDX-License-Identifier: MIT
/*
 * LoongGPU module entry point.
 *
 * Owns the GPU PCI function and the DRM memory, VM, scheduler and display
 * lifetimes. The display controller is a separate PCI supplier.
 */
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/pci.h>

#include <linux/aperture.h>

#include <drm/drm_client_event.h>
#include <drm/drm_drv.h>

#include "loonggpu_fbdev.h"
#include <drm/drm_atomic_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_probe_helper.h>

#include <drm/loonggpu_drm.h>

#include "loonggpu_drv.h"
#include "loonggpu_fwq.h"
#include "loonggpu_dc_hw.h"
#include "loonggpu_pm.h"
#include "loonggpu_reset.h"
#include "loonggpu_display.h"
#include "loonggpu_hw.h"
#include "loonggpu_ih.h"
#include "loonggpu_ids.h"
#include "loonggpu_ring.h"
#include "loonggpu_bpipe.h"
#include "loonggpu_debugfs.h"
#include "loonggpu_mmu.h"
#include "loonggpu_vram.h"
#include "loonggpu_vm.h"

static bool loonggpu_ring_test_cpipe;
module_param_named(ring_test_cpipe, loonggpu_ring_test_cpipe, bool, 0444);
MODULE_PARM_DESC(ring_test_cpipe, "run the ring self test on cpipe instead of gpipe");

static uint loonggpu_ring_test_param;
module_param_named(ring_test, loonggpu_ring_test_param, uint, 0444);

MODULE_PARM_DESC(ring_test,
		 "run the single-frame WB32 ring self test after hw_init");

static bool loonggpu_vmid_rotate;
module_param_named(vmid_rotate, loonggpu_vmid_rotate, bool, 0444);
MODULE_PARM_DESC(vmid_rotate,
		 "hand consecutive VMs different VMIDs instead of reusing the first free one");

static uint loonggpu_gtt_size_mb;
module_param_named(gtt_size_mb, loonggpu_gtt_size_mb, uint, 0444);
MODULE_PARM_DESC(gtt_size_mb,
		 "limit the VMID 0 BO aperture end in MiB (0 = full available aperture)");

/*
 * Probe-failure injection for the unwind audit (admin bring-up switch, 0444 so
 * it can only be set at load time).  A failed probe never reaches ->remove(),
 * so the drmm teardown runs from drm_dev_put inside devres_release_all(); each
 * value makes probe fail at one stage and lets the teardown be exercised on
 * hardware: 1 = after hw_init, 2 = after dc_hw_init, 3 = after display_init,
 * 4 = after reset_init, 5 = before drm_dev_register.
 */
static uint loonggpu_fail_probe_at;
module_param_named(fail_probe_at, loonggpu_fail_probe_at, uint, 0444);
MODULE_PARM_DESC(fail_probe_at,
		 "fail probe at a stage to test the unwind path (0 = off, 1..5)");

static int loonggpu_probe_fail_inject(uint stage)
{
	if (loonggpu_fail_probe_at != stage)
		return 0;

	pr_info("loonggpu: probe failure injected at stage %u\n", stage);
	return -EIO;
}



/* LG200: 2K3000/3B6000M, GPU function (D6:F0).  DC is D6:F1 and comes later. */
#define LOONGGPU_PCI_VENDOR	0x0014
#define LOONGGPU_PCI_GPU_LG200	0x7a35

static void loonggpu_sched_fini_action(struct drm_device *drm, void *data);
static void loonggpu_ring_fini_action(struct drm_device *drm, void *data);
static void loonggpu_gart_fini_action(struct drm_device *drm, void *data)
{
	loonggpu_gart_fini(data);
}

static void loonggpu_vmid_fini_action(struct drm_device *drm, void *data)
{
	struct loonggpu_device *adev = data;

	xa_destroy(&adev->logical_vms);
	ida_destroy(&adev->compute_pasids);
	loonggpu_vmid_mgr_fini(&adev->vmid_mgr);
}

static void loonggpu_mmu_fault_fini_action(struct drm_device *drm, void *data)
{
	struct loonggpu_device *adev = data;

	loonggpu_mmu_fault_fini(adev);
}

static void loonggpu_display_fini_action(struct drm_device *drm, void *data)
{
	loonggpu_display_fini(data);
}

static void loonggpu_dc_hw_fini_action(struct drm_device *drm, void *data)
{
	struct loonggpu_device *adev = data;

	loonggpu_dc_hw_fini(adev);
}

static void loonggpu_reset_fini_action(struct drm_device *drm, void *data)
{
	struct loonggpu_device *adev = data;

	loonggpu_reset_fini(adev);
}

static void loonggpu_hw_fini_action(struct drm_device *drm, void *data);

static void loonggpu_ih_sw_fini_action(struct drm_device *drm, void *data)
{
	loonggpu_ih_sw_fini(data);
}

static void loonggpu_mmio_fini_action(struct drm_device *drm, void *data)
{
	struct loonggpu_device *adev = data;

	if (adev->mmio)
		pci_iounmap(adev->pdev, adev->mmio);
}

/*
 * Release operational resources while PCI functions and their mappings are
 * still accessible. Removal has already shut down KMS and unplugged DRM.
 *
 * The current GPU BAR is explicitly pci_iomap'ed with a drmm unmap action;
 * DC hardware state is drmm-allocated, and dc_hw_fini releases its mapping,
 * region and PCI references. These are not devm allocations that disappear
 * ahead of the DRM actions. Explicit action release here drains work and
 * hardware users before detach; it also removes those actions from the drmm
 * list, so the later devres DRM put cannot run them twice. Every action below
 * is registered unconditionally in probe, including when its object is absent.
 *
 * Retained failed-DMA owners take the early return below: neither detach nor
 * releasing the display supplier establishes that their backing may be freed.
 */
static void loonggpu_drm_teardown(struct loonggpu_device *adev)
{
	struct drm_device *drm = &adev->drm;

	loonggpu_device_stop_reaper(adev);
	/* Transfer per-file ownership before maintenance/scheduler teardown. */
	loonggpu_file_close_all(adev);
	drmm_release_action(drm, loonggpu_reset_fini_action, adev);
	drmm_release_action(drm, loonggpu_display_fini_action, adev);
	drmm_release_action(drm, loonggpu_dc_hw_fini_action, adev);
	drmm_release_action(drm, loonggpu_sched_fini_action, adev);
	drmm_release_action(drm, loonggpu_hw_fini_action, adev);
	if (READ_ONCE(adev->dma_retained)) {
		/*
		 * VM close acquired live device/module references before detach.
		 * Drain software access, but keep IH/ring/GART/VMID/TTM ownership.
		 * A successful CP stop does not retire the failed VM's native DMA.
		 */
		loonggpu_ring_quiesce(&adev->xdma);
		loonggpu_ring_quiesce(&adev->bpipe);
		loonggpu_ring_quiesce(&adev->cpipe);
		loonggpu_ring_quiesce(&adev->gpipe);
		drmm_release_action(drm, loonggpu_mmu_fault_fini_action, adev);
		return;
	}
	drmm_release_action(drm, loonggpu_ih_sw_fini_action, adev);
	drmm_release_action(drm, loonggpu_ring_fini_action, adev);
	drmm_release_action(drm, loonggpu_gart_fini_action, adev);
	drmm_release_action(drm, loonggpu_vmid_fini_action, adev);
	/* Registered right after the vmid action, so it is released before it. */
	drmm_release_action(drm, loonggpu_mmu_fault_fini_action, adev);
}

/* The console is the default client after firmware framebuffer eviction. */
static bool loonggpu_take_over_console = true;
module_param_named(take_over_console, loonggpu_take_over_console, bool, 0644);
MODULE_PARM_DESC(take_over_console,
		 "Register the fbdev console after firmware framebuffer eviction (default: on)");

/* LG211 shares 7a35 but needs its own firmware and IH encoding. */
#define LOONGGPU_HWINF 0x8c
#define LOONGGPU_LG200_FW "loonggpu/lg200_cp.bin"
MODULE_FIRMWARE(LOONGGPU_LG200_FW);

static const struct loonggpu_chip_info lg200 = {
	.family = LOONGGPU_FAMILY_LG200,
	.chip_id = DRM_LOONGGPU_CHIP_LG200,
	.core_gen = DRM_LOONGGPU_CORE_LG200,
	.command_abi = DRM_LOONGGPU_COMMAND_ABI_LG200_V1,
	.shader_abi = DRM_LOONGGPU_SHADER_ABI_LG200_V1,
	.num_cu = 2,
	.va_bits = LOONGGPU_VA_BITS,
	.dma_bits = 40,
	.ih_size_field = 0xbu << 4, /* 2048 16-byte IVs */
	.firmware = LOONGGPU_LG200_FW,
	.dc = &loonggpu_dc_lg200_ops,
	.rings = lg200_rings,
	.soft_reset = loonggpu_hw_gpipe_reset,
	.mq_software_doorbell = true,
};

static int loonggpu_check_hwinf(u32 hwinf)
{
	return (hwinf & 0xfff) == 0x200 ? 0 : -ENODEV;
}

static int loonggpu_pci_probe(struct pci_dev *pdev,
			      const struct pci_device_id *id)
{
	const struct loonggpu_chip_info *chip = (const void *)id->driver_data;
	struct loonggpu_device *adev;
	u64 gtt_end;
	bool private_vm;
	struct drm_device *drm;
	int ret;

	/*
	 * TTM DMA arrays and GPU PTEs currently have a one-to-one page layout.
	 * DKMS bypasses Kconfig, so reject unsupported hosts before touching PCI
	 * resources, linking the display supplier or evicting its console.
	 */
	if (!chip || pdev->device != LOONGGPU_PCI_GPU_LG200)
		return -ENODEV;
	if (PAGE_SIZE != LOONGGPU_PAGE_SIZE)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "requires 16 KiB CPU pages\n");

	ret = loonggpu_device_check_reprobe(pdev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "previous DMA backing retained; reboot required\n");

	ret = chip->dc && chip->dc->link_supplier ? chip->dc->link_supplier(pdev) : 0;
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "display controller supplier unavailable\n");

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	pci_set_master(pdev);

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(chip->dma_bits));
	if (ret)
		return ret;

	adev = devm_drm_dev_alloc(&pdev->dev, &loonggpu_drm_driver,
				  struct loonggpu_device, drm);
	if (IS_ERR(adev))
		return PTR_ERR(adev);

	ret = drmm_mutex_init(&adev->drm, &adev->cmd_lock);
	if (ret)
		return ret;

	ret = loonggpu_file_init(adev);
	if (ret)
		return ret;

	adev->pdev = pdev;
	adev->chip = chip;
	adev->va_bits = chip->va_bits;
	adev->gpu_page_size = LOONGGPU_PAGE_SIZE;
	adev->vram_size = SZ_1G;
	gtt_end = loonggpu_vm_gtt_end();
	private_vm = gtt_end == LOONGGPU_GART_WINDOW;
	if (loonggpu_gtt_size_mb)
		gtt_end = min_t(u64, gtt_end, (u64)loonggpu_gtt_size_mb << 20);
	if (gtt_end <= LOONGGPU_GTT_START)
		return dev_err_probe(&pdev->dev, -EINVAL, "GTT aperture has no usable pages\n");
	adev->gart_bo_end = gtt_end;
	adev->gtt_size = gtt_end - LOONGGPU_GTT_START;
	if (private_vm) {
		u64 ram = (u64)totalram_pages() << PAGE_SHIFT;

		/* Match the vendor's system-memory budget on LG200. */
		adev->gtt_size = round_down(min_t(u64, 3ULL * SZ_1G, ram * 3 / 4),
					    PAGE_SIZE);
	}
	adev->max_queues = 8;
	/* Execution features are added after ring bring-up. */
	adev->features = DRM_LOONGGPU_FEATURE_VM_BIND |
			 DRM_LOONGGPU_FEATURE_SCANOUT |
			 DRM_LOONGGPU_FEATURE_VM_BIND_CANCEL |
			 DRM_LOONGGPU_FEATURE_EXEC_VA_SCOPE |
			 DRM_LOONGGPU_FEATURE_EXEC_DEP_ERROR_FENCE |
			 DRM_LOONGGPU_FEATURE_EXEC_IMPLICIT_SYNC;
	/* Advertise the asynchronous bind experiment only while its module
	 * parameter is enabled, so userspace never selects a refused path. */
	if (loonggpu_vm_bind_async_enabled())
		adev->features |= DRM_LOONGGPU_FEATURE_ASYNC_BIND;

	/*
	 * Map the BAR under drmm, not devres: the hw/ring teardown actions write
	 * MMIO registers and they run inside drm_dev_put, i.e. after
	 * devres_release_all() has already freed pcim resources on a failed probe
	 * (kms-audit-2 P0-1).  pcim_iomap() additionally takes the BAR region, which
	 * this driver never releases explicitly; pci_iomap + a drmm unmap keeps the
	 * mapping alive exactly as long as the drmm actions that use it.
	 */
	adev->mmio = pci_iomap(pdev, 0, 0);
	if (!adev->mmio)
		return -ENOMEM;
	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_mmio_fini_action, adev);
	if (ret)
		return ret;

	if (pci_resource_len(pdev, 0) < LOONGGPU_HWINF + sizeof(u32))
		return -ENODEV;
	adev->hwinf = readl(adev->mmio + LOONGGPU_HWINF);
	ret = loonggpu_check_hwinf(adev->hwinf);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "unsupported %04x rev %02x HWINF %#x (%s)\n",
				     pdev->device, pdev->revision, adev->hwinf,
				     (adev->hwinf & 0xfff) == 0x211 ? "LG211" : "unknown");
	adev->family = chip->family;
	adev->num_cu = chip->num_cu;
	dev_info(&pdev->dev, "LG200 %04x rev %02x HWINF %#x\n",
		 pdev->device, pdev->revision, adev->hwinf);

	/*
	 * VMID 0 is the kernel's GART and must be marked used before any user
	 * VM asks for one; otherwise the first client is handed VMID 0 and
	 * runs in the kernel's page directory.
	 */
	loonggpu_vmid_mgr_init(&adev->vmid_mgr, loonggpu_native_compute_configured(adev));
	ida_init(&adev->compute_pasids);
	xa_init_flags(&adev->logical_vms, XA_FLAGS_ALLOC1);
	mutex_init(&adev->cpipe_control_lock);
	/*
	 * Bring-up A/B: with rotation on, consecutive VMs get different VMIDs
	 * instead of every VM landing on the first free one.  A failure that
	 * follows the reused VMID and disappears under rotation is the engine
	 * keeping per-VMID state the install does not clear.
	 */
	adev->vmid_mgr.rotate = loonggpu_vmid_rotate;
	spin_lock_init(&adev->vmid_lock);
	atomic64_set(&adev->vmid_owner_epoch, 0);

	/*
	 * The MMU resume work needs the fault lock and a cancel point before the
	 * device can go away: a fault arriving during teardown would otherwise
	 * schedule work on a freed adev.
	 */
	loonggpu_mmu_fault_init(adev);
	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_mmu_fault_fini_action,
				       adev);
	if (ret)
		return ret;

	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_vmid_fini_action,
				       adev);
	if (ret)
		return ret;

	/*
	 * The VRAM window is firmware data, not a constant: discover it before
	 * TTM and the page tables are built.  There is no safe fallback - with a
	 * base of 0 every VRAM buffer would be programmed as physical address 0 -
	 * so a device that does not describe its carveout fails the probe
	 * instead of initialising a GPU that would corrupt memory.
	 */
	if (loonggpu_vram_discover(adev)) {
		dev_err(&pdev->dev,
			"VRAM carveout not described by firmware (_DSD vram_info); refusing to initialise the GPU\n");
		return -ENODEV;
	}

	ret = loonggpu_ttm_init(adev);
	if (ret)
		return ret;

	/*
	 * The GART has to exist before the rings: ring buffers live in GTT and
	 * their PTEs are written by the TTM move path, which needs the table.
	 */
	ret = loonggpu_gart_init(adev);
	if (ret)
		return ret;
	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_gart_fini_action,
				       adev);
	if (ret)
		return ret;

	ret = loonggpu_ring_init(adev, &adev->gpipe, LOONGGPU_RING_GPIPE);
	if (ret)
		return ret;
	ret = loonggpu_ring_init(adev, &adev->cpipe, LOONGGPU_RING_CPIPE);
	if (ret) {
		loonggpu_ring_fini(&adev->gpipe);
		return ret;
	}

	ret = loonggpu_ring_init(adev, &adev->bpipe, LOONGGPU_RING_BPIPE);
	if (ret) {
		loonggpu_ring_fini(&adev->cpipe);
		loonggpu_ring_fini(&adev->gpipe);
		return ret;
	}

	ret = loonggpu_ring_init(adev, &adev->xdma, LOONGGPU_RING_XDMA);
	if (ret) {
		loonggpu_ring_fini(&adev->bpipe);
		loonggpu_ring_fini(&adev->cpipe);
		loonggpu_ring_fini(&adev->gpipe);
		return ret;
	}

	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_ring_fini_action,
				       adev);
	if (ret)
		return ret;

	/* Retain IH storage until hardware shutdown, including failed probe. */
	ret = loonggpu_ih_sw_init(adev);
	if (ret)
		return ret;
	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_ih_sw_fini_action,
				       adev);
	if (ret)
		return ret;

	/*
	 * drmm actions run LIFO, and the scheduler has to stop before the rings
	 * are torn down: drm_sched_fini() cancels pending jobs, and a
	 * run_job/free_job that runs after loonggpu_ring_fini() would touch a
	 * freed ring and queue work from freed memory.  Registering the
	 * scheduler action after the ring action gives that order.
	 */
	/*
	 * LIFO order is the teardown order: the scheduler action is registered
	 * AFTER the hardware action so it runs BEFORE it.  Otherwise the
	 * hardware is shut down (rings unbound, interrupt processing disabled) while
	 * drm_sched_fini() still lets a queued job run, and run_job/free_job
	 * then touch a dead ring or freed memory.
	 */
	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_hw_fini_action,
				       adev);
	if (ret)
		return ret;

	/* No fallible step may separate scheduler creation and its cleanup. */
	ret = loonggpu_sched_init(adev);
	if (ret)
		return ret;
	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_sched_fini_action,
				       adev);
	if (ret)
		return ret;

	ret = loonggpu_hw_init(adev);
	if (ret)
		return ret;

	ret = loonggpu_probe_fail_inject(1);
	if (ret)
		return ret;

	/*
	 * Prove the ring works before advertising it.  The reference driver gates
	 * acceleration on a ring test and never serves a client with an untested
	 * queue; this driver used to enable the ring and trust it, which turned a
	 * bring-up fault into "the fence completes and the pixels never appear".
	 * A failed test now marks the ring not ready, so submissions fail loudly
	 * with -ENODEV instead of being accepted and ignored.
	 */
	if (loonggpu_ring_test(&adev->gpipe, false)) {   /* 0 == landed */
		dev_warn(adev->drm.dev,
			 "ring gpipe: the bring-up WB32 test did not land; the ring stays disabled\n");
		adev->gpipe.ready = false;
	} else {
		dev_info(adev->drm.dev,
			 "ring gpipe: bring-up WB32 test landed (rptr advanced)\n");
	}

	if (loonggpu_ring_test_param)
		loonggpu_ring_test(loonggpu_ring_test_cpipe ? &adev->cpipe :
							     &adev->gpipe, true);

	if (loonggpu_vmid_test)
		loonggpu_ring_test_vmid(&adev->gpipe);

	if (loonggpu_ib_test)
		loonggpu_ring_test_ib_vmid(&adev->gpipe);

	ret = loonggpu_dc_hw_init(adev);
	if (ret)
		dev_dbg(&pdev->dev, "no display controller: %d\n", ret);

	/* drmm unwinds in reverse order. Register cleanup after the backend
	 * has allocated its managed state but before creating KMS objects.
	 */
	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_dc_hw_fini_action,
				       adev);
	if (ret)
		return ret;

	ret = loonggpu_probe_fail_inject(2);
	if (ret)
		return ret;

	ret = loonggpu_display_init(adev);
	if (ret)
		return ret;

	/* Drain IRQ/work/timers before drmm releases vblank and KMS objects. */
	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_display_fini_action,
				       adev);
	if (ret)
		return ret;

	ret = loonggpu_probe_fail_inject(3);
	if (ret)
		return ret;

	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_reset_fini_action,
				       adev);
	if (ret)
		return ret;

	ret = loonggpu_reset_init(adev);
	if (ret)
		return ret;

	ret = loonggpu_probe_fail_inject(4);
	if (ret)
		return ret;

	ret = loonggpu_probe_fail_inject(5);
	if (ret)
		return ret;

	drm = &adev->drm;

	/*
	 * The firmware's framebuffer lives at the start of VRAM and simpledrm redraws
	 * it on every console update. Evict it before exposing the device to clients,
	 * so their allocations cannot overlap a console that is still drawing into
	 * the same memory. Nonzero VRAM offsets also support scanout; evicting the
	 * firmware client is an ownership requirement, not an addressing workaround.
	 */
	if (adev->vram_size) {
		ret = aperture_remove_conflicting_devices(adev->vram_base,
							  adev->vram_size,
							  "loonggpu");
		if (ret)
			dev_warn(&pdev->dev,
				 "cannot evict the boot framebuffer (%d); scanout stays out of reach\n",
				 ret);
		else if (adev->dc_hw)
			adev->dc_hw->boot_fb_evicted = true;
	}

	/* Ring readiness changes during reset and resume. Publish the queue
	 * capabilities once, after bring-up and before clients can query them. */
	adev->features |= loonggpu_exec_features(adev);
	ret = drm_dev_register(drm, 0);
	if (ret)
		return ret;

	/*
	 * debugfs_root is only created by drm_dev_register(), so the state file
	 * has to be added afterwards or it lands outside dri/<minor>/.
	 */
	ret = loonggpu_debugfs_init(adev);
	if (ret)
		return ret;

	/* A diagnostic override can leave the device without a console client. */
	if (loonggpu_take_over_console)
		loonggpu_fbdev_setup(drm);

	loonggpu_bpipe_selftest(adev);

	pci_set_drvdata(pdev, adev);

	return 0;
}

static void loonggpu_hw_fini_action(struct drm_device *drm, void *data)
{
	int ret = loonggpu_hw_fini(data);

	if (ret)
		dev_err(drm->dev, "hardware teardown failed: %d\n", ret);
}

static void loonggpu_ring_fini_action(struct drm_device *drm, void *data)
{
	struct loonggpu_device *adev = data;

	loonggpu_ring_fini(&adev->xdma);
	loonggpu_ring_fini(&adev->bpipe);
	loonggpu_ring_fini(&adev->cpipe);
	loonggpu_ring_fini(&adev->gpipe);
}

static void loonggpu_sched_fini_action(struct drm_device *drm, void *data)
{
	loonggpu_sched_fini(data);
}

/* Stop clients and atomic commits before releasing the hardware mappings. */
static void loonggpu_pci_remove(struct pci_dev *pdev)
{
	struct loonggpu_device *adev = pci_get_drvdata(pdev);

	if (!adev)
		return;

	drm_kms_helper_poll_disable(&adev->drm);
	drm_client_dev_unregister(&adev->drm);
	drm_atomic_helper_shutdown(&adev->drm);
	drm_dev_unplug(&adev->drm);

	loonggpu_drm_teardown(adev);
	/*
	 * The reference itself belongs to devm_drm_dev_alloc's devres, which
	 * runs when the PCI device detaches; putting it here as well would
	 * drop it twice.
	 */
}

static const struct pci_device_id loonggpu_pci_ids[] = {
	{ PCI_DEVICE(LOONGGPU_PCI_VENDOR, LOONGGPU_PCI_GPU_LG200),
	  .driver_data = (kernel_ulong_t)&lg200 },
	{ }
};
MODULE_DEVICE_TABLE(pci, loonggpu_pci_ids);

static struct pci_driver loonggpu_pci_driver = {
	.name = "loonggpu",
	.id_table = loonggpu_pci_ids,
	.probe = loonggpu_pci_probe,
	.remove = loonggpu_pci_remove,
	.driver.pm = pm_ptr(&loonggpu_pm_ops),
};

/*
 * Two PCI functions, two drivers in one module: the GPU function (00:06.0)
 * binds the DRM driver above, and the display function (00:06.1) needs a
 * driver of its own only so the PCI core maps its interrupt line - request_irq()
 * on an unbound function's IRQ fails with -EINVAL, which is why dc_irq=1 could
 * never install the KMS handler (kms-audit-2 P1-4).  The DC driver does no
 * register work; the GPU driver's DC layer owns the BAR.
 *
 * Unregister order is the reverse of registration: the GPU driver goes first so
 * its teardown (free_irq, DC hw fini) completes while the DC function is still
 * bound and its IRQ mapping alive.
 */
static int __init loonggpu_init(void)
{
	int ret;

	ret = loonggpu_exec_module_init();
	if (ret)
		return ret;

	/*
	 * The display function is claimed first: binding a driver to it is what makes
	 * the PCI core map its interrupt line (pci_assign_irq + pcibios_alloc_irq),
	 * and the GPU probe that runs during the second registration installs the KMS
	 * handler on that line.  With the GPU driver registered first the KMS probe
	 * requested an unmapped IRQ and failed with -EINVAL.  The GPU probe also
	 * releases a display pipe the firmware left in soft reset, so this ordering
	 * does not depend on the DC being pre-initialised.
	 */
	ret = loonggpu_dc_pci_driver_register();
	if (ret)
		goto err_exec;

	ret = pci_register_driver(&loonggpu_pci_driver);
	if (ret) {
		loonggpu_dc_pci_driver_unregister();
		goto err_exec;
	}

	return 0;

err_exec:
	loonggpu_exec_module_fini();
	return ret;
}

static void __exit loonggpu_exit(void)
{
	pci_unregister_driver(&loonggpu_pci_driver);
	loonggpu_dc_pci_driver_unregister();
	loonggpu_exec_module_fini();
}

module_init(loonggpu_init);
module_exit(loonggpu_exit);

MODULE_AUTHOR("LoongGPU contributors");
MODULE_DESCRIPTION("LoongGPU DRM driver (LG200)");
MODULE_LICENSE("Dual MIT/GPL");
MODULE_IMPORT_NS("DMA_BUF");
