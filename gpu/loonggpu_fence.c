// SPDX-License-Identifier: MIT
#include <linux/dma-fence.h>
#include <linux/jiffies.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>

#include "loonggpu_drv.h"
#include "loonggpu_fence.h"
#include "loonggpu_ring.h"

static const char *loonggpu_fence_get_driver_name(struct dma_fence *f)
{
	return "loonggpu";
}

static const char *loonggpu_fence_get_timeline_name(struct dma_fence *f)
{
	struct loonggpu_fence *fence = to_loonggpu_fence(f);
	struct loonggpu_ring *ring = fence->ring;

	return loonggpu_ring_name(ring);
}

static const struct dma_fence_ops loonggpu_fence_ops = {
	.get_driver_name = loonggpu_fence_get_driver_name,
	.get_timeline_name = loonggpu_fence_get_timeline_name,
	/* base is the first member; use the core's RCU-safe default release. */
};

int loonggpu_fence_driver_init(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;

	drv->context = dma_fence_context_alloc(1);

	atomic_set(&drv->last_seq, 0);
	drv->sync_seq = 0;
	drv->cpu_addr = ring->wb;
	drv->gpu_addr = ring->wb_gpu_addr;
	spin_lock_init(&drv->process_lock);
	INIT_LIST_HEAD(&drv->fences);

	return 0;
}

void loonggpu_fence_driver_fini(struct loonggpu_ring *ring)
{
#ifdef __KERNEL__
	loonggpu_fence_force_complete_source(ring, -ENODEV,
					      LOONGGPU_FENCE_ERROR_TEARDOWN);
#else
	loonggpu_fence_force_complete(ring, -ENODEV);
#endif
	/* Readers of the pre-signal ops may still use the ring's timeline name. */
	synchronize_rcu();
}

/* Allocate before changing mappings, without reserving a hardware sequence. */
struct loonggpu_fence *loonggpu_fence_alloc(void)
{
	return kzalloc_obj(struct loonggpu_fence, GFP_KERNEL);
}

/*
 * Arm only when the frame is ready to publish. Allocations may occur in any
 * order; the hardware sequence must follow emit_lock's submission order.
 */
struct dma_fence *loonggpu_fence_arm(struct loonggpu_ring *ring,
				    struct loonggpu_fence *fence)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	unsigned long flags;

	lockdep_assert_held(&ring->emit_lock);
	fence->ring = ring;
	fence->seqno = ++drv->sync_seq;
#ifdef __KERNEL__
	fence->error_source = LOONGGPU_FENCE_ERROR_NONE;
#endif

	dma_fence_init(&fence->base, &loonggpu_fence_ops, NULL,
		       drv->context, fence->seqno);

	/* The process lock serializes list changes with completion IRQs. */
	spin_lock_irqsave(&drv->process_lock, flags);
	list_add_tail(&fence->link, &drv->fences);
	spin_unlock_irqrestore(&drv->process_lock, flags);

	return &fence->base;
}

/* The completion list owns the returned reference; callers take their own. */
struct dma_fence *loonggpu_fence_create(struct loonggpu_ring *ring)
{
	struct loonggpu_fence *fence = loonggpu_fence_alloc();

	if (!fence)
		return NULL;
	return loonggpu_fence_arm(ring, fence);
}

struct dma_fence *loonggpu_fence_emit(struct loonggpu_ring *ring)
{
	/* run_job must transfer a caller reference to the DRM scheduler. */
	return dma_fence_get(loonggpu_fence_create(ring));
}

void loonggpu_fence_process(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	struct loonggpu_fence *fence, *tmp;
	unsigned long flags;
	u32 seq;

	if (!drv->cpu_addr)
		return;

	/*
	 * The IH (hardirq), the per-job WB fallback (workqueue) and the
	 * timeout/reset path can call this and force_complete() concurrently; the
	 * list walk below deletes and frees entries, so it needs its own irq-safe
	 * lock. Each exported fence retains its own lock after ring teardown.
	 * Without it two callers passed the seq check and walked the same list,
	 * corrupting it and double-putting fences (fence-fallback-review P1-1/P1-2).
	 */
	spin_lock_irqsave(&drv->process_lock, flags);
	if (!drv->cpu_addr) {
		spin_unlock_irqrestore(&drv->process_lock, flags);
		return;
	}

	seq = le32_to_cpu(READ_ONCE(*drv->cpu_addr));
	if ((s32)(seq - atomic_read(&drv->last_seq)) <= 0) {
		spin_unlock_irqrestore(&drv->process_lock, flags);
		return;
	}

	atomic_set(&drv->last_seq, seq);
	list_for_each_entry_safe(fence, tmp, &drv->fences, link) {
		if ((s32)(fence->seqno - seq) > 0)
			break;
		list_del_init(&fence->link);
		dma_fence_signal(&fence->base);
		dma_fence_put(&fence->base);
	}
	spin_unlock_irqrestore(&drv->process_lock, flags);
	/* Publish list removal and finish callbacks before waking waiters. */
	wake_up_all(&ring->fence_wait);
}

#ifdef __KERNEL__
void loonggpu_fence_force_complete_source(
	struct loonggpu_ring *ring, int err,
	enum loonggpu_fence_error_source source)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	struct loonggpu_fence *fence, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&drv->process_lock, flags);
	list_for_each_entry_safe(fence, tmp, &drv->fences, link) {
		list_del_init(&fence->link);
		fence->error_source = source;
		dma_fence_set_error(&fence->base, err);
		dma_fence_signal(&fence->base);
		dma_fence_put(&fence->base);
	}
	spin_unlock_irqrestore(&drv->process_lock, flags);
	wake_up_all(&ring->fence_wait);
}

enum loonggpu_fence_error_source
loonggpu_fence_error_source(struct loonggpu_device *adev, struct dma_fence *fence)
{
	const struct loonggpu_ring *rings[] = {
		&adev->gpipe, &adev->cpipe, &adev->bpipe, &adev->xdma,
	};
	const struct dma_fence_ops *ops;
	unsigned int i;

	if (!fence)
		return LOONGGPU_FENCE_ERROR_NONE;
	ops = rcu_access_pointer(fence->ops);
	if (ops && ops != &loonggpu_fence_ops)
		return LOONGGPU_FENCE_ERROR_NONE;

	/* A nonzero context owns ring-fence allocations even after teardown.
	 * The core can detach ops on signal, and WB storage has its own lifetime. */
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		u64 context = READ_ONCE(rings[i]->fence_drv.context);

		if (context && context == fence->context)
			return READ_ONCE(to_loonggpu_fence(fence)->error_source);
	}
	return LOONGGPU_FENCE_ERROR_NONE;
}
#else
void loonggpu_fence_force_complete(struct loonggpu_ring *ring, int err)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	struct loonggpu_fence *fence, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&drv->process_lock, flags);
	list_for_each_entry_safe(fence, tmp, &drv->fences, link) {
		list_del_init(&fence->link);
		dma_fence_set_error(&fence->base, err);
		dma_fence_signal(&fence->base);
		dma_fence_put(&fence->base);
	}
	spin_unlock_irqrestore(&drv->process_lock, flags);
	wake_up_all(&ring->fence_wait);
}
#endif

/* The caller holds emit_lock, so sync_seq cannot change while waiting. */
static int loonggpu_fence_drain_status(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&drv->process_lock, flags);
	if (!list_empty(&drv->fences))
		ret = -EBUSY;
	else if ((u32)atomic_read(&drv->last_seq) != drv->sync_seq)
		/* Forced error completion does not advance the hardware sequence. */
		ret = -EIO;
	else
		ret = 0;
	spin_unlock_irqrestore(&drv->process_lock, flags);
	return ret;
}

int loonggpu_fence_wait_empty(struct loonggpu_ring *ring,
			     unsigned int timeout_ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);
	unsigned long remaining;
	int ret;

	lockdep_assert_held(&ring->emit_lock);
	if (!ring->fence_drv.cpu_addr)
		return -ENODEV;

	for (;;) {
		/* Bounded WB fallback also covers maintenance without a job timer. */
		loonggpu_fence_process(ring);
		ret = loonggpu_fence_drain_status(ring);
		if (ret != -EBUSY)
			return ret;
		remaining = deadline - jiffies;
		if ((long)remaining <= 0)
			return -ETIMEDOUT;
		wait_event_timeout(ring->fence_wait,
				   loonggpu_fence_drain_status(ring) != -EBUSY,
				   min(remaining, msecs_to_jiffies(5)));
	}
}
