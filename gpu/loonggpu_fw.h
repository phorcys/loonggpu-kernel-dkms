/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_FW_H_
#define _LOONGGPU_FW_H_

#include <linux/types.h>

struct loonggpu_device;

int loonggpu_fw_load(struct loonggpu_device *adev);
int loonggpu_fw_enable(struct loonggpu_device *adev, bool enable);
u32 loonggpu_fw_version(struct loonggpu_device *adev);

#endif /* _LOONGGPU_FW_H_ */
