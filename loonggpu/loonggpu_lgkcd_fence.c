/*
 * Copyright 2016-2018 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include <linux/dma-fence.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/stacktrace.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sched/mm.h>
#include "loonggpu_lgkcd.h"
#include "kcd_svm.h"

static const struct dma_fence_ops lgkcd_fence_ops;
static atomic_t fence_seq = ATOMIC_INIT(0);

/*
 * Eviction fence
 *
 * A KCD submission runs on a user queue, so a BO can only be evicted if every
 * user queue of its process is evicted; all BOs of a process share one eviction
 * fence.  When TTM is short of memory it asks
 * ttm_device_funcs->eviction_valuable() whether a BO may be evicted: false for
 * a BO of the faulting process, true otherwise.
 *
 * An evictable BO then moves through loonggpu_bo_move() and
 * loonggpu_copy_buffer(), which queue a scheduler job and a fence callback that
 * runs enable_signaling() once the BO is free to move.  enable_signaling()
 * quiesces the user queues from a work item, signals the fence, and arms the
 * delayed restore work.
 */

struct loonggpu_lgkcd_fence *loonggpu_lgkcd_fence_create(u64 context,
				struct mm_struct *mm,
				struct svm_range_bo *svm_bo)
{
	struct loonggpu_lgkcd_fence *fence;

	fence = kzalloc(sizeof(*fence), GFP_KERNEL);
	if (fence == NULL)
		return NULL;

	/* This reference gets released in lgkcd_fence_release */
	mmgrab(mm);
	fence->mm = mm;
	get_task_comm(fence->timeline_name, current);
	spin_lock_init(&fence->lock);
	fence->svm_bo = svm_bo;
	dma_fence_init(&fence->base, &lgkcd_fence_ops, &fence->lock,
		   context, atomic_inc_return(&fence_seq));

	return fence;
}

struct loonggpu_lgkcd_fence *to_loonggpu_lgkcd_fence(struct dma_fence *f)
{
	struct loonggpu_lgkcd_fence *fence;

	if (!f)
		return NULL;

	fence = container_of(f, struct loonggpu_lgkcd_fence, base);
	if (fence && f->ops == &lgkcd_fence_ops)
		return fence;

	return NULL;
}

static const char *lgkcd_fence_get_driver_name(struct dma_fence *f)
{
	return "loonggpu_lgkcd_fence";
}

static const char *lgkcd_fence_get_timeline_name(struct dma_fence *f)
{
	struct loonggpu_lgkcd_fence *fence = to_loonggpu_lgkcd_fence(f);

	return fence->timeline_name;
}

/**
 * lgkcd_fence_enable_signaling - called when TTM wants to evict a KCD BO
 *
 * @f: the fence to enable signalling for
 *
 * Returns true when the fence is already signalled, otherwise schedules the
 * work item that evicts the process's user queues and signals it.
 */
static bool lgkcd_fence_enable_signaling(struct dma_fence *f)
{
	struct loonggpu_lgkcd_fence *fence = to_loonggpu_lgkcd_fence(f);

	if (!fence)
		return false;

	if (dma_fence_is_signaled(f))
		return true;

	if (!fence->svm_bo) {
		if (!kgd2kcd_schedule_evict_and_restore_process(fence->mm, f))
			return true;
	} else {
		if (!svm_range_schedule_evict_svm_bo(fence))
			return true;
	}
	return false;
}

/**
 * lgkcd_fence_release - callback that the fence can be freed
 *
 * @f: dma_fence
 *
 * Called when the reference count drops to zero: drops the mm_struct reference
 * and frees the fence through RCU.
 */
static void lgkcd_fence_release(struct dma_fence *f)
{
	struct loonggpu_lgkcd_fence *fence = to_loonggpu_lgkcd_fence(f);

	if (WARN_ON(!fence))
		return; /* Not an loonggpu_lgkcd_fence */

	mmdrop(fence->mm);
	kfree_rcu(f, rcu);
}

/**
 * lgkcd_fence_check_mm - check whether @mm may evict @f
 *
 * @f: [IN] fence
 * @mm: [IN] mm that needs to be verified
 *
 * Returns true when @mm is the one the fence belongs to, false otherwise.  A
 * fence for an SVM BO answers false: those BOs support VRAM overcommitment.
 */
bool lgkcd_fence_check_mm(struct dma_fence *f, struct mm_struct *mm)
{
	struct loonggpu_lgkcd_fence *fence = to_loonggpu_lgkcd_fence(f);

	if (!fence)
		return false;
	else if (fence->mm == mm  && !fence->svm_bo)
		return true;

	return false;
}

static const struct dma_fence_ops lgkcd_fence_ops = {
	.get_driver_name = lgkcd_fence_get_driver_name,
	.get_timeline_name = lgkcd_fence_get_timeline_name,
	.enable_signaling = lgkcd_fence_enable_signaling,
	.release = lgkcd_fence_release,
};
