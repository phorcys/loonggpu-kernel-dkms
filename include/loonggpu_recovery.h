/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LOONGGPU_RECOVERY_H__
#define __LOONGGPU_RECOVERY_H__
struct loonggpu_ring;
struct drm_sched_job;

/*
 * All three are serialized by adev->lock_reset; only the timeout handler
 * passes @bad.
 */
void loonggpu_sched_freeze_for_reset(struct loonggpu_ring *ring,
				    struct drm_sched_job *bad);
int loonggpu_sched_finish_canceled(struct loonggpu_ring *ring, int error);
int loonggpu_sched_resume_new_epoch(struct loonggpu_ring *ring);
#endif
