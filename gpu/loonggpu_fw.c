// SPDX-License-Identifier: MIT
/*
 * LG2XX CP microcode load.
 *
 * The firmware image is a flat dword stream written to FW_WPORT; the
 * controller counts the dwords it accepted in FW_WPTR, which is the only
 * acknowledgement the upload has.  EC_CTRL bit 0 starts and stops the
 * controller, and STATUS must reach DONE before the rings may be bound.
 *
 * Source: spec/hardware/lg200-cmd-port.yaml and the prototype's
 * loonggpu_cp.c (all [CODE]; the manual does not document the upload port).
 */
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "loonggpu_cmd.h"
#include "loonggpu_drv.h"
#include "loonggpu_fw.h"

#define LOONGGPU_REG_EC_CTRL	0x80
#define LOONGGPU_REG_FW_WPORT	0xf0
#define LOONGGPU_REG_FW_WPTR	0xf4
#define LOONGGPU_REG_FW_VERSION	0x40

#define LOONGGPU_EC_CTRL_RUN	0x01
#define LOONGGPU_EC_CTRL_STOP	0x00

#define LOONGGPU_FW_MAX_SIZE	0x10000
#define LOONGGPU_FW_NAME	"loonggpu/lg200_cp.bin"

MODULE_FIRMWARE(LOONGGPU_FW_NAME);

static int loonggpu_fw_wait_done(struct loonggpu_device *adev)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(1000);

	do {
		if (loonggpu_cmd_wait_done(adev))
			return 0;
	} while (time_before(jiffies, timeout));

	return -ETIMEDOUT;
}

int loonggpu_fw_load(struct loonggpu_device *adev)
{
	const struct firmware *fw;
	int ret, i;
	u32 wptr;

	ret = request_firmware(&fw, LOONGGPU_FW_NAME, adev->drm.dev);
	if (ret)
		return ret;

	if (!fw->size || fw->size > LOONGGPU_FW_MAX_SIZE || (fw->size & 3)) {
		ret = -EINVAL;
		goto out;
	}

	/*
	 * Upload only with the controller stopped.  On probe it may already be
	 * running from a previous firmware image; the prototype writes
	 * EC_CTRL.ENABLE=0 before the first dword and re-enables afterwards.
	 * The image is fetched first on purpose: a missing firmware package is
	 * the common deployment failure, and stopping a controller that is
	 * already running would leave the part worse than before the probe.
	 */
	ret = loonggpu_fw_enable(adev, false);
	if (ret)
		goto out;

	for (i = 0; i < fw->size; i += 4)
		writel(le32_to_cpup((const __le32 *)(fw->data + i)),
		       adev->mmio + LOONGGPU_REG_FW_WPORT);

	wptr = readl(adev->mmio + LOONGGPU_REG_FW_WPTR);
	if (wptr != fw->size)
		ret = -EIO;

out:
	release_firmware(fw);

	return ret;
}

int loonggpu_fw_enable(struct loonggpu_device *adev, bool enable)
{
	u32 ctrl = readl(adev->mmio + LOONGGPU_REG_EC_CTRL);

	if (enable)
		ctrl |= LOONGGPU_EC_CTRL_RUN;
	else
		ctrl &= ~LOONGGPU_EC_CTRL_RUN;

	writel(ctrl, adev->mmio + LOONGGPU_REG_EC_CTRL);
	mdelay(100);

	if (!enable)
		return 0;

	return loonggpu_fw_wait_done(adev);
}

u32 loonggpu_fw_version(struct loonggpu_device *adev)
{
	return readl(adev->mmio + LOONGGPU_REG_FW_VERSION);
}
