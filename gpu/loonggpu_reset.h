/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_RESET_H_
#define _LOONGGPU_RESET_H_

#include <linux/workqueue.h>

struct loonggpu_device;
struct drm_sched_job;

enum loonggpu_reset_state {
	LOONGGPU_RESET_IDLE = 0,
	LOONGGPU_RESET_SCHEDULED,
	LOONGGPU_RESET_PREPARING,
	LOONGGPU_RESET_HW_RESET,
	LOONGGPU_RESET_POST_RESET,
	LOONGGPU_RESET_COMPLETE,
	/*
	 * Hardware reset, PM shutdown or restoration failed.
	 * There is no known second mechanism, so the device stays out of service
	 * instead of accepting submissions that can only time out twice as many
	 * seconds later (observed: GPIPE stopped consuming and every reload of the
	 * microcode brought the CP back without the front-end).
	 */
	LOONGGPU_RESET_WEDGED,
};

enum loonggpu_device_health {
	LOONGGPU_DEVICE_OK,
	LOONGGPU_DEVICE_RECOVERING,
	LOONGGPU_DEVICE_WEDGED_TERMINAL,
};

struct loonggpu_reset;

/* Time to collect original hardware completions as reset drains producers. */
#define LOONGGPU_RESET_DRAIN_MS 50

int loonggpu_reset_init(struct loonggpu_device *adev);
void loonggpu_reset_fini(struct loonggpu_device *adev);

/* Queue a full engine reset; safe to call from atomic context. */
void loonggpu_reset_schedule(struct loonggpu_device *adev);
/* Report an old MQ dispatch or queue-control failure before hardware rebuild. */
void loonggpu_reset_request_mq_recovery(struct loonggpu_device *adev);

/*
 * Claim before inspecting mutable ring state. The sole owner then calls
 * recover(), which stops the scheduler before obtaining exclusive access.
 */
int loonggpu_reset_recover(struct loonggpu_device *adev,
			   struct drm_sched_job *bad, int error);
/* Outer runtime access lock: acquire before VM/resv/PT/ring locks. */
int loonggpu_reset_read_lock(struct loonggpu_device *adev);
int loonggpu_reset_read_trylock(struct loonggpu_device *adev);
int loonggpu_reset_admission_trylock(struct loonggpu_device *adev);
enum loonggpu_device_health loonggpu_reset_health(struct loonggpu_device *adev);
int loonggpu_reset_wait_recovery(struct loonggpu_device *adev, long timeout);
void loonggpu_reset_read_unlock(struct loonggpu_device *adev);
void loonggpu_reset_assert_held(struct loonggpu_device *adev);
void loonggpu_reset_assert_exclusive(struct loonggpu_device *adev);

bool loonggpu_reset_begin(struct loonggpu_device *adev);
/* Commit after scheduler restart; new faults can veto apparent success. */
bool loonggpu_reset_end(struct loonggpu_device *adev, bool recovered);
bool loonggpu_reset_in_progress(struct loonggpu_device *adev);

/*
 * Park/drain submission and stop hardware, retaining all software storage.
 * Resume rebuilds hardware and checks live rings before reopening submission.
 * A failed hardware transition wedges the device; pre-stop drain failures
 * restore the existing submission state. PM serializes these callbacks.
 * Native engine/cache retirement remains a hardware validation requirement.
 */
int loonggpu_gpu_suspend(struct loonggpu_device *adev);
int loonggpu_gpu_resume(struct loonggpu_device *adev);

#endif
