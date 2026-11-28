// SPDX-License-Identifier: MIT
/* Actual input wait, pthread task/fence boundaries. No GPU scheduling model. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef uint32_t u32;
#define ERESTARTSYS 512
#define TASK_RUNNING 0
#define TASK_INTERRUPTIBLE 1
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
struct task_struct {
	pthread_mutex_t lock;
	pthread_cond_t changed;
	int state, result;
	unsigned schedules;
	bool interrupted, finished;
};
static _Thread_local struct task_struct *current;
struct dma_fence;
struct dma_fence_cb {
	struct dma_fence_cb *next;
	void (*func)(struct dma_fence *, struct dma_fence_cb *);
};
struct dma_fence { int refs, status; struct dma_fence_cb *callbacks; struct dma_fence *payload; };
static inline struct dma_fence *dma_fence_chain_contained(struct dma_fence *f)
{
	return f->payload ? f->payload : f;
}
struct drm_file { struct dma_fence *handles[16]; };
struct drm_syncobj { int refs; };
static pthread_mutex_t fence_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned adds, removes, active;
static struct dma_fence *on_add, *on_schedule, *on_poll;
static unsigned signal_at_add;
static int injected_status;
static void drm_syncobj_put(struct drm_syncobj *s) { assert(s->refs-- > 1); }
static int drm_syncobj_find_fence(struct drm_file *f, u32 h, uint64_t p,
				uint64_t flags, struct dma_fence **out)
{
	assert(!p && !flags);
	if (h >= 16 || !f->handles[h])
		return -EINVAL;
	*out = f->handles[h];
	(*out)->refs++;
	return 0;
}
static void dma_fence_put(struct dma_fence *f) { if (f) assert(f->refs-- > 1); }
static void signal_locked(struct dma_fence *f, int status);
static int dma_fence_get_status(struct dma_fence *f)
{
	pthread_mutex_lock(&fence_lock);
	int status = f->status;
	if (f == on_poll && adds) {
		on_poll = NULL;
		signal_locked(f, injected_status);
	}
	pthread_mutex_unlock(&fence_lock);
	return status;
}
static void signal_locked(struct dma_fence *f, int status)
{
	assert(!f->status && status);
	f->status = status;
	while (f->callbacks) {
		struct dma_fence_cb *cb = f->callbacks;
		f->callbacks = cb->next;
		active--;
		cb->func(f, cb);
	}
}
static void signal_fence(struct dma_fence *f, int status)
{
	pthread_mutex_lock(&fence_lock);
	signal_locked(f, status);
	pthread_mutex_unlock(&fence_lock);
}
static inline int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
			void (*func)(struct dma_fence *, struct dma_fence_cb *))
{
	pthread_mutex_lock(&fence_lock);
	if (++adds == signal_at_add)
		signal_locked(on_add, injected_status);
	int ret = f->status ? -ENOENT : 0;
	if (!ret) {
		cb->func = func;
		cb->next = f->callbacks;
		f->callbacks = cb;
		active++;
	}
	pthread_mutex_unlock(&fence_lock);
	return ret;
}
static inline bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{
	pthread_mutex_lock(&fence_lock);
	struct dma_fence_cb **p = &f->callbacks;
	while (*p && *p != cb) p = &(*p)->next;
	bool removed = *p != NULL;
	if (removed) { *p = cb->next; active--; }
	removes++;
	pthread_mutex_unlock(&fence_lock);
	return removed;
}
static int wake_up_process(struct task_struct *task)
{
	pthread_mutex_lock(&task->lock);
	task->state = TASK_RUNNING;
	pthread_cond_broadcast(&task->changed);
	pthread_mutex_unlock(&task->lock);
	return 1;
}
static inline void set_current_state(int state)
{
	pthread_mutex_lock(&current->lock);
	current->state = state;
	pthread_mutex_unlock(&current->lock);
}
#define __set_current_state(s) set_current_state(s)
static inline bool signal_pending(struct task_struct *task)
{
	pthread_mutex_lock(&task->lock);
	bool pending = task->interrupted;
	pthread_mutex_unlock(&task->lock);
	return pending;
}
static struct timespec deadline(void)
{
	struct timespec t;
	assert(!clock_gettime(CLOCK_REALTIME, &t));
	t.tv_sec += 2;
	return t;
}
static inline void schedule(void)
{
	/* Signal after the last status poll but before the scheduler consumes
	 * the task state: a wake before sleep must not be lost. */
	if (on_schedule) {
		struct dma_fence *f = on_schedule;
		on_schedule = NULL;
		signal_fence(f, injected_status);
	}
	pthread_mutex_lock(&current->lock);
	current->schedules++;
	pthread_cond_broadcast(&current->changed);
	struct timespec until = deadline();
	while (current->state != TASK_RUNNING && !current->interrupted)
		assert(!pthread_cond_timedwait(&current->changed, &current->lock, &until));
	pthread_mutex_unlock(&current->lock);
}
/* The old helper uses this boundary; timeout/error cannot be mistaken for
 * a successful wake in the regression run against the old production source. */
static inline long dma_fence_wait(struct dma_fence *f, bool intr)
{
	assert(intr);
	return dma_fence_get_status(f) ? 0 : -ETIMEDOUT;
}
#define GFP_KERNEL 0
#define GFP_KERNEL_ACCOUNT 2
#define kvcalloc(n, size, flags) calloc(n, size)
#define kvfree(p) free(p)
#define kfree(p) free(p)
#include "production.inc"

static struct task_struct task;
static struct loonggpu_sync_inputs inputs;
static struct dma_fence order[4096], payload[4096];
static unsigned test_count;
static bool fragmented;
static pthread_t worker;
static void reset(unsigned count, bool timeline)
{
	assert(!active);
	memset(&inputs, 0, sizeof(inputs));
	memset(order, 0, sizeof(order));
	memset(payload, 0, sizeof(payload));
	task = (struct task_struct){0};
	assert(!pthread_mutex_init(&task.lock, NULL));
	assert(!pthread_cond_init(&task.changed, NULL));
	if (fragmented && count > LOONGGPU_SYNC_MAX_INPUTS) {
		inputs.blocks = calloc(1, sizeof(*inputs.blocks));
		assert(inputs.blocks);
		unsigned n = (count - LOONGGPU_SYNC_MAX_INPUTS + LOONGGPU_SYNC_BLOCK_ROWS - 1) /
			LOONGGPU_SYNC_BLOCK_ROWS;
		for (unsigned i = 0; i < n; i++) {
			inputs.blocks->block[i] = calloc(1, sizeof(*inputs.blocks->block[i]));
			assert(inputs.blocks->block[i]);
		}
	} else {
		assert(!loonggpu_sync_inputs_reserve(&inputs, count));
	}
	test_count = count;
	for (unsigned i = 0; i < count; i++) {
		order[i].refs = payload[i].refs = 2;
		loonggpu_sync_inputs_append(&inputs, &order[i], timeline ? &payload[i] : NULL);
	}
	adds = removes = 0;
	on_add = on_schedule = on_poll = NULL;
	signal_at_add = 0;
}
static void *run(void *arg)
{
	(void)arg;
	current = &task;
	int result = loonggpu_sync_inputs_wait(&inputs);
	pthread_mutex_lock(&task.lock);
	task.result = result;
	task.finished = true;
	pthread_cond_broadcast(&task.changed);
	pthread_mutex_unlock(&task.lock);
	return NULL;
}
static void start(void) { assert(!pthread_create(&worker, NULL, run, NULL)); }
static void sleeping(unsigned count)
{
	pthread_mutex_lock(&task.lock);
	struct timespec until = deadline();
	while (task.schedules < count && !task.finished)
		assert(!pthread_cond_timedwait(&task.changed, &task.lock, &until));
	assert(!task.finished && task.schedules >= count);
	pthread_mutex_unlock(&task.lock);
}
static void finish(int expected)
{
	pthread_mutex_lock(&task.lock);
	struct timespec until = deadline();
	while (!task.finished)
		assert(!pthread_cond_timedwait(&task.changed, &task.lock, &until));
	assert(task.result == expected && task.state == TASK_RUNNING);
	pthread_mutex_unlock(&task.lock);
	assert(!pthread_join(worker, NULL));
	assert(!active);
	for (unsigned i = 0; i < test_count; i++) {
		assert(!order[i].callbacks && !payload[i].callbacks);
		/* Fire after stack teardown to catch leaked callbacks. */
		if (!order[i].status) signal_fence(&order[i], 1);
		if (!payload[i].status) signal_fence(&payload[i], 1);
	}
	loonggpu_sync_inputs_fini(&inputs);
	assert(!inputs.extra && !inputs.blocks && !inputs.count);
	assert(!pthread_cond_destroy(&task.changed));
	assert(!pthread_mutex_destroy(&task.lock));
}
static void legacy_capture_wait(void)
{
	const int errors[] = {-ENOENT, -ECANCELED, -EAGAIN, -ENOMEM, -ETIME};
	for (unsigned n = 2; n <= 16; n += 14) {
		for (unsigned e = 0; e < sizeof(errors) / sizeof(errors[0]); e++) {
			struct drm_file file = {0};
			u32 handles[16];
			reset(0, false);
			test_count = n;
			for (unsigned i = 0; i < n; i++) {
				order[i].refs = payload[i].refs = 1;
				order[i].payload = &payload[i];
				file.handles[i] = &order[i];
				handles[i] = i;
			}
			assert(!loonggpu_sync_inputs_capture(&inputs, &file, handles, n));
			memset(&file, 0, sizeof(file));
			start(); sleeping(1);
			signal_fence(&payload[n - 1], errors[e]);
			finish(errors[e]);
			assert(adds == 2 * n && removes == 2 * n);
			for (unsigned i = 0; i < n; i++)
				assert(order[i].refs == 1 && payload[i].refs == 1);
		}
	}
	reset(0, false);
	test_count = 1;
	order[0].refs = payload[0].refs = 1;
	order[0].payload = &payload[0];
	struct drm_file file = {.handles = {&order[0]}};
	u32 handle = 0;
	assert(!loonggpu_sync_inputs_capture(&inputs, &file, &handle, 1));
	start(); sleeping(1);
	signal_fence(&payload[0], 1); sleeping(2);
	assert(!dma_fence_get_status(&order[0]));
	signal_fence(&order[0], 1); finish(0);
	assert(order[0].refs == 1 && payload[0].refs == 1);
	puts("PASS: actual legacy capture wakes on late chain payload error and keeps full ordering on success");
}

int main(void)
{
	reset(0, false); start(); finish(0); assert(!adds);
	reset(16, true);
	for (unsigned i = 0; i < 16; i++) order[i].status = payload[i].status = 1;
	start(); finish(0); assert(!adds);
	reset(2, false); order[1].status = -EIO;
	start(); finish(-EIO); assert(!adds);
	puts("PASS: empty/complete/error fast paths never register callbacks or sleep");
	for (unsigned timeline = 0; timeline < 2; timeline++) {
		const int errors[] = {-ENOENT, -ECANCELED, -EAGAIN, -ENOMEM, -ETIME};
		for (unsigned e = 0; e < sizeof(errors) / sizeof(errors[0]); e++) {
			reset(2, timeline); start(); sleeping(1);
			signal_fence(timeline ? &payload[1] : &order[1], errors[e]);
			finish(errors[e]);
		}
	}
	puts("PASS: any binary/selected-payload error wakes despite older chain or peer pending");
	reset(1, true); start(); sleeping(1);
	signal_fence(&payload[0], 1); sleeping(2);
	assert(!dma_fence_get_status(&order[0]));
	signal_fence(&order[0], 1); finish(0);
	reset(1, true); start(); sleeping(1);
	signal_fence(&order[0], -EIO); finish(-EIO);
	puts("PASS: payload success still waits ordering; wrapper failure is terminal");
	reset(16, true); start(); sleeping(1);
	pthread_mutex_lock(&fence_lock); assert(active == 32); pthread_mutex_unlock(&fence_lock);
	signal_fence(&payload[15], -ENOENT); finish(-ENOENT);
	reset(16, true);
	for (unsigned i = 0; i < 16; i++) inputs.fences[i] = inputs.errors[i] = &order[0];
	order[0].refs = 17;
	start(); sleeping(1); signal_fence(&order[0], 1); finish(0);
	assert(adds == 16 && removes == 16);
	puts("PASS: maximum paired input vector and aliased callback cleanup");
	reset(16, true); start(); sleeping(1);
	pthread_mutex_lock(&task.lock); task.interrupted = true; pthread_mutex_unlock(&task.lock);
	wake_up_process(&task); finish(-ERESTARTSYS); assert(removes == 32);
	puts("PASS: interrupted wait detaches every pending callback before stack teardown");
	for (unsigned position = 1; position <= 4; position++) {
		reset(2, true); on_add = &payload[1]; signal_at_add = position;
		injected_status = -ECANCELED; start(); finish(-ECANCELED);
	}
	puts("PASS: signal during each registration slot cannot be lost");
	reset(1, true); on_schedule = &payload[0]; injected_status = -ENOENT;
	start(); finish(-ENOENT); assert(task.schedules == 1);
	reset(1, true); on_poll = &payload[0]; injected_status = -ECANCELED;
	start(); finish(-ECANCELED);
	reset(1, false); start(); sleeping(1); wake_up_process(&task); sleeping(2);
	signal_fence(&order[0], 1); finish(0);
	puts("PASS: wake between poll/sleep and spurious wake preserve readiness");
	const unsigned counts[] = {17, 31, 32, 33, 1024, 4096};
	for (unsigned c = 0; c < sizeof(counts)/sizeof(counts[0]); c++) {
		unsigned n = counts[c];
		reset(n, true); start(); sleeping(1);
		pthread_mutex_lock(&fence_lock); assert(active == 2 * n); pthread_mutex_unlock(&fence_lock);
		signal_fence(&payload[n - 1], -ENOMEM); finish(-ENOMEM);
		assert(removes == 2 * n);
	}
	reset(4096, true); start(); sleeping(1);
	pthread_mutex_lock(&task.lock); task.interrupted = true; pthread_mutex_unlock(&task.lock);
	wake_up_process(&task); finish(-ERESTARTSYS); assert(removes == 8192);
	puts("PASS: 17..4096 captured inputs wake on overflow payload failure and detach all 8192 callbacks on interruption");
	fragmented = true;
	for (unsigned n = 17; n <= 4096; n = 4096) {
		reset(n, true); start(); sleeping(1);
		signal_fence(&payload[n - 1], -ENOMEM); finish(-ENOMEM);
		assert(removes == 2 * n);
		if (n == 4096) break;
	}
	reset(4096, true); start(); sleeping(1);
	pthread_mutex_lock(&task.lock); task.interrupted = true; pthread_mutex_unlock(&task.lock);
	wake_up_process(&task); finish(-ERESTARTSYS); assert(removes == 8192);
	fragmented = false;
	puts("PASS: fragmented input callbacks preserve late error wakeup and interrupted-wait cleanup");
	legacy_capture_wait();
	return 0;
}
