// SPDX-License-Identifier: GPL-2.0
#include "loonggpu.h"

/* This fence has its own allocation. In particular it must NOT own the
 * bundle: BO -> resv -> access fence -> bundle -> BO would be a cycle. The
 * published-ring list and the HW callback own the bundle while DMA may run.
 */
struct loonggpu_access_fence {
	struct dma_fence base;
	spinlock_t lock;
	struct loonggpu_device *adev;
	void *owner;
};

static const char *loonggpu_access_driver_name(struct dma_fence *f)
{
	return "loonggpu";
}

static const char *loonggpu_access_timeline_name(struct dma_fence *f)
{
	return "access_done";
}

static const struct dma_fence_ops loonggpu_access_ops = {
	.get_driver_name = loonggpu_access_driver_name,
	.get_timeline_name = loonggpu_access_timeline_name,
	.release = dma_fence_free,
};

bool loonggpu_is_access_fence(struct dma_fence *fence)
{
	return fence && fence->ops == &loonggpu_access_ops;
}

void *loonggpu_access_fence_owner(struct dma_fence *fence)
{
	return container_of(fence, struct loonggpu_access_fence, base)->owner;
}

bool loonggpu_access_fence_same_dev(struct dma_fence *fence,
				  struct loonggpu_device *adev)
{
	return container_of(fence, struct loonggpu_access_fence, base)->adev == adev;
}

static void loonggpu_job_resources_release_work(struct work_struct *work)
{
	struct loonggpu_job_resources *res =
		container_of(work, struct loonggpu_job_resources, release_work);

	/* BO/TTM teardown may sleep. No callback ever frees BOs in hard IRQ or
	 * while holding the HW fence spinlock.
	 */
	dma_fence_put(res->hw_fence);
	dma_fence_put(res->access_fence);
	for (unsigned i = 0; i < res->num_bos; ++i)
		loonggpu_bo_unref(&res->bos[i]);
	kfree(res->bos);
	if (res->vm_root)
		loonggpu_bo_unref(&res->vm_root);
	if (res->fpriv)
		loonggpu_fpriv_put(res->fpriv);
	kfree(res);
}

static void loonggpu_job_resources_release(struct kref *ref)
{
	struct loonggpu_job_resources *res =
		container_of(ref, struct loonggpu_job_resources, ref);

	schedule_work(&res->release_work);
}

void loonggpu_job_resources_put(struct loonggpu_job_resources *res)
{
	if (res)
		kref_put(&res->ref, loonggpu_job_resources_release);
}

int loonggpu_job_resources_init(struct loonggpu_job *job,
				struct loonggpu_vm *vm)
{
	struct loonggpu_job_resources *res;
	struct loonggpu_access_fence *access;

	res = kzalloc(sizeof(*res), GFP_KERNEL);
	if (!res)
		return -ENOMEM;
	access = kzalloc(sizeof(*access), GFP_KERNEL);
	if (!access) {
		kfree(res);
		return -ENOMEM;
	}
	spin_lock_init(&access->lock);
	access->adev = job->ring ? job->ring->adev
				 : to_loonggpu_ring(job->base.sched)->adev;
	access->owner = LOONGGPU_FENCE_OWNER_UNDEFINED;
	/* A job is not an ordered timeline. Unique contexts prevent reservation
	 * coalescing from dropping an earlier, independently retained access.
	 */
	dma_fence_init(&access->base, &loonggpu_access_ops, &access->lock,
		       dma_fence_context_alloc(1), 1);
	kref_init(&res->ref);
	INIT_WORK(&res->release_work, loonggpu_job_resources_release_work);
	INIT_LIST_HEAD(&res->access_link);
	res->access_fence = &access->base;
	job->resources = res;
	loonggpu_job_resources_set_vm(job, vm);
	return 0;
}

void loonggpu_job_resources_set_vm(struct loonggpu_job *job,
				  struct loonggpu_vm *vm)
{
	struct loonggpu_job_resources *res = job->resources;

	if (!vm || res->vm_identity)
		return;
	res->vm_identity = vm;
	if (vm->root.base.bo)
		res->vm_root = loonggpu_bo_ref(vm->root.base.bo);
	if (vm->fpriv) {
		loonggpu_fpriv_get(vm->fpriv);
		res->fpriv = vm->fpriv;
	}
}

int loonggpu_job_resources_arm(struct loonggpu_job *job)
{
	if (!job->resources || !job->base.s_fence)
		return -EINVAL;
	job->resources->admission_epoch = job->admission_epoch;
	if (job->vm)
		job->vm_required_gen = READ_ONCE(job->vm->pt_gen);
	container_of(job->resources->access_fence, struct loonggpu_access_fence,
		     base)->owner = job->base.s_fence->owner;
	/* Allocation was completed before arm; assigning metadata cannot fail. */
	return 0;
}

static void loonggpu_job_access_signal(struct loonggpu_job_resources *res,
				      int error)
{
	unsigned long flags;
	struct dma_fence *f = res->access_fence;
	struct loonggpu_access_fence *access =
		container_of(f, struct loonggpu_access_fence, base);

	spin_lock_irqsave(&access->lock, flags);
	if (!dma_fence_is_signaled_locked(f)) {
		if (error < 0)
			dma_fence_set_error(f, error);
		dma_fence_signal_locked(f);
	}
	spin_unlock_irqrestore(&access->lock, flags);
}

/* Detach under one lock. Callback and quiesce may race; exactly one owns
 * the published-list reference and signals access.
 */
static bool loonggpu_job_access_detach(struct loonggpu_job_resources *res)
{
	struct loonggpu_ring *ring = res->access_ring;
	unsigned long flags;
	bool detached;

	spin_lock_irqsave(&ring->access_lock, flags);
	detached = res->access_pending;
	if (detached) {
		res->access_pending = false;
		list_del_init(&res->access_link);
	}
	spin_unlock_irqrestore(&ring->access_lock, flags);
	return detached;
}

static void loonggpu_job_access_done(struct dma_fence *f,
				    struct dma_fence_cb *cb)
{
	struct loonggpu_job_resources *res =
		container_of(cb, struct loonggpu_job_resources, access_cb);

	/* The list reference is what the fail-closed policy is made of: only a
	 * clean completion releases it, so an interrupted submission keeps its
	 * BOs, its IB storage and the ring's access list entry alive.
	 *
	 * The fence itself must signal either way.  A fence in a reservation is
	 * a promise that every waiter will be woken; one that can never be
	 * signalled makes the buffer permanently unmappable for the CPU, and a
	 * reset that force-completes a submission is exactly how that happens.
	 * The verdict travels as the fence's error instead (-ECANCELED for a
	 * forced completion), which is what the reuse answer and the kernel's
	 * own waiters can see.  The userspace retirement answer is derived from
	 * the result fence (loonggpu_ctx_fence_status()), so nothing here can
	 * turn a failed submission into a reusable one.
	 */
	if (f->error >= 0 && loonggpu_job_access_detach(res))
		loonggpu_job_resources_put(res); /* list */
	loonggpu_job_access_signal(res, f->error);
	loonggpu_job_resources_put(res); /* callback */
}

void loonggpu_job_resources_publish(struct loonggpu_job *job,
				    struct loonggpu_ring *ring,
				    struct dma_fence *hw_fence)
{
	struct loonggpu_job_resources *res = job->resources;
	unsigned long flags;

	/* Called with emit_lock, before set_wptr can expose this frame. */
	if (WARN_ON_ONCE(res->ever_published))
		return;
	res->ever_published = true;
	res->access_ring = ring;
	res->hw_fence = dma_fence_get(hw_fence);
	kref_get(&res->ref); /* published-list owner */
	spin_lock_irqsave(&ring->access_lock, flags);
	res->access_pending = true;
	list_add_tail(&res->access_link, &ring->access_resources);
	spin_unlock_irqrestore(&ring->access_lock, flags);
	kref_get(&res->ref); /* callback owner */
	if (dma_fence_add_callback(hw_fence, &res->access_cb,
				   loonggpu_job_access_done))
		loonggpu_job_access_done(hw_fence, &res->access_cb);
}

void loonggpu_job_resources_cancel(struct loonggpu_job *job, int error)
{
	if (job->resources && !job->resources->ever_published)
		loonggpu_job_access_signal(job->resources, error);
}

void loonggpu_job_resources_abort(struct loonggpu_job *job, int error)
{
	struct loonggpu_job_resources *res = job->resources;

	/* Only a checked-commit failure may retract publication: no doorbell
	 * was written, so removal of the callback cannot hide real DMA.
	 */
	if (dma_fence_remove_callback(res->hw_fence, &res->access_cb))
		loonggpu_job_resources_put(res); /* callback */
	if (loonggpu_job_access_detach(res)) {
		loonggpu_job_access_signal(res, error);
		loonggpu_job_resources_put(res); /* list */
	}
	res->ever_published = false;
}

/**
 * loonggpu_job_resources_quiesce - drop every bundle admitted up to @epoch
 *
 * @ring: ring whose list is being retired
 * @epoch: the admission epoch sampled before the reset
 *
 * Retire the bundles @ring retained once a reset has run and reported success.
 * Without this the retention policy is not "fail closed until the pipe is
 * proven quiescent" but "fail closed until the next boot": a submission whose
 * hardware fence was force-completed with an error stays on the ring's list for
 * ever, because loonggpu_job_access_done() only detaches on a clean completion,
 * so every fault keeps loonggpu_job_resources_pending() true and the recovery
 * gate can never take its control-test lease.
 *
 * The proof is the weaker one the vendor driver ships with: the reset ran
 * (GPIPE reset with the CP firmware reload, or the full device reset) and
 * reported success, so the CP state and the executing pipes are gone and
 * nothing can start an access from the old epoch afterwards.  A fault then
 * costs the offending client its submission and costs the device nothing.
 *
 * Only call this with @epoch sampled before the reset and only when the reset
 * returned success: bundles admitted afterwards belong to work it never
 * touched.
 */
void loonggpu_job_resources_quiesce(struct loonggpu_ring *ring, u64 epoch)
{
	struct loonggpu_job_resources *res, *next;
	unsigned long flags;
	LIST_HEAD(retired);

	/* Caller must prove this engine can no longer access old-epoch memory.
	 * Scheduler stop, a signalled error fence and reset-return == 0 alone are
	 * not that proof, and no recovery path may call this speculatively.  The
	 * one sanctioned caller is loonggpu_device_gpu_recover(), at the point
	 * where the reset has just returned success and the recovery gate has not
	 * run yet.
	 */
	spin_lock_irqsave(&ring->access_lock, flags);
	list_for_each_entry_safe(res, next, &ring->access_resources, access_link) {
		if (res->admission_epoch <= epoch) {
			res->access_pending = false;
			list_move_tail(&res->access_link, &retired);
		}
	}
	spin_unlock_irqrestore(&ring->access_lock, flags);
	list_for_each_entry_safe(res, next, &retired, access_link) {
		list_del_init(&res->access_link);
		loonggpu_job_access_signal(res, -ECANCELED);
		loonggpu_job_resources_put(res); /* list */
	}
}

/**
 * loonggpu_job_resources_pending - does this ring still hold an unretired bundle?
 *
 * @ring: ring to ask
 *
 * True while any submission on @ring still owns its BOs, its IB storage and its
 * access fence.  It is the admission guard's question, not a diagnosis: a ring
 * that answers true refuses its control-test lease and the recovery gate cannot
 * proceed.
 */
bool loonggpu_job_resources_pending(struct loonggpu_ring *ring)
{
	unsigned long flags;
	bool pending;

	spin_lock_irqsave(&ring->access_lock, flags);
	pending = !list_empty(&ring->access_resources);
	spin_unlock_irqrestore(&ring->access_lock, flags);
	return pending;
}
