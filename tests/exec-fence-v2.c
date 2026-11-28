// SPDX-License-Identifier: MIT
/* Actual completion relay against a deterministic dma-fence ownership model. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
#define GFP_KERNEL 0
#define READ_ONCE(x) (x)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define kzalloc_obj(t, flags) ((void)(flags), allocate(sizeof(t)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
struct dma_fence;
struct dma_fence_cb {
	void (*fn)(struct dma_fence *fence, struct dma_fence_cb *callback);
};
struct dma_fence_ops {
	const char *(*get_driver_name)(struct dma_fence *fence);
	const char *(*get_timeline_name)(struct dma_fence *fence);
	void (*release)(struct dma_fence *fence);
	void (*wait)(void);
};
struct dma_fence {
	const struct dma_fence_ops *ops;
	struct dma_fence_cb *callback;
	u64 context, seqno, timestamp;
	unsigned int refs;
	int error;
	bool signaled, locked;
};
static bool fail_alloc, race_signal;
static unsigned int allocated, released;
static struct dma_fence *deferred, *drop_job_during_signal;
static void *allocate(size_t size)
{
	if (fail_alloc)
		return NULL;
	void *p = calloc(1, size);

	assert(p);
	allocated++;
	return p;
}
static void dma_fence_init64(struct dma_fence *f, const struct dma_fence_ops *ops,
			     void *lock, u64 context, u64 seqno)
{
	assert(!lock);
	f->ops = ops;
	f->context = context;
	f->seqno = seqno;
	f->refs = 1;
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	assert(f->refs);
	f->refs++;
	return f;
}
static void dma_fence_put(struct dma_fence *f)
{
	assert(f->refs);
	if (--f->refs)
		return;
	assert(!f->ops || (!f->ops->release && !f->ops->wait));
	assert(!deferred);
	deferred = f;
}
static void reclaim(void)
{
	assert(deferred && !deferred->refs && !deferred->locked);
	free(deferred);
	deferred = NULL;
	released++;
}
static void dma_fence_set_error(struct dma_fence *f, int error)
{
	assert(!f->signaled && error < 0);
	f->error = error;
}
static u64 dma_fence_timestamp(struct dma_fence *f)
{
	assert(f->signaled);
	return f->timestamp;
}
static void dma_fence_signal_timestamp(struct dma_fence *f, u64 timestamp)
{
	assert(f->refs && !f->locked && !f->signaled);
	f->locked = true;
	f->signaled = true;
	f->timestamp = timestamp;
	if (f->ops && !f->ops->release && !f->ops->wait)
		f->ops = NULL;
	if (drop_job_during_signal == f) {
		drop_job_during_signal = NULL;
		dma_fence_put(f);
		assert(f->refs); /* Relay callback must still own a reference. */
	}
	if (f->callback) {
		struct dma_fence_cb *cb = f->callback;

		f->callback = NULL;
		cb->fn(f, cb);
	}
	f->locked = false;
}
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
				  void (*fn)(struct dma_fence *, struct dma_fence_cb *))
{
	assert(!f->callback);
	if (race_signal)
		dma_fence_signal_timestamp(f, 123456789);
	if (f->signaled)
		return -ENOENT;
	cb->fn = fn;
	f->callback = cb;
	return 0;
}
struct loonggpu_vm_wait_state { int refs, active, notifications, error; };
static void loonggpu_vm_wait_source_begin(struct loonggpu_vm_wait_state *s)
{ assert(s->refs > 0); s->refs++; s->active++; }
static void loonggpu_vm_wait_source_end(struct loonggpu_vm_wait_state *s, int error)
{ assert(s->active == 1); s->active--; s->refs--; s->notifications++; s->error = error; }
#include "production.inc"

int main(void)
{
	_Static_assert(offsetof(struct loonggpu_exec_fence, base) == 0,
		       "default release requires base first");
	fail_alloc = true;
	assert(!loonggpu_exec_fence_alloc(41));
	fail_alloc = false;
	struct dma_fence *f = loonggpu_exec_fence_alloc(41);

	assert(f && !f->ops->release && !f->ops->wait);
	dma_fence_put(f); /* Admission failed before arm; no callback owner. */
	reclaim();
	const int errors[] = {0, -ENOMEM, -ECANCELED, -ESRCH, -ENODEV, -ENOENT};

	for (unsigned int i = 0; i < ARRAY_SIZE(errors); i++) {
		for (unsigned int mode = 0; mode < 5; mode++) {
			struct dma_fence parent = {.refs = 1, .context = 17,
				.seqno = UINT64_C(0x100000007), .error = errors[i]};

			f = loonggpu_exec_fence_alloc(41);
			assert(!strcmp(f->ops->get_timeline_name(f), "exec"));
			assert(!strcmp(f->ops->get_driver_name(f), "loonggpu"));
			if (mode == 1)
				dma_fence_signal_timestamp(&parent, 123456789);
			race_signal = mode == 2;
			struct loonggpu_vm_wait_state state = {.refs = 1};
			loonggpu_exec_fence_arm(f, &parent, &state);
			race_signal = false;
			assert(f->context == 41 && f->context != parent.context);
			assert(f->seqno == parent.seqno && parent.refs == 1);
			if (!parent.signaled) {
				assert(!f->signaled && f->refs == 2);
				if (mode == 3)
					dma_fence_put(f); /* Job cleanup races callback entry. */
				if (mode == 4)
					drop_job_during_signal = f;
				dma_fence_signal_timestamp(&parent, 123456789);
			}
			assert(f->signaled && f->error == errors[i] && !f->ops);
			assert(!((struct loonggpu_exec_fence *)f)->wait_state);
			assert(state.refs == 1 && !state.active && state.notifications == 1 && state.error == errors[i]);
			assert(f->timestamp == 123456789 && !parent.callback);
			memset(&parent, 0xa5, sizeof(parent)); /* Scheduler gone. */
			assert(f->context == 41 && f->seqno == UINT64_C(0x100000007));
			if (mode < 3) {
				assert(f->refs == 1 && !deferred);
				dma_fence_put(f);
			}
			reclaim();
		}
	}
	assert(allocated == released && !deferred);
	puts("PASS: 30 relay cases: errors, timestamp, registration races and reference ownership");
	return 0;
}
