// SPDX-License-Identifier: GPL-2.0
#include "loonggpu.h"
#include "loonggpu_helper.h"
#include "loonggpu_recovery.h"

void loonggpu_sched_freeze_for_reset(struct loonggpu_ring *ring,
				    struct drm_sched_job *bad)
{
	lockdep_assert_held(&ring->adev->lock_reset);
	if (!ring->scheduler_stopped) {
		/* stop drains the run/free workers and detaches parent
		 * callbacks; it also reinserts the bad job the timeout handler
		 * removed.
		 */
		lg_drm_sched_stop(&ring->sched, bad);
		ring->scheduler_stopped = true;
	} else if (bad) {
		/* A cooldown can outlive another timeout interval, and a second
		 * stop would wait for a parent that is already detached.  Put
		 * @bad back instead: the scheduler removed it under
		 * job_list_lock before calling timedout, and the stopped run/free
		 * workers cannot consume pending_list.
		 */
		spin_lock(&ring->sched.job_list_lock);
		if (list_empty(&bad->list))
			list_add(&bad->list, &ring->sched.pending_list);
		spin_unlock(&ring->sched.job_list_lock);
	}
	WRITE_ONCE(ring->scheduler_frozen, true);
}

int loonggpu_sched_finish_canceled(struct loonggpu_ring *ring, int error)
{
	int r;

	lockdep_assert_held(&ring->adev->lock_reset);
	if (!ring->scheduler_stopped)
		return 0;
	/* Admission is closed and every published job has its own access
	 * gate, so start(error) terminates detached results instead of
	 * replaying their IBs, and newly dequeued jobs see the closed gate.
	 */
	r = lg_drm_sched_start(&ring->sched, error);
	if (r)
		return r;
	ring->scheduler_stopped = false;
	lg_ring_sched_thread_park(ring);
	return 0;
}

int loonggpu_sched_resume_new_epoch(struct loonggpu_ring *ring)
{
	lockdep_assert_held(&ring->adev->lock_reset);
	if (ring->scheduler_stopped)
		return -EBUSY;
	if (ring->scheduler_frozen) {
		WRITE_ONCE(ring->scheduler_frozen, false);
		lg_ring_sched_thread_unpark(ring);
	}
	return 0;
}
