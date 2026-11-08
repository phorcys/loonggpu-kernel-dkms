// SPDX-License-Identifier: MIT
/*
 * GPU reset and submission quiescence.
 *
 * The state machine exists so a future scheduler-mediated reset (stop the
 * entities, wait for the in-flight jobs, re-init, restart) has one owner and
 * one serialization point.  Today the hardware reset is the microcode reload
 * in loonggpu_hw_reset(); if that fails there is no second mechanism, and the
 * driver says so instead of pretending to recover.
 */
#include <linux/rwsem.h>
#include <linux/workqueue.h>
#include <linux/wait.h>

#include <drm/drm_managed.h>
#include <drm/gpu_scheduler.h>

#include "loonggpu_drv.h"
#include "loonggpu_cpipe.h"
#include "loonggpu_fence.h"
#include "loonggpu_hw.h"
#include "loonggpu_mmu.h"
#include "loonggpu_reset.h"
#include "loonggpu_vm.h"

enum loonggpu_submission_state {
	LOONGGPU_SUBMISSION_ACTIVE,
	/* Claim against reset, but let the running dispatch callback finish. */
	LOONGGPU_SUBMISSION_PARKING,
	LOONGGPU_SUBMISSION_QUIESCED,
};

struct loonggpu_reset {
	struct loonggpu_device *adev;
	spinlock_t lock;
	/* Outer lock for runtime ring/MMU access, before any VM or BO lock. */
	struct rw_semaphore access_lock;
	wait_queue_head_t recovery_wait;
	enum loonggpu_reset_state state;
	enum loonggpu_submission_state submission;
	bool deferred_reset;
	/* Fault reported after the current recovery owner began rebuilding. */
	bool recovery_fault;
	struct work_struct work;
};

/* Successful rebuild must make every enabled submission path usable again.
 * GPIPE is mandatory; optional rings that were never enabled have no queue.
 * This checks command consumption, not native-engine DMA retirement. */
static struct loonggpu_ring *loonggpu_reset_failed_ring(struct loonggpu_device *adev)
{
	struct loonggpu_ring *rings[] = {
		&adev->gpipe, &adev->cpipe, &adev->bpipe, &adev->xdma,
	};
	unsigned int i;

	loonggpu_reset_assert_exclusive(adev);
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		if ((i == 0 || rings[i]->ready) &&
		    !loonggpu_ring_probe_alive(rings[i]))
			return rings[i];
	}
	return NULL;
}

#ifdef __KERNEL__
/* Dispatch is stopped and the reset writer excludes new ring producers.
 * Give frames already executing a bounded chance to publish their own WB
 * before replacing any outstanding parent with the reset error. VM last_use
 * retains the raw parent, even after the scheduler detaches the job. */
static void loonggpu_reset_wait_ring(struct loonggpu_ring *ring)
{
	if (!ring->ready)
		return;
	mutex_lock(&ring->emit_lock);
	loonggpu_fence_wait_empty(ring, LOONGGPU_RESET_DRAIN_MS);
	mutex_unlock(&ring->emit_lock);
}
#endif

/* Only probe commands have been published to the rebuilt rings. A failed
 * XDMA probe can be retried after one complete hardware restart, while the
 * original reset owner still excludes producers and retains all VM state. */
static int loonggpu_reset_rebuild(struct loonggpu_device *adev)
{
	struct loonggpu_reset *reset = adev->reset;
	unsigned long flags;
	unsigned int attempt;

	for (attempt = 0; attempt < 2; attempt++) {
		struct loonggpu_ring *failed;
		bool fault;
		int ret = loonggpu_hw_reset(adev);

		if (ret)
			return ret;
		failed = loonggpu_reset_failed_ring(adev);
		if (!failed)
			return 0;
		if (failed != &adev->xdma || attempt)
			return -ENODEV;
		spin_lock_irqsave(&reset->lock, flags);
		fault = reset->recovery_fault;
		spin_unlock_irqrestore(&reset->lock, flags);
		if (fault)
			return -EIO;
		dev_warn(adev->drm.dev, "restarting hardware after failed XDMA probe\n");
	}
	return -ENODEV;
}

/* Called only by the owner that claimed the reset state. */
int loonggpu_reset_recover(struct loonggpu_device *adev,
			   struct drm_sched_job *bad, int error)
{
	struct loonggpu_reset *reset = adev->reset;
#ifdef __KERNEL__
	struct loonggpu_ring *rings[] = {
		&adev->gpipe, &adev->cpipe, &adev->bpipe, &adev->xdma,
	};
	unsigned int i;
#endif
	unsigned long flags;
	int ret;

	/*
	 * Stop before taking the writer: a running scheduler callback may need
	 * the reader to finish. The claimed state refuses new readers; existing
	 * maintenance readers have bounded waits and must leave before reset.
	 */
#ifdef __KERNEL__
	loonggpu_sched_quiesce_all(adev, bad);
	down_write(&reset->access_lock);
	for (i = 0; i < ARRAY_SIZE(rings); i++)
		loonggpu_reset_wait_ring(rings[i]);
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		int ring_error = error;

		/* A directed TDR owns only its scheduler's timeout. Pending work
		 * interrupted on the other engines gets a cancellation. */
		if (bad && bad->sched != adev->sched_list[rings[i]->type])
			ring_error = -ECANCELED;
		loonggpu_fence_force_complete_source(rings[i], ring_error,
						     LOONGGPU_FENCE_ERROR_DEVICE_RESET);
	}
#else
	loonggpu_sched_stop_all(adev, bad);
	down_write(&reset->access_lock);
	loonggpu_fence_force_complete(&adev->gpipe, error);
	loonggpu_fence_force_complete(&adev->cpipe, error);
	loonggpu_fence_force_complete(&adev->bpipe, error);
	loonggpu_fence_force_complete(&adev->xdma, error);
#endif
	/* Run parent callbacks through CPU sync before core stop can detach
	 * them. A peer with confirmed writeback keeps its successful result. */
	loonggpu_sched_drain_cpu_sync(adev);
#ifdef __KERNEL__
	loonggpu_sched_stop_all(adev, bad);
#endif
	ret = loonggpu_reset_rebuild(adev);
	spin_lock_irqsave(&reset->lock, flags);
	if (!ret && reset->recovery_fault)
		ret = -EIO;
	spin_unlock_irqrestore(&reset->lock, flags);
	if (ret)
		loonggpu_mmu_fault_quiesce(adev);

	/*
	 * Start while holding the writer. Resumed run_job readers cannot see
	 * PREPARING and reject healthy queued work before we publish IDLE. Keep
	 * ownership through start: publishing IDLE earlier would let a new owner
	 * stop the scheduler before this start, undoing its stop. start may run
	 * fence callbacks, so it must not hold the reset spinlock.
	 */
	/* The ring and CPU completions above settle jobs with parents. Pass
	 * the causal error as a fallback for jobs still pending without one.
	 * Failed reconstruction separately wedges future dispatch. */
	loonggpu_sched_start_all(adev, error);
	if (loonggpu_reset_end(adev, ret == 0)) {
		/*
		 * Success is committed under the fault lock, after the last scheduler
		 * operation. A subsequent fault has a new owner, whose writer waits
		 * for this GPUVM cleanup. Readers cannot observe partial cleanup.
		 */
		loonggpu_vm_reset_completed(adev);
	} else if (!ret) {
		/* Fault during scheduler restart: never clear shared GPUVM state.
		 * Queued dispatch is still blocked by our writer and will see WEDGED.
		 * Already failed parents keep their original completion errors.
		 */
		ret = -EIO;
		loonggpu_mmu_fault_quiesce(adev);
	}
	up_write(&reset->access_lock);
	wake_up_all(&reset->recovery_wait);

	if (ret)
		dev_err(adev->drm.dev, "GPU reset failed: %d\n", ret);
	return ret;
}

static void loonggpu_reset_work(struct work_struct *work)
{
	struct loonggpu_reset *reset =
		container_of(work, struct loonggpu_reset, work);
	unsigned long flags;

	spin_lock_irqsave(&reset->lock, flags);
	reset->state = LOONGGPU_RESET_PREPARING;
	reset->recovery_fault = false;
	spin_unlock_irqrestore(&reset->lock, flags);
	loonggpu_reset_recover(reset->adev, NULL, -ENODEV);
}

static enum loonggpu_device_health
loonggpu_reset_health_locked(struct loonggpu_reset *reset)
{
	lockdep_assert_held(&reset->lock);
	if (reset->state == LOONGGPU_RESET_WEDGED)
		return LOONGGPU_DEVICE_WEDGED_TERMINAL;
	if (reset->state != LOONGGPU_RESET_IDLE)
		return LOONGGPU_DEVICE_RECOVERING;
	return LOONGGPU_DEVICE_OK;
}

enum loonggpu_device_health loonggpu_reset_health(struct loonggpu_device *adev)
{
	struct loonggpu_reset *reset = adev->reset;
	enum loonggpu_device_health health;
	unsigned long flags;

	if (!reset)
		return LOONGGPU_DEVICE_WEDGED_TERMINAL;
	spin_lock_irqsave(&reset->lock, flags);
	health = loonggpu_reset_health_locked(reset);
	spin_unlock_irqrestore(&reset->lock, flags);
	return health;
}

/* A failed fence may become visible well before the reset writer has
 * rebuilt the rings. Wait before capturing any VM state or reservations.
 * The final admission check still detects a new reset racing the capture. */
int loonggpu_reset_wait_recovery(struct loonggpu_device *adev, long timeout)
{
	enum loonggpu_device_health health = loonggpu_reset_health(adev);
	long ret;

	if (health == LOONGGPU_DEVICE_RECOVERING) {
		ret = wait_event_killable_timeout(adev->reset->recovery_wait,
			(health = loonggpu_reset_health(adev)) != LOONGGPU_DEVICE_RECOVERING,
			timeout);
		if (ret <= 0)
			return ret ? ret : -EAGAIN;
	}
	return health == LOONGGPU_DEVICE_OK ? 0 : -ENODEV;
}

static int loonggpu_reset_check_reader(struct loonggpu_reset *reset, bool admission)
{
	enum loonggpu_device_health health;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&reset->lock, flags);
	health = loonggpu_reset_health_locked(reset);
	if (health == LOONGGPU_DEVICE_WEDGED_TERMINAL)
		ret = -ENODEV;
	else if (health == LOONGGPU_DEVICE_RECOVERING)
		/* A reset can claim the device after the VM snapshot but before
		 * taking the writer. Unpublished EXEC and VM_BIND can recapture. */
		ret = admission ? -EAGAIN : -EBUSY;
	else if (reset->submission == LOONGGPU_SUBMISSION_QUIESCED ||
		 (admission && reset->submission == LOONGGPU_SUBMISSION_PARKING))
		ret = -EBUSY;
	spin_unlock_irqrestore(&reset->lock, flags);
	if (ret)
		up_read(&reset->access_lock);
	return ret;
}

int loonggpu_reset_read_lock(struct loonggpu_device *adev)
{
	struct loonggpu_reset *reset = adev->reset;
	int ret;

	if (!reset)
		return -ENODEV;
	ret = down_read_killable(&reset->access_lock);
	return ret ?: loonggpu_reset_check_reader(reset, false);
}

/* A caller holding reservations must release them before waiting for reset. */
static int loonggpu_reset_try_reader(struct loonggpu_device *adev, bool admission)
{
	struct loonggpu_reset *reset = adev->reset;

	if (!reset)
		return -ENODEV;
	if (!down_read_trylock(&reset->access_lock))
		return -EAGAIN;
	return loonggpu_reset_check_reader(reset, admission);
}

int loonggpu_reset_read_trylock(struct loonggpu_device *adev)
{
	return loonggpu_reset_try_reader(adev, false);
}

int loonggpu_reset_admission_trylock(struct loonggpu_device *adev)
{
	return loonggpu_reset_try_reader(adev, true);
}

void loonggpu_reset_read_unlock(struct loonggpu_device *adev)
{
	up_read(&adev->reset->access_lock);
}

void loonggpu_reset_assert_held(struct loonggpu_device *adev)
{
	lockdep_assert_held(&adev->reset->access_lock);
}

void loonggpu_reset_assert_exclusive(struct loonggpu_device *adev)
{
	lockdep_assert_held_write(&adev->reset->access_lock);
}

int loonggpu_reset_init(struct loonggpu_device *adev)
{
	struct loonggpu_reset *reset;

	/*
	 * drmm, not devm: loonggpu_reset_fini() runs from the drmm reset_fini action,
	 * i.e. from drm_dev_put, which is a devres callback that runs AFTER the
	 * devm objects are freed on a failed probe (kms-audit-2 P0-1).
	 */
	reset = drmm_kzalloc(&adev->drm, sizeof(*reset), GFP_KERNEL);
	if (!reset)
		return -ENOMEM;

	reset->adev = adev;
	spin_lock_init(&reset->lock);
	init_rwsem(&reset->access_lock);
	init_waitqueue_head(&reset->recovery_wait);
	reset->state = LOONGGPU_RESET_IDLE;
	INIT_WORK(&reset->work, loonggpu_reset_work);

	adev->reset = reset;

	return 0;
}

void loonggpu_reset_fini(struct loonggpu_device *adev)
{
	/*
	 * IRQ/fault and scheduler producers are shut down later. Cancellation
	 * alone would let one of them requeue recovery after this drain, while
	 * the remaining teardown actions release its rings and scheduler.
	 * Synchronous timeout recovery is separately drained by sched_fini.
	 */
	if (adev->reset)
		disable_work_sync(&adev->reset->work);
}

bool loonggpu_reset_begin(struct loonggpu_device *adev)
{
	struct loonggpu_reset *reset = adev->reset;
	unsigned long flags;
	bool claimed = false;

	if (!reset)
		return false;

	spin_lock_irqsave(&reset->lock, flags);
	if (reset->state == LOONGGPU_RESET_IDLE &&
	    reset->submission == LOONGGPU_SUBMISSION_ACTIVE) {
		reset->state = LOONGGPU_RESET_PREPARING;
		reset->recovery_fault = false;
		claimed = true;
	}
	spin_unlock_irqrestore(&reset->lock, flags);

	return claimed;
}

bool loonggpu_reset_end(struct loonggpu_device *adev, bool recovered)
{
	struct loonggpu_reset *reset = adev->reset;
	unsigned long flags;

	if (!reset)
		return false;

	spin_lock_irqsave(&reset->lock, flags);
	/*
	 * A failed recovery must not return to IDLE.  run_job() only refuses
	 * submissions while a reset is in progress, so IDLE on a dead device
	 * means every submission times out and starts another reset, forever.
	 * WEDGED keeps refusing them - the same state the asynchronous reset
	 * path already leaves behind - and loonggpu_reset_in_progress() reports
	 * it, so the refusal reaches the caller instead of a timeout.
	 */
	recovered = recovered && !reset->recovery_fault;
	reset->state = recovered ? LOONGGPU_RESET_IDLE : LOONGGPU_RESET_WEDGED;
	spin_unlock_irqrestore(&reset->lock, flags);
	return recovered;
}

static void loonggpu_reset_request(struct loonggpu_device *adev, bool fault)
{
	struct loonggpu_reset *reset = adev->reset;
	unsigned long flags;

	if (!reset)
		return;

	spin_lock_irqsave(&reset->lock, flags);
	if (reset->submission != LOONGGPU_SUBMISSION_ACTIVE) {
		/* Do not lose a hardware fault while PM owns the device. */
		reset->deferred_reset = true;
	} else if (reset->state == LOONGGPU_RESET_IDLE) {
		reset->state = LOONGGPU_RESET_SCHEDULED;
		queue_work(system_unbound_wq, &reset->work);
	} else if (fault && reset->state == LOONGGPU_RESET_PREPARING) {
		/* A fault after ownership was claimed invalidates this recovery.
		 * SCHEDULED notifications coalesce before rebuilding; WEDGED stays
		 * failed. Never queue a concurrent stop/start pair for this owner.
		 */
		reset->recovery_fault = true;
	}
	spin_unlock_irqrestore(&reset->lock, flags);
}

void loonggpu_reset_schedule(struct loonggpu_device *adev)
{
	loonggpu_reset_request(adev, true);
}

void loonggpu_reset_request_mq_recovery(struct loonggpu_device *adev)
{
	/* The reset owner drains MQ dispatch work and takes exclusive access
	 * against HIQ controls before rebuilding the hardware.
	 */
	loonggpu_reset_request(adev, false);
}

bool loonggpu_reset_in_progress(struct loonggpu_device *adev)
{
	unsigned long flags;
	bool busy;

	struct loonggpu_reset *reset = adev->reset;

	if (!reset)
		return false;

	spin_lock_irqsave(&reset->lock, flags);
	busy = reset->state != LOONGGPU_RESET_IDLE;
	spin_unlock_irqrestore(&reset->lock, flags);

	return busy;
}

/* The access writer prevents restarted dispatch from observing partial state. */
static int loonggpu_submission_restart_locked(struct loonggpu_device *adev,
					      bool resume)
{
	struct loonggpu_reset *reset = adev->reset;
	unsigned long flags;

	lockdep_assert_held_write(&reset->access_lock);
	spin_lock_irqsave(&reset->lock, flags);
	/* A rebuilt resume can commit only if no fault arrived before this
	 * handoff. Keep QUIESCED on failure so the caller can stop and wedge.
	 * Suspend rollback instead defers the fault to the existing worker. */
	if (resume && reset->deferred_reset) {
		spin_unlock_irqrestore(&reset->lock, flags);
		return -EIO;
	}
	reset->submission = LOONGGPU_SUBMISSION_ACTIVE;
	if (reset->deferred_reset) {
		reset->deferred_reset = false;
		reset->state = LOONGGPU_RESET_SCHEDULED;
		/* Recovery owns restarting the scheduler after a deferred fault. */
		queue_work(system_unbound_wq, &reset->work);
	} else {
		/*
		 * Only queues work; does not sleep. Serialize with reset_begin and
		 * reset_schedule so their stop cannot be undone by this start.
		 */
		loonggpu_mmu_fault_resume(adev);
		loonggpu_sched_unpark_all(adev);
	}
	spin_unlock_irqrestore(&reset->lock, flags);
	return 0;
}

/*
 * Hardware teardown can fail after disabling rings or the controller. Do not
 * restart dispatch against that partial state. Wake the scheduler only to
 * reject queued work through the WEDGED access gate; no parent is forced done.
 */
static void loonggpu_pm_wedge_locked(struct loonggpu_device *adev)
{
	struct loonggpu_reset *reset = adev->reset;
	unsigned long flags;

	lockdep_assert_held_write(&reset->access_lock);
	loonggpu_mmu_fault_quiesce(adev);
	spin_lock_irqsave(&reset->lock, flags);
	reset->state = LOONGGPU_RESET_WEDGED;
	reset->submission = LOONGGPU_SUBMISSION_ACTIVE;
	reset->deferred_reset = false;
	loonggpu_sched_unpark_all(adev);
	spin_unlock_irqrestore(&reset->lock, flags);
}

int loonggpu_gpu_suspend(struct loonggpu_device *adev)
{
	struct loonggpu_ring *rings[] = {
		&adev->gpipe, &adev->cpipe, &adev->bpipe, &adev->xdma,
	};
	struct loonggpu_reset *reset = adev->reset;
	unsigned long flags;
	int ret = 0;

	if (!reset)
		return -ENODEV;
	spin_lock_irqsave(&reset->lock, flags);
	if (reset->state == LOONGGPU_RESET_WEDGED)
		ret = -ENODEV;
	else if (reset->state != LOONGGPU_RESET_IDLE ||
		 reset->submission != LOONGGPU_SUBMISSION_ACTIVE)
		ret = -EBUSY;
	else
		reset->submission = LOONGGPU_SUBMISSION_PARKING;
	spin_unlock_irqrestore(&reset->lock, flags);
	if (ret)
		return ret;

	/*
	 * Normal sleep must keep parent callbacks and queued jobs intact.
	 * PARKING still admits a running run_job's reader; acquiring the writer
	 * before stopping this work would deadlock against that reader.
	 */
	loonggpu_sched_park_all(adev);
	down_write(&reset->access_lock);
	spin_lock_irqsave(&reset->lock, flags);
	reset->submission = LOONGGPU_SUBMISSION_QUIESCED;
	if (reset->deferred_reset)
		ret = -EIO;
	spin_unlock_irqrestore(&reset->lock, flags);
	if (ret)
		goto restart;

	for (unsigned int i = 0; i < ARRAY_SIZE(rings); i++) {
		mutex_lock(&rings[i]->emit_lock);
		ret = loonggpu_fence_wait_empty(rings[i], 1000);
		mutex_unlock(&rings[i]->emit_lock);
		if (ret)
			goto restart;
	}
	/* All hardware callbacks have queued their CPU work before this flush. */
	loonggpu_sched_drain_cpu_sync(adev);
	/* Retry work is not scheduler work and must be drained separately. */
	loonggpu_mmu_fault_quiesce(adev);
	spin_lock_irqsave(&reset->lock, flags);
	if (reset->deferred_reset)
		ret = -EIO;
	spin_unlock_irqrestore(&reset->lock, flags);
	if (ret)
		goto restart;

	/*
	 * Retain BOs, page tables and queued jobs across sleep. A successful CP
	 * drain does not by itself establish native engine/cache retirement;
	 * the hardware stop contract still needs validation for those engines.
	 */
	ret = loonggpu_cpipe_suspend(adev);
	if (ret)
		goto restart;
	ret = adev->hw_up ? loonggpu_hw_fini(adev) : -ENODEV;
	spin_lock_irqsave(&reset->lock, flags);
	if (!ret && reset->deferred_reset)
		ret = -EIO;
	spin_unlock_irqrestore(&reset->lock, flags);
	if (ret)
		loonggpu_pm_wedge_locked(adev);
	up_write(&reset->access_lock);
	return ret;

restart:
	/* No forced fence completion: a timeout leaves recovery to the TDR. */
	loonggpu_submission_restart_locked(adev, false);
	up_write(&reset->access_lock);
	return ret;
}

int loonggpu_gpu_resume(struct loonggpu_device *adev)
{
	struct loonggpu_reset *reset = adev->reset;
	unsigned long flags;
	int ret = 0, stop;

	if (!reset)
		return -ENODEV;
	/* PM serializes suspend/resume; no rwsem ownership crosses callbacks. */
	down_write(&reset->access_lock);
	spin_lock_irqsave(&reset->lock, flags);
	if (reset->state == LOONGGPU_RESET_WEDGED)
		ret = -ENODEV;
	else if (reset->state != LOONGGPU_RESET_IDLE)
		ret = -EBUSY;
	spin_unlock_irqrestore(&reset->lock, flags);
	if (ret || reset->submission != LOONGGPU_SUBMISSION_QUIESCED)
		goto out;

	/* PCI core restores the function before this callback reaches MMIO. */
	ret = loonggpu_hw_init(adev);
	if (ret)
		goto failed;
	if (loonggpu_reset_failed_ring(adev)) {
		ret = -ENODEV;
		goto failed;
	}

	/* Commit the fault check and dispatch restart together before clearing
	 * GPUVM state. A fault after this handoff belongs to a new reset owner,
	 * whose access writer waits for this cleanup. Resumed dispatch readers
	 * also remain blocked until the complete GPUVM state is published. */
	ret = loonggpu_submission_restart_locked(adev, true);
	if (ret)
		goto failed;
	/* GPUVM owns installation validity; engines have no private PT cache. */
	loonggpu_vm_reset_completed(adev);
	goto out;

failed:
	/* init unwinds its own failures; liveness failure needs teardown here. */
	stop = loonggpu_hw_fini(adev);
	if (stop)
		dev_err(adev->drm.dev, "GPU stop after failed resume: %d\n", stop);
	loonggpu_pm_wedge_locked(adev);
out:
	up_write(&reset->access_lock);
	return ret;
}
