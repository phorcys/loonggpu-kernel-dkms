#include "loonggpu.h"

static void loonggpu_sa_bo_remove_locked(struct loonggpu_sa_bo *sa_bo);
static void loonggpu_sa_bo_try_free(struct loonggpu_sa_manager *sa_manager);

int loonggpu_sa_bo_manager_init(struct loonggpu_device *adev,
			      struct loonggpu_sa_manager *sa_manager,
			      unsigned size, u32 align, u32 domain)
{
	int i, r;

	init_waitqueue_head(&sa_manager->wq);
	sa_manager->bo = NULL;
	sa_manager->size = size;
	sa_manager->domain = domain;
	sa_manager->align = align;
	sa_manager->hole = &sa_manager->olist;
	INIT_LIST_HEAD(&sa_manager->olist);
	for (i = 0; i < LOONGGPU_SA_NUM_FENCE_LISTS; ++i)
		INIT_LIST_HEAD(&sa_manager->flist[i]);

	r = loonggpu_bo_create_kernel(adev, size, align, domain, &sa_manager->bo,
				&sa_manager->gpu_addr, &sa_manager->cpu_ptr);
	if (r) {
		dev_err(adev->dev, "(%d) failed to allocate bo for manager\n", r);
		return r;
	}

	memset(sa_manager->cpu_ptr, 0, sa_manager->size);
	return r;
}

void loonggpu_sa_bo_manager_fini(struct loonggpu_device *adev,
					struct loonggpu_sa_manager *sa_manager)
{
	struct loonggpu_sa_bo *sa_bo, *tmp;

	if (sa_manager->bo == NULL) {
		dev_err(adev->dev, "no bo for sa manager\n");
		return;
	}

	if (!list_empty(&sa_manager->olist)) {
		sa_manager->hole = &sa_manager->olist,
		loonggpu_sa_bo_try_free(sa_manager);
		if (!list_empty(&sa_manager->olist)) {
			dev_err(adev->dev, "sa_manager is not empty, clearing anyway\n");
		}
	}
	list_for_each_entry_safe(sa_bo, tmp, &sa_manager->olist, olist) {
		loonggpu_sa_bo_remove_locked(sa_bo);
	}

	loonggpu_bo_free_kernel(&sa_manager->bo, &sa_manager->gpu_addr, &sa_manager->cpu_ptr);
	sa_manager->size = 0;
}

static void loonggpu_sa_bo_remove_locked(struct loonggpu_sa_bo *sa_bo)
{
	struct loonggpu_sa_manager *sa_manager = sa_bo->manager;
	if (sa_manager->hole == &sa_bo->olist) {
		sa_manager->hole = sa_bo->olist.prev;
	}
	list_del_init(&sa_bo->olist);
	list_del_init(&sa_bo->flist);
	dma_fence_put(sa_bo->fence);
	kfree(sa_bo);
}

static void loonggpu_sa_bo_try_free(struct loonggpu_sa_manager *sa_manager)
{
	struct loonggpu_sa_bo *sa_bo, *tmp;

	if (sa_manager->hole->next == &sa_manager->olist)
		return;

	sa_bo = list_entry(sa_manager->hole->next, struct loonggpu_sa_bo, olist);
	list_for_each_entry_safe_from(sa_bo, tmp, &sa_manager->olist, olist) {
		if (sa_bo->fence == NULL ||
		    !dma_fence_is_signaled(sa_bo->fence)) {
			return;
		}
		loonggpu_sa_bo_remove_locked(sa_bo);
	}
}

static inline unsigned loonggpu_sa_bo_hole_soffset(struct loonggpu_sa_manager *sa_manager)
{
	struct list_head *hole = sa_manager->hole;

	if (hole != &sa_manager->olist) {
		return list_entry(hole, struct loonggpu_sa_bo, olist)->eoffset;
	}
	return 0;
}

static inline unsigned loonggpu_sa_bo_hole_eoffset(struct loonggpu_sa_manager *sa_manager)
{
	struct list_head *hole = sa_manager->hole;

	if (hole->next != &sa_manager->olist) {
		return list_entry(hole->next, struct loonggpu_sa_bo, olist)->soffset;
	}
	return sa_manager->size;
}

static bool loonggpu_sa_bo_try_alloc(struct loonggpu_sa_manager *sa_manager,
				   struct loonggpu_sa_bo *sa_bo,
				   unsigned size, unsigned align)
{
	unsigned soffset, eoffset, wasted;

	soffset = loonggpu_sa_bo_hole_soffset(sa_manager);
	eoffset = loonggpu_sa_bo_hole_eoffset(sa_manager);
	wasted = (align - (soffset % align)) % align;

	if ((eoffset - soffset) >= (size + wasted)) {
		soffset += wasted;

		sa_bo->manager = sa_manager;
		sa_bo->soffset = soffset;
		sa_bo->eoffset = soffset + size;
		list_add(&sa_bo->olist, sa_manager->hole);
		INIT_LIST_HEAD(&sa_bo->flist);
		sa_manager->hole = &sa_bo->olist;
		return true;
	}
	return false;
}

static bool loonggpu_sa_bo_next_hole(struct loonggpu_sa_manager *sa_manager,
				   struct dma_fence **fences,
				   unsigned *tries)
{
	struct loonggpu_sa_bo *best_bo = NULL;
	unsigned i, soffset, best, tmp;

	/* if hole points to the end of the buffer */
	if (sa_manager->hole->next == &sa_manager->olist) {
		/* try again with its beginning */
		sa_manager->hole = &sa_manager->olist;
		return true;
	}

	soffset = loonggpu_sa_bo_hole_soffset(sa_manager);
	/* Offsets are counted from the hole, so a block before it counts as a
	 * pool length further on and best starts past any real distance. */
	best = sa_manager->size * 2;
	/* Walk the fence lists and pick the sa_bo closest after the hole. */
	for (i = 0; i < LOONGGPU_SA_NUM_FENCE_LISTS; ++i) {
		struct loonggpu_sa_bo *sa_bo;

		fences[i] = NULL;

		if (list_empty(&sa_manager->flist[i]))
			continue;

		sa_bo = list_first_entry(&sa_manager->flist[i],
					 struct loonggpu_sa_bo, flist);

		if (!dma_fence_is_signaled(sa_bo->fence)) {
			fences[i] = sa_bo->fence;
			continue;
		}

		/* limit the number of tries each ring gets */
		if (tries[i] > 2) {
			continue;
		}

		tmp = sa_bo->soffset;
		if (tmp < soffset) {
			/* wrap around, pretend it's after */
			tmp += sa_manager->size;
		}
		tmp -= soffset;
		if (tmp < best) {
			/* this sa bo is the closest one */
			best = tmp;
			best_bo = sa_bo;
		}
	}

	if (best_bo) {
		uint32_t idx = best_bo->fence->context;

		idx %= LOONGGPU_SA_NUM_FENCE_LISTS;
		++tries[idx];
		sa_manager->hole = best_bo->olist.prev;

		/* Signalled, so it can be released here. */
		loonggpu_sa_bo_remove_locked(best_bo);
		return true;
	}
	return false;
}

/**
 * loonggpu_sa_bo_manager_retire_all - release every sub-allocation at once
 * @sa_manager: the pool
 * @unsignaled: out, how many of them were still waiting on a fence
 *
 * The allocator only reclaims forward from its hole, and it stops at the first
 * block whose fence has not signalled - that is what a bump allocator over one
 * buffer has to do.  After a reset that pins the pool: the IB storage of the
 * epoch the reset removed is handed back against fences the removed ring
 * position can never signal, no later allocation gets past them, and the
 * recovery's own control test then fails for want of its own storage.
 *
 * This releases all of it.  The caller must have proof that the owning epoch is
 * gone; the fences are put, never signalled, because a client waits on its
 * access fence and that one is retired separately.
 *
 * Returns the number of blocks released.
 */
unsigned loonggpu_sa_bo_manager_retire_all(struct loonggpu_sa_manager *sa_manager,
					   unsigned *unsignaled)
{
	struct loonggpu_sa_bo *sa_bo, *tmp;
	unsigned freed = 0, live = 0;

	spin_lock(&sa_manager->wq.lock);
	list_for_each_entry_safe(sa_bo, tmp, &sa_manager->olist, olist) {
		if (sa_bo->fence && !dma_fence_is_signaled(sa_bo->fence))
			live++;
		loonggpu_sa_bo_remove_locked(sa_bo);
		freed++;
	}
	/* try_alloc()/try_free() index from the hole; the list is empty now. */
	sa_manager->hole = &sa_manager->olist;
	spin_unlock(&sa_manager->wq.lock);

	if (unsignaled)
		*unsignaled = live;
	return freed;
}

int loonggpu_sa_bo_new(struct loonggpu_sa_manager *sa_manager,
		     struct loonggpu_sa_bo **sa_bo,
		     unsigned size, unsigned align)
{
	struct dma_fence *fences[LOONGGPU_SA_NUM_FENCE_LISTS];
	unsigned tries[LOONGGPU_SA_NUM_FENCE_LISTS];
	int i, r;
	if (!sa_bo)
		return -EINVAL;
	*sa_bo = NULL;
	if (!size || !align || !is_power_of_2(align))
		return -EINVAL;

	if (WARN_ON_ONCE(align > sa_manager->align))
		return -EINVAL;

	if (WARN_ON_ONCE(size > sa_manager->size))
		return -EINVAL;

	*sa_bo = kmalloc(sizeof(struct loonggpu_sa_bo), GFP_KERNEL);
	if (!(*sa_bo))
		return -ENOMEM;
	(*sa_bo)->manager = sa_manager;
	(*sa_bo)->fence = NULL;
	INIT_LIST_HEAD(&(*sa_bo)->olist);
	INIT_LIST_HEAD(&(*sa_bo)->flist);

	spin_lock(&sa_manager->wq.lock);
	do {
		for (i = 0; i < LOONGGPU_SA_NUM_FENCE_LISTS; ++i)
			tries[i] = 0;

		do {
			loonggpu_sa_bo_try_free(sa_manager);

			if (loonggpu_sa_bo_try_alloc(sa_manager, *sa_bo,
						   size, align)) {
				spin_unlock(&sa_manager->wq.lock);
				return 0;
			}

			/* Try to skip over the allocations in front of the hole. */
		} while (loonggpu_sa_bo_next_hole(sa_manager, fences, tries));

		/* An error-completed job can retain its SA storage until a proven
		 * quiesce, and many callers hold BO reservations while they wait,
		 * so blocking here can park recovery behind those same
		 * reservations for good.  Exhaustion is admission backpressure,
		 * never completion evidence: report it and let the caller unwind
		 * before it arms a scheduler job. */
		r = -ENOSPC;

	} while (!r);

	spin_unlock(&sa_manager->wq.lock);
	kfree(*sa_bo);
	*sa_bo = NULL;
	return r;
}

void loonggpu_sa_bo_free(struct loonggpu_device *adev, struct loonggpu_sa_bo **sa_bo,
		       struct dma_fence *fence)
{
	struct loonggpu_sa_manager *sa_manager;

	if (sa_bo == NULL || *sa_bo == NULL) {
		return;
	}

	sa_manager = (*sa_bo)->manager;
	spin_lock(&sa_manager->wq.lock);
	if (fence && !dma_fence_is_signaled(fence)) {
		uint32_t idx;

		(*sa_bo)->fence = dma_fence_get(fence);
		idx = fence->context % LOONGGPU_SA_NUM_FENCE_LISTS;
		list_add_tail(&(*sa_bo)->flist, &sa_manager->flist[idx]);
	} else {
		loonggpu_sa_bo_remove_locked(*sa_bo);
	}
	wake_up_all_locked(&sa_manager->wq);
	spin_unlock(&sa_manager->wq.lock);
	*sa_bo = NULL;
}

#if defined(CONFIG_DEBUG_FS)

void loonggpu_sa_bo_dump_debug_info(struct loonggpu_sa_manager *sa_manager,
				  struct seq_file *m)
{
	struct loonggpu_sa_bo *i;
	unsigned total = 0, unsignaled = 0, free_bytes = 0, used_bytes = 0;

	spin_lock(&sa_manager->wq.lock);
	list_for_each_entry(i, &sa_manager->olist, olist) {
		total++;
		used_bytes += i->eoffset - i->soffset;
		if (i->fence && !dma_fence_is_signaled(i->fence))
			unsignaled++;
		uint64_t soffset = i->soffset + sa_manager->gpu_addr;
		uint64_t eoffset = i->eoffset + sa_manager->gpu_addr;
		if (&i->olist == sa_manager->hole) {
			seq_printf(m, ">");
		} else {
			seq_printf(m, " ");
		}
		seq_printf(m, "[0x%010llx 0x%010llx] size %8lld",
			   soffset, eoffset, eoffset - soffset);

		/*
		 * Whether the fence has signalled tells the two reasons an
		 * allocation can fail apart: a pool whose blocks are waiting on
		 * fences that will still signal, and a pool pinned by the epoch a
		 * reset removed.
		 */
		if (i->fence)
			seq_printf(m, " protected by 0x%016llx on context %llu%s",
				   (u64)i->fence->seqno, i->fence->context,
				   dma_fence_is_signaled(i->fence) ? " signalled" : "");

		seq_printf(m, "\n");
	}
	free_bytes = sa_manager->size - used_bytes;
	seq_printf(m, "summary: %u block(s) of %u bytes; %u used, %u free; %u waiting on an unsignalled fence\n",
		   total, sa_manager->size, used_bytes, free_bytes, unsignaled);
	spin_unlock(&sa_manager->wq.lock);
}
#endif
