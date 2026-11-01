#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/limits.h>
#include <linux/debugfs.h>
#include <linux/sched.h>
#include "loonggpu.h"
#include "loonggpu_drm.h"
#include "loonggpu_scheduler_helper.h"

/*
 * Rings
 * Most engines on the GPU are fed via ring buffers.  Ring
 * buffers are areas of GPU accessible memory that the host
 * writes commands into and the GPU reads commands out of.
 * There is a rptr (read pointer) that determines where the
 * GPU is currently reading, and a wptr (write pointer)
 * which determines where the host has written.  When the
 * pointers are equal, the ring is idle.  When the host
 * writes commands to the ring buffer, it increments the
 * wptr.  The GPU then starts fetching commands and executes
 * them until the pointers are equal again.
 */
static int loonggpu_debugfs_ring_init(struct loonggpu_device *adev,
				    struct loonggpu_ring *ring);
static void loonggpu_debugfs_ring_fini(struct loonggpu_ring *ring);

/**
 * loonggpu_ring_is_registered - is this engine part of this device?
 *
 * @ring: ring to test
 *
 * Ring structs live inside struct loonggpu_device and are zeroed memory until
 * the owning IP block calls loonggpu_ring_init(), which is what links the ring
 * into adev->rings[].  The function table is published by the IP block itself,
 * so a non-NULL funcs is not evidence either.  Taking the address of
 * adev->bpipe.ring therefore proves nothing: LG200 has no DPIPE/EPIPE block and
 * LG100 has no BPIPE block at all, so the queue mapper may hand out a ring that
 * was never registered and loonggpu_cs_ib_fill() would dereference a NULL
 * ring->funcs.
 *
 * Registration does not change for the life of the device.  Readiness does, and
 * is a separate question - see loonggpu_ring_check_submit().
 */
bool loonggpu_ring_is_registered(const struct loonggpu_ring *ring)
{
	if (!ring || !ring->adev || !ring->funcs ||
	    ring->idx >= LOONGGPU_MAX_RINGS)
		return false;

	return ring->adev->rings[ring->idx] == ring;
}

/**
 * loonggpu_ring_check_submit - may a *new* submission use this engine now?
 *
 * Existence is not admission.  WAIT_CS and FENCE_STATUS still have to resolve
 * fences published before a ring stopped accepting work, so the queue mapper
 * answers only "does this engine exist" and this function answers "may new work
 * go here", from the submission path.
 *
 * Returns 0 when the ring can take new work, -ENODEV when the engine does not
 * exist on this device, and -EAGAIN when it exists but is reloading or parked
 * for recovery - a retryable answer, deliberately distinct from -ENODEV.
 */
int loonggpu_ring_check_submit(struct loonggpu_ring *ring)
{
	if (!loonggpu_ring_is_registered(ring))
		return -ENODEV;

	if (!READ_ONCE(ring->ready) || READ_ONCE(ring->scheduler_stopped))
		return -EAGAIN;

	return 0;
}

int loonggpu_ring_direct_enter(struct loonggpu_ring *ring)
{
	int r = 0;

	lockdep_assert_held(&ring->adev->lock_reset);
	mutex_lock(&ring->emit_lock);
	/* Parking a scheduler prevents new writers, but does not stop old DMA.
	 * Neither force-completing result fences nor a reset ACK proves that
	 * retained access bundles are safe to overwrite. */
	if (ring->direct_owner ||
	    (!ring->scheduler_frozen && !ring->direct_scheduler_parked) ||
	    loonggpu_fence_count_emitted(ring) ||
	    loonggpu_job_resources_pending(ring))
		r = -EBUSY;
	else
		WRITE_ONCE(ring->direct_owner, current);
	mutex_unlock(&ring->emit_lock);
	return r;
}

void loonggpu_ring_direct_exit(struct loonggpu_ring *ring)
{
	lockdep_assert_held(&ring->adev->lock_reset);
	mutex_lock(&ring->emit_lock);
	if (!WARN_ON_ONCE(ring->direct_owner != current))
		WRITE_ONCE(ring->direct_owner, NULL);
	mutex_unlock(&ring->emit_lock);
}

int loonggpu_ring_test_begin(struct loonggpu_ring *ring)
{
	struct loonggpu_device *adev;
	int r;

	if (!ring || !ring->ready)
		return -ENODEV;
	adev = ring->adev;
	/* The recovery coordinator can lend its lease to nested controls. */
	if (READ_ONCE(ring->direct_owner) == current)
		return 0;
	if (!mutex_trylock(&adev->lock_reset))
		return -EBUSY;
	if (ring->scheduler_frozen || ring->scheduler_stopped ||
	    adev->in_gpu_reset || !lg_ring_sched_thread_avai(ring)) {
		r = -EBUSY;
		goto unlock;
	}
	/* Drain run_job before changing emission ownership. Do not hold the
	 * emit mutex or admission write lock while stopping its worker. */
	lg_ring_sched_thread_park(ring);
	ring->direct_scheduler_parked = true;
	r = loonggpu_ring_direct_enter(ring);
	if (!r)
		return 1; /* This invocation owns park + lock_reset. */
	ring->direct_scheduler_parked = false;
	lg_ring_sched_thread_unpark(ring);
unlock:
	mutex_unlock(&adev->lock_reset);
	return r;
}

void loonggpu_ring_test_end(struct loonggpu_ring *ring, int lease)
{
	if (!lease)
		return;
	loonggpu_ring_direct_exit(ring);
	ring->direct_scheduler_parked = false;
	lg_ring_sched_thread_unpark(ring);
	mutex_unlock(&ring->adev->lock_reset);
}

int loonggpu_ring_test_ring(struct loonggpu_ring *ring)
{
	int lease, r;

	if (!ring || !ring->funcs || !ring->funcs->test_ring)
		return -EOPNOTSUPP;
	lease = loonggpu_ring_test_begin(ring);
	if (lease < 0)
		return lease;
	r = ring->funcs->test_ring(ring);
	loonggpu_ring_test_end(ring, lease);
	return r;
}

static int loonggpu_ring_run_ib_test(struct loonggpu_ring *ring, long timeout,
				   int (*test)(struct loonggpu_ring *, long))
{
	int lease, r;

	if (!ring || !ring->funcs || !test)
		return -EOPNOTSUPP;
	lease = loonggpu_ring_test_begin(ring);
	if (lease < 0)
		return lease;
	r = test(ring, timeout);
	loonggpu_ring_test_end(ring, lease);
	return r;
}

int loonggpu_ring_test_ib(struct loonggpu_ring *ring, long timeout)
{
	return loonggpu_ring_run_ib_test(ring, timeout,
					 ring && ring->funcs ? ring->funcs->test_ib : NULL);
}

int loonggpu_ring_test_xdma(struct loonggpu_ring *ring, long timeout)
{
	return loonggpu_ring_run_ib_test(ring, timeout,
					 ring && ring->funcs ? ring->funcs->test_xdma : NULL);
}

int loonggpu_ring_test_bpipe(struct loonggpu_ring *ring, long timeout)
{
	return loonggpu_ring_run_ib_test(ring, timeout,
					 ring && ring->funcs ? ring->funcs->test_bpipe : NULL);
}

int loonggpu_ring_test_cs(struct loonggpu_ring *ring, long timeout)
{
	return loonggpu_ring_run_ib_test(ring, timeout,
					 ring && ring->funcs ? ring->funcs->test_cs : NULL);
}

int loonggpu_ring_test_tl_ib(struct loonggpu_ring *ring, long timeout)
{
	return loonggpu_ring_run_ib_test(ring, timeout,
					 ring && ring->funcs ? ring->funcs->test_tl_ib : NULL);
}

struct dma_fence *loonggpu_ring_credit_fence(struct loonggpu_ring *ring)
{
	struct dma_fence *fence = NULL;
	u32 seq;

	/* prepare_job may return this dependency without dequeuing/failing the
	 * job. run_job errors are terminal on drm_sched, not a retry protocol. */
	mutex_lock(&ring->emit_lock);
	if (loonggpu_fence_count_emitted(ring) >= ring->submission_limit) {
		seq = (u32)atomic_read(&ring->fence_drv.last_seq) + 1;
		rcu_read_lock();
		fence = dma_fence_get_rcu_safe(&ring->fence_drv.fences[
			seq & ring->fence_drv.num_fences_mask]);
		rcu_read_unlock();
	}
	mutex_unlock(&ring->emit_lock);
	return fence;
}

/**
 * loonggpu_ring_publish_owner - record who owns the current frame
 *
 * @ring: ring
 * @task: the task that just took the frame (alive by construction)
 *
 * The diagnostic must not read a task_struct whose lifetime it does not hold,
 * so the identity is copied here and read back with a sequence guard.
 */
void loonggpu_ring_publish_owner(struct loonggpu_ring *ring,
				 struct task_struct *task)
{
	struct loonggpu_ring_owner snapshot = { .valid = task != NULL };

	if (!ring || !task)
		return;

	snapshot.pid = task->pid;
	get_task_comm(snapshot.comm, task);

	WRITE_ONCE(ring->frame_owner_seq, ring->frame_owner_seq + 1);
	ring->frame_owner_snapshot = snapshot;
	WRITE_ONCE(ring->frame_owner_seq, ring->frame_owner_seq + 1);
}

/**
 * loonggpu_ring_owner_snapshot - copy the published owner identity
 *
 * @ring: ring
 * @out: destination
 *
 * Returns false when no owner was ever published.  A reader that races an update
 * retries; the publisher only runs while it owns the ring, so this terminates.
 */
bool loonggpu_ring_owner_snapshot(struct loonggpu_ring *ring,
				  struct loonggpu_ring_owner *out)
{
	unsigned int attempt, seq;

	if (!ring || !out)
		return false;

	for (attempt = 0; attempt < 4; attempt++) {
		seq = READ_ONCE(ring->frame_owner_seq);
		if (seq & 1)
			continue;
		*out = ring->frame_owner_snapshot;
		if (seq == READ_ONCE(ring->frame_owner_seq))
			return out->valid;
	}

	/* An owner that never stops changing is still worth reporting, but say so
	 * rather than pretending the copy is consistent. */
	out->valid = false;
	snprintf(out->comm, sizeof(out->comm), "(changing)");
	out->pid = 0;
	return false;
}

/**
 * loonggpu_ring_alloc - stage space for one frame in the ring buffer
 *
 * @ring: loonggpu_ring structure holding ring information
 * @ndw: number of dwords to allocate in the ring buffer
 * @owner: which kind of caller is taking the frame
 *
 * Allocate @ndw dwords of the ring budget to the caller.  The dwords are staged
 * and only become visible to the GPU when loonggpu_ring_commit() publishes the
 * complete frame.
 * Returns 0 on success, error on failure.
 */
int loonggpu_ring_alloc(struct loonggpu_ring *ring, unsigned ndw,
			enum loonggpu_emit_owner owner)
{
	unsigned in_flight;

	/* Report a recursive begin rather than deadlocking on this task's frame. */
	if (READ_ONCE(ring->frame_owner) == current)
		return -EDEADLK;
	mutex_lock(&ring->emit_lock);
	if ((owner == LOONGGPU_EMIT_DIRECT && ring->direct_owner != current) ||
	    (owner == LOONGGPU_EMIT_SCHEDULER && ring->direct_owner) ||
	    (owner != LOONGGPU_EMIT_DIRECT && owner != LOONGGPU_EMIT_SCHEDULER)) {
		mutex_unlock(&ring->emit_lock);
		return -EBUSY;
	}
	if (WARN_ON_ONCE(!ring->frame_dw)) {
		mutex_unlock(&ring->emit_lock);
		return -ENOMEM;
	}
	if (WARN_ON_ONCE(ring->pending_seq_valid)) {
		mutex_unlock(&ring->emit_lock);
		return -EBUSY;
	}
	/* GFX rptr is a lazy writeback, so it cannot prove byte-level free
	 * space. Every writer consumes the same bounded scheduler credit. */
	in_flight = loonggpu_fence_count_emitted(ring);
	/* A sequence that appears to run backwards means reset/fence state is
	 * not a valid capacity observation. Fail closed until recovery rebuilds it. */
	if ((s32)(READ_ONCE(ring->fence_drv.sync_seq) -
		  (u32)atomic_read(&ring->fence_drv.last_seq)) < 0) {
		mutex_unlock(&ring->emit_lock);
		return -EIO;
	}
	if (in_flight >= ring->submission_limit) {
		mutex_unlock(&ring->emit_lock);
		return -EBUSY;
	}
	/* Align requested size with padding so unlock_commit can
	 * pad safely */
	if (ndw > UINT_MAX - ring->funcs->align_mask) {
		mutex_unlock(&ring->emit_lock);
		return -EOVERFLOW;
	}
	ndw = (ndw + ring->funcs->align_mask) & ~ring->funcs->align_mask;

	/* Reject an allocation larger than the maximum for one submission. */
	if (WARN_ON_ONCE(ndw > ring->max_dw)) {
		mutex_unlock(&ring->emit_lock);
		return -ENOMEM;
	}

	ring->count_dw = ndw;
	ring->overflow_dw = 0;
	ring->frame_used = 0;
	ring->wptr_old = ring->wptr;
	ring->ctx_old = ring->current_ctx;
	WRITE_ONCE(ring->frame_owner, current);
	/* Copy the identity while the owner is provably alive - it is the task
	 * running this alloc - so the watchdog never has to follow a pointer
	 * that commit or undo may never get to clear. */
	loonggpu_ring_publish_owner(ring, current);

	if (ring->funcs->begin_use)
		ring->funcs->begin_use(ring);

	return 0;
}

/** loonggpu_ring_insert_nop - insert NOP packets
 *
 * @ring: loonggpu_ring structure holding ring information
 * @count: the number of NOP packets to insert
 *
 * This is the generic insert_nop function for rings except XDMA
 */
void loonggpu_ring_insert_nop(struct loonggpu_ring *ring, uint32_t count)
{
	u32 i;

	for (i = 0; i < count; i++)
		loonggpu_ring_write(ring, ring->funcs->nop);
}

/** loonggpu_ring_generic_pad_ib - pad IB with NOP packets
 *
 * @ring: loonggpu_ring structure holding ring information
 * @ib: IB to add NOP packets to
 *
 * This is the generic pad_ib function for rings except XDMA
 */
void loonggpu_ring_generic_pad_ib(struct loonggpu_ring *ring, struct loonggpu_ib *ib)
{
	while (ib->length_dw & ring->funcs->align_mask)
		ib->ptr[ib->length_dw++] = ring->funcs->nop;
}

/**
 * loonggpu_ring_commit - tell the GPU to execute the new commands on the ring
 *
 * @ring: loonggpu_ring structure holding ring information
 *
 * Returns 0 only after publishing a complete frame; an overflow cancels its
 * unexposed fence and returns -ENOSPC to the submitting job.
 */
int loonggpu_ring_commit(struct loonggpu_ring *ring)
{
	uint32_t count, i;
	bool arm_watch = ring->pending_seq_valid;

	if (WARN_ON_ONCE(READ_ONCE(ring->frame_owner) != current))
		return -EPERM;

	/*
	 * A frame that over-ran its budget is not published.  Every dword past
	 * the budget was dropped by loonggpu_ring_write(), so what is in the
	 * ring now is a truncated command stream; advancing wptr would hand the
	 * GPU a packet with missing operands and advance into space nobody
	 * reserved.  Roll back exactly like loonggpu_ring_undo() does, cancel
	 * the unpublished fence, and return an immediate error.
	 */
	if (unlikely(ring->overflow_dw))
		goto overflow;

	/* Pad to match the fetch size.  The padding itself consumes the same
	 * reservation and must be part of the final capacity check. */
	count = ring->funcs->align_mask + 1 -
		(ring->wptr & ring->funcs->align_mask);
	count %= ring->funcs->align_mask + 1;
	ring->funcs->insert_nop(ring, count);
	if (unlikely(ring->overflow_dw))
		goto overflow;
	if (WARN_ON_ONCE(ring->frame_used > ring->frame_capacity ||
	    ((ring->wptr - ring->wptr_old) & ring->ptr_mask) !=
		   ring->frame_used))
		goto overflow;

	/* All emitters and padding succeeded.  Make this sequence observable
	 * before the GPU sees the new wptr, never on a canceled frame.  The
	 * device-visible ring is untouched until this copy of a complete frame. */
	for (i = 0; i < ring->frame_used; ++i)
		ring->ring[(ring->wptr_old + i) & ring->buf_mask] = ring->frame_dw[i];
	loonggpu_fence_publish_pending(ring);
	mb();
	loonggpu_ring_set_wptr(ring);
	ring->frame_used = 0;
	/* Arm while emit_lock still serializes publication against a worker
	 * deciding that the ring is idle.  A continuous stream does not push
	 * the deadline back: only the inactive -> active edge arms the watch. */
	if (ring->ready && arm_watch && !ring->stuck_watch_active) {
		ring->stuck_watch_active = true;
		ring->stuck_watch_wb = le32_to_cpu(ring->adev->wb.wb[ring->fence_offs]);
		mod_delayed_work(system_wq, &ring->stuck_watch,
				 msecs_to_jiffies(1000));
	}

	if (ring->funcs->end_use)
		ring->funcs->end_use(ring);

	loonggpu_ring_lru_touch(ring->adev, ring);
	WRITE_ONCE(ring->frame_owner, NULL);
	mutex_unlock(&ring->emit_lock);
	return 0;

overflow:
	if (!ring->overflow_dw)
		ring->overflow_dw = 1; /* invariant failure, not safe to publish */
	DRM_ERROR("loonggpu: ring %s: frame over-ran its budget by %u dwords (%u frames refused so far); not publishing it\n",
		  ring->name, ring->overflow_dw, ring->overflow_frames + 1);
	ring->overflow_frames++;
	ring->overflow_dw = 0;
	ring->wptr = ring->wptr_old;
	ring->frame_used = 0;
	ring->current_ctx = ring->ctx_old;
	loonggpu_fence_cancel_pending(ring);
	if (ring->funcs->end_use)
		ring->funcs->end_use(ring);
	WRITE_ONCE(ring->frame_owner, NULL);
	mutex_unlock(&ring->emit_lock);
	return -ENOSPC;
}

/**
 * loonggpu_ring_undo - reset the wptr
 *
 * @ring: loonggpu_ring structure holding ring information
 *
 * Reset the driver's copy of the wptr (all asics).
 */
void loonggpu_ring_undo(struct loonggpu_ring *ring)
{
	if (WARN_ON_ONCE(READ_ONCE(ring->frame_owner) != current))
		return;
	ring->wptr = ring->wptr_old;
	ring->frame_used = 0;
	ring->current_ctx = ring->ctx_old;
	loonggpu_fence_cancel_pending(ring);

	if (ring->funcs->end_use)
		ring->funcs->end_use(ring);
	WRITE_ONCE(ring->frame_owner, NULL);
	mutex_unlock(&ring->emit_lock);
}

/**
 * loonggpu_ring_priority_put - restore a ring's priority
 *
 * @ring: loonggpu_ring structure holding the information
 * @priority: target priority
 *
 * Release a request for executing at @priority
 */
void loonggpu_ring_priority_put(struct loonggpu_ring *ring,
			      enum drm_sched_priority priority)
{
	int i;

	if (!ring->funcs->set_priority)
		return;

	if (atomic_dec_return(&ring->num_jobs[priority]) > 0)
		return;

	/* no need to restore if the job is already at the lowest priority */
	if (priority == DRM_SCHED_PRIORITY_NORMAL)
		return;

	mutex_lock(&ring->priority_mutex);
	/* something higher prio is executing, no need to decay */
	if (ring->priority > priority)
		goto out_unlock;

	/* decay priority to the next level with a job available */
#if !defined(LG_DRM_SCHED_PRIORITY_MIN)
	for (i = priority; i <= LG_DRM_SCHED_PRIORITY_LOW; i++) {
#else
	for (i = priority; i >= LG_DRM_SCHED_PRIORITY_LOW; i--) {
#endif
		if (i == DRM_SCHED_PRIORITY_NORMAL
				|| atomic_read(&ring->num_jobs[i])) {
			ring->priority = i;
			ring->funcs->set_priority(ring, i);
			break;
		}
	}

out_unlock:
	mutex_unlock(&ring->priority_mutex);
}

/**
 * loonggpu_ring_priority_get - change the ring's priority
 *
 * @ring: loonggpu_ring structure holding the information
 * @priority: target priority
 *
 * Request a ring's priority to be raised to @priority (refcounted).
 */
void loonggpu_ring_priority_get(struct loonggpu_ring *ring,
			      enum drm_sched_priority priority)
{
	if (!ring->funcs->set_priority)
		return;

	if (atomic_inc_return(&ring->num_jobs[priority]) <= 0)
		return;

	mutex_lock(&ring->priority_mutex);
	if (priority <= ring->priority)
		goto out_unlock;

	ring->priority = priority;
	ring->funcs->set_priority(ring, priority);

out_unlock:
	mutex_unlock(&ring->priority_mutex);
}

/**
 * loonggpu_ring_init - init driver ring struct.
 *
 * @adev: loonggpu_device pointer
 * @ring: loonggpu_ring structure holding ring information
 * @max_dw: maximum number of dw for ring alloc
 * @irq_src: interrupt source of this ring
 * @irq_type: interrupt type of this ring
 *
 * Initialize the driver information for the selected ring (all asics).
 * Returns 0 on success, error on failure.
 */
int loonggpu_ring_init(struct loonggpu_device *adev, struct loonggpu_ring *ring,
		     unsigned max_dw, struct loonggpu_irq_src *irq_src,
		     unsigned irq_type)
{
	int r, i;
	int sched_hw_submission = loonggpu_sched_hw_submission;

	if (ring->adev == NULL) {
		if (adev->num_rings >= LOONGGPU_MAX_RINGS)
			return -EINVAL;

		ring->adev = adev;
		mutex_init(&ring->emit_lock);
		spin_lock_init(&ring->access_lock);
		INIT_LIST_HEAD(&ring->access_resources);
		spin_lock_init(&ring->submit_log_lock);
		ring->idx = adev->num_rings++;
		adev->rings[ring->idx] = ring;
		r = loonggpu_fence_driver_init_ring(ring, sched_hw_submission);
		if (r)
			return r;
	}

	r = loonggpu_device_wb_get(adev, &ring->rptr_offs);
	if (r) {
		dev_err(adev->dev, "(%d) ring rptr_offs wb alloc failed\n", r);
		return r;
	}

	r = loonggpu_device_wb_get(adev, &ring->wptr_offs);
	if (r) {
		dev_err(adev->dev, "(%d) ring wptr_offs wb alloc failed\n", r);
		return r;
	}

	r = loonggpu_device_wb_get(adev, &ring->fence_offs);
	if (r) {
		dev_err(adev->dev, "(%d) ring fence_offs wb alloc failed\n", r);
		return r;
	}

	r = loonggpu_device_wb_get(adev, &ring->cond_exe_offs);
	if (r) {
		dev_err(adev->dev, "(%d) ring cond_exec_polling wb alloc failed\n", r);
		return r;
	}
	ring->cond_exe_gpu_addr = adev->wb.gpu_addr + (ring->cond_exe_offs * 4);
	ring->cond_exe_cpu_addr = &adev->wb.wb[ring->cond_exe_offs];
	/* always set cond_exec_polling to CONTINUE */
	*ring->cond_exe_cpu_addr = 1;
	if (sched_hw_submission <= 0 || !max_dw ||
	    max_dw > UINT_MAX / 4 / sched_hw_submission)
		return -EINVAL;
	if (ring->frame_capacity < max_dw) {
		u32 *new_frame = kcalloc(max_dw, sizeof(*new_frame), GFP_KERNEL);
		if (!new_frame)
			return -ENOMEM;
		kfree(ring->frame_dw);
		ring->frame_dw = new_frame;
		ring->frame_capacity = max_dw;
	}

	r = loonggpu_fence_driver_start_ring(ring, irq_src, irq_type);
	if (r) {
		dev_err(adev->dev, "failed initializing fences (%d).\n", r);
		return r;
	}

	ring->ring_size = roundup_pow_of_two(max_dw * 4 * sched_hw_submission);

	ring->buf_mask = ring->ring_size/4 - 1;
	ring->ptr_mask = ring->funcs->support_64bit_ptrs ?
		0xffffffffffffffff : ring->buf_mask;
	/* Allocate ring buffer */
	if (ring->ring_obj == NULL) {
		r = loonggpu_bo_create_kernel(adev, ring->ring_size + ring->funcs->extra_dw, PAGE_SIZE,
					    LOONGGPU_GEM_DOMAIN_GTT,
					    &ring->ring_obj,
					    &ring->gpu_addr,
					    (void **)&ring->ring);
		if (r) {
			dev_err(adev->dev, "(%d) ring create failed\n", r);
			return r;
		}
		loonggpu_ring_clear_ring(ring);
	}

	ring->max_dw = max_dw;
	ring->submission_limit = sched_hw_submission;
	ring->priority = DRM_SCHED_PRIORITY_NORMAL;
	mutex_init(&ring->priority_mutex);
	INIT_DELAYED_WORK(&ring->stuck_watch, loonggpu_ring_stuck_watch);
	ring->stuck_watch_active = false;
	ring->stuck_watch_wb = 0;
	atomic_long_set(&ring->stuck_dump_last, 0);
	INIT_LIST_HEAD(&ring->lru_list);
	loonggpu_ring_lru_touch(adev, ring);

	for (i = 0; i < LG_DRM_SCHED_PRIORITY_MAX; ++i)
		atomic_set(&ring->num_jobs[i], 0);

	if (loonggpu_debugfs_ring_init(adev, ring)) {
		DRM_ERROR("Failed to register debugfs file for rings !\n");
	}

	return 0;
}

/**
 * loonggpu_ring_fini - tear down the driver ring struct.
 *
 * @ring: loonggpu_ring structure holding ring information
 *
 * Tear down the driver information for the selected ring (all asics).
 */
void loonggpu_ring_fini(struct loonggpu_ring *ring)
{
	ring->ready = false;
	ring->scheduler_stopped = false;

	cancel_delayed_work_sync(&ring->stuck_watch);
	kfree(ring->frame_dw);
	ring->frame_dw = NULL;
	ring->frame_capacity = 0;

	/* Not to finish a ring which is not initialized */
	if (!(ring->adev) || !(ring->adev->rings[ring->idx]))
		return;

	loonggpu_device_wb_free(ring->adev, ring->rptr_offs);
	loonggpu_device_wb_free(ring->adev, ring->wptr_offs);

	loonggpu_device_wb_free(ring->adev, ring->cond_exe_offs);
	loonggpu_device_wb_free(ring->adev, ring->fence_offs);

	loonggpu_bo_free_kernel(&ring->ring_obj,
			      &ring->gpu_addr,
			      (void **)&ring->ring);

	loonggpu_debugfs_ring_fini(ring);

	dma_fence_put(ring->vmid_wait);
	ring->vmid_wait = NULL;
	ring->me = 0;

	ring->adev->rings[ring->idx] = NULL;
}

static void loonggpu_ring_lru_touch_locked(struct loonggpu_device *adev,
					 struct loonggpu_ring *ring)
{
	/* list_move_tail handles the case where ring isn't part of the list */
	list_move_tail(&ring->lru_list, &adev->ring_lru_list);
}

static bool loonggpu_ring_is_blacklisted(struct loonggpu_ring *ring,
				       int *blacklist, int num_blacklist)
{
	int i;

	for (i = 0; i < num_blacklist; i++) {
		if (ring->idx == blacklist[i])
			return true;
	}

	return false;
}

/**
 * loonggpu_ring_lru_get - get the least recently used ring for a HW IP block
 *
 * @adev: loonggpu_device pointer
 * @type: loonggpu_ring_type enum
 * @blacklist: blacklisted ring ids array
 * @num_blacklist: number of entries in @blacklist
 * @lru_pipe_order: find a ring from the least recently used pipe
 * @ring: output ring
 *
 * Retrieve the loonggpu_ring structure for the least recently used ring of
 * a specific IP block (all asics).
 * Returns 0 on success, error on failure.
 */
int loonggpu_ring_lru_get(struct loonggpu_device *adev, int type,
			int *blacklist,	int num_blacklist,
			bool lru_pipe_order, struct loonggpu_ring **ring)
{
	struct loonggpu_ring *entry;

	/* List is sorted in LRU order, find first entry corresponding
	 * to the desired HW IP */
	*ring = NULL;
	spin_lock(&adev->ring_lru_list_lock);
	list_for_each_entry(entry, &adev->ring_lru_list, lru_list) {
		if (entry->funcs->type != type)
			continue;

		if (loonggpu_ring_is_blacklisted(entry, blacklist, num_blacklist))
			continue;

		if (!*ring) {
			*ring = entry;

			/* the first match is the least recently used one */
			if (!lru_pipe_order)
				break;
		}

		/* Move all rings on the same pipe to the end of the list */
		if (entry->pipe == (*ring)->pipe)
			loonggpu_ring_lru_touch_locked(adev, entry);
	}

	/* Move the ring found above to the end of the list */
	if (*ring)
		loonggpu_ring_lru_touch_locked(adev, *ring);

	spin_unlock(&adev->ring_lru_list_lock);

	if (!*ring) {
		DRM_ERROR("Ring LRU contains no entries for ring type:%d\n", type);
		return -EINVAL;
	}

	return 0;
}

/**
 * loonggpu_ring_lru_touch - mark a ring as recently being used
 *
 * @adev: loonggpu_device pointer
 * @ring: ring to touch
 *
 * Move @ring to the tail of the lru list
 */
void loonggpu_ring_lru_touch(struct loonggpu_device *adev, struct loonggpu_ring *ring)
{
	spin_lock(&adev->ring_lru_list_lock);
	loonggpu_ring_lru_touch_locked(adev, ring);
	spin_unlock(&adev->ring_lru_list_lock);
}

/**
 * loonggpu_ring_emit_reg_write_reg_wait_helper - ring helper
 *
 * @ring: loonggpu_ring structure holding ring information
 * @reg0: register to write
 * @reg1: register to wait on
 * @ref: reference value to write/wait on
 * @mask: mask to wait on
 *
 * Helper for rings that don't support write and wait in a
 * single oneshot packet.
 */
void loonggpu_ring_emit_reg_write_reg_wait_helper(struct loonggpu_ring *ring,
						uint32_t reg0, uint32_t reg1,
						uint32_t ref, uint32_t mask)
{
	loonggpu_ring_emit_wreg(ring, reg0, ref);
	loonggpu_ring_emit_reg_wait(ring, reg1, mask, mask);
}

/*
 * Debugfs info
 */
#if defined(CONFIG_DEBUG_FS)

/* Layout of file is 12 bytes consisting of
 * - rptr
 * - wptr
 * - driver's copy of wptr
 *
 * followed by n-words of ring data
 */
static ssize_t loonggpu_debugfs_ring_read(struct file *f, char __user *buf,
					size_t size, loff_t *pos)
{
	struct loonggpu_ring *ring = file_inode(f)->i_private;
	int r, i;
	uint32_t value, result, early[3];

	if (*pos & 3 || size & 3)
		return -EINVAL;

	result = 0;

	if (*pos < 12) {
		early[0] = loonggpu_ring_get_rptr(ring) & ring->buf_mask;
		early[1] = loonggpu_ring_get_wptr(ring) & ring->buf_mask;
		early[2] = ring->wptr & ring->buf_mask;
		for (i = *pos / 4; i < 3 && size; i++) {
			r = put_user(early[i], (uint32_t *)buf);
			if (r)
				return r;
			buf += 4;
			result += 4;
			size -= 4;
			*pos += 4;
		}
	}

	while (size) {
		if (*pos >= (ring->ring_size + 12))
			return result;

		value = ring->ring[(*pos - 12)/4];
		r = put_user(value, (uint32_t *)buf);
		if (r)
			return r;
		buf += 4;
		result += 4;
		size -= 4;
		*pos += 4;
	}

	return result;
}

static const struct file_operations loonggpu_debugfs_ring_fops = {
	.owner = THIS_MODULE,
	.read = loonggpu_debugfs_ring_read,
	.llseek = default_llseek
};

#endif

static int loonggpu_debugfs_ring_init(struct loonggpu_device *adev,
				    struct loonggpu_ring *ring)
{
#if defined(CONFIG_DEBUG_FS)
	struct drm_minor *minor = adev->ddev->primary;
	struct dentry *ent, *root = minor->debugfs_root;
	char name[32];

	sprintf(name, "loonggpu_ring_%s", ring->name);

	ent = debugfs_create_file(name,
				  S_IFREG | S_IRUGO, root,
				  ring, &loonggpu_debugfs_ring_fops);
	if (!ent)
		return -ENOMEM;

	i_size_write(ent->d_inode, ring->ring_size + 12);
	ring->ent = ent;
#endif
	return 0;
}

static void loonggpu_debugfs_ring_fini(struct loonggpu_ring *ring)
{
#if defined(CONFIG_DEBUG_FS)
	debugfs_remove(ring->ent);
#endif
}
