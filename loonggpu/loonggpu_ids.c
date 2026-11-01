#include "loonggpu_ids.h"

#include <linux/idr.h>
#include <linux/dma-fence-array.h>

#include "loonggpu.h"
#include "loonggpu_cp.h"
#include "loonggpu_helper.h"
#include "loonggpu_trace.h"

extern int loonggpu_vmid_handover_idle;

/*
 * PASID manager
 *
 * PASIDs are global address space identifiers that can be shared
 * between the GPU, an IOMMU and the driver. VMs on different devices
 * may use the same PASID if they share the same address
 * space. Therefore PASIDs are allocated using a global IDA. VMs are
 * looked up from the PASID per loonggpu_device.
 */
static DEFINE_IDA(loonggpu_pasid_ida);

/* Helper to free pasid from a fence callback */
struct loonggpu_pasid_cb {
	struct dma_fence_cb cb;
	unsigned int pasid;
};

/**
 * loonggpu_pasid_alloc - Allocate a PASID
 * @bits: Maximum width of the PASID in bits, must be at least 1
 *
 * Allocates a PASID of the given width while keeping smaller PASIDs
 * available if possible.
 *
 * Returns a positive integer on success. Returns %-EINVAL if bits==0.
 * Returns %-ENOSPC if no PASID was available. Returns %-ENOMEM on
 * memory allocation failure.
 */
int loonggpu_pasid_alloc(unsigned int bits)
{
	int pasid = -EINVAL;

	for (bits = min(bits, 31U); bits > 0; bits--) {
		pasid = lg_ida_simple_get(&loonggpu_pasid_ida, bits);
		if (pasid != -ENOSPC)
			break;
	}

	if (pasid >= 0)
		trace_loonggpu_pasid_allocated(pasid);

	return pasid;
}

/**
 * loonggpu_pasid_free - Free a PASID
 * @pasid: PASID to free
 */
void loonggpu_pasid_free(unsigned int pasid)
{
	trace_loonggpu_pasid_freed(pasid);
	lg_ida_simple_remove(&loonggpu_pasid_ida, pasid);
}

static void loonggpu_pasid_free_cb(struct dma_fence *fence,
				 struct dma_fence_cb *_cb)
{
	struct loonggpu_pasid_cb *cb =
		container_of(_cb, struct loonggpu_pasid_cb, cb);

	loonggpu_pasid_free(cb->pasid);
	dma_fence_put(fence);
	kfree(cb);
}

/**
 * loonggpu_pasid_free_delayed - free pasid when fences signal
 *
 * @resv: reservation object with the fences to wait for
 * @pasid: pasid to free
 *
 * Free the pasid only after all the fences in resv are signaled.
 */
void loonggpu_pasid_free_delayed(lg_dma_resv_t *resv, unsigned int pasid)
{
	struct dma_fence *fence, **fences;
	struct loonggpu_pasid_cb *cb;
	unsigned count;
	int r;

	r = lg_dma_resv_get_fences_rcu(resv, NULL, &count, &fences, LG_DMA_RESV_USAGE_BOOKKEEP);
	if (r)
		goto fallback;

	if (count == 0) {
		loonggpu_pasid_free(pasid);
		return;
	}

	if (count == 1) {
		fence = fences[0];
		kfree(fences);
	} else {
		uint64_t context = dma_fence_context_alloc(1);
		struct dma_fence_array *array;

		array = dma_fence_array_create(count, fences, context,
					       1, false);
		if (!array) {
			kfree(fences);
			goto fallback;
		}
		fence = &array->base;
	}

	cb = kmalloc(sizeof(*cb), GFP_KERNEL);
	if (!cb) {
		/* Out of memory: wait for the fences and free the pasid now. */
		dma_fence_wait(fence, false);
		dma_fence_put(fence);
		loonggpu_pasid_free(pasid);
	} else {
		cb->pasid = pasid;
		if (dma_fence_add_callback(fence, &cb->cb,
					   loonggpu_pasid_free_cb))
			loonggpu_pasid_free_cb(fence, &cb->cb);
	}

	return;

fallback:
	/* Not enough memory for the delayed delete, as last resort
	 * block for all the fences to complete.
	 */
	lg_dma_resv_wait_timeout_rcu(resv, LG_DMA_RESV_USAGE_READ, true, false, MAX_SCHEDULE_TIMEOUT);
	loonggpu_pasid_free(pasid);
}

/*
 * VMID manager
 *
 * A VMID names the page-directory base that an engine walks.
 */

/**
 * loonggpu_vmid_note_handover - record a change of VMID owner
 *
 * @adev: loonggpu_device pointer
 * @vmid: vmid that changed hands
 * @prev_owner: fence context of the owner being replaced
 * @new_owner: fence context of the owner taking the vmid
 * @prev_pasid: PASID bound before the handover
 * @new_pasid: PASID bound after it
 * @waited: whether the new owner waited for the previous one's work
 * @all_rings: whether every ring was waited for, not just the submitting one
 *
 * A vmid that changes owner while the previous owner still has work in flight
 * faults against the new owner's page directory.  Whether the driver waited
 * before reprogramming the base is not visible afterwards, so record it and a
 * later fault dump can say which of the two happened.
 */
void loonggpu_vmid_note_handover(struct loonggpu_device *adev, unsigned vmid,
				 u64 prev_owner, u64 new_owner,
				 unsigned prev_pasid, unsigned new_pasid,
				 bool waited, bool all_rings)
{
	typeof(adev->vmid_handover[0]) *entry;
	unsigned slot;

	if (!adev)
		return;

	slot = READ_ONCE(adev->vmid_handover_pos) % ARRAY_SIZE(adev->vmid_handover);
	entry = &adev->vmid_handover[slot];
	entry->ts_ns = ktime_get_ns();
	entry->vmid = vmid;
	entry->prev_owner = lower_32_bits(prev_owner);
	entry->new_owner = lower_32_bits(new_owner);
	entry->prev_pasid = prev_pasid;
	entry->new_pasid = new_pasid;
	entry->waited = waited;
	entry->all_rings = all_rings;
	/* Monotone: it doubles as the handover count the dump prints. */
	WRITE_ONCE(adev->vmid_handover_pos, READ_ONCE(adev->vmid_handover_pos) + 1);
}

/**
 * loonggpu_vmid_had_gpu_reset - check for a reset since the last use
 *
 * @adev: loonggpu_device pointer
 * @id: VMID structure
 *
 * Check whether a GPU reset happened since this VMID was last programmed.
 */
bool loonggpu_vmid_had_gpu_reset(struct loonggpu_device *adev,
			       struct loonggpu_vmid *id)
{
	return id->current_gpu_reset_count !=
		atomic_read(&adev->gpu_reset_counter);
}

/**
 * loonggpu_vmid_grab_idle - grab an idle VMID
 *
 * @vm: vm to allocate an id for
 * @ring: ring the job is submitted on
 * @sync: sync object the dependencies are added to
 * @idle: resulting idle VMID
 *
 * Find an idle VMID or, if none is idle, add a fence to wait on to the sync
 * object.  Returns -ENOMEM when out of memory, -ENOSPC when every VMID is
 * reserved.
 */
extern int loonggpu_vmid_strict_idle;

static int loonggpu_vmid_grab_idle(struct loonggpu_vm *vm,
				 struct loonggpu_ring *ring,
				 struct loonggpu_sync *sync,
				 struct loonggpu_vmid **idle)
{
	struct loonggpu_device *adev = ring->adev;
	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;
	struct dma_fence **fences;
	unsigned i;
	int r;

	if (ring->vmid_wait && !dma_fence_is_signaled(ring->vmid_wait))
		return loonggpu_sync_fence(adev, sync, ring->vmid_wait, false);

	fences = kmalloc_array(id_mgr->num_ids, sizeof(void *), GFP_KERNEL);
	if (!fences)
		return -ENOMEM;

	/* Look for an idle VMID. */
	i = 0;
	list_for_each_entry((*idle), &id_mgr->ids_lru, list) {
		/*
		 * Handing a VMID to a different VM reprograms its page-directory
		 * base, and the ring cannot order that against work already in
		 * the pipeline: a draw still executing when the flush packet
		 * rewrites the register walks one VA with the new base and
		 * faults where nothing is mapped.  The relaxation in
		 * loonggpu_sync_peek_fence - for fences from the same ring,
		 * "scheduled" is enough because the ring orders them - holds
		 * only while the VMID keeps its owner.  On a handover the
		 * previous owner's work has to have retired, so peek strictly
		 * (ring == NULL) before reusing the VMID for another VM.
		 */
		struct loonggpu_ring *peek_ring = ring;

		if (loonggpu_vmid_strict_idle &&
		    (*idle)->owner != vm->entity.fence_context)
			peek_ring = NULL;

		fences[i] = loonggpu_sync_peek_fence(&(*idle)->active, peek_ring);
		if (!fences[i])
			break;
		++i;
	}

	/*
	 * Every VMID is reserved, so there is nothing to wait for.  A
	 * dma_fence_array of zero fences trips the !num_fences WARN and
	 * returns a fence nobody signals, so refuse the submission instead:
	 * that is recoverable, a permanent wait is not.
	 */
	if (i == 0 && list_empty(&id_mgr->ids_lru)) {
		kfree(fences);
		return -ENOSPC;
	}

	/* No idle VMID: wait for the ones in use to be returned. */
	if (&(*idle)->list == &id_mgr->ids_lru) {
		u64 fence_context = adev->vm_manager.fence_context + ring->idx;
		unsigned seqno = ++adev->vm_manager.seqno[ring->idx];
		struct dma_fence_array *array;
		unsigned j;

		*idle = NULL;
		for (j = 0; j < i; ++j)
			dma_fence_get(fences[j]);

		array = dma_fence_array_create(i, fences, fence_context,
					       seqno, true);
		if (!array) {
			for (j = 0; j < i; ++j)
				dma_fence_put(fences[j]);
			kfree(fences);
			return -ENOMEM;
		}

		r = loonggpu_sync_fence(adev, sync, &array->base, false);
		dma_fence_put(ring->vmid_wait);
		ring->vmid_wait = &array->base;
		return r;
	}
	kfree(fences);

	return 0;
}

/**
 * loonggpu_vmid_grab_reserved - try to assign the reserved VMID
 *
 * @vm: vm to allocate the id for
 * @ring: ring the job is submitted on
 * @sync: sync object the dependencies are added to
 * @fence: fence protecting the id from reuse
 * @job: job that wants to use the VMID
 * @id: resulting VMID, NULL when the caller has to wait first
 *
 * A reserved VMID is held by its VM until the VM is destroyed, so there is no
 * pool search here: only the flush, and the VMID's own earlier submissions,
 * may still have to be waited for.
 */
static int loonggpu_vmid_grab_reserved(struct loonggpu_vm *vm,
				     struct loonggpu_ring *ring,
				     struct loonggpu_sync *sync,
				     struct dma_fence *fence,
				     struct loonggpu_job *job,
				     struct loonggpu_vmid **id)
{
	struct loonggpu_device *adev = ring->adev;
	uint64_t fence_context = adev->fence_context + ring->idx;
	struct dma_fence *updates = sync->last_vm_update;
	struct loonggpu_ring *filter;
	bool needs_flush = vm->use_cpu_for_update;
	int r = 0;

	*id = vm->reserved_vmid;
	if (updates && (*id)->flushed_updates &&
	    updates->context == (*id)->flushed_updates->context &&
	    !dma_fence_is_later(updates, (*id)->flushed_updates))
	    updates = NULL;

	/*
	 * Do not flush only when the page-directory base changed.  It looks
	 * free, and it is not: a client that keeps a TLB entry to a frame that
	 * has since been reused reads garbage commands instead of taking a
	 * clean protection fault, and the run hangs rather than failing.  The
	 * invalidate per submission stays.
	 */
	if ((*id)->owner != vm->entity.fence_context ||
	    job->vm_pd_addr != (*id)->pd_gpu_addr ||
	    updates || !(*id)->last_flush ||
	    ((*id)->last_flush->context != fence_context &&
	     !dma_fence_is_signaled((*id)->last_flush))) {
		struct dma_fence *tmp;

		/*
		 * A base that is really about to change must wait for every
		 * ring, not just this one.  The flush below is emitted into
		 * this ring, so FIFO order covers the work this ring already
		 * queued, but a VMID can be in use on another ring at the same
		 * time (gfx and xdma both carry client work), and reprogramming
		 * the base while that ring still executes makes its in-flight
		 * fetches walk the new owner's page tables.  Only a real change
		 * pays for this: a submission that keeps its VMID writes the
		 * same base and waits for this ring alone.
		 */
		/* Forget the programmed base, so a retry waits again. */
		(*id)->pd_gpu_addr = 0;
		filter = (loonggpu_vmid_strict_idle &&
			  (*id)->owner != vm->entity.fence_context) ? NULL : ring;
		tmp = loonggpu_sync_peek_fence(&(*id)->active, filter);
		loonggpu_vmid_note_handover(adev, (unsigned)((*id) - adev->vm_manager.id_mgr.ids),
					    (*id)->owner, vm->entity.fence_context,
					    (*id)->pasid, job->pasid,
					    tmp != NULL, filter == NULL);
		if (tmp) {
			*id = NULL;
			r = loonggpu_sync_fence(adev, sync, tmp, false);
			return r;
		}
		needs_flush = true;
	}

	/* This VMID is usable: remember this submission as its user. */
	r = loonggpu_sync_fence(ring->adev, &(*id)->active, fence, false);
	if (r)
		return r;

	if (updates) {
		dma_fence_put((*id)->flushed_updates);
		(*id)->flushed_updates = dma_fence_get(updates);
	}
	job->vm_needs_flush = needs_flush;
	return 0;
}

/**
 * loonggpu_vmid_grab_used - try to reuse a VMID
 *
 * @vm: vm to allocate the id for
 * @ring: ring the job is submitted on
 * @sync: sync object the dependencies are added to
 * @fence: fence protecting the id from reuse
 * @job: job that wants to use the VMID
 * @id: resulting VMID, NULL when this VM has none
 *
 * Look for a VMID this VM already owns whose page directory matches.
 */
static int loonggpu_vmid_grab_used(struct loonggpu_vm *vm,
				 struct loonggpu_ring *ring,
				 struct loonggpu_sync *sync,
				 struct dma_fence *fence,
				 struct loonggpu_job *job,
				 struct loonggpu_vmid **id)
{
	struct loonggpu_device *adev = ring->adev;
	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;
	uint64_t fence_context = adev->fence_context + ring->idx;
	struct dma_fence *updates = sync->last_vm_update;
	int r;

	job->vm_needs_flush = vm->use_cpu_for_update;

	/* Check for a VMID already assigned to this VM. */
	list_for_each_entry_reverse((*id), &id_mgr->ids_lru, list) {
		bool needs_flush = vm->use_cpu_for_update;
		struct dma_fence *flushed;

		/* Check all the prerequisites to using this VMID */
		if ((*id)->owner != vm->entity.fence_context)
			continue;

		if ((*id)->pd_gpu_addr != job->vm_pd_addr)
			continue;

		if (!(*id)->last_flush ||
		    ((*id)->last_flush->context != fence_context &&
		     !dma_fence_is_signaled((*id)->last_flush)))
			needs_flush = true;

		flushed  = (*id)->flushed_updates;
		/* Ordering only exists within a timeline; across contexts treat
		 * the update as newer (conservative) instead of comparing. */
		if (updates && (!flushed || updates->context != flushed->context ||
				dma_fence_is_later(updates, flushed)))
			needs_flush = true;

		/* Remember this submission as a user of the VMID. */
		r = loonggpu_sync_fence(ring->adev, &(*id)->active, fence, false);
		if (r)
			return r;

		if (updates && (!flushed || updates->context != flushed->context ||
				dma_fence_is_later(updates, flushed))) {
			dma_fence_put((*id)->flushed_updates);
			(*id)->flushed_updates = dma_fence_get(updates);
		}

		job->vm_needs_flush |= needs_flush;
		return 0;
	}

	*id = NULL;
	return 0;
}

/**
 * loonggpu_vmid_grab - allocate the next free VMID
 *
 * @vm: vm to allocate an id for
 * @ring: ring the job is submitted on
 * @sync: sync object the dependencies are added to
 * @fence: fence protecting the id from reuse
 * @job: job that wants to use the VMID
 *
 * Allocate an id for the vm, adding fences to the sync object as necessary.
 */
int loonggpu_vmid_grab(struct loonggpu_vm *vm, struct loonggpu_ring *ring,
		     struct loonggpu_sync *sync, struct dma_fence *fence,
		     struct loonggpu_job *job)
{
	struct loonggpu_device *adev = ring->adev;
	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;
	struct loonggpu_vmid *idle = NULL;
	struct loonggpu_vmid *id = NULL;
	int r = 0;

	mutex_lock(&id_mgr->lock);
	r = loonggpu_vmid_grab_idle(vm, ring, sync, &idle);
	if (r || !idle)
		goto error;

	if (vm->reserved_vmid) {
		r = loonggpu_vmid_grab_reserved(vm, ring, sync, fence, job, &id);
		if (r || !id)
			goto error;
	} else {
		r = loonggpu_vmid_grab_used(vm, ring, sync, fence, job, &id);
		if (r)
			goto error;

		if (!id) {
			struct dma_fence *updates = sync->last_vm_update;

			/* Still no ID to use? Then use the idle one found earlier */
			id = idle;

			/* Remember this submission as user of the VMID */
			r = loonggpu_sync_fence(ring->adev, &id->active,
					      fence, false);
			if (r)
				goto error;

			dma_fence_put(id->flushed_updates);
			id->flushed_updates = dma_fence_get(updates);
			/*
			 * This VMID came off the idle list, so its register may
			 * still describe another VM's page directory.  The
			 * flush and its TLB invalidate stay unconditional:
			 * skipping the invalidate when the base already
			 * matches leaves a client translating into a buffer
			 * the driver has since reused, and it executes garbage
			 * commands instead of taking a clean fault.  What can
			 * be skipped safely is the base rewrite, which
			 * loonggpu_mmu.c omits when the register reads back as
			 * the value it would write (loonggpu_pgd_skip).
			 *
			 * The previous owner's fences have signalled, but a
			 * fence is a command-processor event: ask the CP itself
			 * to go idle before the base is rewritten under a walk
			 * that is still running.  Bounded and silent; a busy CP
			 * is normal here.
			 */
			loonggpu_wait_cp_idle_at_boundary(adev, "vmid handover");

			job->vm_needs_flush = true;
		}

		list_move_tail(&id->list, &id_mgr->ids_lru);
	}

	id->pd_gpu_addr = job->vm_pd_addr;
	id->owner = vm->entity.fence_context;

	if (job->vm_needs_flush) {
		dma_fence_put(id->last_flush);
		id->last_flush = NULL;
	}
	job->vmid = id - id_mgr->ids;
	job->pasid = vm->pasid;
	trace_loonggpu_vm_grab_id(vm, ring, job);

error:
	mutex_unlock(&id_mgr->lock);

	/*
	 * Console output stays outside id_mgr->lock.  dev_info() writes to the
	 * console synchronously and this runs once per submission, so holding
	 * the lock across it would serialise every VMID grab behind the
	 * console; the compute queue create/doorbell path takes the same lock.
	 * job->vmid and job->pasid were published above, before the unlock.
	 */
	if (!r && loonggpu_vmid_trace)
		dev_info(ring->adev->dev,
			 "vmid: vm pasid=0x%x vmid=%u reserved=%d pd=0x%llx\n",
			 job->pasid, job->vmid, !!vm->reserved_vmid,
			 (unsigned long long)job->vm_pd_addr);

	return r;
}

unsigned loonggpu_vmid_to_pasid(struct loonggpu_device *adev, unsigned vmid)
{
	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;

	if (vmid >= id_mgr->num_ids)
		return 0;
	return READ_ONCE(id_mgr->ids[vmid].pasid);
}

int loonggpu_vmid_alloc_reserved(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	struct loonggpu_vmid_mgr *id_mgr;
	struct loonggpu_vmid *idle;
	unsigned limit;
	int r = 0;
	int drm_vmid;

	id_mgr = &adev->vm_manager.id_mgr;
	mutex_lock(&id_mgr->lock);
	if (vm->reserved_vmid)
		goto unlock;

	/*
	 * A firmware-executed compute queue needs a VMID that neither KCD nor
	 * another DRM VM can take over while the queue is live: the firmware
	 * learns the VMID from the page-table flush, so a recycled VMID leaves
	 * the queue running under a page directory that is not its own.
	 *
	 * The DRM 1..3 / KCD 4..7 partition is sealed at init, so ask the DRM
	 * half first.  It answers only once the CPIPE is shared, which is
	 * exactly when a compute queue exists; everything else keeps the
	 * least-recently-used behaviour.
	 */
	drm_vmid = loonggpu_cpipe_drm_alloc_vmid(adev);
	if (drm_vmid >= 0) {
		idle = &id_mgr->ids[drm_vmid];
		/*
		 * Take it only when nothing else holds it.  A VMID still in
		 * the LRU is free, but one a graphics VM is executing in is
		 * not: it has been reserved at VM creation, so absence from
		 * the LRU means somebody is using it.  Give the CPIPE its bit
		 * back and fall through to the general pool.
		 */
		if (!list_empty(&idle->list)) {
			list_del_init(&idle->list);
			vm->reserved_vmid = idle;
			vm->reserved_vmid_from_drm = true;
			atomic_inc(&id_mgr->reserved_vmid_num);
			mutex_unlock(&id_mgr->lock);
			DRM_INFO("vmid: reserved DRM vmid %d for pasid 0x%x\n",
				 drm_vmid, vm->pasid);
			return 0;
		}
		loonggpu_cpipe_drm_free_vmid(adev, drm_vmid);
	}

	/*
	 * Two limits, and the tighter one is the pool.  The reservation cap is
	 * larger than the pool itself, so on its own it would not fire before
	 * ids_lru ran dry, and list_first_entry() on an empty list returns the
	 * list head - which is not a loonggpu_vmid, and ends up as an
	 * out-of-range index into id_mgr->ids[].
	 *
	 * Keep two VMIDs out of the reservation pool: a VM that does not
	 * reserve allocates from the LRU and must always find something there.
	 */
	limit = min_t(unsigned, LOONGGPU_VM_MAX_RESERVED_VMID,
		      id_mgr->num_ids > 2 ? id_mgr->num_ids - 2 : 1);
	if (atomic_inc_return(&id_mgr->reserved_vmid_num) > limit) {
		atomic_dec(&id_mgr->reserved_vmid_num);
		r = -ENOENT;
		goto unlock;
	}
	if (list_empty(&id_mgr->ids_lru)) {
		atomic_dec(&id_mgr->reserved_vmid_num);
		r = -ENOSPC;
		goto unlock;
	}
	/*
	 * Prefer a vmid whose previous user has had time to drain.  One handed
	 * out the moment it is returned can still be finishing the previous
	 * VM's page-table walk, on a directory the new VM does not have: the
	 * hardware reports an access to address 0 while the submission itself
	 * is correct.  The grace period is bounded, so a pool of not-yet-drained
	 * vmids cannot stall a new client.
	 */
	idle = NULL;
	list_for_each_entry(idle, &id_mgr->ids_lru, list) {
		if (!idle->needs_drain ||
		    time_after(jiffies, idle->free_jiffies +
				 msecs_to_jiffies(LOONGGPU_VMID_DRAIN_MS)))
			break;
	}
	if (&idle->list == &id_mgr->ids_lru)
		idle = list_first_entry(&id_mgr->ids_lru, struct loonggpu_vmid,
					list);
	idle->needs_drain = false;
	list_del_init(&idle->list);
	vm->reserved_vmid = idle;
	mutex_unlock(&id_mgr->lock);

	return 0;
unlock:
	mutex_unlock(&id_mgr->lock);
	return r;
}

void loonggpu_vmid_free_reserved(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;
	bool from_drm;
	int vmid;

	mutex_lock(&id_mgr->lock);
	if (vm->reserved_vmid) {
		vmid = (int)(vm->reserved_vmid - id_mgr->ids);
		from_drm = vm->reserved_vmid_from_drm;
		list_add_tail(&vm->reserved_vmid->list,
			      &id_mgr->ids_lru);
		vm->reserved_vmid->needs_drain = true;
		vm->reserved_vmid->free_jiffies = jiffies;
		vm->reserved_vmid = NULL;
		vm->reserved_vmid_from_drm = false;
		atomic_dec(&id_mgr->reserved_vmid_num);
		mutex_unlock(&id_mgr->lock);
		if (from_drm)
			loonggpu_cpipe_drm_free_vmid(adev, vmid);
		return;
	}
	mutex_unlock(&id_mgr->lock);
}

/**
 * loonggpu_vmid_reset - forget which VM owns a VMID
 *
 * @adev: loonggpu device structure
 * @vmid: VMID to reset
 *
 * Clearing the owner makes the next submission flush and reprogram the
 * page-directory base instead of reusing the one already in the register.
 */
void loonggpu_vmid_reset(struct loonggpu_device *adev, unsigned vmid)
{
	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;
	struct loonggpu_vmid *id = &id_mgr->ids[vmid];

	mutex_lock(&id_mgr->lock);
	id->owner = 0;
	mutex_unlock(&id_mgr->lock);
}

/**
 * loonggpu_vmid_reset_all - forget the owner of every VMID
 *
 * @adev: loonggpu device structure
 *
 * Forces a flush on the next use of each VMID; VMID 0 belongs to the kernel
 * and is left alone.
 */
void loonggpu_vmid_reset_all(struct loonggpu_device *adev)
{
	unsigned i;

	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;

	for (i = 1; i < id_mgr->num_ids; ++i)
		loonggpu_vmid_reset(adev, i);
}

/**
 * loonggpu_vmid_mgr_init - init the VMID manager
 *
 * @adev: loonggpu_device pointer
 *
 * Initialize the VM manager structures
 */
void loonggpu_vmid_mgr_init(struct loonggpu_device *adev)
{
	unsigned i;

	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;

	mutex_init(&id_mgr->lock);
	INIT_LIST_HEAD(&id_mgr->ids_lru);
	atomic_set(&id_mgr->reserved_vmid_num, 0);

	/* skip over VMID 0, since it is the system VM */
	for (i = 1; i < id_mgr->num_ids; ++i) {
		loonggpu_vmid_reset(adev, i);
		loonggpu_sync_create(&id_mgr->ids[i].active);
		list_add_tail(&id_mgr->ids[i].list, &id_mgr->ids_lru);
	}
}

/**
 * loonggpu_vmid_mgr_fini - cleanup VM manager
 *
 * @adev: loonggpu_device pointer
 *
 * Cleanup the VM manager and free resources.
 */
void loonggpu_vmid_mgr_fini(struct loonggpu_device *adev)
{
	unsigned i;

	struct loonggpu_vmid_mgr *id_mgr = &adev->vm_manager.id_mgr;

	mutex_destroy(&id_mgr->lock);
	for (i = 0; i < LOONGGPU_NUM_VMID; ++i) {
		struct loonggpu_vmid *id = &id_mgr->ids[i];

		loonggpu_sync_free(&id->active);
		dma_fence_put(id->flushed_updates);
		dma_fence_put(id->last_flush);
		dma_fence_put(id->pasid_mapping);
	}
}
