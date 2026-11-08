/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_HW_H_
#define _LOONGGPU_HW_H_

#include <linux/types.h>

struct loonggpu_device;

bool loonggpu_native_compute_configured(const struct loonggpu_device *adev);
int loonggpu_hw_init(struct loonggpu_device *adev);
/* Always attempts full teardown; returns the first failure, not DMA idle. */
int loonggpu_hw_fini(struct loonggpu_device *adev);
int loonggpu_hw_reset(struct loonggpu_device *adev);
int loonggpu_hw_gpipe_reset(struct loonggpu_device *adev);

#endif /* _LOONGGPU_HW_H_ */
