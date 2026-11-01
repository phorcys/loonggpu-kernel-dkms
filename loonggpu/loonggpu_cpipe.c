#include <linux/bitmap.h>
#include <linux/bitops.h>

#include "loonggpu.h"
#include "loonggpu_cpipe.h"

static bool loonggpu_cpipe_is_lg2xx(struct loonggpu_device *adev)
{
	return adev->family_type == CHIP_LG200 ||
	       adev->family_type == CHIP_LG210;
}

static bool loonggpu_cpipe_owner_valid(struct loonggpu_cpipe *cpipe,
				       enum loonggpu_cpipe_owner owner);

bool loonggpu_cpipe_topology_valid(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	if (!cpipe->partition_initialized)
		return false;
	if (adev->gfx.mec.num_mec != 1 ||
	    adev->gfx.mec.num_pipe_per_mec != 1 ||
	    adev->gfx.mec.num_queue_per_pipe != 8)
		return false;
	if (bitmap_weight(cpipe->valid_queue_bitmap,
			  LOONGGPU_MAX_COMPUTE_QUEUES) != 8)
		return false;
	if (!bitmap_equal(cpipe->kcd_queue_bitmap, cpipe->valid_queue_bitmap,
			  LOONGGPU_MAX_COMPUTE_QUEUES))
		return false;
	if (!bitmap_equal(cpipe->drm_queue_bitmap, cpipe->valid_queue_bitmap,
			  LOONGGPU_MAX_COMPUTE_QUEUES))
		return false;

	return cpipe->valid_vmid_bitmap == GENMASK(7, 0) &&
	       cpipe->drm_vmid_bitmap == GENMASK(3, 1) &&
	       cpipe->kcd_vmid_bitmap == GENMASK(7, 4) &&
	       !(cpipe->drm_vmid_bitmap & cpipe->kcd_vmid_bitmap) &&
	       (cpipe->drm_vmid_bitmap | cpipe->kcd_vmid_bitmap | BIT(0)) ==
		cpipe->valid_vmid_bitmap &&
	       cpipe->hiq_owner == LOONGGPU_CPIPE_OWNER_KCD;
}

int loonggpu_cpipe_init_topology(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	if (!loonggpu_cpipe_is_lg2xx(adev))
		return 0;
	if (cpipe->partition_initialized)
		return -EALREADY;
	spin_lock_init(&cpipe->state_lock);
	mutex_init(&cpipe->control_lock);
	mutex_init(&cpipe->retired_lock);
	cpipe->state = LOONGGPU_CPIPE_DISABLED;
	if (adev->gfx.mec.num_mec != 1 ||
	    adev->gfx.mec.num_pipe_per_mec != 1 ||
	    adev->gfx.mec.num_queue_per_pipe != 8 ||
	    adev->vm_manager.first_kcd_vmid != 4)
		goto fail;

	bitmap_zero(cpipe->valid_queue_bitmap, LOONGGPU_MAX_COMPUTE_QUEUES);
	bitmap_set(cpipe->valid_queue_bitmap, 0, 8);
	/*
	 * Both frontends get the same queue slots: a queue id is namespaced by
	 * PASID, so the firmware keeps the two frontends' queues apart and
	 * neither range is the other's to give away.  VMIDs are a global
	 * resource and are partitioned.
 */
	bitmap_copy(cpipe->drm_queue_bitmap, cpipe->valid_queue_bitmap,
		    LOONGGPU_MAX_COMPUTE_QUEUES);
	bitmap_copy(cpipe->kcd_queue_bitmap, cpipe->valid_queue_bitmap,
		    LOONGGPU_MAX_COMPUTE_QUEUES);

	cpipe->valid_vmid_bitmap = GENMASK(LOONGGPU_LG2XX_NUM_HW_VMIDS - 1, 0);
	/* VMID 0 is reserved; DRM gets 1..3, KCD keeps 4..7. */
	cpipe->drm_vmid_bitmap = GENMASK(3, 1);
	cpipe->kcd_vmid_bitmap = GENMASK(7, 4);
	cpipe->hiq_owner = LOONGGPU_CPIPE_OWNER_KCD;
	cpipe->drm_used_vmid_bitmap = 0;
	cpipe->state = LOONGGPU_CPIPE_OWNERSHIP_READY;
	cpipe->reset_domain = LOONGGPU_CPIPE_RESET_NONE;
	cpipe->partition_initialized = true;
	cpipe->resources_quarantined = false;

	if (!loonggpu_cpipe_topology_valid(adev)) {
		goto fail;
	}

	DRM_INFO("CPIPE ownership sealed: queues valid=%*pb drm=%*pb kcd=%*pb, VMIDs drm=0x%x kcd=0x%x\n",
		 LOONGGPU_MAX_COMPUTE_QUEUES, cpipe->valid_queue_bitmap,
		 LOONGGPU_MAX_COMPUTE_QUEUES, cpipe->drm_queue_bitmap,
		 LOONGGPU_MAX_COMPUTE_QUEUES, cpipe->kcd_queue_bitmap,
		 cpipe->drm_vmid_bitmap, cpipe->kcd_vmid_bitmap);
	return 0;

fail:
	cpipe->state = LOONGGPU_CPIPE_FAILED;
	return -EINVAL;
}

bool loonggpu_cpipe_is_kcd_vmid(struct loonggpu_device *adev, u32 vmid)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	return cpipe->partition_initialized &&
	       vmid < LOONGGPU_LG2XX_NUM_HW_VMIDS &&
	       (cpipe->kcd_vmid_bitmap & BIT(vmid));
}

bool loonggpu_cpipe_pasid_owned(struct loonggpu_device *adev, u32 pasid,
			       enum loonggpu_cpipe_owner owner)
{
	struct loonggpu_vm *vm;
	unsigned long flags;
	bool owned = false;

	if (!pasid || owner == LOONGGPU_CPIPE_OWNER_NONE)
		return false;
	spin_lock_irqsave(&adev->vm_manager.pasid_lock, flags);
	vm = idr_find(&adev->vm_manager.pasid_idr, pasid);
	/*
	 * Ownership is keyed on compute_owner alone, not on is_compute_context.
	 * compute_owner says which CPIPE frontend owns the VM's queues;
	 * is_compute_context marks a VM as SVM-capable and routes its faults into
	 * the HMM restore path.  A DRM compute VM has to be attributable without
	 * becoming SVM-capable: svm_range_restore_pages() would find no KCD
	 * process for the PASID, return 0, and the fault would be reported as
	 * handled and dropped.  KCD sets both flags together and quarantine
	 * clears the owner, so its ownership answer is unchanged.
 */
	if (vm && vm->pasid == pasid &&
	    READ_ONCE(vm->compute_owner) == owner)
		owned = true;
	spin_unlock_irqrestore(&adev->vm_manager.pasid_lock, flags);
	return owned;
}

enum loonggpu_cpipe_owner
loonggpu_cpipe_irq_owner(struct loonggpu_device *adev,
			 const struct loonggpu_iv_entry *entry)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	enum loonggpu_cpipe_owner owner = LOONGGPU_CPIPE_OWNER_NONE;

	if (entry->src_id != LOONGGPU_LG200_SRCID_CPIPE ||
	    !cpipe->partition_initialized)
		return LOONGGPU_CPIPE_OWNER_NONE;

	/*
	 * Attribute the interrupt by PASID, not by VMID.  KCD queues are created
	 * with q_properties->vmid == 0 and struct lg2xx_mqd has no vmid field,
	 * so every CPIPE IV carries vmid 0 and a vmid filter would reject every
	 * KCD interrupt.  The MQD pasid field is programmed and the IV reports
	 * it, so PASID identifies the owner.  kcd_vmid_bitmap describes the VMID
	 * split the driver intends; it must not gate interrupt delivery.
 */
	if (!entry->pasid)
		return owner;

	if (loonggpu_cpipe_pasid_owned(adev, entry->pasid,
					      LOONGGPU_CPIPE_OWNER_KCD))
		owner = LOONGGPU_CPIPE_OWNER_KCD;
	else if (loonggpu_cpipe_pasid_owned(adev, entry->pasid,
					      LOONGGPU_CPIPE_OWNER_DRM))
		owner = LOONGGPU_CPIPE_OWNER_DRM;

	/*
	 * The state is the final admission check, so a reset cannot leave a
	 * stale admission behind: KCD_ONLY admits the KCD owner only (which the
	 * PASID probe above has established), SHARED admits both frontends.
 */
	spin_lock_irqsave(&cpipe->state_lock, flags);
	if (cpipe->state != LOONGGPU_CPIPE_KCD_ONLY &&
	    cpipe->state != LOONGGPU_CPIPE_SHARED)
		owner = LOONGGPU_CPIPE_OWNER_NONE;
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	return owner;
}

int loonggpu_cpipe_set_state(struct loonggpu_device *adev,
			    enum loonggpu_cpipe_state expected,
			    enum loonggpu_cpipe_state next)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	int r = 0;

	spin_lock_irqsave(&cpipe->state_lock, flags);
	if (cpipe->state != expected)
		r = -EINVAL;
	else
		cpipe->state = next;
	spin_unlock_irqrestore(&cpipe->state_lock, flags);

	return r;
}

void loonggpu_cpipe_fail(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;

	spin_lock_irqsave(&cpipe->state_lock, flags);
	cpipe->state = LOONGGPU_CPIPE_FAILED;
	/* Once failed we cannot prove the CPIPE is quiesced; retain DMA memory. */
	cpipe->resources_quarantined = true;
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
}

/*
 * Faults can leave a task in uninterruptible sleep, and enumerating tasks is
 * exactly what is blocked then, so the culprit cannot be identified after the
 * fact.  Dump the blocked tasks before the reset, while this is still possible.
 */
static void loonggpu_report_stuck_tasks(struct loonggpu_device *adev)
{
	struct task_struct *p, *t;
	unsigned shown = 0;

	rcu_read_lock();
	for_each_process_thread(p, t) {
		if (t->flags & PF_KTHREAD)
			continue;
		if (READ_ONCE(t->__state) != TASK_UNINTERRUPTIBLE)
			continue;
		dev_warn(adev->dev, "stuck task pid=%d comm=%s\n",
			 t->pid, t->comm);
		if (++shown >= 8)
			break;
	}
	rcu_read_unlock();
}

/*
 * Drive a recovery attempt for a quarantined pipe.
 *
 * loonggpu_cpipe_recovery_finish() moves the pipe to FAILED whenever an attempt
 * fails, and the ring-timeout path is the only other caller that starts a new
 * attempt - which a fault burst never reaches, because the faults stop every
 * later submission without any ring timing out.  Without this work one failed
 * recovery would keep compute refused until the next module load.
 */
static void loonggpu_cpipe_recovery_work(struct work_struct *work)
{
	struct loonggpu_device *adev = container_of(to_delayed_work(work),
						    struct loonggpu_device,
						    gfx.mec.cpipe.recovery_work);
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long work_flags;

	spin_lock_irqsave(&cpipe->state_lock, work_flags);
	atomic_set(&cpipe->recovery_work_running, 1);
	atomic_set(&cpipe->recovery_work_armed, 0);
	spin_unlock_irqrestore(&cpipe->state_lock, work_flags);
	if (atomic_read(&cpipe->recovery_shutdown))
		goto disarm;

	if (cpipe->state != LOONGGPU_CPIPE_FAILED)
		goto disarm;

	/* A fault inside the settle window means the burst is ongoing; a reset
	 * now would race it, so come back later and leave the pipe quarantined.
	 */
	if (time_before(jiffies, cpipe->last_unresolved_fault +
				msecs_to_jiffies(2000))) {
		loonggpu_cpipe_schedule_recovery(adev);
		goto disarm;
	}

	/*
	 * Isolate the offender before the reset, so a client whose fault cost the
	 * whole pipe cannot come back a frame later and fault again.  This runs
	 * in process context and may take the file list mutex, which the
	 * interrupt handler that recorded the PASID may not.
 */
	loonggpu_report_stuck_tasks(adev);
	{
		const u32 pasid = atomic_xchg(&adev->offender_pasid, 0);
		const u32 vmid = (u32)atomic_xchg(&adev->offender_vmid, 0);

		/*
		 * A PASID is recycled, so the number the hardware reported may
		 * already belong to another process; marking that one guilty shuts a
		 * healthy client out for good, because every submission it makes
		 * then fails with -ECANCELED and it cannot tell why.  Mark the
		 * offender only when the vmid the fault came from still holds that
		 * PASID's page directory.  The age test points the other way: after
		 * a reset the table can still name the previous owner, and a fresh
		 * record naming a different PASID is a recycled number, not
		 * evidence.
 */
		const bool stale_attribution =
			pasid && vmid < ARRAY_SIZE(adev->vmid_pgd) &&
			adev->vmid_pgd[vmid].vm_pasid &&
			adev->vmid_pgd[vmid].vm_pasid != pasid &&
			adev->vmid_pgd[vmid].ts_ns &&
			ktime_get_ns() - adev->vmid_pgd[vmid].ts_ns < 1000000000ULL;

		if (stale_attribution) {
			dev_warn(adev->dev,
				 "offender pasid %u does not own vmid %u any more (that vmid is pasid %u): not marking it guilty\n",
				 pasid, vmid, adev->vmid_pgd[vmid].vm_pasid);
		}

		if (pasid && !stale_attribution) {
			unsigned int guilty =
				loonggpu_kill_pasid_contexts(adev, pasid);

			dev_warn(adev->dev,
				 "offender pasid %u: marked %u context(s) guilty, later submissions will be refused instead of faulting again\n",
				 pasid, guilty);
		}
	}

	dev_info(adev->dev,
		 "CPIPE fault burst over; attempting recovery of the quarantined pipe\n");

	/* one coordinator: closes admission, joins the timeout handler,
	 * freezes the schedulers, then completes the result notifications */
	loonggpu_device_gpu_recover(adev, NULL, true);
	atomic64_set(&adev->recovery_done_ns, ktime_get_ns());

disarm:
	atomic_set(&cpipe->recovery_work_running, 0);
}

/*
 * Queue a recovery attempt from a context that may not block.  The recovery
 * path runs under lock_reset, so escalating from inside it deadlocks; this
 * arms the work above and the workqueue starts the attempt.  Returns false
 * when a recovery was already queued.
 */
bool loonggpu_cpipe_schedule_recovery(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	bool queued = false;

	/* Serialize schedule against fini's shutdown/cancel boundary. */
	spin_lock_irqsave(&cpipe->state_lock, flags);
	if (!atomic_read(&cpipe->recovery_shutdown) &&
	    atomic_cmpxchg(&cpipe->recovery_work_armed, 0, 1) == 0) {
		queued = schedule_delayed_work(&cpipe->recovery_work,
					       msecs_to_jiffies(1000));
		if (!queued)
			atomic_set(&cpipe->recovery_work_armed, 0);
	}
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	return queued;
}

bool loonggpu_cpipe_recovery_pending(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	if (!cpipe->partition_initialized)
		return false;
	return atomic_read(&cpipe->recovery_work_armed) ||
	       atomic_read(&cpipe->recovery_work_running);
}

int loonggpu_cpipe_recovery_init(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	INIT_DELAYED_WORK(&cpipe->recovery_work, loonggpu_cpipe_recovery_work);
	atomic_set(&cpipe->recovery_work_armed, 0);
	atomic_set(&cpipe->recovery_work_running, 0);
	atomic_set(&cpipe->recovery_shutdown, 0);
	return 0;
}

void loonggpu_cpipe_recovery_fini(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	unsigned long flags;

	spin_lock_irqsave(&cpipe->state_lock, flags);
	atomic_set(&cpipe->recovery_shutdown, 1);
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	cancel_delayed_work_sync(&cpipe->recovery_work);
	atomic_set(&cpipe->recovery_work_armed, 0);
	atomic_set(&cpipe->recovery_work_running, 0);
}

void loonggpu_cpipe_note_unresolved_fault(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags, now = jiffies;
	bool quarantine = false;

	if (!cpipe->partition_initialized)
		return;
	spin_lock_irqsave(&cpipe->state_lock, flags);
	/*
	 * A single unresolvable fault quarantines the pipe.  This function is only
	 * reached for faults the driver could not resolve, and such a fault
	 * leaves the pipe unable to consume any later queue: the rings keep
	 * accepting submissions and minting fences that can never signal, so
	 * every client that waits on one hangs.  Waiting for a count only delays
	 * that reaction.  The window below keeps the count in the log
	 * meaningful; it does not gate the action.
 */
	if (time_after(now, cpipe->last_unresolved_fault +
			    msecs_to_jiffies(5000)))
		cpipe->unresolved_faults = 0;
	cpipe->last_unresolved_fault = now;
	/*
	 * Record whether the pipe was shared while that is still answerable.
	 * Recovery restores pre_reset_shared on success, and from the next line
	 * on the state is FAILED, which never means SHARED: taking the snapshot
	 * here rather than in recovery_begin() is what keeps a successful reset
	 * from restoring KCD_ONLY and parking every ring for good.  Later faults
	 * keep the first answer.
	 */
	if (cpipe->state != LOONGGPU_CPIPE_FAILED)
		cpipe->pre_reset_shared =
			(cpipe->state == LOONGGPU_CPIPE_SHARED);

	cpipe->unresolved_faults++;
	if (cpipe->state != LOONGGPU_CPIPE_FAILED) {
		cpipe->state = LOONGGPU_CPIPE_FAILED;
		cpipe->resources_quarantined = true;
		quarantine = true;
	}
	spin_unlock_irqrestore(&cpipe->state_lock, flags);

	if (quarantine) {
		dev_err(adev->dev,
			"CPIPE quarantined after %u unresolvable GPU faults: compute is refused until recovery\n",
			cpipe->unresolved_faults);
		loonggpu_cpipe_schedule_recovery(adev);
	}
}

void loonggpu_cpipe_quarantine_resources(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;

	spin_lock_irqsave(&cpipe->state_lock, flags);
	cpipe->resources_quarantined = true;
	cpipe->state = LOONGGPU_CPIPE_FAILED;
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
}

bool loonggpu_cpipe_resources_quarantined(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	bool quarantined;

	if (!cpipe->partition_initialized)
		return false;
	spin_lock_irqsave(&cpipe->state_lock, flags);
	quarantined = cpipe->resources_quarantined;
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	return quarantined;
}

int loonggpu_cpipe_recovery_begin(struct loonggpu_device *adev,
				 enum loonggpu_cpipe_reset_domain domain)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	int r = 0;

	if (!cpipe->partition_initialized)
		return -ENODEV;
	mutex_lock(&cpipe->control_lock);
	spin_lock_irqsave(&cpipe->state_lock, flags);
	/*
	 * A recovery attempt may start from FAILED.  recovery_finish() moves the
	 * pipe to FAILED whenever an attempt fails and nothing else leaves that
	 * state, so refusing it here would make one failed recovery permanent.
	 * A failed pipe admits no new work, so re-attempting the reset cannot
	 * disturb anything live, and it is the only way back.
 */
	if ((cpipe->state != LOONGGPU_CPIPE_KCD_ONLY &&
	     cpipe->state != LOONGGPU_CPIPE_SHARED &&
	     cpipe->state != LOONGGPU_CPIPE_FAILED) ||
	    domain == LOONGGPU_CPIPE_RESET_NONE) {
		r = -EINVAL;
	} else {
		cpipe->reset_domain = domain;
		/*
		 * Only a live state can answer this.  A quarantined pipe arrives as
		 * FAILED carrying the snapshot taken when it was quarantined, and
		 * overwriting that here would restore KCD_ONLY after a successful
		 * reset.
 */
		if (cpipe->state != LOONGGPU_CPIPE_FAILED)
			cpipe->pre_reset_shared =
				(cpipe->state == LOONGGPU_CPIPE_SHARED);
		cpipe->state = LOONGGPU_CPIPE_QUIESCING;
	}
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	mutex_unlock(&cpipe->control_lock);
	return r;
}

int loonggpu_cpipe_recovery_mark_resetting(struct loonggpu_device *adev)
{
	return loonggpu_cpipe_set_state(adev, LOONGGPU_CPIPE_QUIESCING,
					LOONGGPU_CPIPE_RESETTING);
}

int loonggpu_cpipe_recovery_mark_recovering(struct loonggpu_device *adev)
{
	return loonggpu_cpipe_set_state(adev, LOONGGPU_CPIPE_RESETTING,
					LOONGGPU_CPIPE_RECOVERING);
}

int loonggpu_cpipe_recovery_finish(struct loonggpu_device *adev, int result)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;

	spin_lock_irqsave(&cpipe->state_lock, flags);
	if (cpipe->state != LOONGGPU_CPIPE_RECOVERING)
		result = result ?: -EINVAL;
	if (result) {
		cpipe->state = LOONGGPU_CPIPE_FAILED;
		cpipe->resources_quarantined = true;
	} else {
		/*
		 * Restore the admission the machine had when the reset began: SHARED
		 * stays SHARED, because the DRM frontend learns about the reset from
		 * its own queue teardown and dropping to KCD_ONLY would revoke
		 * admission it still holds; a pipe that was never shared does not
		 * become shared because a recovery succeeded.
 */
		cpipe->state = cpipe->pre_reset_shared
				       ? LOONGGPU_CPIPE_SHARED
				       : LOONGGPU_CPIPE_KCD_ONLY;
		cpipe->reset_domain = LOONGGPU_CPIPE_RESET_NONE;
		/*
		 * A successful reset reinitialises the pipe, so the quarantine it
		 * was holding is released.  Keeping the flag set would make the
		 * recovery pointless: the state machine would report SHARED again
		 * while availability and queue creation still consulted
		 * resources_quarantined, and compute would stay refused for the rest
		 * of the session.
 */
		cpipe->resources_quarantined = false;
		cpipe->recovery_gen++;
	}
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	return result;
}

int loonggpu_cpipe_kcd_reset_unsupported(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;

	if (!cpipe->partition_initialized)
		return -EOPNOTSUPP;
	mutex_lock(&cpipe->control_lock);
	spin_lock_irqsave(&cpipe->state_lock, flags);
	cpipe->reset_domain = LOONGGPU_CPIPE_RESET_CPIPE;
	cpipe->state = LOONGGPU_CPIPE_FAILED;
	cpipe->resources_quarantined = true;
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	mutex_unlock(&cpipe->control_lock);

	dev_err(adev->dev,
		"CPIPE recovery requested without a CPIPE/full-reset primitive\n");
	return -EOPNOTSUPP;
}

int loonggpu_cpipe_control_lock(struct loonggpu_device *adev,
			       enum loonggpu_cpipe_owner owner)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	int r = 0;

	if (!cpipe->partition_initialized)
		return -ENODEV;
	mutex_lock(&cpipe->control_lock);
	spin_lock_irqsave(&cpipe->state_lock, flags);
	/*
	 * Both frontends are legitimate owners and the control mutex is what
	 * excludes them, so the per-owner question is only whether the caller is
	 * registered.  Blocking states still reject.
	 *
	 * The in-reset exemption exists because a recovery has to reprogram the
	 * pipe it is recovering, and the kernel queue is programmed through this
	 * call: kgd_hiq_mqd_destroy()/kgd_hiq_mqd_load() take the control lock
	 * and issue the CPIPE UBCQ/BCQ commands.  A quarantined pipe is FAILED,
	 * so without the exemption the recovery would be refused by the very
	 * quarantine it is clearing.  Only the KCD owner reaches this lock, and
	 * lock_reset is held for the whole attempt, so the exemption admits the
	 * recovery and nothing else.
 */
	if (!loonggpu_cpipe_owner_valid(cpipe, owner))
		r = -EACCES;
	else if (adev->in_gpu_reset && owner == LOONGGPU_CPIPE_OWNER_KCD)
		r = 0;
	else if (cpipe->state == LOONGGPU_CPIPE_DISABLED ||
		 cpipe->state == LOONGGPU_CPIPE_RESETTING ||
		 cpipe->state == LOONGGPU_CPIPE_FAILED)
		r = -EACCES;
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	if (r)
		mutex_unlock(&cpipe->control_lock);
	return r;
}

int loonggpu_cpipe_submit_lock(struct loonggpu_device *adev,
			      enum loonggpu_cpipe_owner owner)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	int r = 0;

	if (!cpipe->partition_initialized)
		return -ENODEV;
	mutex_lock(&cpipe->control_lock);
	spin_lock_irqsave(&cpipe->state_lock, flags);
	/*
	 * The gate below keeps clients out of a pipe that is being reset or has
	 * failed, but the reset itself loads the kernel queue (HIQ MQD) through
	 * this same path, so it has to be let through.  lock_reset is held for
	 * the whole attempt, so no client submission can be running here.
 */
	if (adev->in_gpu_reset && owner == LOONGGPU_CPIPE_OWNER_KCD) {
		r = 0;
	} else if (cpipe->state == LOONGGPU_CPIPE_KCD_ONLY) {
		/* DRM is not admitted yet, so only the sealed owner may submit. */
		if (owner != LOONGGPU_CPIPE_OWNER_KCD)
			r = -EACCES;
	} else if (cpipe->state == LOONGGPU_CPIPE_SHARED) {
		/*
		 * Both frontends may submit.  Which queue an owner is
		 * touching is not visible here and does not need to be:
		 * queue ids are per-PASID, so the firmware already keeps the
		 * two frontends' queues apart by PASID.
 */
		if (owner != LOONGGPU_CPIPE_OWNER_KCD &&
		    owner != LOONGGPU_CPIPE_OWNER_DRM)
			r = -EACCES;
	} else {
		r = -EACCES;
	}
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	if (r)
		mutex_unlock(&cpipe->control_lock);
	return r;
}

void loonggpu_cpipe_control_unlock(struct loonggpu_device *adev)
{
	mutex_unlock(&adev->gfx.mec.cpipe.control_lock);
}

/*
 * Is @owner a registered CPIPE owner?  Called with state_lock held.
 *
 * The KCD frontend is the sealed owner of the CPIPE.  The DRM compute
 * frontend becomes an owner only after loonggpu_cpipe_enter_shared() admits
 * it.  Keeping the check here means every entry point agrees on who may
 * touch the pipe.
 */
static bool loonggpu_cpipe_owner_valid(struct loonggpu_cpipe *cpipe,
				       enum loonggpu_cpipe_owner owner)
{
	switch (owner) {
	case LOONGGPU_CPIPE_OWNER_KCD:
		return cpipe->hiq_owner == LOONGGPU_CPIPE_OWNER_KCD;
	case LOONGGPU_CPIPE_OWNER_DRM:
		return cpipe->state == LOONGGPU_CPIPE_SHARED;
	default:
		return false;
	}
}

bool loonggpu_cpipe_drm_ready(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	if (!cpipe->partition_initialized)
		return false;
	return cpipe->state == LOONGGPU_CPIPE_SHARED ||
	       cpipe->state == LOONGGPU_CPIPE_KCD_ONLY;
}

unsigned int loonggpu_cpipe_queue_slots(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	if (!cpipe->partition_initialized)
		return 0;
	/* Queue ids are per-PASID, so this is the per-process slot count. */
	return bitmap_weight(cpipe->valid_queue_bitmap,
			     LOONGGPU_MAX_COMPUTE_QUEUES);
}

/*
 * Move the sealed CPIPE from KCD-only to shared.  Idempotent: the first DRM
 * compute queue flips the state, later queues find it already shared.  The
 * VMID partition never changes, so this cannot displace a KCD queue.
 */
int loonggpu_cpipe_enter_shared(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	int r = 0;

	if (!cpipe->partition_initialized)
		return -ENODEV;
	mutex_lock(&cpipe->control_lock);
	spin_lock_irqsave(&cpipe->state_lock, flags);
	if (cpipe->state == LOONGGPU_CPIPE_KCD_ONLY) {
		cpipe->state = LOONGGPU_CPIPE_SHARED;
		DRM_INFO("CPIPE shared: DRM compute admitted beside KCD\n");
	} else if (cpipe->state != LOONGGPU_CPIPE_SHARED) {
		r = -EINVAL;
	}
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	mutex_unlock(&cpipe->control_lock);
	return r;
}

int loonggpu_cpipe_drm_alloc_vmid(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;
	int vmid = -ENOSPC;
	u32 free_vmids;

	if (!cpipe->partition_initialized)
		return -ENODEV;
	spin_lock_irqsave(&cpipe->state_lock, flags);
	if (cpipe->state != LOONGGPU_CPIPE_SHARED) {
		vmid = -EACCES;
		goto out;
	}
	free_vmids = cpipe->drm_vmid_bitmap & ~cpipe->drm_used_vmid_bitmap;
	if (free_vmids) {
		vmid = __ffs(free_vmids);
		cpipe->drm_used_vmid_bitmap |= BIT(vmid);
	}
out:
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
	return vmid;
}

void loonggpu_cpipe_drm_free_vmid(struct loonggpu_device *adev, int vmid)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned long flags;

	if (!cpipe->partition_initialized || vmid < 0 ||
	    vmid >= LOONGGPU_LG2XX_NUM_HW_VMIDS)
		return;
	spin_lock_irqsave(&cpipe->state_lock, flags);
	cpipe->drm_used_vmid_bitmap &= ~BIT(vmid);
	spin_unlock_irqrestore(&cpipe->state_lock, flags);
}

/*
 * Retired teardown resources.
 *
 * The close, unmap or page-table retire did not complete, so the firmware may
 * still read the object and it may not be freed.  This ledger makes the leak
 * visible, names it and caps it.  It is deliberately not a reclaim path: there
 * is no evidence that the queue or the VM has stopped.
 */
void loonggpu_cpipe_retire_resource(struct loonggpu_device *adev, u32 pasid,
				    enum loonggpu_retire_reason reason)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;

	if (!cpipe->partition_initialized)
		return;

	mutex_lock(&cpipe->retired_lock);
	if (cpipe->retired_count < LOONGGPU_MAX_RETIRED_RESOURCES) {
		struct loonggpu_retired_resource *r =
			&cpipe->retired[cpipe->retired_count];

		r->pasid = pasid;
		r->reason = reason;
		r->recovery_gen = cpipe->recovery_gen;
		r->stamp = jiffies;
		cpipe->retired_count++;
	}
	dev_err(adev->dev,
		"retired resource: pasid 0x%x reason %u recovery_gen %llu; retained %u/%u (firmware may still read it, no reclaim without quiescence evidence)\n",
		pasid, (unsigned int)reason, cpipe->recovery_gen,
		cpipe->retired_count, LOONGGPU_MAX_RETIRED_RESOURCES);
	mutex_unlock(&cpipe->retired_lock);
}

bool loonggpu_cpipe_retired_full(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	bool full;

	if (!cpipe->partition_initialized)
		return false;

	mutex_lock(&cpipe->retired_lock);
	full = cpipe->retired_count >= LOONGGPU_MAX_RETIRED_RESOURCES;
	mutex_unlock(&cpipe->retired_lock);
	return full;
}

unsigned int loonggpu_cpipe_retired_count(struct loonggpu_device *adev)
{
	struct loonggpu_cpipe *cpipe = &adev->gfx.mec.cpipe;
	unsigned int n;

	if (!cpipe->partition_initialized)
		return 0;

	mutex_lock(&cpipe->retired_lock);
	n = cpipe->retired_count;
	mutex_unlock(&cpipe->retired_lock);
	return n;
}
