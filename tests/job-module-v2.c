// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __init
#define __exit
#define WQ_UNBOUND 1
#define WQ_MEM_RECLAIM 2
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
struct work_struct { void (*fn)(struct work_struct *); };
struct workqueue_struct { pthread_t thread; };
struct drm_sched_job { struct work_struct work; };
struct loonggpu_queue { int kref; };
struct loonggpu_job {
	struct drm_sched_job base;
	struct work_struct cleanup_work, dispatch_work;
	bool cleanup_from_kill;
	int fence_fallback;
	struct loonggpu_queue *queue;
	void *gpuvm, *ibs;
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static struct work_struct *pending;
static bool run_cleanup, exiting, put_seen, release_tail, destroy_started, exit_done;
static bool callback_ended, producer_release, producer_waiting;
static struct work_struct *producer_work, *dispatch_work;
static bool dispatch_waiting, dispatch_release;
static struct work_struct *current_work(void) { return producer_work; }
static void flush_work(struct work_struct *work)
{
	assert(work == producer_work || work == dispatch_work);
	pthread_mutex_lock(&lock);
	if (work == dispatch_work) {
		dispatch_waiting = true;
		pthread_cond_broadcast(&changed);
		while (!dispatch_release) pthread_cond_wait(&changed, &lock);
		pthread_mutex_unlock(&lock);
		return;
	}
	producer_waiting = true;
	pthread_cond_broadcast(&changed);
	while (!producer_release)
		pthread_cond_wait(&changed, &lock);
	pthread_mutex_unlock(&lock);
}
static int failure, allocations, dc_live, pci_live, stage, module_refs;
static const int loonggpu_pci_driver;
static void *job_address, *ib_address;
#define THIS_MODULE (&module_refs)

static void *worker(void *data)
{
	pthread_mutex_lock(&lock);
	for (;;) {
		while (!exiting && !(pending && run_cleanup))
			pthread_cond_wait(&changed, &lock);
		if (!pending && exiting)
			break;
		struct work_struct *work = pending;
		void (*fn)(struct work_struct *) = work->fn;

		pending = NULL;
		pthread_mutex_unlock(&lock);
		fn(work); /* Callback may free its own work item. */
		pthread_mutex_lock(&lock);
		callback_ended = true;
		pthread_cond_broadcast(&changed);
	}
	pthread_mutex_unlock(&lock);
	return NULL;
}
static struct workqueue_struct *alloc_workqueue(const char *name, int flags, int max_active)
{
	assert(flags == (WQ_UNBOUND | WQ_MEM_RECLAIM));
	if (failure == 1)
		return NULL;
	struct workqueue_struct *wq = calloc(1, sizeof(*wq));

	assert(wq);
	assert(!pthread_create(&wq->thread, NULL, worker, NULL));
	allocations++;
	return wq;
}
static void destroy_workqueue(struct workqueue_struct *wq)
{
	assert(wq && !module_refs);
	pthread_mutex_lock(&lock);
	destroy_started = exiting = true;
	pthread_cond_broadcast(&changed);
	pthread_mutex_unlock(&lock);
	assert(!pthread_join(wq->thread, NULL));
	allocations--;
	free(wq);
}
static bool queue_work(struct workqueue_struct *wq, struct work_struct *work)
{
	assert(wq);
	pthread_mutex_lock(&lock);
	assert(!pending && !exiting);
	pending = work;
	pthread_cond_broadcast(&changed);
	pthread_mutex_unlock(&lock);
	return true;
}
static void loonggpu_ring_fence_fallback_cancel(int *fallback)
{
	assert(dispatch_waiting && dispatch_release && stage++ == 0);
}
static void loonggpu_job_release_resources(struct loonggpu_job *job) { assert(stage++ == 1); }
static void drm_sched_job_cleanup(struct drm_sched_job *job) { assert(stage++ == 2); }
static void drm_gpuvm_put(void *vm) { assert(stage++ == 3); }
static void loonggpu_queue_release(int *ref) { assert(false); }
static void kref_put(int *ref, void (*release)(int *)) { assert(stage++ == 4); }
static void kfree(void *p)
{
	assert((stage == 5 && p == ib_address) || (stage == 6 && p == job_address));
	stage++;
	free(p);
}
static void module_put(int *refs)
{
	assert(stage == 7);
	pthread_mutex_lock(&lock);
	assert(*refs == 1);
	--*refs;
	put_seen = true;
	pthread_cond_broadcast(&changed);
	/* Module exit may start now, but cannot free the executing worker text. */
	while (!release_tail)
		pthread_cond_wait(&changed, &lock);
	pthread_mutex_unlock(&lock);
}
static int loonggpu_dc_pci_driver_register(void)
{
	assert(allocations == 1 && !dc_live);
	if (failure == 2)
		return -EIO;
	dc_live = 1;
	return 0;
}
static void loonggpu_dc_pci_driver_unregister(void)
{
	assert(dc_live && !pci_live);
	dc_live = 0;
}
static int pci_register_driver(const int *driver)
{
	assert(dc_live && !pci_live);
	if (failure == 3)
		return -EBUSY;
	pci_live = 1;
	return 0;
}
static void pci_unregister_driver(const int *driver)
{
	assert(pci_live && dc_live && !module_refs);
	pci_live = 0;
}
#include "production.inc"

static void *exit_module(void *unused)
{
	loonggpu_exit();
	pthread_mutex_lock(&lock);
	exit_done = true;
	pthread_cond_broadcast(&changed);
	pthread_mutex_unlock(&lock);
	return NULL;
}
int main(void)
{
	for (failure = 1; failure <= 3; failure++) {
		exiting = destroy_started = false;
		int expected = failure == 1 ? -ENOMEM : failure == 2 ? -EIO : -EBUSY;

		assert(loonggpu_init() == expected);
		assert(!allocations && !dc_live && !pci_live && !loonggpu_job_free_wq);
	}
	puts("PASS: actual module initialization failures unwind workqueue and PCI registration");
	failure = 0;
	exiting = destroy_started = false;
	assert(!loonggpu_init());
	struct loonggpu_queue q = {0};
	struct loonggpu_job *job = calloc(1, sizeof(*job));

	assert(job);
	job_address = job;
	ib_address = job->ibs = malloc(1);
	job->queue = &q;
	job->cleanup_work.fn = loonggpu_job_cleanup_work;
	module_refs = 1; /* Actual publisher's acquisition is tested by job-submit-v2. */
	producer_work = &job->base.work;
	dispatch_work = &job->dispatch_work;
	loonggpu_free_job(&job->base);
	assert(module_refs == 1 && !stage); /* Scheduler callback only queued cleanup. */
	pthread_mutex_lock(&lock);
	run_cleanup = true;
	pthread_cond_broadcast(&changed);
	while (!producer_waiting && !put_seen && !callback_ended)
		pthread_cond_wait(&changed, &lock);
	assert(producer_waiting && !put_seen && module_refs == 1 && !stage);
	producer_release = true;
	pthread_cond_broadcast(&changed);
	while (!dispatch_waiting && !put_seen && !callback_ended)
		pthread_cond_wait(&changed, &lock);
	assert(dispatch_waiting && !put_seen && module_refs == 1 && !stage);
	dispatch_release = true;
	pthread_cond_broadcast(&changed);
	while (!put_seen && !callback_ended)
		pthread_cond_wait(&changed, &lock);
	assert(put_seen && !module_refs && stage == 7);
	pthread_mutex_unlock(&lock);
	pthread_t exit_thread;

	assert(!pthread_create(&exit_thread, NULL, exit_module, NULL));
	pthread_mutex_lock(&lock);
	while (!destroy_started && !exit_done)
		pthread_cond_wait(&changed, &lock);
	assert(destroy_started && !exit_done);
	release_tail = true;
	pthread_cond_broadcast(&changed);
	pthread_mutex_unlock(&lock);
	assert(!pthread_join(exit_thread, NULL));
	assert(exit_done && !allocations && !dc_live && !pci_live && !loonggpu_job_free_wq);
	puts("PASS: cleanup joins running dispatch before fallback/resources; last module put follows cleanup; module exit waits for worker tail to return");
	return 0;
}
