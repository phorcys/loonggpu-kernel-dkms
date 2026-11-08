// SPDX-License-Identifier: MIT
/*
 * System-sleep GPU hardware and display transitions. Native DMA retirement and
 * full engine/DC restoration across power loss still require hardware validation.
 *
 * Runtime PM is not supported yet. Keep the usage reference acquired by
 * local_pci_probe(); the PCI core balances it on failed probe or removal.
 * Do not enable/disable runtime PM here or drop that reference. A successful
 * runtime_suspend callback would let the PCI core power down the device,
 * even if the callback itself did not touch any hardware registers.
 */
#include <linux/suspend.h>

#include "loonggpu_display.h"
#include "loonggpu_drv.h"
#include "loonggpu_pm.h"
#include "loonggpu_reset.h"

static int loonggpu_pm_prepare(struct device *dev)
{
	struct loonggpu_device *adev = dev_get_drvdata(dev);

	/* Userspace is frozen. Native work can still be waiting for an
	 * external input or executing after the entity FIFO was emptied.
	 */
	if (pm_suspend_target_state == PM_SUSPEND_MEM &&
	    atomic_read(&adev->mq_unfinished_jobs)) {
		dev_info(dev, "deferring deep suspend with unfinished native compute work\n");
		return -EBUSY;
	}
	return 0;
}

static int loonggpu_pm_suspend(struct device *dev)
{
	struct loonggpu_device *adev = dev_get_drvdata(dev);
	int ret;

	/* Atomic disable may depend on rendering that is still queued. */
	ret = loonggpu_display_suspend(adev);
	if (ret)
		return ret;
	ret = loonggpu_gpu_suspend(adev);
	if (ret) {
		int restore = loonggpu_display_resume(adev);

		if (restore)
			dev_err(dev, "display rollback after failed suspend: %d\n",
				restore);
	}
	return ret;
}

static int loonggpu_pm_resume(struct device *dev)
{
	struct loonggpu_device *adev = dev_get_drvdata(dev);
	int ret;

	ret = loonggpu_gpu_resume(adev);
	if (ret)
		return ret;
	return loonggpu_display_resume(adev);
}

const struct dev_pm_ops loonggpu_pm_ops = {
	.prepare = loonggpu_pm_prepare,
	SYSTEM_SLEEP_PM_OPS(loonggpu_pm_suspend, loonggpu_pm_resume)
};
