// SPDX-License-Identifier: MIT
/*
 * Bring-up order: microcode, controller run, interrupt ring, command rings,
 * interrupt line.  Teardown is the exact reverse.  Everything here talks to
 * hardware; nothing in this file runs until a device is probed.
 */
#include "loonggpu_drv.h"
#include "loonggpu_fw.h"
#include "loonggpu_hw.h"
#include "loonggpu_gart.h"
#include "loonggpu_ih.h"
#include "loonggpu_mmu.h"
#include "loonggpu_irq.h"
#include "loonggpu_fwq.h"
#include "loonggpu_ring.h"
#include "loonggpu_cmd.h"
#include "loonggpu_vm.h"

bool loonggpu_skip_fw;
module_param_named(skip_fw, loonggpu_skip_fw, bool, 0444);
MODULE_PARM_DESC(skip_fw,
		 "assume the CP firmware is already running (vendor has no upload path)");

static bool loonggpu_enable_cpipe = true;
module_param_named(enable_cpipe, loonggpu_enable_cpipe, bool, 0444);
MODULE_PARM_DESC(enable_cpipe, "enable the LG200 compute ring (default: enabled)");

static bool loonggpu_enable_bpipe = true;
module_param_named(enable_bpipe, loonggpu_enable_bpipe, bool, 0444);
MODULE_PARM_DESC(enable_bpipe, "enable the LG200 2D ring");

static bool loonggpu_enable_xdma = true;
module_param_named(enable_xdma, loonggpu_enable_xdma, bool, 0444);
MODULE_PARM_DESC(enable_xdma, "enable the LG200 XDMA ring");

static bool loonggpu_skip_ih;
module_param_named(skip_ih, loonggpu_skip_ih, bool, 0444);
MODULE_PARM_DESC(skip_ih,
		 "skip GPU IH setup and IRQ installation (bring-up only)");

/* All inputs are fixed for the device lifetime. Reserve firmware VMIDs
 * before the first VM is created, including across reset and resume.
 */
bool loonggpu_native_compute_configured(const struct loonggpu_device *adev)
{
	return adev->family == LOONGGPU_FAMILY_LG200 && loonggpu_enable_cpipe &&
	       !loonggpu_skip_ih && loonggpu_vm_gtt_end() == LOONGGPU_GART_WINDOW;
}

static bool loonggpu_reset_on_load;
module_param_named(reset_on_load, loonggpu_reset_on_load, bool, 0644);
MODULE_PARM_DESC(reset_on_load,
		 "issue the GPIPE soft reset while bringing the pipe up");

static void loonggpu_hw_record_stop_error(struct loonggpu_device *adev,
					const char *stage, int error)
{
	if (!error)
		return;
	if (!adev->hw_stop_error) {
		adev->hw_stop_error = error;
		/* Clear the GPU function's bus-master bit on the first stop
		 * error. Retirement still owns any in-flight DMA backing. */
		pci_clear_master(adev->pdev);
	}
	dev_err(adev->drm.dev, "%s stop failed: %d\n", stage, error);
}

static void loonggpu_hw_stop_mmu(struct loonggpu_device *adev)
{
	/* An unanswered unbind leaves a possible consumer of the current
	 * translation. Preserve MMUEN and stop the CP via its control register. */
	if (!adev->hw_stop_error)
		loonggpu_hw_record_stop_error(adev, "MMU", loonggpu_mmu_disable(adev));
}

int loonggpu_hw_init(struct loonggpu_device *adev)
{
	int ret, err;

	/* No supported recovery can erase an uncertain previous stop. */
	if (adev->hw_stop_error)
		return adev->hw_stop_error;
	if (adev->hw_up)
		return -EBUSY;

	/* Rebuild may follow power loss without going through the reset wrapper. */
	loonggpu_vm_invalidate_hw(adev);

	if (loonggpu_reset_on_load) {
		ret = loonggpu_hw_gpipe_reset(adev);
		if (ret)
			return ret;
	}

	if (!loonggpu_skip_fw) {
		ret = loonggpu_fw_load(adev);
		if (ret)
			return ret;

		ret = loonggpu_fw_enable(adev, true);
		if (ret)
			goto err_fw;
	}

	dev_info(adev->drm.dev, "CP firmware version 0x%08x\n",
		 loonggpu_fw_version(adev));

	/*
	 * The firmware queue ABI (MQD layout, HIQ packet encodings, queue type
	 * and unmap-filter numbers) is a hardware contract, so a mismatch is a
	 * driver bug that must fail the load instead of corrupting a queue
	 * later.  Pure encoder check: no hardware access.
	 */
	ret = loonggpu_fwq_selftest();
	if (ret) {
		dev_err(adev->drm.dev,
			"firmware queue ABI self test failed: %d\n", ret);
		goto err_fw;
	}

	/*
	 * The GART is built before the rings exist (see probe): the ring
	 * buffers live in the GTT and their PTEs are written when TTM places
	 * them, which needs the table.
	 */
	ret = loonggpu_mmu_enable(adev);
	if (ret) {
		/* The enable may have written MMUEN before the flush failed:
		 * leave the MMU off before the table goes away. */
		goto err_mmu;
	}

	ret = loonggpu_skip_ih ? 0 : loonggpu_ih_init(adev);
	if (ret)
		goto err_mmu;

	ret = loonggpu_ring_enable(&adev->gpipe);
	if (ret)
		goto err_gpipe;

	if (loonggpu_enable_cpipe) {
		ret = loonggpu_ring_enable(&adev->cpipe);
		if (ret)
			goto err_cpipe;
	}

	if (adev->family == LOONGGPU_FAMILY_LG200 && loonggpu_enable_bpipe) {
		ret = loonggpu_ring_enable(&adev->bpipe);
		if (ret)
			goto err_bpipe;
	}

	if (adev->family == LOONGGPU_FAMILY_LG200 && loonggpu_enable_xdma) {
		ret = loonggpu_ring_enable(&adev->xdma);
		if (ret)
			goto err_xdma;
	}

	/*
	 * skip_ih is a complete GPU interrupt disable switch. Installing the
	 * handler while leaving IH uninitialised makes the ring self-test emit an
	 * interrupt that nobody can drain, which is reported as a spurious IRQ and
	 * can leave the vector disabled for the rest of the boot.
	 */
	if (!loonggpu_skip_ih) {
		ret = loonggpu_irq_install(adev);
		if (ret)
			goto err_xdma;
	}

	adev->hw_up = true;
	loonggpu_mmu_fault_resume(adev);

	return 0;

err_xdma:
	err = loonggpu_ring_disable(&adev->xdma);
	loonggpu_hw_record_stop_error(adev, "XDMA", err);
err_bpipe:
	err = loonggpu_ring_disable(&adev->bpipe);
	loonggpu_hw_record_stop_error(adev, "BPIPE", err);
err_cpipe:
	err = loonggpu_ring_disable(&adev->cpipe);
	loonggpu_hw_record_stop_error(adev, "CPIPE", err);
err_gpipe:
	err = loonggpu_ring_disable(&adev->gpipe);
	loonggpu_hw_record_stop_error(adev, "GPIPE", err);
	loonggpu_ih_quiesce(adev);
err_mmu:
	/* MMUEN may already have been written even if MMU setup failed. */
	loonggpu_hw_stop_mmu(adev);
err_fw:
	err = loonggpu_fw_enable(adev, false);
	loonggpu_hw_record_stop_error(adev, "CP", err);

	return ret;
}

/*
 * Best-effort hardware teardown with the first error retained. The caller
 * excludes dispatch/reset. A failure is not a successful suspend or reset:
 * teardown still proceeds to stop the controller and leaves hw_up false.
 * hw_up is an admission flag, not stop evidence: retain a failed stop across
 * later fini/init/reset calls. Do not retry commands after stopping their CP.
 * Even success does not establish native engine/cache retirement.
 */
int loonggpu_hw_fini(struct loonggpu_device *adev)
{
	struct loonggpu_ring *rings[] = {
		&adev->xdma, &adev->bpipe, &adev->cpipe, &adev->gpipe,
	};
	int err;
	unsigned int i;

	if (!adev->hw_up)
		return adev->hw_stop_error;

	/* Failed teardown can lose installations too; invalidate before MMIO. */
	loonggpu_vm_invalidate_hw(adev);
	adev->hw_up = false;

	loonggpu_irq_uninstall(adev);
	/* Drain queued fault work before turning off its command port. */
	loonggpu_mmu_fault_quiesce(adev);
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		err = loonggpu_ring_disable(rings[i]);
		loonggpu_hw_record_stop_error(adev, loonggpu_ring_name(rings[i]), err);
	}
	loonggpu_ih_quiesce(adev);
	loonggpu_hw_stop_mmu(adev);
	/* IH/ring/GART storage is retained until software teardown. */
	err = loonggpu_fw_enable(adev, false);
	loonggpu_hw_record_stop_error(adev, "CP", err);

	return adev->hw_stop_error;
}

/*
 * Full engine reset: tear the run-time state down and bring it back up.
 *
 * This is the whole of what the driver can do today: the microcode reload
 * re-runs probe bring-up: command/IH rings are reprogrammed and the IRQ is
 * reinstalled. It does not reset the hardware through a firmware/PSP entry
 * point: none is known for this part (UNRESOLVED). It relies on the
 * controller accepting a fresh microcode load.
 */
/*
 * GPIPE soft reset through the command port: ICMD32(MOP_GPIPE, SOP_GPIPE_RESET).
 * The reference driver's whole LG200 reset is exactly this command, and the
 * microcode reload alone could not revive a halted front-end (observed: every
 * later submission timed out while the CP reported its version normally).
 */
#define LOONGGPU_ICMD32(mop, sop)	(((mop) & 0xFFu) | (((sop) & 0xFFu) << 8))
#define LOONGGPU_MOP_GPIPE		1
#define LOONGGPU_SOP_GPIPE_RESET	4

int loonggpu_hw_gpipe_reset(struct loonggpu_device *adev)
{
	u64 result = loonggpu_cmd_exec(adev,
		LOONGGPU_ICMD32(LOONGGPU_MOP_GPIPE, LOONGGPU_SOP_GPIPE_RESET),
		0, 0);

	if (result == ~0ULL) {
		dev_err(adev->drm.dev, "GPIPE soft reset did not complete\n");
		return -ETIMEDOUT;
	}

	return 0;
}

int loonggpu_hw_reset(struct loonggpu_device *adev)
{
	int ret;

	if (adev->hw_stop_error)
		return adev->hw_stop_error;
	if (!adev->hw_up)
		return -ENODEV;

	/* Stop command-port retries before the first reset command, too. */
	loonggpu_mmu_fault_quiesce(adev);

	/* Even a failed soft reset invalidates queued EXEC snapshots. */
	atomic_inc(&adev->exec_reset_gen);
	loonggpu_vm_invalidate_hw(adev);

	/*
	 * The soft reset is the part that clears a halted front-end; the
	 * microcode reload below only restarts the CP.
	 */
	ret = loonggpu_hw_gpipe_reset(adev);
	if (ret)
		return ret;

	ret = loonggpu_hw_fini(adev);
	if (ret)
		return ret;

	return loonggpu_hw_init(adev);
}

/* Shared host facts: disagreement is a build failure, not a new encoding. */
_Static_assert(LOONGGPU_MOP_GPIPE == LOONGGPU_SPEC_ICMD32_MOP_GPIPE,
	       "ICMD32_MOP_GPIPE source agreement");
_Static_assert(LOONGGPU_SOP_GPIPE_RESET == LOONGGPU_SPEC_ICMD32_GPIPE_SOP_RESET,
	       "ICMD32_GPIPE_SOP_RESET source agreement");
