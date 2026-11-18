/* SPDX-License-Identifier: MIT */
/*
 * LG2XX command port: the synchronous path every hardware command goes
 * through (ring bind/unbind, TLB invalidate, firmware handshake).
 *
 * One global port, serialised by a mutex.  A command writes its arguments,
 * triggers EC_INT and polls STATUS for DONE; the result is RETURN1:RETURN0.
 * Source: spec/hardware/lg200-cmd-port.yaml.
 */
#ifndef _LOONGGPU_CMD_H_
#define _LOONGGPU_CMD_H_

#include <linux/types.h>

struct loonggpu_device;

#define LOONGGPU_CMD_PORT_TIMEOUT_MS	2000

enum loonggpu_cmd_timeout_phase {
	LOONGGPU_CMD_TIMEOUT_NONE = 0,
	LOONGGPU_CMD_TIMEOUT_IDLE,
	LOONGGPU_CMD_TIMEOUT_ACK,
};

/* A timeout only says that this command did not complete within its budget.
 * A short read-only probe records whether the port became responsive after
 * the timeout.  UNRESPONSIVE is evidence for recovery policy, not itself a
 * device-wedged transition. */
enum loonggpu_cmd_health_result {
	LOONGGPU_CMD_HEALTH_UNKNOWN = 0,
	LOONGGPU_CMD_HEALTH_RESPONSIVE,
	LOONGGPU_CMD_HEALTH_UNRESPONSIVE,
};

/* True when STATUS reports DONE within the port timeout. */
bool loonggpu_cmd_wait_done(struct loonggpu_device *adev);

/* Returns the 64-bit result, or ~0ULL on timeout. */
u64 loonggpu_cmd_exec(struct loonggpu_device *adev, u32 cmd, u32 arg0,
		      u32 arg1);
u64 loonggpu_cmd_exec_cfg(struct loonggpu_device *adev, u32 cmd, u32 cfg,
			  u32 arg0, u32 arg1);
u64 loonggpu_cmd_exec_cfg_phase(struct loonggpu_device *adev, u32 cmd,
				 u32 cfg, u32 arg0, u32 arg1,
				 enum loonggpu_cmd_timeout_phase *phase);

/* Poll STATUS without issuing a command.  The result is deliberately
 * observational and must not be used as a VM-local error or a wedge verdict
 * by itself. */
enum loonggpu_cmd_health_result
loonggpu_cmd_probe_health(struct loonggpu_device *adev, unsigned int timeout_ms);

#endif /* _LOONGGPU_CMD_H_ */
