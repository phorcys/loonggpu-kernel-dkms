// SPDX-License-Identifier: MIT
#include <generated/loonggpu_spec.h>

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>

#include "loonggpu_cmd.h"
#include "loonggpu_drv.h"

#define LOONGGPU_REG_COMMAND	0x00
#define LOONGGPU_REG_STATUS	0x04
#define LOONGGPU_REG_ARGUMENT0	0x08
#define LOONGGPU_REG_ARGUMENT1	0x0C
#define LOONGGPU_REG_RETURN0	0x10
#define LOONGGPU_REG_RETURN1	0x14
#define LOONGGPU_REG_EC_INT	0x84

#define LOONGGPU_STS_NULL	0x00000000
#define LOONGGPU_STS_DONE	0xD02ED02E

static bool loonggpu_cmd_wait_done_until(struct loonggpu_device *adev,
					 unsigned long deadline)
{
	do {
		if (readl(adev->mmio + LOONGGPU_REG_STATUS) == LOONGGPU_STS_DONE)
			return true;
		usleep_range(10, 20);
	} while (time_before(jiffies, deadline));

	return false;
}

bool loonggpu_cmd_wait_done(struct loonggpu_device *adev)
{
	return loonggpu_cmd_wait_done_until(adev, jiffies +
					msecs_to_jiffies(LOONGGPU_CMD_PORT_TIMEOUT_MS));
}

u64 loonggpu_cmd_exec(struct loonggpu_device *adev, u32 cmd, u32 arg0,
		      u32 arg1)
{
	return loonggpu_cmd_exec_cfg(adev, cmd, 0, arg0, arg1);
}

/*
 * Some MMU commands carry their target (a VMID) in the instruction's config
 * field, not in an argument: the config is part of the command word itself.
 */
u64 loonggpu_cmd_exec_cfg(struct loonggpu_device *adev, u32 cmd, u32 cfg,
			  u32 arg0, u32 arg1)
{
	return loonggpu_cmd_exec_cfg_phase(adev, cmd, cfg, arg0, arg1, NULL);
}

u64 loonggpu_cmd_exec_cfg_phase(struct loonggpu_device *adev, u32 cmd,
				 u32 cfg, u32 arg0, u32 arg1,
				 enum loonggpu_cmd_timeout_phase *phase)
{
	unsigned long idle_deadline;
	u64 ret;

	if (phase) {
		*phase = LOONGGPU_CMD_TIMEOUT_NONE;
		idle_deadline = jiffies + msecs_to_jiffies(LOONGGPU_CMD_PORT_TIMEOUT_MS);
		/* Command-port owners share the idle phase with lock contention. */
		while (!mutex_trylock(&adev->cmd_lock)) {
			if (time_after_eq(jiffies, idle_deadline)) {
				*phase = LOONGGPU_CMD_TIMEOUT_IDLE;
				return ~0ULL;
			}
			usleep_range(50, 100);
		}
	} else {
		mutex_lock(&adev->cmd_lock);
		idle_deadline = jiffies + msecs_to_jiffies(LOONGGPU_CMD_PORT_TIMEOUT_MS);
	}

	if (time_after_eq(jiffies, idle_deadline) ||
	    !loonggpu_cmd_wait_done_until(adev, idle_deadline)) {
		if (phase)
			*phase = LOONGGPU_CMD_TIMEOUT_IDLE;
		ret = ~0ULL;
		goto out;
	}

	writel(LOONGGPU_STS_NULL, adev->mmio + LOONGGPU_REG_STATUS);
	writel(cmd | ((cfg & 0xFFFFu) << 16), adev->mmio + LOONGGPU_REG_COMMAND);
	writel(arg0, adev->mmio + LOONGGPU_REG_ARGUMENT0);
	writel(arg1, adev->mmio + LOONGGPU_REG_ARGUMENT1);
	writel(1, adev->mmio + LOONGGPU_REG_EC_INT);

	if (!loonggpu_cmd_wait_done(adev)) {
		if (phase)
			*phase = LOONGGPU_CMD_TIMEOUT_ACK;
		ret = ~0ULL;
		goto out;
	}

	ret = readl(adev->mmio + LOONGGPU_REG_RETURN0);
	ret |= (u64)readl(adev->mmio + LOONGGPU_REG_RETURN1) << 32;

out:
	mutex_unlock(&adev->cmd_lock);

	return ret;
}

enum loonggpu_cmd_health_result
loonggpu_cmd_probe_health(struct loonggpu_device *adev, unsigned int timeout_ms)
{
	unsigned long timeout;
	bool responsive = false;

	if (!adev || !adev->mmio)
		return LOONGGPU_CMD_HEALTH_UNKNOWN;

	/* The command port is a device-wide resource.  A probe observes the
	 * status while holding the same leaf lock as command execution, so it
	 * cannot race a second command writer or consume its acknowledgement. */
	if (!mutex_trylock(&adev->cmd_lock))
		return LOONGGPU_CMD_HEALTH_UNKNOWN;
	timeout = jiffies + msecs_to_jiffies(timeout_ms);
	do {
		if (readl(adev->mmio + LOONGGPU_REG_STATUS) == LOONGGPU_STS_DONE) {
			responsive = true;
			break;
		}
		if (!timeout_ms)
			break;
		usleep_range(10, 20);
	} while (time_before(jiffies, timeout));
	mutex_unlock(&adev->cmd_lock);

	return responsive ? LOONGGPU_CMD_HEALTH_RESPONSIVE :
		LOONGGPU_CMD_HEALTH_UNRESPONSIVE;
}

/* Shared host facts: disagreement is a build failure, not a new encoding. */
_Static_assert(LOONGGPU_REG_COMMAND == LOONGGPU_SPEC_CMD_PORT_COMMAND,
	       "CMD_PORT_COMMAND source agreement");
_Static_assert(LOONGGPU_REG_STATUS == LOONGGPU_SPEC_CMD_PORT_STATUS,
	       "CMD_PORT_STATUS source agreement");
_Static_assert(LOONGGPU_REG_ARGUMENT0 == LOONGGPU_SPEC_CMD_PORT_ARGUMENT0,
	       "CMD_PORT_ARGUMENT0 source agreement");
_Static_assert(LOONGGPU_REG_ARGUMENT1 == LOONGGPU_SPEC_CMD_PORT_ARGUMENT1,
	       "CMD_PORT_ARGUMENT1 source agreement");
_Static_assert(LOONGGPU_REG_RETURN0 == LOONGGPU_SPEC_CMD_PORT_RETURN0,
	       "CMD_PORT_RETURN0 source agreement");
_Static_assert(LOONGGPU_REG_RETURN1 == LOONGGPU_SPEC_CMD_PORT_RETURN1,
	       "CMD_PORT_RETURN1 source agreement");
_Static_assert(LOONGGPU_REG_EC_INT == LOONGGPU_SPEC_CMD_PORT_EC_INT,
	       "CMD_PORT_EC_INT source agreement");
_Static_assert(LOONGGPU_STS_NULL == LOONGGPU_SPEC_CMD_PORT_STATUS_NULL,
	       "CMD_PORT_STATUS_NULL source agreement");
_Static_assert(LOONGGPU_STS_DONE == LOONGGPU_SPEC_CMD_PORT_STATUS_DONE,
	       "CMD_PORT_STATUS_DONE source agreement");
