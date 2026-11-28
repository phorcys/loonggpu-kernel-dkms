// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#define GFP_KERNEL 0
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
static unsigned int errors_logged;
#define dev_err(...) ((void)errors_logged++)
#define __maybe_unused __attribute__((unused))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define spinlock_t pthread_mutex_t
#define spin_lock_init(p) assert(!pthread_mutex_init(p, NULL))
static void fault_before_pm_commit(void *lock);
#define spin_lock_irqsave(p, f) do { fault_before_pm_commit(p); (f) = 0; assert(!pthread_mutex_lock(p)); } while (0)
#define spin_unlock_irqrestore(p, f) do { (void)(f); assert(!pthread_mutex_unlock(p)); } while (0)
struct rw_semaphore { pthread_rwlock_t native; };
struct mutex { pthread_mutex_t native; };
struct work_struct {
	void (*func)(struct work_struct *work);
	bool disabled, running;
};
static pthread_mutex_t work_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_changed = PTHREAD_COND_INITIALIZER;
static sem_t recovery_entered, release_recovery, disabling;
static bool pause_recovery;
/* Deterministic arrival sites, including both sides of the final handoff. */
enum fault_site {
	FAULT_NONE, FAULT_STOP, FAULT_CPU, FAULT_REBUILD,
	FAULT_GPIPE, FAULT_CPIPE, FAULT_BPIPE, FAULT_XDMA,
	FAULT_START, FAULT_START_TAIL, FAULT_COMMITTED,
};
static enum fault_site inject_fault;
static unsigned int injected_faults, initial_queued;
static void *run_async_recovery(void *arg);
static void inject_at(enum fault_site site);
struct mutex;
static void fault_at_update_lock(struct mutex *m);
static atomic_bool fini_returned;
#define INIT_WORK(p, fn) ((p)->func = (fn))
static atomic_int readers, hardware_calls, dispatch_done;
static _Thread_local int owned_read, owned_write;
static sem_t writer_waiting, dispatch_attempt;
static bool notify_writer;
static int fail_read;
static void init_rwsem(struct rw_semaphore *s)
{
	assert(!pthread_rwlock_init(&s->native, NULL));
}
static int down_read_killable(struct rw_semaphore *s)
{
	if (fail_read)
		return fail_read;
	assert(!pthread_rwlock_rdlock(&s->native));
	owned_read++;
	atomic_fetch_add(&readers, 1);
	return 0;
}
static void up_read(struct rw_semaphore *s)
{
	assert(owned_read == 1);
	owned_read--;
	atomic_fetch_sub(&readers, 1);
	assert(!pthread_rwlock_unlock(&s->native));
}
static void down_write(struct rw_semaphore *s)
{
	assert(!owned_read && !owned_write);
	if (notify_writer)
		assert(!sem_post(&writer_waiting));
	assert(!pthread_rwlock_wrlock(&s->native));
	assert(!atomic_load(&readers));
	owned_write++;
}
static void up_write(struct rw_semaphore *s)
{
	assert(owned_write == 1);
	owned_write--;
	assert(!pthread_rwlock_unlock(&s->native));
}
#define lockdep_assert_held_read(p) do { (void)(p); assert(owned_read == 1); } while (0)
#define lockdep_assert_held_write(p) do { (void)(p); assert(owned_write == 1); } while (0)
static void mutex_lock(struct mutex *m)
{
	fault_at_update_lock(m);
	assert(!pthread_mutex_lock(&m->native));
}
static void mutex_unlock(struct mutex *m) { assert(!pthread_mutex_unlock(&m->native)); }
struct dma_fence { int refs, status; };
static void dma_fence_put(struct dma_fence *f)
{
	if (f)
		assert(f->refs-- > 0);
}
struct drm_device { void *dev; };
struct drm_gpu_scheduler { int unused; };
struct drm_sched_job { int unused; };
struct loonggpu_ring { unsigned int id; bool ready; struct mutex emit_lock; };
struct loonggpu_gart {
	bool update_pending;
	struct mutex update_lock;
	struct dma_fence *update_fence;
	unsigned long flushed_gen, programmed_gen;
};
struct loonggpu_device {
	int mq_unfinished_jobs;
	bool hw_up;
	struct drm_device drm;
	struct drm_gpu_scheduler sched;
	struct loonggpu_reset *reset;
	struct loonggpu_gart gart;
	struct loonggpu_ring gpipe, cpipe, bpipe, xdma;
};
static int system_unbound_wq;
static unsigned int queued, cancelled, stopped, started, forced, probes;
static unsigned int cpu_drained, parked, unparked, drained;
static bool retry_open;
static unsigned int hw_stops, hw_starts, live_rings;
static int stop_error, init_error, dead_ring;
static bool fault_stop, fault_init, fault_probe;
static bool pm_test, pm_dispatch_live, fault_parking, fault_cpu;
static bool pm_precommit_fault, pm_postcommit_fault;
static int fail_drain, fault_drain, display_suspend_error, display_resume_error;
static unsigned int display_suspended, display_resumed;
static int reset_error, probe_ok, expected_error, expected_dispatch, recovery_result;
static struct loonggpu_device *active;
static struct drm_sched_job *expected_bad;
static pthread_t dispatch_thread;
static void *drmm_kzalloc(struct drm_device *d, size_t size, int flags)
{
	return calloc(1, size);
}
static void queue_work(int wq, struct work_struct *w)
{
	assert(!pthread_mutex_lock(&work_lock));
	if (!w->disabled)
		queued++;
	assert(!pthread_mutex_unlock(&work_lock));
}

static void drain_work(struct work_struct *w, bool disable)
{
	assert(!pthread_mutex_lock(&work_lock));
	if (disable)
		w->disabled = true;
	if (pause_recovery)
		assert(!sem_post(&disabling));
	while (w->running)
		assert(!pthread_cond_wait(&work_changed, &work_lock));
	cancelled++;
	assert(!pthread_mutex_unlock(&work_lock));
}

static void __maybe_unused disable_work_sync(struct work_struct *w)
{
	drain_work(w, true);
}
/* Keep the old API available for the compiled cancellation-only negative. */
static void __maybe_unused cancel_work_sync(struct work_struct *w)
{
	drain_work(w, false);
}
static void drm_sched_stop(struct drm_gpu_scheduler *sched, struct drm_sched_job *bad);
static void drm_sched_start(struct drm_gpu_scheduler *sched, int error);
static void loonggpu_fence_force_complete(struct loonggpu_ring *ring, int error);
static void loonggpu_sched_drain_cpu_sync(struct loonggpu_device *adev);
static void loonggpu_mmu_fault_quiesce(struct loonggpu_device *adev)
{
	assert(owned_write);
	retry_open = false;
}
static void loonggpu_mmu_fault_resume(struct loonggpu_device *adev)
{
	assert(owned_write);
	retry_open = true;
}
static int loonggpu_hw_reset(struct loonggpu_device *adev);
static int loonggpu_hw_fini(struct loonggpu_device *adev);
static int loonggpu_hw_init(struct loonggpu_device *adev);
static bool loonggpu_ring_probe_alive(struct loonggpu_ring *ring);
static void loonggpu_vm_reset_completed(struct loonggpu_device *adev);
static void drm_sched_wqueue_stop(struct drm_gpu_scheduler *sched);
static void drm_sched_wqueue_start(struct drm_gpu_scheduler *sched);
static int loonggpu_fence_wait_empty(struct loonggpu_ring *ring, unsigned int timeout);
#include "production.h"
/* Scheduler fanout is tested from its actual implementation separately; this
 * coordinator fixture models the stop/start service boundary. */
static void loonggpu_sched_stop_all(struct loonggpu_device *a, struct drm_sched_job *bad)
{ drm_sched_stop(&a->sched, bad); }
static void loonggpu_sched_start_all(struct loonggpu_device *a, int error)
{ drm_sched_start(&a->sched, error); }
static void loonggpu_sched_park_all(struct loonggpu_device *a)
{ drm_sched_wqueue_stop(&a->sched); }
static void loonggpu_sched_unpark_all(struct loonggpu_device *a)
{ drm_sched_wqueue_start(&a->sched); }
#include "production.inc"

struct device { struct loonggpu_device *adev; };
struct dev_pm_ops {
	int (*prepare)(struct device *dev);
	int (*suspend)(struct device *dev);
	int (*resume)(struct device *dev);
};
#define SYSTEM_SLEEP_PM_OPS(s, r) .suspend = (s), .resume = (r)
#define PM_SUSPEND_MEM 3
#define dev_info(...) ((void)0)
static int pm_suspend_target_state;
#define atomic_read(p) (*(p))
static void *dev_get_drvdata(struct device *dev) { return dev->adev; }
static int loonggpu_display_suspend(struct loonggpu_device *adev)
{
	assert(!owned_write && !owned_read && !parked && !unparked);
	assert(adev->reset->submission == LOONGGPU_SUBMISSION_ACTIVE);
	/* A previous atomic commit can still need a queued GPU job here. */
	if (adev->reset->state == LOONGGPU_RESET_IDLE) {
		assert(!loonggpu_reset_read_lock(adev));
		loonggpu_reset_read_unlock(adev);
	}
	display_suspended++;
	return display_suspend_error;
}
static int loonggpu_display_resume(struct loonggpu_device *adev)
{
	assert(!owned_write && !owned_read);
	assert(adev->reset->submission == LOONGGPU_SUBMISSION_ACTIVE);
	assert(!parked || unparked == 1 || queued == 1);
	display_resumed++;
	return display_resume_error;
}
#include "pm.inc"

static void fault_before_pm_commit(void *lock)
{
	if (!pm_precommit_fault || !active || lock != &active->reset->lock ||
	    !hw_starts || live_rings != 15)
		return;
	pm_precommit_fault = false;
	assert(active->reset->submission == LOONGGPU_SUBMISSION_QUIESCED);
	injected_faults++;
	loonggpu_reset_schedule(active);
	loonggpu_reset_schedule(active);
	assert(!queued);
}

static void inject_at(enum fault_site site)
{
	if (inject_fault != site)
		return;
	injected_faults++;
	loonggpu_reset_schedule(active);
	loonggpu_reset_schedule(active);
	/* Before handoff, the existing owner must absorb both notifications. */
	assert(queued == initial_queued + (site == FAULT_COMMITTED ? 1u : 0u));
}
static void fault_at_update_lock(struct mutex *m)
{
	if (active && m == &active->gart.update_lock && pm_postcommit_fault) {
		/* Cleanup must follow the atomic success/dispatch handoff. A fault
		 * here now owns a new reset, never a deferred old resume fault. */
		pm_postcommit_fault = false;
		assert(active->reset->submission == LOONGGPU_SUBMISSION_ACTIVE);
		assert(unparked == 1 && active->reset->state == LOONGGPU_RESET_IDLE);
		injected_faults++;
		loonggpu_reset_schedule(active);
		loonggpu_reset_schedule(active);
		assert(queued == 1 && !active->reset->deferred_reset);
	}

	if (active && m == &active->gart.update_lock &&
	    inject_fault == FAULT_COMMITTED) {
		assert(started == 1);
		assert(active->reset->state == LOONGGPU_RESET_IDLE);
		inject_at(FAULT_COMMITTED);
	}
}

static void drm_sched_stop(struct drm_gpu_scheduler *sched, struct drm_sched_job *bad)
{
	assert(bad == expected_bad && !owned_write && !owned_read);
	/* stop must not hold the writer needed by a running run_job. */
	int ret = pthread_rwlock_tryrdlock(&active->reset->access_lock.native);

	assert(!ret);
	assert(!pthread_rwlock_unlock(&active->reset->access_lock.native));
	stopped++;
	inject_at(FAULT_STOP);
}
static void *resumed_dispatch(void *unused)
{
	assert(!sem_post(&dispatch_attempt));
	int ret = loonggpu_reset_read_lock(active);

	assert(ret == expected_dispatch);
	if (!ret) {
		loonggpu_reset_assert_held(active);
		loonggpu_reset_read_unlock(active);
	}
	atomic_store(&dispatch_done, 1);
	return NULL;
}
static void drm_sched_start(struct drm_gpu_scheduler *sched, int error)
{
	/* Restart status belongs to interrupted jobs, not hardware health. */
	assert(owned_write && !atomic_load(&readers));
	assert(cpu_drained == 1);
	/* A fault inside start is decided at final handoff. Already completed
	 * parents keep their original error; blocked queued dispatch must fail. */
	bool late = inject_fault >= FAULT_START;
	assert(retry_open == !(expected_dispatch && !late));
	assert(error == expected_error);
	assert(!pthread_mutex_trylock(&active->reset->lock));
	assert(!pthread_mutex_unlock(&active->reset->lock));
	inject_at(FAULT_START);
	assert(active->reset->state == LOONGGPU_RESET_PREPARING);
	started++;
	assert(!pthread_create(&dispatch_thread, NULL, resumed_dispatch, NULL));
	assert(!sem_wait(&dispatch_attempt));
	assert(!atomic_load(&dispatch_done));
	inject_at(FAULT_START_TAIL);
}
static void loonggpu_fence_force_complete(struct loonggpu_ring *ring, int error)
{
	assert(owned_write && !atomic_load(&readers) && stopped == 1);
	assert(error == expected_error);
	forced |= 1u << ring->id;
}
static void loonggpu_sched_drain_cpu_sync(struct loonggpu_device *adev)
{
	assert(owned_write && !started);
	if (pm_test && !stopped) {
		assert(parked == 1 && !forced && drained == 15);
		if (fault_cpu)
			loonggpu_reset_schedule(adev);
	} else {
		assert(stopped == 1 && forced == 15);
	}
	cpu_drained++;
	inject_at(FAULT_CPU);
}
static int loonggpu_hw_reset(struct loonggpu_device *adev)
{
	assert(owned_write && !atomic_load(&readers) && forced == 15);
	assert(cpu_drained == 1);
	atomic_fetch_add(&hardware_calls, 1);
	if (pause_recovery) {
		assert(!sem_post(&recovery_entered));
		assert(!sem_wait(&release_recovery));
	}
	inject_at(FAULT_REBUILD);
	retry_open = !reset_error; /* Successful hw_init reopens admission. */
	return reset_error;
}
static bool loonggpu_ring_probe_alive(struct loonggpu_ring *ring)
{
	assert(owned_write);
	if (pm_test && !stopped) {
		assert(hw_starts == 1 && active->hw_up && !unparked);
		assert(ring->ready);
		live_rings |= 1u << ring->id;
		if (fault_probe)
			loonggpu_reset_schedule(active);
		probes++;
		return (int)ring->id != dead_ring;
	}
	live_rings |= 1u << ring->id;
	probes++;
	inject_at(FAULT_GPIPE + ring->id);
	return ring->ready && probe_ok && (int)ring->id != dead_ring;
}

static int loonggpu_hw_fini(struct loonggpu_device *adev)
{
	assert(pm_test && owned_write && !atomic_load(&readers));
	assert(adev->reset->submission == LOONGGPU_SUBMISSION_QUIESCED);
	assert(parked == 1 && drained == 15 && cpu_drained == 1 && !unparked);
	if (!adev->hw_up)
		return 0;
	hw_stops++;
	adev->hw_up = false;
	retry_open = false;
	if (fault_stop)
		loonggpu_reset_schedule(adev);
	return stop_error;
}

static int loonggpu_hw_init(struct loonggpu_device *adev)
{
	assert(pm_test && owned_write && !atomic_load(&readers));
	assert(adev->reset->submission == LOONGGPU_SUBMISSION_QUIESCED);
	assert(hw_stops == 1 && !adev->hw_up && !unparked && !retry_open);
	hw_starts++;
	if (fault_init)
		loonggpu_reset_schedule(adev);
	if (init_error)
		return init_error;
	adev->hw_up = true;
	retry_open = true;
	return 0;
}
static void *recover(void *unused)
{
	recovery_result = loonggpu_reset_recover(active, expected_bad, expected_error);
	return NULL;
}
static void drm_sched_wqueue_stop(struct drm_gpu_scheduler *sched)
{
	assert(pm_test && !owned_write && !owned_read && display_suspended == 1);
	assert(active->reset->submission == LOONGGPU_SUBMISSION_PARKING);
	/* Model the in-progress dispatch that cancel_work_sync must let return. */
	assert(!loonggpu_reset_read_lock(active));
	loonggpu_reset_read_unlock(active);
	assert(!loonggpu_reset_begin(active));
	if (fault_parking) {
		loonggpu_reset_schedule(active);
		loonggpu_reset_schedule(active);
		assert(!queued);
	}
	parked++;
}
static void drm_sched_wqueue_start(struct drm_gpu_scheduler *sched)
{
	assert(pm_test && owned_write && !atomic_load(&readers));
	/* Reset must not be able to claim between publishing ACTIVE and start. */
	assert(pthread_mutex_trylock(&active->reset->lock) == EBUSY);
	assert(active->reset->submission == LOONGGPU_SUBMISSION_ACTIVE);
	assert(active->reset->state == (expected_dispatch == -ENODEV ?
		LOONGGPU_RESET_WEDGED : LOONGGPU_RESET_IDLE));
	assert(!forced && parked == 1 && !display_resumed);
	assert(retry_open == (expected_dispatch != -ENODEV));
	if (hw_starts && !expected_dispatch)
		assert(active->hw_up && live_rings & 1);
	unparked++;
	pm_dispatch_live = true;
	assert(!pthread_create(&dispatch_thread, NULL, resumed_dispatch, NULL));
	assert(!sem_wait(&dispatch_attempt));
	assert(!atomic_load(&dispatch_done));
}
static int loonggpu_fence_wait_empty(struct loonggpu_ring *ring, unsigned int timeout)
{
	assert(owned_write && !atomic_load(&readers) && parked == 1 && !forced);
	assert(timeout == 1000);
	assert(pthread_mutex_trylock(&ring->emit_lock.native) == EBUSY);
	assert(active->reset->submission == LOONGGPU_SUBMISSION_QUIESCED);
	drained |= 1u << ring->id;
	if ((int)ring->id == fault_drain)
		loonggpu_reset_schedule(active);
	return (int)ring->id == fail_drain ? -ETIMEDOUT : 0;
}
static void setup(struct loonggpu_device *adev, struct dma_fence *old)
{
	*adev = (struct loonggpu_device){
		.hw_up = true, .gpipe.ready = true, .cpipe.id = 1, .bpipe.id = 2, .xdma.id = 3,
	};
	assert(!loonggpu_reset_init(adev));
	assert(!pthread_mutex_init(&adev->gpipe.emit_lock.native, NULL));
	assert(!pthread_mutex_init(&adev->cpipe.emit_lock.native, NULL));
	assert(!pthread_mutex_init(&adev->bpipe.emit_lock.native, NULL));
	assert(!pthread_mutex_init(&adev->xdma.emit_lock.native, NULL));
	assert(!pthread_mutex_init(&adev->gart.update_lock.native, NULL));
	*old = (struct dma_fence){.refs = 2, .status = -ETIMEDOUT};
	adev->gart.update_fence = old;
	adev->gart.update_pending = true;
	adev->gart.flushed_gen = 7;
	adev->gart.programmed_gen = 3;
	active = adev;
	stopped = started = forced = probes = queued = cancelled = 0;
	cpu_drained = parked = unparked = drained = 0;
	retry_open = true;
	hw_stops = 0;
	hw_starts = 0;
	live_rings = 0;
	stop_error = 0;
	init_error = 0;
	dead_ring = -1;
	fault_stop = false;
	fault_init = false;
	fault_probe = false;
	display_suspended = display_resumed = errors_logged = 0;
	pm_test = pm_dispatch_live = fault_parking = fault_cpu = false;
	pm_precommit_fault = pm_postcommit_fault = false;
	fail_drain = fault_drain = -1;
	display_suspend_error = display_resume_error = 0;
	inject_fault = FAULT_NONE;
	injected_faults = initial_queued = 0;
	reset_error = 0;
	probe_ok = 1;
	expected_error = -ETIMEDOUT;
	expected_dispatch = 0;
	expected_bad = NULL;
	notify_writer = false;
	atomic_store(&hardware_calls, 0);
	atomic_store(&dispatch_done, 0);
}
static void cleanup(struct loonggpu_device *adev)
{
	loonggpu_reset_fini(adev);
	assert(cancelled == 1);
	assert(!owned_read && !owned_write && !atomic_load(&readers));
	assert(!pthread_mutex_destroy(&adev->gart.update_lock.native));
	assert(!pthread_mutex_destroy(&adev->gpipe.emit_lock.native));
	assert(!pthread_mutex_destroy(&adev->cpipe.emit_lock.native));
	assert(!pthread_mutex_destroy(&adev->bpipe.emit_lock.native));
	assert(!pthread_mutex_destroy(&adev->xdma.emit_lock.native));
	assert(!pthread_rwlock_destroy(&adev->reset->access_lock.native));
	assert(!pthread_mutex_destroy(&adev->reset->lock));
	free(adev->reset);
	adev->reset = NULL;
}
static void join_pm_dispatch(void)
{
	assert(pm_dispatch_live && unparked == 1);
	assert(!pthread_join(dispatch_thread, NULL));
	assert(atomic_load(&dispatch_done));
	pm_dispatch_live = false;
}
static int suspend_result;
static void *suspend_thread(void *arg)
{
	suspend_result = loonggpu_pm_ops.suspend(arg);
	return NULL;
}
static void finish_deferred_reset(struct loonggpu_device *adev)
{
	assert(queued == 1 && !unparked && !forced && !stopped);
	assert(adev->reset->state == LOONGGPU_RESET_SCHEDULED);
	assert(!adev->reset->deferred_reset);
	assert(loonggpu_reset_read_lock(adev) == -EBUSY);
	/* Reuse the reset assertions after checking the PM phase above. */
	cpu_drained = 0;
	expected_error = -ENODEV;
	adev->reset->work.func(&adev->reset->work);
	assert(!pthread_join(dispatch_thread, NULL));
	assert(started == 1 && stopped == 1 && forced == 15);
	assert(!loonggpu_reset_in_progress(adev));
}
static void recovery_fault_tests(void)
{
	struct loonggpu_device adev;
	struct dma_fence old;

	for (unsigned int async = 0; async < 2; async++) {
		for (enum fault_site site = FAULT_STOP; site <= FAULT_START_TAIL; site++) {
			setup(&adev, &old);
			adev.cpipe.ready = adev.bpipe.ready = adev.xdma.ready = true;
			inject_fault = site;
			expected_dispatch = -ENODEV;
			if (async) {
				expected_error = -ENODEV;
				loonggpu_reset_schedule(&adev);
				initial_queued = 1;
				adev.reset->work.func(&adev.reset->work);
			} else {
				assert(loonggpu_reset_begin(&adev));
				assert(loonggpu_reset_recover(&adev, NULL, expected_error) == -EIO);
			}
			assert(!pthread_join(dispatch_thread, NULL));
			assert(injected_faults == 1 && queued == async);
			assert(started == 1 && stopped == 1 && !retry_open);
			assert(adev.reset->state == LOONGGPU_RESET_WEDGED);
			assert(adev.gart.update_fence == &old && old.refs == 2);
			assert(adev.gart.flushed_gen == 7 && adev.gart.programmed_gen == 3);
			assert(old.status == -ETIMEDOUT && errors_logged == 1);
			assert(!loonggpu_reset_begin(&adev));
			cleanup(&adev);
		}
	}
	puts("PASS: sync/async faults from stop through scheduler restart wedge before shared GPUVM completion; repeated notifications stay with one owner");

	setup(&adev, &old);
	inject_fault = FAULT_COMMITTED;
	expected_dispatch = -EBUSY;
	assert(loonggpu_reset_begin(&adev));
	assert(!loonggpu_reset_recover(&adev, NULL, expected_error));
	assert(!pthread_join(dispatch_thread, NULL));
	assert(injected_faults == 1 && queued == 1 && retry_open);
	assert(adev.reset->state == LOONGGPU_RESET_SCHEDULED);
	assert(!adev.gart.update_fence && old.refs == 1);
	assert(!adev.gart.update_pending && !adev.gart.flushed_gen && !adev.gart.programmed_gen);
	/* A post-commit fault belongs to a new owner, never overwritten by the
	 * previous recovery's GPUVM cleanup or writer release. */
	inject_fault = FAULT_NONE;
	expected_dispatch = 0;
	cpu_drained = stopped = started = forced = 0;
	atomic_store(&dispatch_done, 0);
	expected_error = -ENODEV;
	adev.reset->work.func(&adev.reset->work);
	assert(!pthread_join(dispatch_thread, NULL));
	assert(adev.reset->state == LOONGGPU_RESET_IDLE && queued == 1);
	assert(started == 1 && stopped == 1 && old.refs == 1);
	cleanup(&adev);
	puts("PASS: post-handoff fault queues a fresh recovery after scheduler restart; prior cleanup cannot erase the new owner");

	setup(&adev, &old);
	inject_fault = FAULT_REBUILD;
	reset_error = -ENOMEM;
	expected_dispatch = -ENODEV;
	assert(loonggpu_reset_begin(&adev));
	assert(loonggpu_reset_recover(&adev, NULL, expected_error) == -ENOMEM);
	assert(!pthread_join(dispatch_thread, NULL));
	assert(adev.gart.update_fence == &old && old.refs == 2 && !retry_open);
	cleanup(&adev);
	puts("PASS: concurrent fault does not replace the original hardware rebuild error");

	setup(&adev, &old);
	pthread_t worker;
	pause_recovery = true;
	expected_error = expected_dispatch = -ENODEV;
	loonggpu_reset_schedule(&adev);
	assert(!pthread_create(&worker, NULL, run_async_recovery, &adev.reset->work));
	assert(!sem_wait(&recovery_entered));
	loonggpu_reset_schedule(&adev);
	loonggpu_reset_schedule(&adev);
	assert(!loonggpu_reset_begin(&adev));
	assert(!sem_post(&release_recovery));
	assert(!pthread_join(worker, NULL));
	assert(!pthread_join(dispatch_thread, NULL));
	assert(queued == 1 && started == 1 && stopped == 1 && !retry_open);
	assert(adev.reset->state == LOONGGPU_RESET_WEDGED);
	assert(adev.gart.update_fence == &old && old.refs == 2);
	pause_recovery = false;
	cleanup(&adev);
	puts("PASS: concurrent fault producer invalidates paused recovery without queueing a second stop/start owner");
}

static void reset_ring_tests(void)
{
	struct loonggpu_device adev;
	struct dma_fence old;

	/* Exact configured universe: mandatory GPIPE plus all eight subsets of
	 * optional rings. A dead disabled ring must not trigger a probe. */
	static const unsigned int masks[] = {4, 2, 1, 0, 3, 5, 6, 7};
	for (unsigned int trial = 0; trial < ARRAY_SIZE(masks); trial++) {
		unsigned int mask = masks[trial];
		for (int dead = 3; dead >= -1; dead--) {
			unsigned int enabled = 1 | mask << 1;
			bool fails = dead >= 0 && (enabled & (1u << dead));
			unsigned int expected_probes = fails ?
				enabled & ((1u << (dead + 1)) - 1) : enabled;
			setup(&adev, &old);
			adev.cpipe.ready = mask & 1;
			adev.bpipe.ready = mask & 2;
			adev.xdma.ready = mask & 4;
			dead_ring = dead;
			expected_dispatch = fails ? -ENODEV : 0;
			assert(loonggpu_reset_begin(&adev));
			assert(loonggpu_reset_recover(&adev, NULL, expected_error) ==
			       (fails ? -ENODEV : 0));
			assert(!pthread_join(dispatch_thread, NULL));
			assert(live_rings == expected_probes);
			assert(stopped == 1 && started == 1 && forced == 15 && cpu_drained == 1);
			assert(adev.reset->state == (fails ? LOONGGPU_RESET_WEDGED : LOONGGPU_RESET_IDLE));
			assert(retry_open == !fails && errors_logged == (unsigned int)fails);
			if (fails) {
				assert(adev.gart.update_fence == &old && old.refs == 2);
				assert(adev.gart.flushed_gen == 7 && adev.gart.programmed_gen == 3);
				assert(loonggpu_reset_read_lock(&adev) == -ENODEV);
				assert(!loonggpu_reset_begin(&adev));
				loonggpu_reset_schedule(&adev);
				assert(!queued);
			} else {
				assert(!adev.gart.update_fence && old.refs == 1);
				assert(!adev.gart.update_pending && !adev.gart.flushed_gen && !adev.gart.programmed_gen);
			}
			assert(old.status == -ETIMEDOUT); /* Failed client use remains failed. */
			cleanup(&adev);
		}
	}
	puts("PASS: reset checks all eight enabled-ring subsets; each failed active ring wedges before GPUVM completion, disabled rings are skipped");

	setup(&adev, &old);
	adev.gpipe.ready = false;
	expected_dispatch = -ENODEV;
	assert(loonggpu_reset_begin(&adev));
	assert(loonggpu_reset_recover(&adev, NULL, expected_error) == -ENODEV);
	assert(!pthread_join(dispatch_thread, NULL));
	assert(probes == 1 && live_rings == 1 && adev.gart.update_fence == &old);
	assert(adev.reset->state == LOONGGPU_RESET_WEDGED && old.refs == 2);
	cleanup(&adev);
	puts("PASS: mandatory GPIPE is checked even when rebuild leaves it unready");

	/* The IRQ/workqueue entry uses exactly the same full-ring recovery gate. */
	for (int dead = 1; dead < 4; dead++) {
		setup(&adev, &old);
		adev.cpipe.ready = adev.bpipe.ready = adev.xdma.ready = true;
		dead_ring = dead;
		expected_error = expected_dispatch = -ENODEV;
		loonggpu_reset_schedule(&adev);
		adev.reset->work.func(&adev.reset->work);
		assert(!pthread_join(dispatch_thread, NULL));
		assert(adev.reset->state == LOONGGPU_RESET_WEDGED && !retry_open);
		assert(adev.gart.update_fence == &old && old.refs == 2);
		assert(live_rings == (1u << (dead + 1)) - 1 && queued == 1);
		cleanup(&adev);
	}
	puts("PASS: asynchronous reset preserves failed GPUVM completion when any enabled optional ring fails liveness");
}

static void pm_handoff_tests(void)
{
	struct loonggpu_device adev;
	struct device dev = {.adev = &adev};
	struct dma_fence old;

	for (unsigned int late = 0; late < 2; late++) {
		setup(&adev, &old);
		pm_test = true;
		adev.cpipe.ready = adev.bpipe.ready = adev.xdma.ready = true;
		assert(!loonggpu_pm_ops.suspend(&dev));
		pm_precommit_fault = !late;
		pm_postcommit_fault = late;
		expected_dispatch = late ? -EBUSY : -ENODEV;
		assert(loonggpu_pm_ops.resume(&dev) == (late ? 0 : -EIO));
		join_pm_dispatch();
		assert(injected_faults == 1);
		if (!late) {
			assert(!queued && !display_resumed && !retry_open);
			assert(adev.reset->state == LOONGGPU_RESET_WEDGED);
			assert(adev.gart.update_fence == &old && old.refs == 2);
			assert(adev.gart.flushed_gen == 7 && adev.gart.programmed_gen == 3);
		} else {
			assert(queued == 1 && display_resumed == 1 && retry_open);
			assert(adev.reset->state == LOONGGPU_RESET_SCHEDULED);
			assert(!adev.gart.update_fence && old.refs == 1);
			assert(!adev.gart.update_pending && !adev.gart.flushed_gen && !adev.gart.programmed_gen);
			/* The committed resume must not consume the subsequent owner. */
			pm_test = false;
			cpu_drained = 0;
			expected_dispatch = 0;
			expected_error = -ENODEV;
			atomic_store(&dispatch_done, 0);
			adev.reset->work.func(&adev.reset->work);
			assert(!pthread_join(dispatch_thread, NULL));
			assert(stopped == 1 && started == 1 && old.refs == 1);
			assert(adev.reset->state == LOONGGPU_RESET_IDLE);
		}
		cleanup(&adev);
	}
	puts("PASS: resume fault before commit preserves GPUVM state; after commit queues a new owner before cleanup and blocks dispatch until recovery");
}

static void pm_tests(void)
{
	struct loonggpu_device adev = {0};
	struct device dev = {.adev = &adev};
	struct dma_fence old;
	pthread_t thread;

	adev.mq_unfinished_jobs = 1;
	assert(!loonggpu_pm_ops.prepare(&dev));
	pm_suspend_target_state = PM_SUSPEND_MEM;
	assert(loonggpu_pm_ops.prepare(&dev) == -EBUSY);
	adev.mq_unfinished_jobs = 0;
	assert(!loonggpu_pm_ops.prepare(&dev));
	pm_suspend_target_state = 0;

	assert(loonggpu_gpu_suspend(&adev) == -ENODEV);
	setup(&adev, &old);
	pm_test = true;
	assert(!loonggpu_reset_read_lock(&adev));
	notify_writer = true;
	assert(!pthread_create(&thread, NULL, suspend_thread, &dev));
	assert(!sem_wait(&writer_waiting));
	assert(parked == 1 && !drained && display_suspended == 1);
	loonggpu_reset_read_unlock(&adev);
	assert(!pthread_join(thread, NULL));
	notify_writer = false;
	assert(!suspend_result && display_suspended == 1 && !unparked && !retry_open);
	assert(!forced && !hardware_calls && !queued && !stopped);
	assert(hw_stops == 1 && !hw_starts && !adev.hw_up);
	assert(loonggpu_reset_read_lock(&adev) == -EBUSY);
	assert(!loonggpu_reset_begin(&adev));
	assert(loonggpu_gpu_suspend(&adev) == -EBUSY && parked == 1);
	assert(!loonggpu_pm_ops.resume(&dev) && display_resumed == 1);
	join_pm_dispatch();
	assert(!loonggpu_gpu_resume(&adev));
	assert(unparked == 1 && hw_starts == 1 && probes == 1 && adev.hw_up);
	assert(!adev.gart.update_fence && old.refs == 1);
	cleanup(&adev);
	puts("PASS: PM parks after display off, waits readers, resumes GPU before display");

	for (int fail = 0; fail < 4; fail++) {
		setup(&adev, &old);
		pm_test = true;
		fail_drain = fail;
		assert(loonggpu_pm_ops.suspend(&dev) == -ETIMEDOUT);
		join_pm_dispatch();
		assert(drained == (1u << (fail + 1)) - 1 && !cpu_drained);
		assert(display_suspended == 1 && display_resumed == 1);
		assert(!forced && !queued && !hardware_calls);
		cleanup(&adev);
	}
	puts("PASS: each ring timeout restarts queued jobs, without cancelling parents");

	for (int fail = 0; fail < 2; fail++) {
		setup(&adev, &old);
		pm_test = true;
		if (!fail) {
			display_suspend_error = -EINVAL;
			assert(loonggpu_pm_ops.suspend(&dev) == -EINVAL);
			assert(!display_resumed);
		} else {
			assert(!loonggpu_pm_ops.suspend(&dev));
			display_resume_error = -EIO;
			assert(loonggpu_pm_ops.resume(&dev) == -EIO);
			assert(display_resumed == 1);
		}
		if (fail)
			join_pm_dispatch();
		assert(display_suspended == 1 && cpu_drained == (unsigned int)fail && !forced);
		cleanup(&adev);
	}
	puts("PASS: display suspend/resume errors propagate without leaving dispatch parked");

	for (int fault = 0; fault < 3; fault++) {
		setup(&adev, &old);
		pm_test = true;
		fault_parking = fault == 0;
		fault_drain = fault == 1 ? 1 : -1;
		fault_cpu = fault == 2;
		assert(loonggpu_pm_ops.suspend(&dev) == -EIO);
		assert(display_suspended == 1 && display_resumed == 1);
		assert(!hw_stops && !hw_starts);
		finish_deferred_reset(&adev);
		cleanup(&adev);
	}
	puts("PASS: faults before hardware stop defer exactly one reset");

	for (int state = 0; state < 3; state++) {
		setup(&adev, &old);
		pm_test = true;
		if (!state)
			assert(loonggpu_reset_begin(&adev));
		else if (state == 1)
			loonggpu_reset_schedule(&adev);
		else
			loonggpu_reset_end(&adev, false);
		assert(loonggpu_pm_ops.suspend(&dev) == (state == 2 ? -ENODEV : -EBUSY));
		assert(!parked && display_suspended == 1 && display_resumed == 1 && !drained);
		cleanup(&adev);
	}
	puts("PASS: claimed/queued reset and WEDGED refuse parking and restore display");
	setup(&adev, &old);
	pm_test = true;
	fail_drain = 0;
	display_resume_error = -EINVAL;
	assert(loonggpu_pm_ops.suspend(&dev) == -ETIMEDOUT);
	join_pm_dispatch();
	assert(errors_logged == 1 && display_resumed == 1);
	cleanup(&adev);
	puts("PASS: failed display rollback is logged while preserving the suspend error");

	/* Every enabled ring must be live before queued jobs can run. */
	for (unsigned int mask = 0; mask < 8; mask++) {
		setup(&adev, &old);
		pm_test = true;
		adev.cpipe.ready = mask & 1;
		adev.bpipe.ready = mask & 2;
		adev.xdma.ready = mask & 4;
		assert(!loonggpu_pm_ops.suspend(&dev));
		assert(!loonggpu_pm_ops.resume(&dev));
		join_pm_dispatch();
		assert(live_rings == (1 | mask << 1));
		assert(hw_starts == 1 && hw_stops == 1);
		cleanup(&adev);
	}
	puts("PASS: resume checks GPIPE and every enabled optional ring before dispatch");

	/* Stop errors leave partial hardware: never rebuild or blindly restart. */
	for (int fail = 0; fail < 2; fail++) {
		setup(&adev, &old);
		pm_test = true;
		expected_dispatch = -ENODEV;
		stop_error = fail ? 0 : -ETIMEDOUT;
		fault_stop = fail;
		assert(loonggpu_pm_ops.suspend(&dev) == (fail ? -EIO : -ETIMEDOUT));
		join_pm_dispatch();
		assert(hw_stops == 1 && !hw_starts && !adev.hw_up);
		assert(!retry_open && !queued && !forced && display_resumed == 1);
		assert(loonggpu_reset_read_lock(&adev) == -ENODEV);
		assert(loonggpu_pm_ops.resume(&dev) == -ENODEV && display_resumed == 1);
		loonggpu_reset_schedule(&adev);
		assert(!queued);
		assert(adev.gart.update_fence == &old && old.refs == 2);
		cleanup(&adev);
	}
	puts("PASS: stop errors/faults wedge, keep storage, and reject queued jobs");

	/* init, each liveness probe, and a fault at each rebuild phase. */
	for (int fail = 0; fail < 8; fail++) {
		setup(&adev, &old);
		pm_test = true;
		adev.cpipe.ready = true;
		adev.bpipe.ready = true;
		adev.xdma.ready = true;
		assert(!loonggpu_pm_ops.suspend(&dev));
		expected_dispatch = -ENODEV;
		init_error = fail == 0 ? -ENOMEM : 0;
		dead_ring = fail > 0 && fail < 5 ? fail - 1 : -1;
		if (fail == 5)
			loonggpu_reset_schedule(&adev);
		fault_init = fail == 6;
		fault_probe = fail == 7;
		/* Cleanup errors must not replace the original resume error. */
		stop_error = -ETIMEDOUT;
		int expected = fail == 0 ? -ENOMEM : fail < 5 ? -ENODEV : -EIO;

		assert(loonggpu_pm_ops.resume(&dev) == expected);
		join_pm_dispatch();
		assert(!adev.hw_up && !retry_open && !display_resumed && !queued);
		assert(!forced && hw_starts == 1 && hw_stops == (fail ? 2u : 1u));
		assert(errors_logged == (fail ? 1u : 0u));
		assert(adev.gart.update_fence == &old && old.refs == 2);
		assert(loonggpu_reset_read_lock(&adev) == -ENODEV);
		assert(loonggpu_pm_ops.resume(&dev) == -ENODEV);
		assert(hw_starts == 1 && !display_resumed);
		cleanup(&adev);
	}
	puts("PASS: rebuild failures retain original error and GPUVM state; no display resume");
}

static void *run_async_recovery(void *arg)
{
	struct work_struct *work = arg;

	assert(!pthread_mutex_lock(&work_lock));
	assert(!work->disabled);
	work->running = true;
	assert(!pthread_mutex_unlock(&work_lock));
	work->func(work);
	assert(!pthread_mutex_lock(&work_lock));
	work->running = false;
	assert(!pthread_cond_broadcast(&work_changed));
	assert(!pthread_mutex_unlock(&work_lock));
	return NULL;
}

static void *finish_reset(void *arg)
{
	loonggpu_reset_fini(arg);
	atomic_store(&fini_returned, true);
	return NULL;
}

static void teardown_tests(void)
{
	struct loonggpu_device adev = {0};
	struct dma_fence old;
	pthread_t worker, finisher;

	/* Idle and queued work must both stay unqueueable after teardown. */
	for (unsigned int pending = 0; pending < 2; pending++) {
		setup(&adev, &old);
		if (pending)
			loonggpu_reset_schedule(&adev);
		loonggpu_reset_fini(&adev);
		assert(adev.reset->work.disabled && cancelled == 1);
		/* Model a later producer after any old owner published IDLE. */
		loonggpu_reset_end(&adev, true);
		loonggpu_reset_schedule(&adev);
		assert(queued == pending && !atomic_load(&hardware_calls));
		cancelled = 0;
		cleanup(&adev);
	}

	setup(&adev, &old);
	pause_recovery = true;
	atomic_store(&fini_returned, false);
	expected_error = -ENODEV;
	loonggpu_reset_schedule(&adev);
	assert(!pthread_create(&worker, NULL, run_async_recovery, &adev.reset->work));
	assert(!sem_wait(&recovery_entered));
	assert(!pthread_create(&finisher, NULL, finish_reset, &adev));
	assert(!sem_wait(&disabling));
	assert(!atomic_load(&fini_returned));
	assert(!sem_post(&release_recovery));
	assert(!pthread_join(worker, NULL));
	assert(!pthread_join(finisher, NULL));
	assert(!pthread_join(dispatch_thread, NULL));
	assert(atomic_load(&fini_returned) && adev.reset->work.disabled);
	assert(queued == 1 && started == 1 && atomic_load(&hardware_calls) == 1);
	/* The running callback finished successfully, restoring IDLE. */
	loonggpu_reset_schedule(&adev);
	assert(queued == 1);
	pause_recovery = false;
	cancelled = 0;
	cleanup(&adev);
	puts("PASS: reset teardown drains running work and permanently rejects late requeue");
}

static void causal_error_tests(void)
{
	const int causes[] = {-ETIMEDOUT, -ECANCELED, -ENODEV};
	struct loonggpu_device adev;
	struct dma_fence old;

	for (unsigned int i = 0; i < ARRAY_SIZE(causes); i++) {
		for (unsigned int fail = 0; fail < 3; fail++) {
			setup(&adev, &old);
			expected_error = causes[i];
			expected_dispatch = fail ? -ENODEV : 0;
			if (fail == 1)
				reset_error = -EIO;
			if (fail == 2)
				probe_ok = 0;
			assert(loonggpu_reset_begin(&adev));
			assert(loonggpu_reset_recover(&adev, NULL, causes[i]) ==
			       (fail == 1 ? -EIO : fail == 2 ? -ENODEV : 0));
			assert(!pthread_join(dispatch_thread, NULL));
			assert(started == 1 && forced == 15);
			cleanup(&adev);
		}
	}
	puts("PASS: timeout/admin/fault causes survive scheduler parent detachment across healthy/failed reconstruction");
}

int main(void)
{
	struct loonggpu_device adev = {0};
	struct dma_fence old;
	struct drm_sched_job bad;
	pthread_t reset_thread;

	assert(!sem_init(&recovery_entered, 0, 0));
	assert(!sem_init(&release_recovery, 0, 0));
	assert(!sem_init(&disabling, 0, 0));
	assert(!sem_init(&writer_waiting, 0, 0));
	assert(!sem_init(&dispatch_attempt, 0, 0));
	assert(loonggpu_reset_read_lock(&adev) == -ENODEV);
	setup(&adev, &old);
	fail_read = -EINTR;
	assert(loonggpu_reset_read_lock(&adev) == -EINTR && !owned_read);
	fail_read = 0;
	assert(!loonggpu_reset_read_lock(&adev));
	assert(loonggpu_reset_begin(&adev));
	assert(!loonggpu_reset_begin(&adev));
	notify_writer = true;
	expected_bad = &bad;
	assert(!pthread_create(&reset_thread, NULL, recover, NULL));
	assert(!sem_wait(&writer_waiting));
	assert(!atomic_load(&hardware_calls) && atomic_load(&readers) == 1);
	loonggpu_reset_read_unlock(&adev);
	assert(!pthread_join(reset_thread, NULL));
	assert(!pthread_join(dispatch_thread, NULL));
	assert(!recovery_result && atomic_load(&dispatch_done));
	assert(stopped == 1 && started == 1 && probes == 1 && forced == 15);
	assert(!adev.gart.update_fence && !adev.gart.update_pending && !adev.gart.flushed_gen && !adev.gart.programmed_gen);
	/* The other reference models the failed VM's retained last_use fence. */
	assert(old.refs == 1 && old.status == -ETIMEDOUT);
	assert(!loonggpu_reset_in_progress(&adev));
	cleanup(&adev);
	puts("PASS: reset waits active maintenance; stop precedes writer; "
	     "resumed dispatch sees IDLE");
	puts("PASS: recovery clears shared completion without retiring failed client use");

	for (unsigned int fail = 0; fail < 2; fail++) {
		setup(&adev, &old);
		expected_dispatch = -ENODEV;
		if (fail)
			probe_ok = 0;
		else
			reset_error = -EIO;
		assert(loonggpu_reset_begin(&adev));
		assert(loonggpu_reset_read_lock(&adev) == -EBUSY && !owned_read);
		assert(loonggpu_reset_recover(&adev, NULL, -ETIMEDOUT) == (fail ? -ENODEV : -EIO));
		assert(!pthread_join(dispatch_thread, NULL));
		assert(adev.reset->state == LOONGGPU_RESET_WEDGED);
		assert(adev.gart.update_fence == &old && old.refs == 2);
		assert(adev.gart.flushed_gen == 7 && adev.gart.programmed_gen == 3);
		assert(loonggpu_reset_read_lock(&adev) == -ENODEV && !owned_read);
		assert(!loonggpu_reset_begin(&adev));
		loonggpu_reset_schedule(&adev);
		assert(!queued && probes == fail);
		cleanup(&adev);
	}
	puts("PASS: hardware/probe failure keeps WEDGED and retains shared failed completion");

	setup(&adev, &old);
	expected_error = -ENODEV;
	loonggpu_reset_schedule(&adev);
	loonggpu_reset_schedule(&adev);
	assert(queued == 1 && !loonggpu_reset_begin(&adev));
	assert(loonggpu_reset_read_lock(&adev) == -EBUSY && !owned_read);
	adev.reset->work.func(&adev.reset->work);
	assert(!pthread_join(dispatch_thread, NULL));
	assert(stopped == 1 && started == 1 && old.refs == 1);
	cleanup(&adev);
	causal_error_tests();
	recovery_fault_tests();
	reset_ring_tests();
	pm_handoff_tests();
	pm_tests();
	teardown_tests();
	assert(!sem_destroy(&recovery_entered));
	assert(!sem_destroy(&release_recovery));
	assert(!sem_destroy(&disabling));
	assert(!sem_destroy(&writer_waiting));
	assert(!sem_destroy(&dispatch_attempt));
	puts("PASS: async reset has one owner and uses the same recovery protocol");
	return 0;
}
