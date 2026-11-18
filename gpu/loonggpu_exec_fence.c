// SPDX-License-Identifier: MIT
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "loonggpu_exec_fence.h"
#include "loonggpu_vm.h"

/* No pointer to a job, queue, scheduler or device survives in this allocation. */
struct loonggpu_exec_fence {
	struct dma_fence base;
	struct dma_fence_cb callback;
	struct work_struct signal_work;
	struct workqueue_struct *signal_wq;
	ktime_t timestamp;
	struct loonggpu_vm_wait_state *wait_state;
	u32 range_count;
	struct loonggpu_vm_exec_range ranges[];
};

static const char *loonggpu_exec_fence_driver(struct dma_fence *fence)
{
	return "loonggpu";
}

static const char *loonggpu_exec_fence_timeline(struct dma_fence *fence)
{
	return "exec";
}

static const struct dma_fence_ops loonggpu_exec_fence_ops = {
	.get_driver_name = loonggpu_exec_fence_driver,
	.get_timeline_name = loonggpu_exec_fence_timeline,
	/* Default release/wait permit core ops detachment after completion. */
};

struct dma_fence *loonggpu_exec_fence_alloc_scoped(u64 context,
				const struct loonggpu_vm_exec_scope *scope)
{
	struct loonggpu_exec_fence *done;
	u32 count = scope ? scope->count : 0;

	done = kzalloc(struct_size(done, ranges, count), GFP_KERNEL);
	if (!done)
		return NULL;
	done->range_count = count;
	if (count)
		memcpy(done->ranges, scope->ranges, count * sizeof(*done->ranges));
	/* The core's inline lock and default RCU free share this allocation. */
	dma_fence_init64(&done->base, &loonggpu_exec_fence_ops, NULL, context, 0);
	return &done->base;
}

struct dma_fence *loonggpu_exec_fence_alloc(u64 context)
{
	return loonggpu_exec_fence_alloc_scoped(context, NULL);
}

/* The caller holds a reference taken from this VM's EXEC ticket list.
 * Its copied VA intervals outlive both the scheduler job and the queue. */
bool loonggpu_exec_fence_affected(struct dma_fence *fence,
				  const struct drm_loonggpu_vm_bind_op *ops,
				  u32 count)
{
	struct loonggpu_exec_fence *done =
		container_of(fence, struct loonggpu_exec_fence, base);

	if (!done->range_count)
		return true;
	for (u32 i = 0; i < count; i++) {
		if (ops[i].op == DRM_LOONGGPU_VM_BIND_OP_MAP)
			continue;
		for (u32 j = 0; j < done->range_count; j++) {
			const struct loonggpu_vm_exec_range *r = &done->ranges[j];

			if (r->addr < ops[i].addr + ops[i].range &&
			    ops[i].addr < r->addr + r->range)
				return true;
		}
	}
	return false;
}

static void loonggpu_exec_fence_signal_work(struct work_struct *work)
{
	struct loonggpu_exec_fence *done =
		container_of(work, struct loonggpu_exec_fence, signal_work);
	struct loonggpu_vm_wait_state *state = done->wait_state;
	int error = done->base.error;
	bool cookie = dma_fence_begin_signalling();

	done->wait_state = NULL;
	dma_fence_signal_timestamp(&done->base, done->timestamp);
	loonggpu_vm_wait_source_end(state, error);
	dma_fence_end_signalling(cookie);
	dma_fence_put(&done->base);
}

static void loonggpu_exec_fence_done(struct dma_fence *parent,
				    struct dma_fence_cb *callback)
{
	struct loonggpu_exec_fence *done =
		container_of(callback, struct loonggpu_exec_fence, callback);
	struct workqueue_struct *wq = done->signal_wq;
	int error = READ_ONCE(parent->error);

	/* Hardware completion can hold the ring fence and scheduler fence locks
	 * here. Run external callbacks outside that entire chain. The callback
	 * reference transfers to the worker even for an already-signalled parent. */
	/* Dispatch can invalidate an accepted snapshot after publication.
	 * Report a terminal cancellation on the external fence. */
	if (error == -EAGAIN || error == -ESTALE)
		error = -ECANCELED;
	if (error)
		dma_fence_set_error(&done->base, error);
	done->timestamp = dma_fence_timestamp(parent);
	done->signal_wq = NULL;
	queue_work(wq, &done->signal_work);
}

void loonggpu_exec_fence_arm(struct dma_fence *fence, struct dma_fence *parent,
			     struct loonggpu_vm_wait_state *state,
			     struct workqueue_struct *wq)
{
	struct loonggpu_exec_fence *done =
		container_of(fence, struct loonggpu_exec_fence, base);

	/* Caller holds submit_lock; neither this fence nor the job is published. */
	fence->seqno = parent->seqno;
	loonggpu_vm_wait_source_begin(state);
	done->wait_state = state;
	done->signal_wq = wq;
	INIT_WORK(&done->signal_work, loonggpu_exec_fence_signal_work);
	dma_fence_get(fence);
	/* Valid parent/callback: the only failure is already-signaled (-ENOENT). */
	if (dma_fence_add_callback(parent, &done->callback, loonggpu_exec_fence_done))
		loonggpu_exec_fence_done(parent, &done->callback);
}
