// SPDX-License-Identifier: MIT
/*
 * DRM-side user-mode compute queue frontend (LG200/LG210 CPIPE).
 *
 * Lets a compute client drive the CPIPE through /dev/dri/renderD*.  The
 * /dev/kcd interface remains a separate compatibility ABI.
 *
 * Userspace owns the MCS ring and writes the translated dispatch stream.  The
 * kernel validates the ring geometry, hands the firmware the MQD
 * (loonggpu_lgkcd_userq_create) and publishes the write pointer on DOORBELL;
 * completion is observed by userspace from the dispatch completion signal,
 * exactly as on the /dev/kcd path.  The kernel never reads the packets, so the
 * data path stays identical to the KCD flow and a malformed packet can only
 * crash its own process.
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/types.h>

#include <linux/moduleparam.h>

#include "loonggpu.h"
#include "loonggpu_drm.h"
#include "loonggpu_object.h"
#include "loonggpu_cpipe.h"
#include "loonggpu_vm.h"
#include "loonggpu_vm_it.h"
#include "loonggpu_lgkcd.h"

/*
 * Whether the DRM compute frontend sends MAP_PROCESS (the process page
 * directory) before MAP_QUEUE.  This is a module parameter because firmware
 * revisions may require either ordering.
 */
static bool userq_map_process = true;
module_param(userq_map_process, bool, 0644);
MODULE_PARM_DESC(userq_map_process,
	"Send MAP_PROCESS before MAP_QUEUE on DRM compute queues (default 1)");

/*
 * Per-queue state a DRM file needs after CREATE.  It holds no pointer into KCD
 * structures: a queue is identified to KCD by (pasid, queue_id), which is all
 * the firmware packet needs.
 */
struct loonggpu_drm_userq {
	struct list_head	list;
	u32			queue_id;	/* CPIPE slot */
	u32			pasid;
	u64			queue_va;
	u64			queue_size;
	u64			wptr;		/* last published write pointer */
	/* Stall observation: when the last doorbell was rung and the firmware
	 * read index seen last time. */
	unsigned long		last_doorbell;
	u32			last_read_index;
	bool			read_index_seen;
	/* The no-progress warning is printed once per stall episode; cleared
	 * when the read index moves or the ring drains. */
	bool			stall_reported;
	void			*stall_kmap;	/* index block, mapped once */
	/* Direct BO/VM mapping references, independent of the closing drm_file. */
	struct loonggpu_bo	*ring_bo;
	struct loonggpu_fpriv	*fpriv;
	bool			retained;
};

/*
 * How long a queue may go without its firmware read index moving before the
 * observer reports it; 0 disables the observer.
 */
unsigned int loonggpu_userq_stall_ms = 3000;
module_param_named(userq_stall_ms, loonggpu_userq_stall_ms, uint, 0644);
MODULE_PARM_DESC(userq_stall_ms,
		 "Observe a user queue this long after its last doorbell (0 disables)");

/*
 * Act on a stall the observer has confirmed: force the stalled client's queues
 * out of the firmware's tables, then fall back to device recovery if that
 * fails.  The interface offers only
 * loonggpu_lgkcd_userq_destroy(), which is per-PASID, so the granularity is
 * the client rather than the queue.  Without the action a confirmed stall is
 * final: the client blocks in drm_release and every later submission queues
 * behind firmware that never advances, so it is on by default and the
 * parameter is an opt-out for observation runs.
 */
static bool loonggpu_userq_stall_action = true;
module_param_named(userq_stall_action, loonggpu_userq_stall_action, bool, 0644);
MODULE_PARM_DESC(userq_stall_action,
		 "Act on a confirmed user-queue stall (default 1; set 0 to observe only)");

/*
 * Bind a user queue's reserved VMID to this PASID and page directory before
 * the queue is handed to the firmware.
 *
 * The binding is the sequence loonggpu_vm_flush() uses on the DRM ring
 * (SCMD32 VM_BIND, the MMU_VMID_OF_PGD write and the FTLB packet), emitted
 * through the GFX scheduler maintenance entity; userq never writes the live
 * ring itself.  A queue with no binding is not a degraded queue: it runs in a
 * VMID whose page directory is not this client's and faults on its own ring
 * page, and such a fault quarantines the CPIPE for good.
 */
static bool loonggpu_userq_bind_vmid = true;
module_param_named(userq_bind_vmid, loonggpu_userq_bind_vmid, bool, 0644);
MODULE_PARM_DESC(userq_bind_vmid,
		"Bind a user queue's reserved VMID to its PASID/PD (default 1)");

static int lg_userq_schedule_vmid_bind(struct loonggpu_device *adev,
					struct loonggpu_vm *vm,
					struct dma_fence **out_fence)
{
	struct loonggpu_ring *ring = &adev->gfx.gfx_ring[0];
	struct loonggpu_bo *root = vm->root.base.bo;
	struct loonggpu_job *job;
	struct dma_fence *update = NULL;
	u64 pd;
	int r;

	if (!adev->gfx.maintenance_entity_ready || !vm->reserved_vmid || !root)
		return -EINVAL;
	if (!ring->funcs || !ring->funcs->emit_wreg ||
	    !ring->funcs->emit_vm_flush ||
	    !adev->gmc.gmc_funcs->emit_pasid_mapping)
		return -EOPNOTSUPP;

	r = loonggpu_bo_reserve(root, true);
	if (r)
		return r;
	pd = loonggpu_bo_gpu_offset(root);
	update = dma_fence_get(vm->last_update);
	if (!pd) {
		dma_fence_put(update);
		loonggpu_bo_unreserve(root);
		return -ENODEV;
	}

	/*
	 * The maintenance job's VM flush emits the PASID mapping, the PD write
	 * and the invalidation in the same GFX frame as its fence.
	 *
	 * It carries no indirect buffer, and that is the point: the CP fetches
	 * an IB through the vmid's page directory, and this frame's first act
	 * is to make that directory the *client's* root, so an IB here would
	 * have to resolve under the client's page tables - which a kernel IB
	 * from ring_tmp_bo cannot, being a GART address.  loonggpu_ib_schedule()
	 * refuses that pairing, so this job asks for no IB at all and the frame
	 * is exactly the flush and the fence.
	 */
	r = loonggpu_job_alloc_no_ib(adev, &job, vm);
	if (r) {
		dma_fence_put(update);
		loonggpu_bo_unreserve(root);
		return r;
	}
	job->vm_pd_addr = pd;

	/* Capture the current VM update while the root reservation still
	 * serializes mapping changes.  The scheduler will wait before run_job. */
	r = loonggpu_sync_fence(adev, &job->sync, update, false);
	dma_fence_put(update);
	update = NULL;
	if (r)
		goto err_free;

	/* Reserve before publication so a successful scheduler enqueue always has
	 * a place to install the lifetime fence. */
	job->resources->vm_root_reserved = true;
	r = loonggpu_job_submit(job, &adev->gfx.maintenance_entity,
				LOONGGPU_FENCE_OWNER_VM, out_fence);
	if (r)
		goto err_free;
	/* Keep the VM/root alive until this maintenance job retires. */
	loonggpu_bo_fence(root, *out_fence, true);
	dma_fence_put(vm->last_update);
	vm->last_update = dma_fence_get(*out_fence);
	loonggpu_bo_unreserve(root);
	return 0;

err_free:
	loonggpu_bo_unreserve(root);
	dma_fence_put(update);
	loonggpu_job_free(job);
	return r;
}

/*
 * Wait for one page-table fence and report what its status says afterwards.
 *
 * Waiting is not enough: a fence that timed out, was cancelled or carries an
 * error must stop the doorbell, and the status has to be read *after* the
 * wait, because a fence can be signalled and still report an error.
 */
static int
lg_userq_wait_fence(struct dma_fence *fence)
{
	long t;
	int status;

	if (!fence)
		return 0;

	t = dma_fence_wait_timeout(fence, true,
				   msecs_to_jiffies(2 * loonggpu_lockup_timeout));
	if (t == 0)
		return -ETIME;
	if (t < 0)
		return t;

	status = dma_fence_get_status(fence);
	return status < 0 ? status : 0;
}

/*
 * Graphics CS submits validate the VM's moved BO list and wait for the page
 * table update before the engine can consume an address.  A CPIPE user queue
 * has no BO list, so its doorbell has to provide the same ordering here.
 */
static int
lg_userq_update_vm(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	struct loonggpu_bo *root = vm->root.base.bo;
	struct dma_fence *clear_fence = NULL;
	struct dma_fence *moved_fence = NULL;
	int r;

	if (!root)
		return -ENODEV;

	r = loonggpu_bo_reserve(root, true);
	if (r)
		return r;

	/* Most doorbells do not move or free a BO, so skip the VM entity and its
	 * previous fence in that common case; this also keeps the resident
	 * VM_ALWAYS_VALID compute BO contract intact.  A *newly mapped* BO is
	 * not in those lists either, but its page-table update is queued on the
	 * XDMA ring and the firmware must not run a dispatch whose buffers are
	 * not translated yet, so an unsignalled vm->last_update is waited for
	 * too. */
	{
		bool moved;
		int status = vm->last_update ? dma_fence_get_status(vm->last_update) : 1;
		if (status < 0) {
			loonggpu_bo_unreserve(root);
			return status;
		}
		spin_lock(&vm->moved_lock);
		moved = !list_empty(&vm->moved);
		spin_unlock(&vm->moved_lock);
		if (!moved && list_empty(&vm->freed) &&
		    list_empty(&vm->relocated) &&
		    status > 0) {
			loonggpu_bo_unreserve(root);
			return 0;
		}
	}

	/*
	 * The firmware learns about this queue right after this function
	 * returns, so a clear that was postponed rather than published must
	 * stop the doorbell (-EAGAIN) instead of leaving PTEs that still
	 * translate memory the client gave back; a later doorbell retries it.
	 */
	r = loonggpu_vm_clear_freed_published(adev, vm, &clear_fence);
	if (!r)
		r = loonggpu_vm_handle_moved(adev, vm);
	if (!r)
		r = loonggpu_vm_update_directories(adev, vm);
	/*
	 * Keep the clear's fence instead of replacing it with vm->last_update:
	 * the clear is submitted on adev->gfx.maintenance_entity while the moved
	 * and directory updates are submitted on vm->entity.  Different
	 * timelines, so the newer fence does not cover the older one and
	 * comparing their sequence numbers is meaningless.  Waiting only on
	 * last_update lets the doorbell through while the clear's page tables
	 * are still in flight.
	 */
	if (!r && vm->last_update)
		moved_fence = dma_fence_get(vm->last_update);
	loonggpu_bo_unreserve(root);

	/*
	 * Bounded and interruptible, and both fences are waited for.  This runs
	 * in an ioctl and every page-table job here goes to a scheduler entity,
	 * so the ring's job timeout fires first on a wedged engine; an unbounded
	 * wait would leave the caller unkillable in D state.
	 */
	if (!r) {
		r = lg_userq_wait_fence(clear_fence);
		if (!r)
			r = lg_userq_wait_fence(moved_fence);
	}
	dma_fence_put(clear_fence);
	dma_fence_put(moved_fence);
	return r;
}

/*
 * Retire a queue's VA lease.  Protected by the VM root BO reservation, the same
 * lock the map/unmap/replace/clear paths hold, so the lease cannot be observed
 * as released while a mapping change is in flight.
 */
static void
lg_userq_va_lease_clear(struct loonggpu_vm *vm, struct loonggpu_bo *bo)
{
	struct loonggpu_bo_va *bo_va;
	struct loonggpu_bo *root = vm->root.base.bo;

	if (!root || !bo)
		return;

	if (loonggpu_bo_reserve(root, false)) {
		/* Reservation failure cannot authorize an unlocked tree mutation.
		 * Leave the conservative lease in place for VM teardown. */
		return;
	}

	bo_va = loonggpu_vm_bo_find(vm, bo);
	if (bo_va) {
		bo_va->userq_va_mapped = false;
		bo_va->userq_va_start = 0;
		bo_va->userq_va_end = 0;
	}
	loonggpu_bo_unreserve(root);
}

static void
lg_userq_unpin_ring(struct loonggpu_drm_userq *q)
{
	struct loonggpu_fpriv *fpriv;
	struct loonggpu_vm *vm;

	if (!q->ring_bo)
		return;

	fpriv = q->fpriv;
	vm = &fpriv->vm;

	/* Retire the VA lease before dropping the explicit mapping reference. */
	lg_userq_va_lease_clear(vm, q->ring_bo);

	loonggpu_gem_vm_close(vm, q->ring_bo);
	loonggpu_bo_unref(&q->ring_bo);
}

static void lg_userq_release(struct loonggpu_drm_userq *q)
{
	struct loonggpu_fpriv *fpriv = q->fpriv;

	lg_userq_unpin_ring(q);
	kfree(q);
	loonggpu_fpriv_put(fpriv);
}

static bool lg_userq_size_valid(u64 size)
{
	return size >= LOONGGPU_USERQ_MIN_SIZE &&
	       size <= LOONGGPU_USERQ_MAX_SIZE &&
	       is_power_of_2(size) &&
	       IS_ALIGNED(size, 64);
}

static bool lg_userq_va_valid(struct loonggpu_vm *vm, u64 va, u64 size)
{
	struct loonggpu_bo_va_mapping *mapping;
	u64 last_byte;
	u64 first_page, last_page;

	if (!size || !IS_ALIGNED(va, 64) ||
	    check_add_overflow(va, size - 1, &last_byte))
		return false;

	first_page = va >> LOONGGPU_GPU_PAGE_SHIFT;
	last_page = last_byte >> LOONGGPU_GPU_PAGE_SHIFT;
	mapping = loonggpu_vm_bo_lookup_mapping(vm, first_page);
	if (!mapping || mapping->start > first_page)
		return false;
	/* The whole ring must lie inside one mapping, including a partial last
	 * page. */
	return mapping->last >= last_page;
}

static int
lg_userq_pin_ring(struct loonggpu_vm *vm,
		  u64 queue_va, u64 queue_size, struct loonggpu_bo **ring_bo_out)
{
	struct loonggpu_bo_va_mapping *mapping;
	struct loonggpu_bo *root, *ring_bo;
	u64 ring_start;
	int r;

	*ring_bo_out = NULL;
	if (queue_va < LOONGGPU_USERQ_INDEX_SIZE)
		return -EINVAL;

	ring_start = queue_va - LOONGGPU_USERQ_INDEX_SIZE;
	root = vm->root.base.bo;
	if (!root)
		return -ENODEV;

	/* VA operations serialize their interval-tree updates on the VM root BO. */
	r = loonggpu_bo_reserve(root, true);
	if (r)
		return r;

	if (!lg_userq_va_valid(vm, ring_start,
			       queue_size + LOONGGPU_USERQ_INDEX_SIZE)) {
		r = -EINVAL;
		goto out_unreserve;
	}

	mapping = loonggpu_vm_bo_lookup_mapping(
		vm, ring_start >> LOONGGPU_GPU_PAGE_SHIFT);
	if (!mapping || !mapping->bo_va || !mapping->bo_va->base.bo) {
		r = -EINVAL;
		goto out_unreserve;
	}

	/* Take a BO reference before dropping the root reservation that protects
	 * the mapping node returned by the interval-tree lookup. */
	ring_bo = loonggpu_bo_ref(mapping->bo_va->base.bo);
	loonggpu_bo_unreserve(root);

	r = loonggpu_gem_vm_open(vm, ring_bo);
	if (r) {
		loonggpu_bo_unref(&ring_bo);
		return r;
	}

	/* The mapping could change between lookup and acquiring its explicit
	 * reference. Revalidate under the root reservation before publishing the
	 * lease. A newly opened but different mapping must never become READY. */
	r = loonggpu_bo_reserve(root, true);
	if (r)
		goto out_close;
	mapping = loonggpu_vm_bo_lookup_mapping(vm,
				     ring_start >> LOONGGPU_GPU_PAGE_SHIFT);
	if (!lg_userq_va_valid(vm, ring_start,
			       queue_size + LOONGGPU_USERQ_INDEX_SIZE) ||
	    !mapping || !mapping->bo_va || mapping->bo_va->base.bo != ring_bo) {
		r = -EAGAIN;
		loonggpu_bo_unreserve(root);
		goto out_close;
	}
	mapping->bo_va->userq_va_start = ring_start;
	mapping->bo_va->userq_va_end = ring_start + queue_size +
				       LOONGGPU_USERQ_INDEX_SIZE;
	mapping->bo_va->userq_va_mapped = true;
	loonggpu_bo_unreserve(root);

	*ring_bo_out = ring_bo;
	return 0;

out_close:
	loonggpu_gem_vm_close(vm, ring_bo);
	loonggpu_bo_unref(&ring_bo);
	return r;

out_unreserve:
	loonggpu_bo_unreserve(root);
	return r;
}

static struct loonggpu_drm_userq *
lg_userq_find(struct loonggpu_fpriv *fpriv, u32 queue_id)
{
	struct loonggpu_drm_userq *q;

	list_for_each_entry(q, &fpriv->userq_queues, list)
		if (q->queue_id == queue_id)
			return q;
	return NULL;
}

/**
 * lg_userq_publish_stale - may this doorbell still be rung?
 *
 * @adev: device
 * @q: queue the doorbell names
 * @vm: the file's VM
 * @prepare_epoch: admission epoch sampled before the preparation began
 * @publish_epoch: admission epoch read under the admission read lock
 * @flushed: whether this doorbell performed a TLB invalidation
 * @flush_gen: the page-table generation that invalidation claimed
 * @flush_epoch: the epoch it claimed
 *
 * The guard at the top of the DOORBELL op reads state, but it is not a lock,
 * and the preparation between it and the doorbell does real work: a VM refresh
 * that can submit, then an invalidation loop.  A reset that begins and
 * finishes in that window leaves in_gpu_reset == 0 again, so re-reading the
 * flags is not enough; the admission epoch spans the whole preparation, and
 * this function is the only place that decides whether it still holds.
 *
 * Returns true when the doorbell must not be rung.  Callers turn that into
 * -EAGAIN, a bounded retry by userspace, never a success.
 */
static bool lg_userq_publish_stale(struct loonggpu_device *adev,
				   struct loonggpu_drm_userq *q,
				   struct loonggpu_vm *vm,
				   u64 prepare_epoch, u64 publish_epoch,
				   bool flushed, u64 flush_gen, u64 flush_epoch)
{
	/* A reset ran (or admission closed) across the preparation. */
	if (publish_epoch != prepare_epoch)
		return true;

	/* The hardware or the pipe stopped being able to accept work. */
	if (READ_ONCE(adev->in_gpu_reset) ||
	    !loonggpu_cpipe_drm_ready(adev) ||
	    loonggpu_cpipe_resources_quarantined(adev))
		return true;

	/* The queue or the file went away while the preparation was running. */
	if (READ_ONCE(q->retained) || READ_ONCE(vm->closing))
		return true;

	/*
	 * The invalidation this doorbell performed has to still be the one that
	 * covers the tables: a page-table change after the flush means the
	 * firmware would walk entries nothing invalidated.
	 */
	if (flushed &&
	    (READ_ONCE(vm->pt_gen) != flush_gen || flush_epoch != publish_epoch))
		return true;

	return false;
}

/**
 * loonggpu_drm_userq_ioctl - DRM_IOCTL_LOONGGPU_USERQ
 *
 * Creates, frees, or rings the doorbell of a user-mode CPIPE compute queue.
 * Only LOONGGPU_HW_IP_COMPUTE is supported; the graphics path keeps using its
 * kernel ring.
 */
int loonggpu_drm_userq_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_fpriv *fpriv = filp->driver_priv;
	struct loonggpu_vm *vm = &fpriv->vm;
	union drm_loonggpu_userq *args = data;
	struct loonggpu_drm_userq *q;
	struct dma_fence *bind_fence = NULL;
	u32 pasid;
	long wait_ret;
	bool bind_uncertain = false;
	bool admission_held = false;
	/* The doorbell's ticket: the epoch is sampled before the preparation (a
	 * VM refresh that can wait, then an invalidation loop) and compared
	 * under the admission read lock at the publish, because a reset can
	 * begin and finish inside that window. */
	u64 prepare_epoch = 0;
	bool flushed = false;
	u64 flush_gen = 0, flush_epoch = 0;
	int r;

	if (!adev->kcd.dev)
		return -ENODEV;
	if (adev->family_type != CHIP_LG200 &&
	    adev->family_type != CHIP_LG210)
		return -ENODEV;
	if (args->in.ip_type != LOONGGPU_HW_IP_COMPUTE)
		return -EINVAL;

	switch (args->in.op) {
	case LOONGGPU_USERQ_OP_CREATE:
		if (!lg_userq_size_valid(args->in.queue_size))
			return -EINVAL;
		if (args->in.queue_va < LOONGGPU_USERQ_INDEX_SIZE)
			return -EINVAL;
		/*
		 * A compute queue needs a PASID for interrupt attribution.
		 * The DRM VM gets one whenever it is mapped for GPU use.
		 */
		pasid = READ_ONCE(vm->pasid);
		if (!pasid)
			return -EINVAL;

		q = kzalloc(sizeof(*q), GFP_KERNEL);
		if (!q)
			return -ENOMEM;
		q->fpriv = fpriv;
		loonggpu_fpriv_get(fpriv);

		mutex_lock(&fpriv->userq_lock);
		/*
		 * The LG200 userq teardown packet is filtered by PASID, not by
		 * queue id.  Keeping more than one DRM queue on this PASID would
		 * therefore make FREE of one queue tear down its siblings.  Mesa
		 * owns one queue per logical device; reject a second queue until a
		 * reviewed per-queue UNMAP packet exists.
		 */
		if (fpriv->userq_count || fpriv->userq_creating ||
		    fpriv->userq_retained) {
			r = -EBUSY;
			goto err_unlock;
		}
		fpriv->userq_creating = true;

		/*
		 * Fail closed once timeout-retained resources fill the ledger:
		 * each new queue could add another object that can never be
		 * reclaimed, so refuse rather than leak without bound.
		 */
		if (loonggpu_cpipe_retired_full(adev)) {
			r = -ENOSPC;
			goto err_unlock;
		}

		/*
		 * Admit the DRM frontend to the CPIPE on first use.  This only
		 * flips KCD_ONLY -> SHARED; the queue/VMID partition is sealed
		 * at init and cannot move, so a KCD queue is never displaced.
		 */
		r = loonggpu_cpipe_enter_shared(adev);
		if (r)
			goto err_unlock;

		/*
		 * The firmware learns a user queue's VMID from the PASID
		 * binding that a page-table flush emits, so a queue without one
		 * runs in a VMID whose page directory is not this client's and
		 * faults on its own ring page.  Such a fault is unresolvable and
		 * quarantines the CPIPE in a way no in-driver reset can clear.
		 * Hold the VMID for as long as this file owns a compute queue,
		 * and bind it to this PASID and page directory before the queue
		 * is handed over.  Both steps are fatal to CREATE: refusing
		 * compute is recoverable, wedging the GPU is not.
		 */
		if (!vm->reserved_vmid) {
			r = loonggpu_vmid_alloc_reserved(adev, vm);
			if (r) {
				dev_err(adev->dev,
					"userq: no VMID can be reserved for pasid 0x%x (%d); refusing the compute queue rather than running it in a foreign VMID\n",
					vm->pasid, r);
				goto err_unlock;
			}
		}

		if (loonggpu_userq_bind_vmid) {
			r = lg_userq_schedule_vmid_bind(adev, vm, &bind_fence);
			if (r) {
				dev_err(adev->dev,
					"userq: cannot bind the reserved VMID to pasid 0x%x (%d); refusing the compute queue (an unbound queue faults in a foreign VMID and the CPIPE cannot be reset)\n",
					vm->pasid, r);
				goto err_unlock;
			}
			/* The scheduler owns ring publication.  Never wait for its
			 * fence while userq_lock is held. */
			mutex_unlock(&fpriv->userq_lock);
			wait_ret = dma_fence_wait_timeout(bind_fence, true,
						msecs_to_jiffies(2000));
			if (wait_ret <= 0) {
				r = wait_ret < 0 ? wait_ret : -ETIMEDOUT;
				bind_uncertain = true;
				fpriv->userq_retained = true;
			} else if (dma_fence_get_status(bind_fence) < 0)
				r = dma_fence_get_status(bind_fence);
			dma_fence_put(bind_fence);
			bind_fence = NULL;
			mutex_lock(&fpriv->userq_lock);
			if (r) {
				dev_err(adev->dev,
					"userq: VMID maintenance job failed for pasid 0x%x (%d)\n",
					vm->pasid, r);
				goto err_unlock;
			}
		}

		/*
		 * Queue ids are per-PASID, so the slot comes from this file's
		 * own bitmap.  Two DRM clients may both use slot 0; the
		 * firmware keeps them apart by PASID, same as KCD does.
		 */
		r = find_first_zero_bit(fpriv->userq_slot_bitmap,
					LOONGGPU_MAX_COMPUTE_QUEUES);
		if (r >= loonggpu_cpipe_queue_slots(adev) ||
		    r >= LOONGGPU_MAX_COMPUTE_QUEUES) {
			r = -ENOSPC;
			goto err_unlock;
		}
		__set_bit(r, fpriv->userq_slot_bitmap);
		q->queue_id = r;
		q->pasid = pasid;
		q->queue_va = args->in.queue_va;
		q->queue_size = args->in.queue_size;

		/* Keep the BO and its vm_bo reference after userspace drops the
		 * GEM handle.  A queue teardown timeout must not let the VA be
		 * removed or reused while the firmware may still own the MQD. */
		r = lg_userq_pin_ring(vm, args->in.queue_va,
				      args->in.queue_size, &q->ring_bo);
		if (r)
			goto err_free_queue;

		/*
		 * Wait for any pending page-table update before handing this
		 * queue to the firmware.  The index block and ring live in the
		 * client's BOs and CREATE is the first moment the firmware is
		 * told about them, so a queue announced before its own ring is
		 * translated faults one step earlier than the doorbell does.
		 */
		mutex_unlock(&fpriv->userq_lock);
		r = lg_userq_update_vm(adev, vm);
		mutex_lock(&fpriv->userq_lock);
		if (r)
			goto err_free_queue;
		r = loonggpu_admission_read_lock(adev, NULL);
		if (r)
			goto err_free_queue;
		admission_held = true;

		/*
		 * The firmware needs the process page directory before it can
		 * translate this PASID's queue virtual addresses.  Emit it for
		 * every CREATE: sending it only for the file's first queue
		 * leaves the PASID unmapped after UNMAP_QUEUE, and a later queue
		 * with the same PASID and queue id then stalls at its first
		 * doorbell.
		 */
		if (userq_map_process) {
			struct loonggpu_bo *root = vm->root.base.bo;
			u64 pgd;

			if (!root) {
				r = -ENODEV;
				goto err_free_queue;
			}

			/*
			 * The PD address is taken at use time, the way the
			 * graphics path does it in loonggpu_cs_ib_vm_chunk(),
			 * because it moves when the PD BO migrates.
			 */
			r = loonggpu_bo_reserve(root, true);
			if (r)
				goto err_free_queue;
			pgd = loonggpu_bo_gpu_offset(root);
			loonggpu_bo_unreserve(root);
			if (!pgd) {
				r = -ENODEV;
				goto err_free_queue;
			}
			q->retained = true; /* firmware acceptance may become unknown */
			r = loonggpu_lgkcd_userq_map_process(adev, pasid, pgd);
			if (r)
				goto err_free_queue;
		}

		q->retained = true;
		r = loonggpu_lgkcd_userq_create(adev, pasid, q->queue_id,
						args->in.queue_va,
						args->in.queue_size);
		if (r)
			goto err_free_queue;
		q->retained = false;

		/*
		 * Publish DRM ownership only after the queue is live, so an
		 * interrupt cannot arrive attributed to a queue that failed to
		 * map.
		 *
		 * compute_owner is what loonggpu_cpipe_irq_owner() keys on.
		 * is_compute_context is deliberately not set: it routes page
		 * faults into the KCD SVM/HMM restore path, which is only valid
		 * for a VM that went through loonggpu_vm_make_compute().  A DRM
		 * compute VM keeps ordinary fault handling, and its CPIPE
		 * interrupts are attributed by PASID and compute_owner alone.
		 */
		WRITE_ONCE(vm->compute_owner, LOONGGPU_CPIPE_OWNER_DRM);

		q->pasid = pasid;
		q->queue_va = args->in.queue_va;
		q->queue_size = args->in.queue_size;

		list_add_tail(&q->list, &fpriv->userq_queues);
		fpriv->userq_count++;
		fpriv->userq_creating = false;
		loonggpu_admission_read_unlock(adev);
		admission_held = false;
		args->out.queue_id = q->queue_id;
		mutex_unlock(&fpriv->userq_lock);

		DRM_INFO("userq: created compute queue id=%u pasid=0x%x va=0x%llx size=0x%llx\n",
			 q->queue_id, pasid, q->queue_va, q->queue_size);
		return 0;

err_free_queue:
		if (admission_held) {
			loonggpu_admission_read_unlock(adev);
			admission_held = false;
		}
		if (q->retained) {
			/* An error from a firmware transaction is not proof that the
			 * process/queue was never installed. Keep the exact BO/VA/VMID
			 * owners, including on failed CREATE, until retraction succeeds. */
			WRITE_ONCE(vm->compute_owner, LOONGGPU_CPIPE_OWNER_DRM);
			fpriv->userq_retained = true;
			fpriv->userq_creating = false;
			list_add_tail(&q->list, &fpriv->userq_queues);
			fpriv->userq_count++;
			loonggpu_cpipe_quarantine_resources(adev);
			loonggpu_cpipe_retire_resource(adev, pasid,
					       LOONGGPU_RETIRE_USERQ_CREATE_UNCERTAIN);
			mutex_unlock(&fpriv->userq_lock);
			return r;
		}
		__clear_bit(q->queue_id, fpriv->userq_slot_bitmap);
		mutex_unlock(&fpriv->userq_lock);
		lg_userq_unpin_ring(q);
		mutex_lock(&fpriv->userq_lock);
		if (!bind_uncertain && !fpriv->userq_count && vm->reserved_vmid)
			loonggpu_vmid_free_reserved(adev, vm);
		fpriv->userq_creating = false;
err_unlock:
		if (!bind_uncertain && fpriv->userq_creating && !fpriv->userq_count &&
		    vm->reserved_vmid)
			loonggpu_vmid_free_reserved(adev, vm);
		if (bind_fence) {
			dma_fence_put(bind_fence);
			bind_fence = NULL;
		}
		if (fpriv->userq_creating)
			fpriv->userq_creating = false;
		mutex_unlock(&fpriv->userq_lock);
		lg_userq_release(q);
		return r;

	case LOONGGPU_USERQ_OP_FREE:
		mutex_lock(&fpriv->userq_lock);
		q = lg_userq_find(fpriv, args->in.queue_id);
		if (!q) {
			mutex_unlock(&fpriv->userq_lock);
			return -EINVAL;
		}
		pasid = q->pasid;
		r = loonggpu_lgkcd_userq_destroy(adev, pasid);
		if (r) {
			mutex_unlock(&fpriv->userq_lock);
			return r;
		}
		list_del(&q->list);
		fpriv->userq_count--;
		/*
		 * Release the slot only after the firmware has acknowledged the
		 * unmap, so a subsequent CREATE cannot reuse a live queue id.
		 */
		__clear_bit(q->queue_id, fpriv->userq_slot_bitmap);

		if (!fpriv->userq_count) {
			fpriv->userq_retained = false;
			WRITE_ONCE(vm->compute_owner, LOONGGPU_CPIPE_OWNER_NONE);
			/* Last queue gone: the VMID can go back to the
			 * partition.  Keeping it would starve other compute
			 * clients of the three DRM VMIDs. */
			loonggpu_vmid_free_reserved(adev, vm);
		}
		lg_userq_unpin_ring(q);
		mutex_unlock(&fpriv->userq_lock);
		lg_userq_release(q);
		return 0;

	case LOONGGPU_USERQ_OP_DOORBELL:
		{
		if (!IS_ALIGNED(args->in.wptr, 64))
			return -EINVAL;

		/*
		 * A doorbell is a direct poke at the firmware's queue tables, so
		 * it must not be delivered while the device is being reset or
		 * while the CPIPE is in a state that cannot accept work.  The
		 * admission check belongs here because the doorbell is client-visible.
		 * The CPIPE state is the shared gate: recovery_begin() sets it
		 * before any hardware is touched.
		 */
		if (READ_ONCE(adev->in_gpu_reset) ||
		    !loonggpu_cpipe_drm_ready(adev) ||
		    loonggpu_cpipe_resources_quarantined(adev)) {
			/* This runs before the mutex_lock below, so it must not
			 * drop userq_lock. */
			pr_info_ratelimited("loonggpu: refusing userq doorbell during reset/recovery (state %u, in_gpu_reset %d)\n",
					    adev->gfx.mec.cpipe.state,
					    READ_ONCE(adev->in_gpu_reset));
			return -EAGAIN;
		}

		/* Hold userq_lock across the VM refresh and the doorbell, not just
		 * across the lookup.  FREE takes this lock too, and it releases the
		 * ring BO's VA mapping before dropping it; a doorbell slipping in
		 * between would publish a write pointer for a queue whose ring the
		 * firmware has already been told to forget. */
		mutex_lock(&fpriv->userq_lock);
		q = lg_userq_find(fpriv, args->in.queue_id);
		if (!q || args->in.wptr >= q->queue_size) {
			mutex_unlock(&fpriv->userq_lock);
			return -EINVAL;
		}
		if (q->retained || READ_ONCE(vm->closing)) {
			mutex_unlock(&fpriv->userq_lock);
			return -EIO;
		}
		q->wptr = args->in.wptr;

		/* The ticket for this doorbell: the epoch sampled here is what the
		 * publish re-check compares against, because a reset can begin and
		 * finish during the preparation and leave in_gpu_reset == 0. */
		prepare_epoch = atomic64_read(&adev->admission_epoch);

		/* Refresh any moved resource mappings before CPIPE sees this stream. */
		r = lg_userq_update_vm(adev, vm);

		/*
		 * A page-table update that retired is not yet a mapping the
		 * firmware can use: the TLB still holds what it learned the last
		 * time it walked that VA, including a stale negative entry from an
		 * earlier fault, and that keeps a present, fence-signalled mapping
		 * faulting.  The compute submission path performs the same
		 * invalidation before publishing the doorbell.
		 *
		 * Here the guard is vm->pt_gen / vm->flushed_gen, bumped by
		 * loonggpu_vm_update_ptes() whenever the tables change, and
		 * loonggpu_gmc_flush_gpu_tlb() is synchronous on this hardware, so
		 * the doorbell below cannot overtake the invalidation.
		 */
		if (!r && vm->compute_owner != LOONGGPU_CPIPE_OWNER_NONE &&
		    (READ_ONCE(vm->pt_gen) != READ_ONCE(vm->userq_flushed_gen) ||
		     READ_ONCE(vm->userq_flushed_epoch) != atomic64_read(&adev->admission_epoch))) {
			const u64 gen = READ_ONCE(vm->pt_gen);

			/*
			 * Flush the VMID the CPIPE executes the queue under,
			 * which is not the VM's own VMID: every user queue is
			 * created through the KCD queue manager, and that
			 * hard-codes q_properties->vmid = 0.  Nothing in this
			 * driver programs vmid 0's page-table base from a VM
			 * either, so the association between a VM and the VMID
			 * the hardware walks is not visible here.  Rather than
			 * guess which VMID that is, invalidate all of them: an
			 * FTLB per VMID is cheap, this only happens when the
			 * tables actually changed, and a missed invalidation is
			 * what leaves a present mapping faulting.
			 */
			unsigned int vmid;

			r = 0;
			for (vmid = 0; vmid < LOONGGPU_LG2XX_NUM_HW_VMIDS; ++vmid) {
				r = loonggpu_gmc_flush_gpu_tlb(adev, vmid);
				if (r)
					break;
			}
			if (!r) {
				flushed = true;
				flush_gen = gen;
				flush_epoch = atomic64_read(&adev->admission_epoch);
				WRITE_ONCE(vm->userq_flushed_gen, gen);
				WRITE_ONCE(vm->userq_flushed_epoch, flush_epoch);
			} else
				pr_err_ratelimited("loonggpu: TLB flush of vmid %u failed (%d); refusing the doorbell\n",
						   vmid, r);
		}

		/*
		 * Publish.  The admission read side is taken here and held across
		 * the doorbell only - never across the waits above, which is what
		 * keeps a writer from queueing behind a GPU wait that only it can
		 * end - and the ticket is re-checked under it: a reset that ran
		 * during the preparation, a queue or file that went away, or a
		 * page-table change after the flush all turn this into -EAGAIN.
		 */
		if (!r) {
			u64 publish_epoch;

			r = loonggpu_admission_read_lock(adev, &publish_epoch);
			if (!r) {
				if (lg_userq_publish_stale(adev, q, vm, prepare_epoch,
							   publish_epoch, flushed,
							   flush_gen, flush_epoch)) {
					pr_info_ratelimited("loonggpu: userq doorbell refused: the preparation no longer matches the device (prepare epoch %llu, publish epoch %llu, flushed %d)\n",
							    (unsigned long long)prepare_epoch,
							    (unsigned long long)publish_epoch,
							    flushed);
					r = -EAGAIN;
				} else {
					r = loonggpu_lgkcd_userq_doorbell(adev, q->pasid,
									  q->queue_id);
				}
				loonggpu_admission_read_unlock(adev);
			}
		}

		/* Start (or restart) the stall observer for this client. */
		if (!r && loonggpu_userq_stall_ms) {
			q->last_doorbell = jiffies;
			if (!READ_ONCE(fpriv->userq_stall_armed)) {
				fpriv->userq_stall_adev = adev;
				WRITE_ONCE(fpriv->userq_stall_armed, true);
				schedule_delayed_work(&fpriv->userq_stall_work,
					msecs_to_jiffies(loonggpu_userq_stall_ms));
			}
		}
		mutex_unlock(&fpriv->userq_lock);
		return r;
		}

	default:
		return -EINVAL;
	}
}

/**
 * loonggpu_drm_userq_fini - retract every queue a file still owns
 *
 * Called when the DRM file closes.  A queue still published to the firmware
 * must be retracted, otherwise the CPIPE keeps a slot pointing at freed
 * userspace memory.
 */
int loonggpu_drm_userq_fini(struct loonggpu_device *adev,
			    struct drm_file *filp,
			    struct loonggpu_fpriv *fpriv)
{
	struct loonggpu_drm_userq *q, *tmp;
	int r;

	/* The observer takes userq_lock, so cancel it before taking the lock. */
	cancel_delayed_work_sync(&fpriv->userq_stall_work);
	WRITE_ONCE(fpriv->userq_stall_armed, false);

	mutex_lock(&fpriv->userq_lock);
	list_for_each_entry_safe(q, tmp, &fpriv->userq_queues, list) {
		r = adev->kcd.dev
			? loonggpu_lgkcd_userq_destroy(adev, q->pasid)
			: -ENODEV;
		if (r) {
			/* Keep fpriv, PASID, BO and vm_bo reference alive.  The
			 * caller must skip VM teardown because the queue may still
			 * be fetching from this address space. */
			loonggpu_cpipe_quarantine_resources(adev);
			mutex_unlock(&fpriv->userq_lock);
			return r;
		}
		list_del(&q->list);
		fpriv->userq_count--;
		__clear_bit(q->queue_id, fpriv->userq_slot_bitmap);
		if (q->stall_kmap) {
			loonggpu_bo_kunmap(q->ring_bo);
			q->stall_kmap = NULL;
		}
		lg_userq_unpin_ring(q);
		lg_userq_release(q);
	}
	WRITE_ONCE(fpriv->vm.compute_owner, LOONGGPU_CPIPE_OWNER_NONE);
	mutex_unlock(&fpriv->userq_lock);
	return 0;
}

/*
 * Read the queue's index block and report progress.  The block is the first 64
 * bytes of the pinned ring BO: write index at 0, read index 8 bytes later.
 */
static void lg_userq_stall_work(struct work_struct *work)
{
	struct loonggpu_fpriv *fpriv = container_of(to_delayed_work(work),
						    struct loonggpu_fpriv,
						    userq_stall_work);
	struct loonggpu_device *adev = fpriv->userq_stall_adev;
	struct loonggpu_drm_userq *q, *tmp;
	unsigned long timeout = msecs_to_jiffies(loonggpu_userq_stall_ms);
	u32 stall_pasid = ~0u;
	bool rearm = false;

	if (unlikely(!adev)) {
		WRITE_ONCE(fpriv->userq_stall_armed, false);
		return;
	}

	mutex_lock(&fpriv->userq_lock);
	list_for_each_entry(q, &fpriv->userq_queues, list) {
		void *kmap = NULL;
		u32 w, r;

		if (time_before(jiffies, q->last_doorbell + timeout)) {
			rearm = true;
			continue;
		}
		if (!q->stall_kmap && q->ring_bo) {
			/* Map the pinned ring BO once and keep it: offset 0 is the
			 * index block, so the firmware's read index is simply word
			 * 2 of it. */
			if (loonggpu_bo_kmap(q->ring_bo, &q->stall_kmap))
				q->stall_kmap = NULL;
		}
		if (!q->stall_kmap)
			continue;
		kmap = q->stall_kmap;
		w = READ_ONCE(((u32 *)kmap)[0]);	/* write index */
		r = READ_ONCE(((u32 *)kmap)[2]);	/* read index, 8 bytes after */

		const bool stalled = q->read_index_seen && r == q->last_read_index;

		/* "No progress" is only meaningful while the client has work
		 * outstanding, which on a ring is a write index ahead of the read
		 * index: a queue that finished long ago also has an old doorbell
		 * and an unmoved read index, and reporting that as a stall would
		 * retract a healthy client. */
		if (w == r) {
			q->read_index_seen = false;
			q->stall_reported = false;
			continue;
		}
		if (r != q->last_read_index)
			q->stall_reported = false;
		if (!q->read_index_seen || r != q->last_read_index)
			pr_info("loonggpu: userq %u (pasid 0x%x) index block: w=%u r=%u; "
				"client wptr=%llu%s\n",
				q->queue_id, q->pasid, w, r,
				(unsigned long long)q->wptr,
				q->read_index_seen ? " (read index advanced)" : " (first look)");

		if (stalled && !q->stall_reported) {
			q->stall_reported = true;
			pr_warn("loonggpu: userq %u (pasid 0x%x) no progress: w=%u r=%u for at least %u ms%s\n",
				q->queue_id, q->pasid, w, r,
				loonggpu_userq_stall_ms,
				loonggpu_userq_stall_action
					? "; retracting the client"
					: " (observe only)");
		}
		q->last_read_index = r;
		q->read_index_seen = true;

		/* Work is still outstanding, so sample the firmware index again:
		 * a queue looked at only once can never confirm a stall. */
		rearm = true;

		if (stalled && loonggpu_userq_stall_action) {
			/* Queue-scoped action first, device recovery only if
			 * that fails. */
			pr_err("loonggpu: userq %u stalled with w=%u r=%u; retracting pasid 0x%x\n",
			       q->queue_id, w, r, q->pasid);
			stall_pasid = q->pasid;
		}
	}
	mutex_unlock(&fpriv->userq_lock);

	if (stall_pasid != ~0u) {
		int sr;

		/*
		 * Hold userq_lock across the firmware teardown and the software
		 * cleanup, exactly like FREE does, so a concurrent FREE cannot
		 * destroy the same PASID twice and a teardown that succeeds
		 * cannot leave a live queue struct behind.
		 */
		mutex_lock(&fpriv->userq_lock);
		sr = adev->kcd.dev
			? loonggpu_lgkcd_userq_destroy(adev, stall_pasid)
			: -ENODEV;

		if (sr) {
			mutex_unlock(&fpriv->userq_lock);
			pr_err("loonggpu: userq retraction of pasid 0x%x failed (%d); requesting device recovery\n",
			       stall_pasid, sr);
			WRITE_ONCE(adev->force_full_reset, true);
			loonggpu_cpipe_schedule_recovery(adev);
		} else {
			/*
			 * The firmware has dropped every queue on this PASID.
			 * Mirror FREE's cleanup so a later DOORBELL cannot be
			 * delivered to a queue the firmware no longer owns and
			 * the slot/VMID are returned.
			 */
			list_for_each_entry_safe(q, tmp, &fpriv->userq_queues, list) {

				if (q->pasid != stall_pasid)
					continue;

				list_del(&q->list);
				fpriv->userq_count--;
				__clear_bit(q->queue_id, fpriv->userq_slot_bitmap);
				if (q->stall_kmap) {
					loonggpu_bo_kunmap(q->ring_bo);
					q->stall_kmap = NULL;
				}
				lg_userq_unpin_ring(q);
				lg_userq_release(q);
			}
			if (!fpriv->userq_count) {
				WRITE_ONCE(fpriv->vm.compute_owner,
					   LOONGGPU_CPIPE_OWNER_NONE);
				loonggpu_vmid_free_reserved(adev, &fpriv->vm);
			}
			mutex_unlock(&fpriv->userq_lock);
		}
	}

	if (rearm && loonggpu_userq_stall_ms)
		schedule_delayed_work(&fpriv->userq_stall_work,
				      msecs_to_jiffies(loonggpu_userq_stall_ms));
	else
		WRITE_ONCE(fpriv->userq_stall_armed, false);
}

void loonggpu_drm_userq_early_init(struct loonggpu_fpriv *fpriv)
{
	mutex_init(&fpriv->userq_lock);
	INIT_LIST_HEAD(&fpriv->userq_queues);
	fpriv->userq_count = 0;
	fpriv->userq_creating = false;
	fpriv->userq_retained = false;
	INIT_DELAYED_WORK(&fpriv->userq_stall_work, lg_userq_stall_work);
	fpriv->userq_stall_armed = false;
	bitmap_zero(fpriv->userq_slot_bitmap, LOONGGPU_MAX_COMPUTE_QUEUES);
}
