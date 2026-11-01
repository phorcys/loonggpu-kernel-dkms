#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <drm/drm_drv.h>
#include <drm/gpu_scheduler.h>
#include "loonggpu.h"
#include "loonggpu_trace.h"
#include "loonggpu_helper.h"
#include "loonggpu_recovery.h"
#if defined(LG_DRM_DRM_BUDDY_H_PRESENT)
#include <linux/xarray.h>
#endif

extern int loonggpu_stuck_dump;

/**
 * loonggpu_task_state_by_pid - the run state of a task, by pid, without its pointer
 *
 * @pid: pid recorded when the frame was taken
 *
 * The stuck-frame watchdog holds no reference on the task that took the frame,
 * so following the recorded task_struct pointer would be a use-after-free.
 * Asking by pid is the supported way: the object is RCU-protected while the pid
 * exists, and a task that has gone answers '?' instead of being read.
 */
static char loonggpu_task_state_by_pid(pid_t pid)
{
	struct task_struct *task;
	char state = '?';

	if (pid <= 0)
		return '-';

	rcu_read_lock();
	task = pid_task(find_vpid(pid), PIDTYPE_PID);
	if (task)
		state = task_state_to_char(task);
	rcu_read_unlock();

	return state;
}

/*
 * Answer "where did the command processor stop, and whose work was it doing?",
 * read-only.  A ring timeout on this part has no protection fault behind it -
 * the fences simply stop retiring - and the ring holds only 16 frames, so the
 * evidence has a short life.  The watchdog below asks this question every
 * second while a fence is outstanding.
 *
 * A moving writeback word means the CP is executing; a static one with sync_seq
 * ahead of last_seq means the frame before it never finished.  The wptr tail,
 * the read pointer, the submit log and vmid_pgd then say where it stopped, what
 * it was fetching, and which page directory it was walking - a fetch through
 * the wrong table stalls exactly like this, with no fault interrupt.
 *
 * Nothing here writes to the device: re-poking wptr would race a commit in
 * flight and publish a half-built frame.
 */
void loonggpu_ring_dump_stuck(struct loonggpu_ring *ring, u32 seq)
{
	struct loonggpu_device *adev = ring->adev;
	u32 rptr_wb, rptr_reg = 0, hw_wptr, sw_wptr, fence, fence2, rptr2;
	u32 tail_wptr = 0;
	typeof(ring->submit_log[0]) oldest_submit = { 0 };
	u32 tail_dw[128];
	unsigned long flags;
	unsigned int i, oldest = 0;
	bool have_oldest = false;
	bool have_tail = false;
	const u32 mask = ring->buf_mask;

	if (!ring->ready)
		return;

	/*
	 * One dump per 20 s.  A stalled ring keeps the watchdog armed, and a
	 * second copy of the same window tells nobody anything.
	 */
	{
		unsigned long now = jiffies;
		unsigned long previous = atomic_long_read(&ring->stuck_dump_last);

		for (;;) {
			if (previous && time_before(now, previous + 20 * HZ))
				return;
			unsigned long observed = atomic_long_cmpxchg(
				&ring->stuck_dump_last, previous, now);
			if (observed == previous)
				break;
			previous = observed;
		}
	}

	rptr_wb = (u32)ring->funcs->get_rptr(ring);
	if (ring->funcs->type == LOONGGPU_RING_TYPE_GFX)
		rptr_reg = RREG32(LOONGGPU_LG2XX_GPIPE_CB_RPTR_OFFSET);
	hw_wptr = (u32)ring->funcs->get_wptr(ring);
	sw_wptr = lower_32_bits(ring->wptr);
	fence = le32_to_cpu(adev->wb.wb[ring->fence_offs]);

	dev_err(adev->dev,
		"stuck: ring=%s seq=%u rptr_wb=%u rptr_reg=0x%x hw_wptr=%u sw_wptr=%u fence_wb=%u last_seq=%u sync_seq=%u fence_gpu=0x%llx mask=%u\n",
		ring->name, seq, rptr_wb, rptr_reg, hw_wptr, sw_wptr, fence,
		atomic_read(&ring->fence_drv.last_seq),
		ring->fence_drv.sync_seq,
		(unsigned long long)ring->fence_drv.gpu_addr, mask);

	if (!seq)
		seq = atomic_read(&ring->fence_drv.last_seq) + 1;

	/*
	 * The oldest submission that has not retired.  hw_submission is 2, so
	 * usually exactly one; the log is scanned instead of trusting an index
	 * because the timeout path and the watchdog arrive at different times.
	 */
	spin_lock_irqsave(&ring->submit_log_lock, flags);
	for (i = 0; i < LOONGGPU_RING_SUBMIT_LOG; i++) {
		const u32 s = ring->submit_log[i].seq;

		if (!s || (s32)(s - seq) < 0)
			continue;
		if (!have_oldest || (s32)(s - oldest) < 0) {
			oldest = s;
			have_oldest = true;
			oldest_submit = ring->submit_log[i];
		}
	}
	spin_unlock_irqrestore(&ring->submit_log_lock, flags);

	/* Copy the live ring in one emission epoch, then print without
	 * holding the writer mutex.  A reset can still make the register
	 * readings stale, but the dwords of one published frame cannot mix. */
	if (mutex_trylock(&ring->emit_lock)) {
		tail_wptr = (u32)ring->funcs->get_wptr(ring);
		const u32 base = (tail_wptr + mask + 1 - 128) & mask;

		for (i = 0; i < 128; ++i)
			tail_dw[i] = ring->ring[(base + i) & mask];
		have_tail = true;
		mutex_unlock(&ring->emit_lock);
	}
	if (have_tail) {
		const u32 base = (tail_wptr + mask + 1 - 128) & mask;
		for (i = 0; i < 128; i += 8)
			dev_err(adev->dev,
				"  tail@wptr=%u[%04u]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				tail_wptr, (base + i) & mask,
				tail_dw[i + 0], tail_dw[i + 1], tail_dw[i + 2],
				tail_dw[i + 3], tail_dw[i + 4], tail_dw[i + 5],
				tail_dw[i + 6], tail_dw[i + 7]);
	} else {
		dev_err(adev->dev, "stuck: ring emission in progress; tail snapshot skipped\n");
	}

	if (have_oldest) {
		const u32 len = oldest_submit.ib_len;

		dev_err(adev->dev,
			"stuck: oldest unfinished seq=%u vmid=%u pasid=%u pid=%d comm=%s ib=0x%llx/%u dw age=%lld ms\n",
			oldest, oldest_submit.vmid,
			oldest_submit.pasid, oldest_submit.pid,
			oldest_submit.comm,
			(unsigned long long)oldest_submit.ib_addr, len,
			oldest_submit.ts_ns ?
				(long long)(ktime_get_ns() - oldest_submit.ts_ns) / 1000000 : -1LL);
		if (oldest_submit.ib_head_len) {
			for (i = 0; i + 8 <= oldest_submit.ib_head_len; i += 8)
				dev_err(adev->dev,
					"  ib[%02u]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
					i, oldest_submit.ib_head[i], oldest_submit.ib_head[i + 1],
					oldest_submit.ib_head[i + 2], oldest_submit.ib_head[i + 3],
					oldest_submit.ib_head[i + 4], oldest_submit.ib_head[i + 5],
					oldest_submit.ib_head[i + 6], oldest_submit.ib_head[i + 7]);
			if (oldest_submit.ib_tail_len) {
				const u32 t = len - 16;

				for (i = 0; i < 16; i += 8)
					dev_err(adev->dev,
						"  ib[%02u]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
						t + i, oldest_submit.ib_tail[i], oldest_submit.ib_tail[i + 1],
						oldest_submit.ib_tail[i + 2], oldest_submit.ib_tail[i + 3],
						oldest_submit.ib_tail[i + 4], oldest_submit.ib_tail[i + 5],
						oldest_submit.ib_tail[i + 6], oldest_submit.ib_tail[i + 7]);
			}
		}

		if ((oldest_submit.vmid & 15) < ARRAY_SIZE(adev->vmid_pgd)) {
			const u32 v = oldest_submit.vmid & 15;

			dev_err(adev->dev,
				"stuck: vmid_pgd[%u] pgd=0x%llx reset_count=%u now=%u pasid=%u changes=%u real=%u age=%lld ms owner=%s/%d\n",
				v, (unsigned long long)adev->vmid_pgd[v].pgd,
				adev->vmid_pgd[v].reset_count,
				atomic_read(&adev->gpu_reset_counter),
				adev->vmid_pgd[v].vm_pasid,
				adev->vmid_pgd[v].changes,
				adev->vmid_pgd[v].real_changes,
				adev->vmid_pgd[v].ts_ns ?
					(long long)(ktime_get_ns() - adev->vmid_pgd[v].ts_ns) / 1000000 : -1LL,
				adev->vmid_pgd[v].comm, adev->vmid_pgd[v].pid);
		}
	} else {
		dev_err(adev->dev,
			"stuck: no unfinished submission in the log (all older than seq %u)\n",
			seq);
	}

	/*
	 * Is it frozen or merely slow?  A CP that is walking commands moves its
	 * own writeback; one standing on a packet does not.
	 */
	msleep(20);
	rptr2 = (u32)ring->funcs->get_rptr(ring);
	fence2 = le32_to_cpu(adev->wb.wb[ring->fence_offs]);
	dev_err(adev->dev,
		"stuck: after 20 ms rptr_wb=%u (%+d) fence_wb=%u (%+d)\n",
		rptr2, (int)(rptr2 - rptr_wb), fence2, (int)(fence2 - fence));
}

/*
 * One-second supervisor, armed by a submission and disarmed when the ring is
 * idle again.  The 15 s scheduler timeout is far too late to see the frame that
 * stalled: the ring holds 16 frames and the CP retires them far faster.  Two
 * consecutive checks with the same fence writeback mean the CP has made no
 * progress for a second, which is already far longer than a frame here.
 */
void loonggpu_ring_stuck_watch(struct work_struct *work)
{
	struct loonggpu_ring *ring =
		container_of(to_delayed_work(work), struct loonggpu_ring, stuck_watch);
	struct loonggpu_device *adev = ring->adev;
	u32 wb;

	if (!READ_ONCE(ring->ready) || !ring->funcs)
		goto decide;
	if (READ_ONCE(ring->fence_drv.sync_seq) ==
	    atomic_read(&ring->fence_drv.last_seq))
		goto decide;

	wb = le32_to_cpu(adev->wb.wb[ring->fence_offs]);
	if (wb == READ_ONCE(ring->stuck_watch_wb)) {
		if (loonggpu_stuck_dump)
			loonggpu_ring_dump_stuck(ring, 0);
	} else {
		WRITE_ONCE(ring->stuck_watch_wb, wb);
	}

decide:
	/*
	 * The fence watchdog above cannot see one class of wedge: a frame written
	 * into the ring but never published.  Nothing times out, because no fence
	 * is outstanding, and every later submission blocks on the emit lock the
	 * frame's owner still holds, so the GPU is dead until a reboot.
	 *
	 * Take the lock with trylock and treat a repeated failure as that wedge:
	 * schedule the recovery an unresolvable fault would schedule, which is
	 * the only path that rebuilds the ring.  Two seconds, not one, so a
	 * merely long emission is not turned into a reset.
	 */
	if (!mutex_trylock(&ring->emit_lock)) {
		if (++ring->stuck_emit_strikes >= 2) {
			/*
			 * Say who holds it.  The frame owner is set by
			 * loonggpu_ring_alloc() and cleared by commit/undo, so a
			 * live owner here names the task whose emission is stuck,
			 * and a dead one names the leak itself.  Diagnosis only:
			 * no recovery is scheduled from this worker, because the
			 * leak has to be fixed where it happens, not papered over
			 * with a reset every time it fires.
			 */
			struct loonggpu_ring_owner owner = { .pid = 0 };
			char state = '-';

			if (loonggpu_stuck_dump)
				loonggpu_ring_dump_stuck(ring, 0);
			/* Read the published identity, never the pointer:
			 * ring->frame_owner is only cleared by commit or undo, so
			 * a client killed mid-emission leaves it dangling. */
			loonggpu_ring_owner_snapshot(ring, &owner);
			if (owner.pid)
				state = loonggpu_task_state_by_pid(owner.pid);
			dev_err(adev->dev,
				"ring %s: the emit lock has not been obtainable for two seconds; frame_owner=%s/%d state=%c strikes=%u\n",
				ring->name, owner.valid ? owner.comm : "(none)",
				owner.pid, state, ring->stuck_emit_strikes);
		}
		mod_delayed_work(system_wq, &ring->stuck_watch,
				 msecs_to_jiffies(1000));
		return;
	}
	ring->stuck_emit_strikes = 0;
	if (ring->ready && READ_ONCE(ring->fence_drv.sync_seq) !=
	    atomic_read(&ring->fence_drv.last_seq))
		mod_delayed_work(system_wq, &ring->stuck_watch,
				 msecs_to_jiffies(1000));
	else
		ring->stuck_watch_active = false;
	mutex_unlock(&ring->emit_lock);
}

static lg_loonggpu_job_timedout_ret loonggpu_job_timedout(struct drm_sched_job *s_job)
{
	struct loonggpu_ring *ring = to_loonggpu_ring(s_job->sched);
	struct loonggpu_job *job = to_loonggpu_job(s_job);

	DRM_ERROR("ring %s timeout, signaled seq=%u, emitted seq=%u\n",
		  job->base.sched->name, atomic_read(&ring->fence_drv.last_seq),
		  ring->fence_drv.sync_seq);

	if (loonggpu_stuck_dump)
		loonggpu_ring_dump_stuck(ring, 0);

	/*
	 * A ring timeout is the silent twin of an unresolvable fault and must be
	 * handled the same way: from a workqueue, not from here.
	 *
	 * Recovering directly from this callback blocks on a wedged device, and
	 * because it runs on the scheduler's own thread, blocking here stops the
	 * ring's scheduling while the ring keeps handing out fences that can
	 * never signal.  The reaction is handed to the deferred machinery
	 * instead: the pipe is quarantined, which is true because the work will
	 * not resume, and the recovery work runs the reset with the rings parked
	 * first, so the fence supply stops whether or not the attempt returns.
	 */
	if (loonggpu_cpipe_topology_valid(ring->adev)) {
		/*
		 * Retire the ring's fences: the display path is waiting on them
		 * and the wedged job will never signal them.  Parking this ring
		 * alone would leave the device with no way back, so the pipe is
		 * handed to the deferred recovery, which is the only code that
		 * resets the engine and unparks the rings when the post-reset
		 * verification passes.  The job that timed out is named so a
		 * graphics timeout can be told from a compute one in the log.
		 */
		/* TDR lends this raw job only until the callback returns. Freeze
		 * synchronously so stop reinserts it; never pass it to deferred work.
		 * The coordinator joins this TDR before canceling detached results. */
		mutex_lock(&ring->adev->lock_reset);
		loonggpu_admission_close(ring->adev, LOONGGPU_ADMISSION_CLOSED);
		loonggpu_sched_freeze_for_reset(ring, s_job);
		loonggpu_fence_driver_force_completion(ring, job->fence);
		dev_warn_ratelimited(ring->adev->dev,
				     "ring %s timeout on a %s submission; retiring its fences and quarantining the pipe for recovery\n",
				     ring->name,
				     job->graphics_submission ? "graphics" : "compute/kernel");
		loonggpu_cpipe_note_unresolved_fault(ring->adev);
		mutex_unlock(&ring->adev->lock_reset);
		loonggpu_cpipe_schedule_recovery(ring->adev);
	} else {
		/* No CPIPE partition on this device: keep the previous behaviour. */
		loonggpu_device_gpu_recover(ring->adev, job, false);
	}
	return LG_DRM_GPU_SCHED_STAT_NOMINAL;
}

int loonggpu_job_alloc(struct loonggpu_device *adev, unsigned num_ibs,
		     struct loonggpu_job **job, struct loonggpu_vm *vm)
{
	size_t size = sizeof(struct loonggpu_job);

	if (num_ibs == 0)
		return -EINVAL;

	size += sizeof(struct loonggpu_ib) * num_ibs;

	*job = kzalloc(size, GFP_KERNEL);
	if (!*job)
		return -ENOMEM;

	/*
	 * Initialize the scheduler to at least one ring so that a pointer to
	 * adev is always available.  loonggpu_ring_fini() clears rings[0], so it
	 * cannot be assumed present.
	 */
	if (!adev->rings[0]) {
		kfree(*job);
		*job = NULL;
		return -ENODEV;
	}
	(*job)->base.sched = &adev->rings[0]->sched;
	(*job)->ring = adev->rings[0];
	(*job)->vm = vm;
	(*job)->graphics_submission = vm && !vm->is_compute_context;
	(*job)->submitter_pid = task_tgid_nr(current);
	get_task_comm((*job)->submitter_comm, current);
	(*job)->ibs = (void *)&(*job)[1];
	(*job)->num_ibs = num_ibs;

	loonggpu_sync_create(&(*job)->sync);
	loonggpu_sync_create(&(*job)->sched_sync);
	(*job)->vram_lost_counter = atomic_read(&adev->vram_lost_counter);
	(*job)->vm_pd_addr = LOONGGPU_BO_INVALID_OFFSET;
	if (loonggpu_job_resources_init(*job, vm)) {
		loonggpu_sync_free(&(*job)->sync);
		loonggpu_sync_free(&(*job)->sched_sync);
		kfree(*job);
		*job = NULL;
		return -ENOMEM;
	}

#if defined(LG_DRM_DRM_BUDDY_H_PRESENT)
	xa_init_flags(&(*job)->base.dependencies, XA_FLAGS_ALLOC);
#endif
	return 0;
}

int loonggpu_job_alloc_with_ib(struct loonggpu_device *adev, unsigned size,
			     struct loonggpu_job **job)
{
	return loonggpu_job_alloc_with_ib_vm(adev, size, job, NULL);
}

int loonggpu_job_alloc_with_ib_vm(struct loonggpu_device *adev, unsigned size,
				  struct loonggpu_job **job,
				  struct loonggpu_vm *vm)
{
	int r;

	r = loonggpu_job_alloc(adev, 1, job, vm);
	if (r)
		return r;

	r = loonggpu_ib_get(adev, NULL, size, &(*job)->ibs[0]);
	if (r) {
		/* No scheduler job was initialized by job_alloc(). */
		loonggpu_sync_free(&(*job)->sync);
		loonggpu_sync_free(&(*job)->sched_sync);
		loonggpu_job_resources_put((*job)->resources);
		kfree(*job);
		*job = NULL;
	} else
		(*job)->vm_pd_addr = adev->gart.table_addr;

	return r;
}

/*
 * A job whose whole content is a VM flush and a fence.
 *
 * The user queue's VMID bind is the only user: it has to emit
 * "MMU_VMID_OF_PGD(vmid) = <client root>" plus the invalidation, and it has to
 * be a scheduler submission so the ring stays owned by the scheduler - but it
 * must not carry an indirect buffer, because the CP fetches an IB through the
 * page directory the same frame installs, and that frame installs the client's
 * directory.  A kernel IB (a GART address) does not resolve there, and the
 * fault it raises is unresolvable.  loonggpu_ib_schedule() refuses that
 * combination outright, and this constructor is how a submission avoids asking
 * for it.
 *
 * num_ibs is 0 while the ibs array stays allocated, so every "first IB"
 * dereference in the submit path reads a zeroed struct rather than memory
 * outside the allocation, and loonggpu_ib_schedule() emits the flush and the
 * fence with no IB packet at all.
 */
int loonggpu_job_alloc_no_ib(struct loonggpu_device *adev,
			     struct loonggpu_job **job, struct loonggpu_vm *vm)
{
	int r;

	r = loonggpu_job_alloc(adev, 1, job, vm);
	if (r)
		return r;

	/* No indirect buffer: this frame is the VM flush and its fence. */
	(*job)->num_ibs = 0;
	(*job)->vm_pd_addr = LOONGGPU_BO_INVALID_OFFSET;

	return 0;
}

void loonggpu_job_free_resources(struct loonggpu_job *job)
{
	struct loonggpu_ring *ring = job->ring;
	struct dma_fence *f;
	unsigned i;

	/* IB storage follows access retirement, never early result completion. */
	f = job->resources ? job->resources->access_fence : job->fence;

	/* base.sched is scheduler state and can be cleared by an aborted submit;
	 * job->ring is set at allocation and never depends on the scheduler. */
	if (!ring) {
		pr_warn_once("loonggpu: job without a ring; leaking its %u IB storage\n",
			     job->num_ibs);
		return;
	}
	for (i = 0; i < job->num_ibs; ++i)
		loonggpu_ib_free(ring->adev, &job->ibs[i], f);
}

static void loonggpu_job_free_cb(struct drm_sched_job *s_job)
{
	struct loonggpu_ring *ring = to_loonggpu_ring(s_job->sched);
	struct loonggpu_job *job = to_loonggpu_job(s_job);

	loonggpu_job_resources_cancel(job, -ECANCELED);
	lg_drm_sched_job_cleanup(s_job);

	loonggpu_ring_priority_put(ring, s_job->s_priority);
	dma_fence_put(job->fence);
	dma_fence_put(job->last_dependency);
	loonggpu_sync_free(&job->sync);
	loonggpu_sync_free(&job->sched_sync);
	loonggpu_job_resources_put(job->resources);
	kfree(job);
}

void loonggpu_job_free(struct loonggpu_job *job)
{
	loonggpu_job_resources_cancel(job, -ECANCELED);
	loonggpu_job_free_resources(job);

	dma_fence_put(job->fence);
	dma_fence_put(job->last_dependency);
	loonggpu_sync_free(&job->sync);
	loonggpu_sync_free(&job->sched_sync);
	loonggpu_job_resources_put(job->resources);
	kfree(job);
}

int loonggpu_job_resources_reserve(struct loonggpu_job *job, unsigned count)
{
	struct loonggpu_job_resources *res = job ? job->resources : NULL;
	struct loonggpu_bo **bos;

	if (!res || count <= res->bos_capacity)
		return 0;
	/* Keep the old array until the resize succeeds.  Submission failure is
	 * allowed before arm, and losing it here would leak every already-captured
	 * BO reference while making the unwind unable to release it. */
	bos = krealloc_array(res->bos, count, sizeof(*res->bos), GFP_KERNEL);
	if (!bos)
		return -ENOMEM;
	res->bos = bos;
	res->bos_capacity = count;
	return 0;
}

int loonggpu_job_resources_add_bo(struct loonggpu_job *job,
				  struct loonggpu_bo *bo)
{
	struct loonggpu_job_resources *res = job ? job->resources : NULL;
	if (!res || !bo)
		return 0;
	for (unsigned i = 0; i < res->num_bos; ++i)
		if (res->bos[i] == bo)
			return 0;
	if (res->num_bos == res->bos_capacity)
		return -ENOSPC;
	res->bos[res->num_bos++] = loonggpu_bo_ref(bo);
	return 0;
}

void loonggpu_job_resources_install(struct loonggpu_job *job)
{
	struct loonggpu_job_resources *res = job->resources;
	if (!res || res->gates_installed)
		return;
	if (res->vm_root)
		loonggpu_bo_fence(res->vm_root, res->access_fence, true);
	for (unsigned i = 0; i < res->num_bos; ++i) {
		bool duplicate = res->vm_root &&
			to_dma_resv(res->bos[i]) == to_dma_resv(res->vm_root);
		for (unsigned j = 0; j < i && !duplicate; ++j)
			duplicate = to_dma_resv(res->bos[i]) == to_dma_resv(res->bos[j]);
		if (!duplicate)
			loonggpu_bo_fence(res->bos[i], res->access_fence, true);
	}
	WRITE_ONCE(res->gates_installed, true);
}

/* Generic producers know their target BO but do not have a CS validation
 * list. Caller owns its reservation through submit. Failure is before arm. */
int loonggpu_job_resources_add_reserved_bo(struct loonggpu_job *job,
					 struct loonggpu_bo *bo)
{
	int r;
	if (!job || !job->resources || !bo)
		return -EINVAL;
	if (job->resources->num_bos == UINT_MAX)
		return -EOVERFLOW;
	r = loonggpu_job_resources_reserve(job, job->resources->num_bos + 1);
	if (r)
		return r;
	r = lg_dma_resv_reserve_shared(to_dma_resv(bo), 2);
	if (r)
		return r;
	return loonggpu_job_resources_add_bo(job, bo);
}

int loonggpu_job_submit(struct loonggpu_job *job, struct drm_sched_entity *entity,
		      void *owner, struct dma_fence **f)
{
	enum drm_sched_priority priority;
	struct loonggpu_ring *ring;
	bool admission_held = false;
	bool root_reserved = false;
	int r;

	if (!job || !entity || !entity->rq || !f)
		return -EINVAL;
	*f = NULL;
	ring = to_loonggpu_ring(entity->rq->sched);
	job->ring = ring;
	/* Reservation acquisition and allocations precede admission. No producer
	 * may hold the read side while sleeping behind a BO lock needed by a
	 * waiter whose fence can only retire through recovery. */
	r = lg_drm_sched_job_init(&job->base, entity, 1, owner, 0);
	if (r)
		return r;
	/* Generic VM jobs do not have the CS parser's ttm validation list.  Keep
	 * the VM root reservation held through arm and publish so their access
	 * gate is installed before the scheduler can run them.  Userq maintenance
	 * already owns this reservation, so reuse it without recursive locking. */
	if (job->resources && job->resources->vm_root) {
		lg_dma_resv_t *resv = to_dma_resv(job->resources->vm_root);
		if (!job->resources->vm_root_reserved) {
			r = loonggpu_bo_reserve(job->resources->vm_root, true);
			if (r)
				goto error_cleanup;
			root_reserved = true;
		}
		/* Reserve the entire remaining publication budget, not just one
		 * extra slot: reserve_fences() is not cumulative across calls. */
		r = lg_dma_resv_reserve_shared(resv, 2);
		if (r)
			goto error_root;
	}
	if (!job->admission_locked) {
		r = loonggpu_admission_read_lock(ring->adev, &job->admission_epoch);
		if (r)
			goto error_root;
		admission_held = true;
	}
	lg_drm_sched_job_arm(&job->base);
	r = loonggpu_job_resources_arm(job);
	if (r) {
		dma_fence_set_error(&job->base.s_fence->finished, r);
	}

	job->owner = owner;
	/* Internal VM/TTM/display callers use this fence for storage lifetime.
	 * Only the CS ioctl exports scheduler finished as the job result. */
	*f = dma_fence_get(job->resources->access_fence);
	loonggpu_job_free_resources(job);
	priority = job->base.s_priority;
	loonggpu_job_resources_install(job);
	if (root_reserved) {
		loonggpu_bo_unreserve(job->resources->vm_root);
	}
	loonggpu_ring_priority_get(ring, priority);
	/* Ownership passes to the scheduler here. Never dereference job again. */
	lg_drm_sched_entity_push_job(&job->base, entity);
	if (admission_held)
		loonggpu_admission_read_unlock(ring->adev);

	return 0;

error_root:
	if (root_reserved)
		loonggpu_bo_unreserve(job->resources->vm_root);
error_cleanup:
	if (admission_held)
		loonggpu_admission_read_unlock(ring->adev);
	lg_drm_sched_job_cleanup(&job->base);
	/* Failed submission does not consume the caller's job. */
	return r;
}

int loonggpu_job_submit_direct(struct loonggpu_job *job, struct loonggpu_ring *ring,
			     struct dma_fence **fence)
{
	struct dma_fence *hw_fence = NULL;
	u64 admission_epoch;
	bool admission_held;
	int r;

	if (!job || !ring || !fence)
		return -EINVAL;
	*fence = NULL;
	/* Runtime maintenance must use an entity. A direct call is legal only
	 * inside the coordinator/test task's drained exclusive interval. */
	if (READ_ONCE(ring->direct_owner) != current)
		return -EBUSY;
	admission_held = !job->admission_locked;
	if (admission_held) {
		r = loonggpu_admission_read_lock(ring->adev, &admission_epoch);
		/*
		 * A reset's own maintenance copy: loonggpu_device_reset() restores
		 * VRAM BOs from their shadows once the engines are back
		 * (loonggpu_device_handle_vram_lost()), and those copies are
		 * submitted through here, where the reset itself has closed
		 * admission.
		 *
		 * Reaching here already means this task holds the ring's direct
		 * lease (checked above) and that lock_reset is held, so the
		 * submission is the reset's own work and not a client's.  It is
		 * accounted in the epoch it runs in rather than admitted through a
		 * gate the reset closed; nothing else can reach this branch.
		 */
		if (r == -EAGAIN && READ_ONCE(ring->adev->in_gpu_reset)) {
			admission_epoch = atomic64_read(&ring->adev->admission_epoch);
			admission_held = false;
			r = 0;
		}
		if (r)
			return r;
		job->admission_epoch = admission_epoch;
	}
	job->base.sched = &ring->sched;
	job->ring = ring;
	job->resources->admission_epoch = job->admission_epoch;
	loonggpu_job_resources_install(job);
	r = loonggpu_ib_schedule(ring, job->num_ibs, job->ibs, job, &hw_fence);
	if (admission_held)
		loonggpu_admission_read_unlock(ring->adev);
	if (r)
		return r;
	job->fence = hw_fence; /* take the emission's reference */
	*fence = dma_fence_get(job->resources->access_fence);

	loonggpu_job_free(job);
	return 0;
}

static struct dma_fence *loonggpu_job_dependency(struct drm_sched_job *sched_job,
					       struct drm_sched_entity *s_entity)
{
	struct loonggpu_ring *ring = to_loonggpu_ring(s_entity->rq->sched);
	struct loonggpu_job *job = to_loonggpu_job(sched_job);
	struct loonggpu_vm *vm = job->vm;
	struct dma_fence *fence;
	bool explicit = false;
	int r;

	if (job->last_dependency) {
		r = dma_fence_get_status(job->last_dependency);
		if (r < 0)
			dma_fence_set_error(&job->base.s_fence->finished, r);
		dma_fence_put(job->last_dependency);
		job->last_dependency = NULL;
	}
	fence = loonggpu_sync_get_fence(&job->sync, &explicit);
	if (fence && explicit) {
		if (lg_drm_sched_dependency_optimized(fence, s_entity)) {
			r = loonggpu_sync_fence(ring->adev, &job->sched_sync,
					      fence, false);
			if (r) {
				DRM_ERROR("Error adding fence (%d)\n", r);
				dma_fence_put(fence);
				dma_fence_set_error(&job->base.s_fence->finished, r);
				return NULL;
			}
		}
	}

	if (vm && READ_ONCE(vm->closing))
		dma_fence_set_error(&job->base.s_fence->finished, -ECANCELED);
	while (fence == NULL && vm && !job->vmid &&
	       !job->sync.error && job->base.s_fence->finished.error >= 0) {
		r = loonggpu_vmid_grab(vm, ring, &job->sync,
				     &job->base.s_fence->finished,
				     job);
		if (r) {
			DRM_ERROR("Error getting VM ID (%d)\n", r);
			dma_fence_set_error(&job->base.s_fence->finished, r);
			break;
		}

		fence = loonggpu_sync_get_fence(&job->sync, NULL);
	}
	if (!fence && !job->sync.error &&
	    job->base.s_fence->finished.error >= 0)
		fence = loonggpu_ring_credit_fence(ring);

	job->last_dependency = dma_fence_get(fence);
	return fence;
}

static struct dma_fence *loonggpu_job_run(struct drm_sched_job *sched_job)
{
	struct loonggpu_ring *ring = to_loonggpu_ring(sched_job->sched);
	struct dma_fence *fence = NULL, *finished;
	struct loonggpu_job *job;
	u64 epoch;
	bool admission_held = false;
	int r;

	job = to_loonggpu_job(sched_job);
	finished = &job->base.s_fence->finished;
	if (job->vm && READ_ONCE(job->vm->closing))
		dma_fence_set_error(finished, -ECANCELED);

	if (!finished->error && loonggpu_sync_peek_fence(&job->sync, NULL))
		dma_fence_set_error(finished, -EINVAL);

	trace_loonggpu_sched_run_job(job);
	/* Keep the read side through ring publication, not just arm/push. A
	 * standalone epoch comparison races recovery closing the gate. */
	r = loonggpu_admission_read_lock(ring->adev, &epoch);
	if (r)
		dma_fence_set_error(finished, r);
	else
		admission_held = true;
	if (job->last_dependency && dma_fence_get_status(job->last_dependency) < 0)
		dma_fence_set_error(finished, dma_fence_get_status(job->last_dependency));
	if (job->sync.error)
		dma_fence_set_error(finished, job->sync.error);

	if (job->vram_lost_counter != atomic_read(&ring->adev->vram_lost_counter))
		dma_fence_set_error(finished, -ECANCELED);/* skip IB as well if VRAM lost */
	else if (admission_held && job->admission_epoch &&
		 job->admission_epoch != epoch)
		dma_fence_set_error(finished, -EAGAIN); /* stale epoch: do not re-enter a reset */

	if (finished->error < 0) {
		DRM_INFO("Skip scheduling IBs!\n");
	} else {
		r = loonggpu_ib_schedule(ring, job->num_ibs, job->ibs, job,
				       &fence);
		if (r) {
			DRM_ERROR("Error scheduling IBs (%d)\n", r);
			dma_fence_set_error(finished, r);
		}
	}
	if (!fence)
		loonggpu_job_resources_cancel(job, finished->error);
	if (admission_held)
		loonggpu_admission_read_unlock(ring->adev);
	/* if gpu reset, hw fence will be replaced here */
	dma_fence_put(job->fence);
	job->fence = dma_fence_get(fence);

	loonggpu_job_free_resources(job);
	return fence;
}

const struct drm_sched_backend_ops loonggpu_sched_ops = {
	lg_sched_ops_set_prepare
	.run_job = loonggpu_job_run,
	.timedout_job = loonggpu_job_timedout,
	.free_job = loonggpu_job_free_cb
};
