#include "loonggpu.h"
#include <drm/drm_auth.h>
#include "loonggpu_sched.h"
#include "loonggpu_scheduler_helper.h"

static int loonggpu_ctx_priority_permit(struct drm_file *filp,
				      enum drm_sched_priority priority)
{
	/* NORMAL and below are accessible by everyone */
#if !defined (LG_DRM_SCHED_PRIORITY_MIN)
	if (priority >= DRM_SCHED_PRIORITY_NORMAL)
#else
	if (priority <= DRM_SCHED_PRIORITY_NORMAL)
#endif
		return 0;

	if (capable(CAP_SYS_NICE))
		return 0;

	if (drm_is_current_master(filp))
		return 0;

	return -EACCES;
}

static int loonggpu_ctx_init(struct loonggpu_device *adev,
			   enum drm_sched_priority priority,
			   struct drm_file *filp,
			   struct loonggpu_ctx *ctx)
{
	unsigned i, j;
	int r;

	if (priority < 0 || priority >= LG_DRM_SCHED_PRIORITY_MAX)
		return -EINVAL;

	r = loonggpu_ctx_priority_permit(filp, priority);
	if (r)
		return r;

	memset(ctx, 0, sizeof(*ctx));
	ctx->adev = adev;
	kref_init(&ctx->refcount);
	spin_lock_init(&ctx->ring_lock);
	ctx->fences = kcalloc(loonggpu_sched_jobs * LOONGGPU_MAX_RINGS,
			      sizeof(struct loonggpu_ctx_fence), GFP_KERNEL);
	if (!ctx->fences)
		return -ENOMEM;

	mutex_init(&ctx->lock);

	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		ctx->rings[i].sequence = 1;
		ctx->rings[i].first_evicted_failure = U64_MAX;
		ctx->rings[i].first_evicted_unretired = U64_MAX;
		ctx->rings[i].retired_upto = 0;
		ctx->rings[i].fences = &ctx->fences[loonggpu_sched_jobs * i];
	}

	ctx->reset_counter = atomic_read(&adev->gpu_reset_counter);
	ctx->reset_epoch = atomic64_read(&adev->reset_epoch);
	ctx->reset_counter_query = ctx->reset_counter;
	ctx->vram_lost_counter = atomic_read(&adev->vram_lost_counter);
	ctx->init_priority = priority;
	ctx->override_priority = LG_DRM_SCHED_PRIORITY_UNSET;

	/* create context entity for each ring */
	for (i = 0; i < adev->num_rings; i++) {
		struct loonggpu_ring *ring = adev->rings[i];
		struct drm_sched_rq *rq;
		struct drm_gpu_scheduler *sched;

		rq = lg_sched_to_sched_rq(&ring->sched, priority);
		sched = &ring->sched;

		r = lg_drm_sched_entity_init(&ctx->rings[i].entity,
						priority, &sched, 1,
						&rq, 1, &ctx->guilty);
		if (r)
			goto failed;
	}

	r = loonggpu_queue_mgr_init(adev, &ctx->queue_mgr);
	if (r)
		goto failed;

	return 0;

failed:
	for (j = 0; j < i; j++)
		drm_sched_entity_destroy(&ctx->rings[j].entity);
	kfree(ctx->fences);
	ctx->fences = NULL;
	return r;
}

static void loonggpu_ctx_fini(struct kref *ref)
{
	struct loonggpu_ctx *ctx = container_of(ref, struct loonggpu_ctx, refcount);
	struct loonggpu_device *adev = ctx->adev;
	unsigned i, j;

	if (!adev)
		return;

	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i)
		for (j = 0; j < loonggpu_sched_jobs; ++j) {
			dma_fence_put(ctx->rings[i].fences[j].result);
			dma_fence_put(ctx->rings[i].fences[j].access);
		}
	kfree(ctx->fences);
	ctx->fences = NULL;

	loonggpu_queue_mgr_fini(adev, &ctx->queue_mgr);

	mutex_destroy(&ctx->lock);

	kfree(ctx);
}

static int loonggpu_ctx_alloc(struct loonggpu_device *adev,
			    struct loonggpu_fpriv *fpriv,
			    struct drm_file *filp,
			    enum drm_sched_priority priority,
			    uint32_t *id)
{
	struct loonggpu_ctx_mgr *mgr = &fpriv->ctx_mgr;
	struct loonggpu_ctx *ctx;
	int r;

	ctx = kmalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_lock(&mgr->lock);
	r = idr_alloc(&mgr->ctx_handles, ctx, 1, 0, GFP_KERNEL);
	if (r < 0) {
		mutex_unlock(&mgr->lock);
		kfree(ctx);
		return r;
	}

	*id = (uint32_t)r;
	r = loonggpu_ctx_init(adev, priority, filp, ctx);
	if (r) {
		idr_remove(&mgr->ctx_handles, *id);
		*id = 0;
		kfree(ctx);
	}
	mutex_unlock(&mgr->lock);
	return r;
}

static void loonggpu_ctx_do_release(struct kref *ref)
{
	struct loonggpu_ctx *ctx;
	u32 i;

	ctx = container_of(ref, struct loonggpu_ctx, refcount);

	for (i = 0; i < ctx->adev->num_rings; i++) {
		drm_sched_entity_destroy(&ctx->rings[i].entity);
	}

	loonggpu_ctx_fini(ref);
}

static int loonggpu_ctx_free(struct loonggpu_fpriv *fpriv, uint32_t id)
{
	struct loonggpu_ctx_mgr *mgr = &fpriv->ctx_mgr;
	struct loonggpu_ctx *ctx;

	mutex_lock(&mgr->lock);
	ctx = idr_remove(&mgr->ctx_handles, id);
	if (ctx)
		kref_put(&ctx->refcount, loonggpu_ctx_do_release);
	mutex_unlock(&mgr->lock);
	return ctx ? 0 : -EINVAL;
}

static int loonggpu_ctx_query(struct loonggpu_device *adev,
			    struct loonggpu_fpriv *fpriv, uint32_t id,
			    union drm_loonggpu_ctx_out *out)
{
	struct loonggpu_ctx *ctx;
	struct loonggpu_ctx_mgr *mgr;
	unsigned reset_counter;

	if (!fpriv)
		return -EINVAL;

	mgr = &fpriv->ctx_mgr;
	mutex_lock(&mgr->lock);
	ctx = idr_find(&mgr->ctx_handles, id);
	if (!ctx) {
		mutex_unlock(&mgr->lock);
		return -EINVAL;
	}

	out->state.flags = 0x0;
	out->state.hangs = 0x0;

	/* determine if a GPU reset has occured since the last call */
	reset_counter = atomic_read(&adev->gpu_reset_counter);
	/* TODO: this should ideally return NO, GUILTY, or INNOCENT. */
	if (ctx->reset_counter_query == reset_counter)
		out->state.reset_status = LOONGGPU_CTX_NO_RESET;
	else
		out->state.reset_status = LOONGGPU_CTX_UNKNOWN_RESET;
	ctx->reset_counter_query = reset_counter;

	mutex_unlock(&mgr->lock);
	return 0;
}

static int loonggpu_ctx_query2(struct loonggpu_device *adev,
	struct loonggpu_fpriv *fpriv, uint32_t id,
	union drm_loonggpu_ctx_out *out)
{
	struct loonggpu_ctx *ctx;
	struct loonggpu_ctx_mgr *mgr;

	if (!fpriv)
		return -EINVAL;

	mgr = &fpriv->ctx_mgr;
	mutex_lock(&mgr->lock);
	ctx = idr_find(&mgr->ctx_handles, id);
	if (!ctx) {
		mutex_unlock(&mgr->lock);
		return -EINVAL;
	}

	out->state.flags = 0x0;
	out->state.hangs = 0x0;

	if (ctx->reset_counter != atomic_read(&adev->gpu_reset_counter))
		out->state.flags |= LOONGGPU_CTX_QUERY2_FLAGS_RESET;

	if (ctx->vram_lost_counter != atomic_read(&adev->vram_lost_counter))
		out->state.flags |= LOONGGPU_CTX_QUERY2_FLAGS_VRAMLOST;

	if (atomic_read(&ctx->guilty))
		out->state.flags |= LOONGGPU_CTX_QUERY2_FLAGS_GUILTY;

	/* The admission half of the flag word comes from the one place that
	 * decides it, so this ioctl and STATE3 cannot disagree about whether the
	 * device is recovering or gone.  It also picks up the quarantine case,
	 * which a hand-built word would miss. */
	out->state.flags |= loonggpu_admission_facts(adev).ctx_flags;

	/* QUERY_STATE2 is sticky with respect to this context's reset epoch; the
	 * reset count is diagnostic and must not be used as a completion sequence. */
	out->state.hangs = atomic_read(&adev->gpu_reset_counter) -
		ctx->reset_counter;

	mutex_unlock(&mgr->lock);
	return 0;
}

int loonggpu_ctx_state3_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_fpriv *fpriv = filp ? filp->driver_priv : NULL;
	struct drm_loonggpu_ctx_state3 *out = data;
	struct loonggpu_ctx *ctx;
	struct loonggpu_ctx_mgr *mgr;

	if (!adev || !fpriv || !out)
		return -EINVAL;

	mgr = &fpriv->ctx_mgr;
	mutex_lock(&mgr->lock);
	ctx = idr_find(&mgr->ctx_handles, out->ctx_id);
	if (!ctx) {
		mutex_unlock(&mgr->lock);
		return -EINVAL;
	}

	/* Do not hold admission while acquiring mgr->lock: another mgr user
	 * can be flushing an entity whose progress requires recovery. */
	down_read(&adev->admission_lock);
	out->flags = 0;
	if (ctx->reset_epoch != atomic64_read(&adev->reset_epoch))
		out->flags |= LOONGGPU_CTX_QUERY2_FLAGS_RESET;
	if (ctx->vram_lost_counter != atomic_read(&adev->vram_lost_counter))
		out->flags |= LOONGGPU_CTX_QUERY2_FLAGS_VRAMLOST;
	if (atomic_read(&ctx->guilty))
		out->flags |= LOONGGPU_CTX_QUERY2_FLAGS_GUILTY;
	out->reset_epoch = atomic64_read(&adev->reset_epoch);
	out->admission_epoch = atomic64_read(&adev->admission_epoch);
	/* State and flags both come from loonggpu_admission_facts(), the same
	 * source QUERY_STATE2 uses: a word built up here could report a device the
	 * reset chain had given up on as "open with a pending recovery". */
	{
		const struct loonggpu_admission_facts facts =
			loonggpu_admission_facts(adev);

		out->admission_state = facts.state;
		out->flags |= facts.ctx_flags;
	}
	/* Do not infer quiescence from admission closure or a pending recovery.
	 * The coordinator has no typed domain evidence yet, so fail closed; the
	 * field stays in the ABI at its current value rather than guessing. */
	out->quiesced_domains = 0;
	out->hangs = min_t(u64, out->reset_epoch - ctx->reset_epoch, U32_MAX);
	out->pad = 0;

	up_read(&adev->admission_lock);
	mutex_unlock(&mgr->lock);
	return 0;
}

/*
 * Mark every context of one PASID guilty.
 *
 * A graphics VM has no graceful fault handler, so an unresolvable fault costs
 * the device a quarantine and a reset, and the offender, which is still
 * running, simply faults again on its next frame and costs another one.  The
 * scheduler already knows what to do with a guilty context -
 * loonggpu_cs_ioctl() refuses it with -ECANCELED - it just has no other way to
 * learn about a fault.
 *
 * Returns the number of contexts marked.
 */
unsigned int
loonggpu_kill_pasid_contexts(struct loonggpu_device *adev, u32 pasid)
{
	struct drm_device *ddev = adev->ddev;
	struct drm_file *file;
	unsigned int marked = 0;

	if (!ddev || !pasid)
		return 0;

	mutex_lock(&ddev->filelist_mutex);
	list_for_each_entry(file, &ddev->filelist, lhead) {
		struct loonggpu_fpriv *fpriv = file->driver_priv;
		struct loonggpu_ctx *ctx;
		int id;

		if (!fpriv || fpriv->vm.pasid != pasid)
			continue;
		mutex_lock(&fpriv->ctx_mgr.lock);
		idr_for_each_entry(&fpriv->ctx_mgr.ctx_handles, ctx, id) {
			atomic_set(&ctx->guilty, 1);
			marked++;
		}
		mutex_unlock(&fpriv->ctx_mgr.lock);
	}
	mutex_unlock(&ddev->filelist_mutex);

	return marked;
}

int loonggpu_ctx_ioctl(struct drm_device *dev, void *data,
		     struct drm_file *filp)
{
	int r;
	uint32_t id;
	enum drm_sched_priority priority;

	union drm_loonggpu_ctx *args = data;
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_fpriv *fpriv = filp->driver_priv;

	r = 0;
	id = args->in.ctx_id;
	r = loonggpu_to_sched_priority(args->in.priority, &priority);

	/* Accept ioctls with garbage in the priority field, for backwards
	 * compatibility */
	if (r == -EINVAL)
		priority = DRM_SCHED_PRIORITY_NORMAL;

	switch (args->in.op) {
	case LOONGGPU_CTX_OP_ALLOC_CTX:
		r = loonggpu_ctx_alloc(adev, fpriv, filp, priority, &id);
		args->out.alloc.ctx_id = id;
		break;
	case LOONGGPU_CTX_OP_FREE_CTX:
		r = loonggpu_ctx_free(fpriv, id);
		break;
	case LOONGGPU_CTX_OP_QUERY_STATE:
		r = loonggpu_ctx_query(adev, fpriv, id, &args->out);
		break;
	case LOONGGPU_CTX_OP_QUERY_STATE2:
		r = loonggpu_ctx_query2(adev, fpriv, id, &args->out);
		break;
	default:
		return -EINVAL;
	}

	return r;
}

struct loonggpu_ctx *loonggpu_ctx_get(struct loonggpu_fpriv *fpriv, uint32_t id)
{
	struct loonggpu_ctx *ctx;
	struct loonggpu_ctx_mgr *mgr;

	if (!fpriv)
		return NULL;

	mgr = &fpriv->ctx_mgr;

	mutex_lock(&mgr->lock);
	ctx = idr_find(&mgr->ctx_handles, id);
	if (ctx)
		kref_get(&ctx->refcount);
	mutex_unlock(&mgr->lock);
	return ctx;
}

int loonggpu_ctx_put(struct loonggpu_ctx *ctx)
{
	if (ctx == NULL)
		return -EINVAL;

	kref_put(&ctx->refcount, loonggpu_ctx_do_release);
	return 0;
}

int loonggpu_ctx_add_fence(struct loonggpu_ctx *ctx, struct loonggpu_ring *ring,
			   struct dma_fence *result, struct dma_fence *access,
			   uint64_t *handler)
{
	struct loonggpu_ctx_ring *cring = &ctx->rings[ring->idx];
	struct loonggpu_ctx_fence old = { 0 };
	uint64_t seq;
	unsigned idx = 0;

	spin_lock(&ctx->ring_lock);
	seq = cring->sequence;
	idx = seq & (loonggpu_sched_jobs - 1);
	old = cring->fences[idx];
	if (old.result)
		BUG_ON(!dma_fence_is_signaled(old.result));

	dma_fence_get(result);
	if (access)
		dma_fence_get(access);

	/*
	 * This slot held the submission loonggpu_sched_jobs before this one,
	 * and that entry is leaving the bounded history now.  Record what its
	 * fences still prove, so the retirement query keeps answering for
	 * sequences that are no longer addressable.  The dirty watermark is
	 * kept ahead of the clean one: a later clean eviction must never vouch
	 * for an earlier dirty entry.
	 */
	if (old.result && seq > loonggpu_sched_jobs) {
		uint64_t evicted = seq - loonggpu_sched_jobs;
		int error = READ_ONCE(old.result->error);

		if (error < 0 && cring->first_evicted_failure == U64_MAX) {
			cring->first_evicted_failure = evicted;
			cring->evicted_error = error;
		}
		if (!old.access || !dma_fence_is_signaled(old.access) ||
		    READ_ONCE(old.access->error) < 0) {
			/* Not drained.  Every entry that leaves here without a
			 * proven drain closes the retirement watermark: "the timer
			 * ended it" is not an observation, so it cannot be treated
			 * as drained just because a later completion might arrive. */
			cring->first_evicted_unretired =
				min(cring->first_evicted_unretired, evicted);
		} else if (cring->retired_upto < evicted) {
			cring->retired_upto = evicted;
		}
	}

	cring->fences[idx].result = result;
	cring->fences[idx].access = access;
	cring->fences[idx].epoch = atomic64_read(&ctx->adev->reset_epoch);
	cring->sequence++;
	spin_unlock(&ctx->ring_lock);

	dma_fence_put(old.result);
	dma_fence_put(old.access);
	if (handler)
		*handler = seq;

	return 0;
}

struct dma_fence *loonggpu_ctx_get_fence(struct loonggpu_ctx *ctx,
				       struct loonggpu_ring *ring, uint64_t seq)
{
	struct loonggpu_ctx_ring *cring = &ctx->rings[ring->idx];
	struct dma_fence *fence;

	spin_lock(&ctx->ring_lock);

	if (seq == ~0ull)
		seq = ctx->rings[ring->idx].sequence - 1;

	if (seq >= cring->sequence) {
		spin_unlock(&ctx->ring_lock);
		return ERR_PTR(-EINVAL);
	}


	if (cring->sequence > loonggpu_sched_jobs &&
	    seq < cring->sequence - loonggpu_sched_jobs) {
		int error = seq >= cring->first_evicted_failure
			? cring->evicted_error : 0;
		spin_unlock(&ctx->ring_lock);
		return error ? ERR_PTR(error) : NULL;
	}

	fence = dma_fence_get(cring->fences[seq & (loonggpu_sched_jobs - 1)].result);
	spin_unlock(&ctx->ring_lock);

	return fence;
}

/*
 * What a submission's completion proved.
 *
 * A fence carries no evidence beyond "signalled" and "signalled with this
 * error", and the error is what separates the two: only a completion the pipe
 * reported arrives without one.
 */
enum loonggpu_fence_evidence {
	LOONGGPU_EVIDENCE_PENDING,	/* not finished */
	LOONGGPU_EVIDENCE_DRAINED,	/* finished, and the pipe said so */
	LOONGGPU_EVIDENCE_FAILED,	/* finished with an error */
};

static enum loonggpu_fence_evidence loonggpu_fence_evidence(bool signalled,
							    int error)
{
	if (!signalled)
		return LOONGGPU_EVIDENCE_PENDING;
	/*
	 * Any error means "this driver does not know the pipe drained it".  The
	 * producers are force-completion after a failed wait (which records
	 * -ETIME) and reset/cancel; the fallback timer only calls
	 * loonggpu_fence_process() and never sets an error, so a signalled fence
	 * carrying one was ended by the driver, not observed by the pipe.
	 *
	 * The confirmation watermark cannot stand in for that observation: it is
	 * an inference about a ring that runs in order, and it must not retire a
	 * submission nobody has seen finish.
	 */
	if (error)
		return LOONGGPU_EVIDENCE_FAILED;
	return LOONGGPU_EVIDENCE_DRAINED;
}

/*
 * May the memory this submission named be handed to someone else, given the
 * fences it still holds?
 *
 * Only one observation authorises it: this submission's own completion,
 * reported by the pipe, with no error attached.  A submission with no access
 * fence cannot prove anything, and a failed one is never retired - a reset
 * stops the engine, but the data it left behind is not something a caller may
 * be told is good.
 */
static bool loonggpu_fence_retired(enum loonggpu_fence_evidence ev,
				   bool has_access)
{
	if (!has_access)
		return false;

	return ev == LOONGGPU_EVIDENCE_DRAINED;
}

/*
 * Watermark decision for a sequence that has aged out of the bounded history.
 *
 * This is the part of the retirement answer that must stay correct after the
 * fences are gone, so it depends on no device state.  The dirty watermark is
 * tested first: a clean eviction that happens later must never vouch for an
 * earlier entry whose access fence did not fire.
 */
static void loonggpu_retirement_evicted(u64 seq, u64 confirmed,
					u64 first_unretired, u64 first_failure,
					int evicted_error, u32 *flags, int *error)
{
	*flags |= LOONGGPU_FENCE_HISTORY_EVICTED;
	if (seq >= first_unretired) {
		if (seq >= first_failure) {
			*flags |= LOONGGPU_FENCE_ERROR;
			*error = evicted_error;
		}
		return;
	}
	if (seq <= confirmed)
		*flags |= LOONGGPU_FENCE_RETIRED;
}

/*
 * Advance the confirmation watermark, under ctx->ring_lock.
 *
 * A ring executes in order, so a completion observed at sequence M proves that
 * every sequence before M drained.  That inference is the whole point: an
 * end-of-pipe interrupt can be lost, and the fallback timer then ends the fence
 * with -ETIME.  "Not observed" is not "not drained", and a submit count is not
 * an observation, so the only sound way to retire such a submission is the next
 * completion the driver does observe.
 *
 * Guarantees, in the order they matter:
 *
 *  - monotone: never moves backwards while the epoch holds, so a caller that
 *    cached it cannot be told an older answer later;
 *  - epoch-scoped: an entry admitted before a reset cannot vouch for the
 *    current device state, and is skipped, not counted;
 *  - never ahead of evidence: a still-running entry stops the walk, because
 *    nothing after it can have been observed;
 *  - bounded: each walk resumes at the last watermark, so a query costs the
 *    entries completed since it, not the whole history.
 */
static u64 loonggpu_ctx_confirm(struct loonggpu_ctx *ctx,
				struct loonggpu_ctx_ring *cring)
{
	u64 claim = max(cring->clean_upto, cring->retired_upto);
	u64 base = cring->sequence > loonggpu_sched_jobs
		   ? cring->sequence - loonggpu_sched_jobs : 0;
	u64 epoch = atomic64_read(&ctx->adev->reset_epoch);
	u64 s = claim + 1;

	/* Never read a slot below the window: it holds a newer sequence now. */
	if (s < base)
		s = base;
	for (; s < cring->sequence; s++) {
		struct loonggpu_ctx_fence *e =
			&cring->fences[s & (loonggpu_sched_jobs - 1)];
		int error;

		if (!e->result) {
			cring->clean_upto = claim;
			return claim;
		}
		if (!dma_fence_is_signaled(e->result))
			break;
		error = READ_ONCE(e->result->error);
		/* A reset starts a new execution timeline.  A completion from the
		 * previous epoch cannot prove that the next entry drained, so stop
		 * the prefix here instead of skipping across the boundary. */
		if (e->epoch != epoch)
			break;
		if (error)
			/* Ended by the driver, not observed by the pipe: it proves
			 * nothing about this submission's drain, so it cannot vouch
			 * for the ones after it either.  Stop here and wait for an
			 * observation that exists. */
			break;
		claim = s;
	}
	cring->clean_upto = claim;
	return claim;
}

/*
 * Retirement: may the memory this submission named be handed to someone else?
 *
 * Two observations answer it and nothing else does: this submission's own
 * completion, or - for an entry that has aged out of the bounded history - a
 * later completion on the same ring, which proves this one drained because a
 * ring runs in order.  'confirmed' carries that second answer so a lost
 * interrupt does not strand the memory for good.
 *
 * Three shapes of answer:
 *
 *   - in the bounded history, the fences decide;
 *   - aged out, the sticky watermarks decide - conservatively in the
 *     direction that costs a wait, never in the direction that loses memory;
 *   - never issued, -EINVAL, the same answer WAIT_CS gives.
 *
 * A failed submission reports ERROR without RETIRED, including when the
 * failure itself aged out of the history.  An entry with no access fence never
 * reports RETIRED: a producer that cannot prove retirement must not authorise
 * reuse.  Never blocks: the caller polls, or calls this once WAIT_CS returned.
 */
int loonggpu_ctx_fence_status(struct loonggpu_ctx *ctx,
			      struct loonggpu_ring *ring, uint64_t seq,
			      struct loonggpu_fence_status *out)
{
	struct loonggpu_device *adev;
	struct loonggpu_ctx_ring *cring;
	struct loonggpu_ctx_fence entry = { 0 };
	u64 confirmed;

	if (!ctx || !ring || !out || ring->idx >= LOONGGPU_MAX_RINGS)
		return -EINVAL;
	adev = ctx->adev;
	cring = &ctx->rings[ring->idx];
	memset(out, 0, sizeof(*out));

	spin_lock(&ctx->ring_lock);
	if (seq == ~0ull)
		seq = cring->sequence - 1;
	if (!seq || seq >= cring->sequence) {
		spin_unlock(&ctx->ring_lock);
		return -EINVAL;
	}
	confirmed = loonggpu_ctx_confirm(ctx, cring);
	out->confirmed = confirmed;
	if (cring->sequence > loonggpu_sched_jobs &&
	    seq < cring->sequence - loonggpu_sched_jobs) {
		/* Evicted: no fences left, only what the watermarks recorded. */
		loonggpu_retirement_evicted(seq, confirmed,
					    cring->first_evicted_unretired,
					    cring->first_evicted_failure,
					    cring->evicted_error,
					    &out->flags, &out->error);
	} else {
		entry = cring->fences[seq & (loonggpu_sched_jobs - 1)];
		if (entry.result)
			dma_fence_get(entry.result);
		if (entry.access)
			dma_fence_get(entry.access);
	}
	spin_unlock(&ctx->ring_lock);

	if (entry.result) {
		/*
		 * One consistent snapshot: ask whether the fence finished first
		 * and only then read the error it finished with.  dma_fence sets
		 * its error before publishing the signal, so an error read after
		 * a positive answer is the final one; reading it first can pair an
		 * old 0 with a later "signalled" and report a failed submission as
		 * drained.
		 */
		bool signalled = dma_fence_is_signaled(entry.result);
		int error = signalled ? READ_ONCE(entry.result->error) : 0;
		enum loonggpu_fence_evidence ev =
			loonggpu_fence_evidence(signalled, error);

		if (ev == LOONGGPU_EVIDENCE_FAILED) {
			out->flags |= LOONGGPU_FENCE_ERROR;
			out->error = error;
		}
		out->seq_epoch = entry.epoch;
		if (loonggpu_fence_retired(ev, entry.access != NULL))
			out->flags |= LOONGGPU_FENCE_RETIRED;
	}

	out->current_epoch = atomic64_read(&adev->reset_epoch);
	if (out->seq_epoch && out->seq_epoch != out->current_epoch)
		out->flags |= LOONGGPU_FENCE_EPOCH_STALE;
	if (ctx->vram_lost_counter != atomic_read(&adev->vram_lost_counter))
		out->flags |= LOONGGPU_FENCE_VRAM_LOST;
	if (atomic_read(&adev->admission_state) == LOONGGPU_ADMISSION_OFFLINE)
		out->flags |= LOONGGPU_FENCE_DEVICE_LOST;

	dma_fence_put(entry.result);
	dma_fence_put(entry.access);
	return 0;
}

int loonggpu_fence_status_ioctl(struct drm_device *dev, void *data,
				struct drm_file *filp)
{
	union drm_loonggpu_fence_status *args = data;
	struct loonggpu_device *adev = dev ? dev->dev_private : NULL;
	struct loonggpu_fpriv *fpriv = filp ? filp->driver_priv : NULL;
	struct loonggpu_fence_status st;
	struct loonggpu_ring *ring = NULL;
	struct loonggpu_ctx *ctx;
	int r;

	if (!adev || !fpriv || !args)
		return -EINVAL;
	/* A future flag must be rejected, not ignored: a caller that asked for
	 * semantics this kernel does not implement must not get an answer that
	 * looks like it did. */
	if (args->in.flags)
		return -EINVAL;

	ctx = loonggpu_ctx_get(fpriv, args->in.ctx_id);
	if (!ctx)
		return -EINVAL;

	r = loonggpu_queue_mgr_map(adev, &ctx->queue_mgr, args->in.ip_type,
				   args->in.ip_instance, args->in.ring, &ring);
	if (!r)
		r = loonggpu_ctx_fence_status(ctx, ring, args->in.seq_no, &st);
	loonggpu_ctx_put(ctx);
	if (r)
		return r;

	memset(args, 0, sizeof(*args));
	args->out.flags = st.flags;
	args->out.error = st.error;
	args->out.seq_epoch = st.seq_epoch;
	args->out.current_epoch = st.current_epoch;
	args->out.confirmed = st.confirmed;
	return 0;
}

void loonggpu_ctx_priority_override(struct loonggpu_ctx *ctx,
				  enum drm_sched_priority priority)
{
	int i;
	struct loonggpu_device *adev = ctx->adev;
	struct drm_sched_entity *entity;
	enum drm_sched_priority ctx_prio;

	ctx->override_priority = priority;

	ctx_prio = (ctx->override_priority == LG_DRM_SCHED_PRIORITY_UNSET) ?
			ctx->init_priority : ctx->override_priority;

	for (i = 0; i < adev->num_rings; i++) {
		entity = &ctx->rings[i].entity;

		drm_sched_entity_set_priority(entity, ctx_prio);
	}
}

int loonggpu_ctx_wait_prev_fence(struct loonggpu_ctx *ctx, unsigned ring_id)
{
	struct loonggpu_ctx_ring *cring = &ctx->rings[ring_id];
	unsigned idx = cring->sequence & (loonggpu_sched_jobs - 1);
	struct dma_fence *other = cring->fences[idx].result;

	if (other) {
		signed long r;
		r = dma_fence_wait(other, true);
		if (r < 0) {
			if (r != -ERESTARTSYS)
				DRM_ERROR("Error (%ld) waiting for fence!\n", r);

			return r;
		}
	}

	return 0;
}

void loonggpu_ctx_mgr_init(struct loonggpu_ctx_mgr *mgr)
{
	mutex_init(&mgr->lock);
	idr_init(&mgr->ctx_handles);
}

void loonggpu_ctx_mgr_entity_flush(struct loonggpu_ctx_mgr *mgr)
{
	struct loonggpu_ctx *ctx;
	struct idr *idp;
	uint32_t id, i;
	long max_wait = MAX_WAIT_SCHED_ENTITY_Q_EMPTY;

	idp = &mgr->ctx_handles;

	mutex_lock(&mgr->lock);
	idr_for_each_entry(idp, ctx, id) {

		if (!ctx->adev) {
			mutex_unlock(&mgr->lock);
			return;
		}

		for (i = 0; i < ctx->adev->num_rings; i++) {
			max_wait = drm_sched_entity_flush(&ctx->rings[i].entity,
							  max_wait);
		}
	}
	mutex_unlock(&mgr->lock);
}

void loonggpu_ctx_mgr_entity_fini(struct loonggpu_ctx_mgr *mgr)
{
	struct loonggpu_ctx *ctx;
	struct idr *idp;
	uint32_t id, i;

	idp = &mgr->ctx_handles;

	idr_for_each_entry(idp, ctx, id) {

		if (!ctx->adev)
			return;

		for (i = 0; i < ctx->adev->num_rings; i++) {
			/*
			 * Wait for the ring's in-flight jobs before the entity goes
			 * away: drm_sched_entity_fini() only kills the entity and
			 * stops the scheduler from touching it, while the wait lives
			 * in drm_sched_entity_flush().  The caller is
			 * loonggpu_driver_postclose_kms(), which runs this before
			 * loonggpu_vm_fini() frees the page tables, so a client that
			 * dies with work still queued would otherwise leave that work
			 * walking page tables that are already gone.
			 *
			 * Flush unconditionally: whether the context is the last
			 * holder decides only whether the entity may be destroyed
			 * here, not whether its queued work has to retire first.
			 *
			 * The wait is bounded for the reason loonggpu_vm_fini()
			 * documents: an unbounded wait in driver context is how a
			 * caller ends up unkillable in D state.  A timeout is logged
			 * and the entity is killed as before, so a wedged pipe still
			 * tears down.
			 */
			const long budget = msecs_to_jiffies(10000);
			long left = drm_sched_entity_flush(&ctx->rings[i].entity,
							   budget);

			/*
			 * drm_sched_entity_flush() returns the time left from the
			 * budget.  The full budget means nothing was queued (it bails
			 * out early when the entity has no runqueue work), zero means
			 * it waited the whole budget with work still outstanding, and
			 * anything in between means it waited and drained.  Only the
			 * zero case is worth reporting.
			 */
			if (left == 0)
				DRM_ERROR("ring %u: queued work still outstanding after %u ms\n",
					  i, jiffies_to_msecs(budget));
			if (kref_read(&ctx->refcount) == 1)
				drm_sched_entity_fini(&ctx->rings[i].entity);
			else
				DRM_ERROR("ctx %p is still alive\n", ctx);
		}
	}
}

void loonggpu_ctx_mgr_fini(struct loonggpu_ctx_mgr *mgr)
{
	struct loonggpu_ctx *ctx;
	struct idr *idp;
	uint32_t id;

	loonggpu_ctx_mgr_entity_fini(mgr);

	idp = &mgr->ctx_handles;

	idr_for_each_entry(idp, ctx, id) {
		if (kref_put(&ctx->refcount, loonggpu_ctx_fini) != 1)
			DRM_ERROR("ctx %p is still alive\n", ctx);
	}

	idr_destroy(&mgr->ctx_handles);
	mutex_destroy(&mgr->lock);
}
