#include <linux/dma-fence-array.h>
#include <linux/interval_tree_generic.h>
#include <linux/idr.h>
#include <linux/overflow.h>
#include "loonggpu.h"
#include "loonggpu_drm.h"
#include "loonggpu_trace.h"
#include "loonggpu_vm_it.h"
#include "loonggpu_gmc.h"
#include "loonggpu_lgkcd.h"
#include "loonggpu_cpipe.h"
#include "loonggpu_cp.h"
#include "loonggpu_helper.h"

extern int loonggpu_vmid_handover_idle;
#include "kcd_svm.h"
#include "loonggpu_gtt_mgr_helper.h"

/**
 * DOC: GPUVM
 *
 * GPUVM is similar to the legacy gart on older asics, however
 * rather than there being a single global gart table
 * for the entire GPU, there are multiple VM page tables active
 * at any given time.  The VM page tables can contain a mix
 * vram pages and system memory pages and system memory pages
 * can be mapped as snooped (cached system pages) or unsnooped
 * (uncached system pages).
 * Each VM has an ID associated with it and there is a page table
 * associated with each VMID.  When execting a command buffer,
 * the kernel tells the the ring what VMID to use for that command
 * buffer.  VMIDs are allocated dynamically as commands are submitted.
 * The userspace drivers maintain their own address space and the kernel
 * sets up their pages tables accordingly when they submit their
 * command buffers and a VMID is assigned.
 * Cayman/Trinity support up to 8 active VMs at any given time;
 * SI supports 16.
 */

/**
 * loonggpu_vm_bo_base_init - Adds bo to the list of bos associated with the vm
 *
 * @base: base structure for tracking BO usage in a VM
 * @vm: vm to which bo is to be added
 * @bo: loonggpu buffer object
 *
 * Initialize a bo_va_base structure and add it to the appropriate lists
 *
 */
static void loonggpu_vm_bo_base_init(struct loonggpu_vm_bo_base *base,
				   struct loonggpu_vm *vm,
				   struct loonggpu_bo *bo)
{
	lg_dma_resv_t *bo_dma_resv, *root_dma_resv;

	base->vm = vm;
	base->bo = bo;
	INIT_LIST_HEAD(&base->bo_list);
	INIT_LIST_HEAD(&base->vm_status);

	if (!bo)
		return;

	list_add_tail(&base->bo_list, &bo->va);

	if (bo->tbo.type == ttm_bo_type_kernel)
		list_move(&base->vm_status, &vm->relocated);

	bo_dma_resv = to_dma_resv(bo);
	root_dma_resv = to_dma_resv(vm->root.base.bo);
	if (bo_dma_resv != root_dma_resv)
		return;

	if (bo->preferred_domains &
	    loonggpu_mem_type_to_domain(lg_get_bo_mem_type(bo)))
		return;

	/*
	 * The per-VM BO is currently evicted: queue it for validation on
	 * the next VM use and it cannot fault.
	 */
	list_move_tail(&base->vm_status, &vm->evicted);
	base->moved = true;
}

static u32 loonggpu_get_pde_pte_size (struct loonggpu_device *ldev)
{
	return ldev->vm_manager.pde_pte_bytes;
}

/**
 * loonggpu_vm_level_shift - return the addr shift for each level
 *
 * @ldev: loonggpu_device pointer
 * @level: VMPT level
 *
 * Returns:
 * The number of bits the pfn needs to be right shifted for a level.
 */
static unsigned loonggpu_vm_level_shift(struct loonggpu_device *ldev,
				      unsigned level)
{
	unsigned shift = 0xff;

	switch (level) {
	case LOONGGPU_VM_DIR0:
		shift = ldev->vm_manager.dir0_shift - ldev->vm_manager.dir2_shift;
		break;
	case LOONGGPU_VM_DIR1:
		shift = ldev->vm_manager.dir1_shift - ldev->vm_manager.dir2_shift;
		break;
	case LOONGGPU_VM_DIR2:
		shift = 0;
		break;
	default:
		dev_err(ldev->dev, "the level%d isn't supported.\n", level);
	}

	return shift;
}

/**
 * loonggpu_vm_set_pasid - manage pasid and vm ptr mapping
 *
 * @adev: loonggpu_device pointer
 * @vm: loonggpu_vm pointer
 * @pasid: the pasid the VM is using on this GPU
 *
 * Set the pasid this VM is using on this GPU, can also be used to remove the
 * pasid by passing in zero.
 *
 */
int loonggpu_vm_set_pasid(struct loonggpu_device *adev, struct loonggpu_vm *vm,
			u32 pasid)
{
	unsigned long flags;
	u32 old_pasid;
	int r;

	if (vm->pasid == pasid)
		return 0;

	old_pasid = vm->pasid;
	spin_lock_irqsave(&adev->vm_manager.pasid_lock, flags);
	if (!pasid) {
		if (vm->pasid_published)
			idr_remove(&adev->vm_manager.pasid_idr, old_pasid);
		vm->pasid_published = false;
		vm->pasid = 0;
		spin_unlock_irqrestore(&adev->vm_manager.pasid_lock, flags);
		return 0;
	}

	r = idr_alloc(&adev->vm_manager.pasid_idr, vm, pasid, pasid + 1,
		      GFP_ATOMIC);
	if (r < 0) {
		spin_unlock_irqrestore(&adev->vm_manager.pasid_lock, flags);
		return r;
	}
	if (vm->pasid_published)
		idr_remove(&adev->vm_manager.pasid_idr, old_pasid);
	vm->pasid = pasid;
	vm->pasid_published = true;
	spin_unlock_irqrestore(&adev->vm_manager.pasid_lock, flags);

	return 0;
}

/**
 * loonggpu_vm_num_entries - return the number of entries in a PD/PT
 *
 * @ldev: loonggpu_device pointer
 * @level: VMPT level
 *
 * Returns:
 * The number of entries in a page directory or page table.
 */
static unsigned loonggpu_vm_num_entries(struct loonggpu_device *ldev,
				      unsigned level)
{
	unsigned width = 0;

	switch (level) {
	case LOONGGPU_VM_DIR0:
		width = ldev->vm_manager.dir0_width;
		break;
	case LOONGGPU_VM_DIR1:
		width = ldev->vm_manager.dir1_width;
		break;
	case LOONGGPU_VM_DIR2:
		width = ldev->vm_manager.dir2_width;
		break;
	default:
		dev_err(ldev->dev, "the level%d isn't supported.\n", level);
	}

	return 1 << width;
}

/**
 * loonggpu_vm_bo_size - returns the size of the BOs in bytes
 *
 * @ldev: loonggpu_device pointer
 * @level: VMPT level
 *
 * Returns:
 * The size of the BO for a page directory or page table in bytes.
 */
static unsigned loonggpu_vm_bo_size(struct loonggpu_device *ldev, unsigned level)
{
	return LOONGGPU_GPU_PAGE_ALIGN(loonggpu_vm_num_entries(ldev, level) *
				loonggpu_get_pde_pte_size(ldev));
}

/**
 * loonggpu_vm_get_pd_bo - add the VM PD to a validation list
 *
 * @vm: vm providing the BOs
 * @validated: head of validation list
 * @entry: entry to add
 *
 * Add the page directory to the list of BOs to
 * validate for command submission.
 */
void loonggpu_vm_get_pd_bo(struct loonggpu_vm *vm,
			 struct list_head *validated,
			 struct loonggpu_bo_list_entry *entry)
{
	entry->robj = vm->root.base.bo;
	entry->priority = 0;
	entry->tv.bo = &entry->robj->tbo;
	lg_ttm_validate_buffer_set_shared(&entry->tv, true);
	entry->user_pages = NULL;
	list_add(&entry->tv.head, validated);
}

/**
 * loonggpu_vm_validate_pt_bos - validate the page table BOs
 *
 * @ldev: loonggpu device pointer
 * @vm: vm providing the BOs
 * @validate: callback to do the validation
 * @param: parameter for the validation callback
 *
 * Validate the page table BOs on command submission if neccessary.
 *
 * Returns:
 * Validation result.
 */
int loonggpu_vm_validate_pt_bos(struct loonggpu_device *ldev, struct loonggpu_vm *vm,
			      int (*validate)(void *p, struct loonggpu_bo *bo),
			      void *param)
{
	lg_ttm_global_t *glob = lg_get_ttm_bo_glob(&ldev->mman.bdev);
	struct loonggpu_vm_bo_base *bo_base, *tmp;
	int r = 0;

	list_for_each_entry_safe(bo_base, tmp, &vm->evicted, vm_status) {
		struct loonggpu_bo *bo = bo_base->bo;

		if (bo->parent) {
			r = validate(param, bo);
			if (r)
				break;
			lg_spin_lock_glob_lock(glob, ldev);
			lg_ttm_bo_move_to_lru_tail(lg_ttm_bo_move_pass_args(&bo->tbo, NULL));
			if (bo->shadow)
				lg_ttm_bo_move_to_lru_tail(lg_ttm_bo_move_pass_args(&bo->shadow->tbo, NULL));
			lg_spin_lock_glob_unlock(glob, ldev);
		}

		if (bo->tbo.type != ttm_bo_type_kernel) {
			spin_lock(&vm->moved_lock);
			list_move(&bo_base->vm_status, &vm->moved);
			spin_unlock(&vm->moved_lock);
		} else {
			list_move(&bo_base->vm_status, &vm->relocated);
		}
	}

	lg_spin_lock_glob_lock(glob, ldev);
	list_for_each_entry(bo_base, &vm->idle, vm_status) {
		struct loonggpu_bo *bo = bo_base->bo;

		if (!bo->parent)
			continue;

		lg_ttm_bo_move_to_lru_tail(lg_ttm_bo_move_pass_args(&bo->tbo, NULL));
		if (bo->shadow)
			lg_ttm_bo_move_to_lru_tail(lg_ttm_bo_move_pass_args(&bo->shadow->tbo, NULL));
	}
	lg_spin_lock_glob_unlock(glob, ldev);

	return r;
}

/**
 * loonggpu_vm_ready - check VM is ready for updates
 *
 * @vm: VM to check
 *
 * Check if all VM PDs/PTs are ready for updates
 *
 * Returns:
 * True if eviction list is empty.
 */
bool loonggpu_vm_ready(struct loonggpu_vm *vm)
{
	return list_empty(&vm->evicted);
}

/**
 * loonggpu_vm_clear_bo - initially clear the PDs/PTs
 *
 * @ldev: loonggpu_device pointer
 * @vm: VM to clear BO from
 * @bo: BO to clear
 * @level: level this BO is at
 *
 * Root PD needs to be reserved when calling this.
 *
 * Returns:
 * 0 on success, errno otherwise.
 */
static int loonggpu_vm_clear_bo(struct loonggpu_device *ldev,
			      struct loonggpu_vm *vm, struct loonggpu_bo *bo,
			      unsigned level)
{
	struct ttm_operation_ctx ctx = { true, false };
	struct dma_fence *fence = NULL;
	lg_dma_resv_t *resv = to_dma_resv(bo);
	unsigned entries;
	struct loonggpu_ring *ring;
	struct loonggpu_job *job;
	u64 addr;
	int r;

	if (ldev->family_type == CHIP_NO_GPU)
		return 0;

	/* A GPU fault can quarantine the compute pipe, and any job submitted
	 * after that never completes.  The device-open path
	 * (loonggpu_driver_open_kms -> loonggpu_vm_init ->
	 * loonggpu_vm_clear_bo) must fail instead of hanging, the same way the
	 * KCD layer refuses work with this predicate. */
	if (loonggpu_cpipe_resources_quarantined(ldev))
		return -EIO;

	entries = loonggpu_bo_size(bo) / loonggpu_get_pde_pte_size(ldev);

	ring = container_of(vm->entity.rq->sched, struct loonggpu_ring, sched);

	r = lg_dma_resv_reserve_shared(resv, 1);
	if (r)
		return r;

	r = ttm_bo_validate(&bo->tbo, &bo->placement, &ctx);
	if (r)
		goto error;

	r = loonggpu_job_alloc_with_ib(ldev, 64, &job);
	if (r)
		goto error;
	loonggpu_job_resources_set_vm(job, vm);
	job->resources->vm_root_reserved = true;
	/* The first root clear precedes vm->root publication. */
	if (!job->resources->vm_root)
		job->resources->vm_root = loonggpu_bo_ref(bo);
	r = loonggpu_job_resources_add_reserved_bo(job, bo);
	if (r)
		goto error_free;

	addr = loonggpu_bo_gpu_offset(bo);

	if (entries)
		loonggpu_vm_set_pte_pde(ldev, &job->ibs[0], addr, 0,
				      entries, LOONGGPU_GPU_PAGE_SIZE, 0);

	loonggpu_ring_pad_ib(ring, &job->ibs[0]);

	WARN_ON(job->ibs[0].length_dw > 64);
	r = loonggpu_sync_resv(ldev, &job->sync, resv, LOONGGPU_SYNC_ALWAYS,
			     LOONGGPU_FENCE_OWNER_UNDEFINED, false);
	if (r)
		goto error_free;

	r = loonggpu_job_submit(job, &vm->entity, LOONGGPU_FENCE_OWNER_UNDEFINED, &fence);
	if (r)
		goto error_free;

	loonggpu_bo_fence(bo, fence, true);
	dma_fence_put(fence);

	if (bo->shadow)
		return loonggpu_vm_clear_bo(ldev, vm, bo->shadow, level);

	return 0;

error_free:
	loonggpu_job_free(job);

error:
	return r;
}

/**
 * loonggpu_vm_alloc_levels - allocate the PD/PT levels
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 * @parent: parent PT
 * @saddr: start of the address range
 * @eaddr: end of the address range
 * @level: VMPT level
 *
 * Make sure the page directories and page tables are allocated
 *
 * Returns:
 * 0 on success, errno otherwise.
 */
static int loonggpu_vm_alloc_levels(struct loonggpu_device *ldev,
				  struct loonggpu_vm *vm,
				  struct loonggpu_vm_pt *parent,
				  u64 saddr, u64 eaddr,
				  unsigned level)
{
	unsigned shift = loonggpu_vm_level_shift(ldev, level);
	unsigned pt_idx, from, to;
	u64 flags;
	int r;

	if (!parent->entries) {
		unsigned num_entries = loonggpu_vm_num_entries(ldev, level);

		parent->entries = kvmalloc_array(num_entries,
						   sizeof(struct loonggpu_vm_pt),
						   GFP_KERNEL | __GFP_ZERO);
		if (!parent->entries)
			return -ENOMEM;
	}

	from = saddr >> shift;
	to = eaddr >> shift;
	if (from >= loonggpu_vm_num_entries(ldev, level) ||
	    to >= loonggpu_vm_num_entries(ldev, level))
		return -EINVAL;

	++level;
	saddr = saddr & ((1 << shift) - 1);
	eaddr = eaddr & ((1 << shift) - 1);

	flags = LOONGGPU_GEM_CREATE_VRAM_CONTIGUOUS;
	if (vm->root.base.bo->shadow)
		flags |= LOONGGPU_GEM_CREATE_SHADOW;
	if (vm->use_cpu_for_update)
		flags |= LOONGGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
	else
		flags |= LOONGGPU_GEM_CREATE_NO_CPU_ACCESS;

	/**
	 * walk over the address space and allocate the page tables
	 */
	for (pt_idx = from; pt_idx <= to; ++pt_idx) {
		lg_dma_resv_t *resv = to_dma_resv(vm->root.base.bo);
		struct loonggpu_vm_pt *entry = &parent->entries[pt_idx];
		struct loonggpu_bo *pt;

		if (!entry->base.bo) {
			struct loonggpu_bo_param bp;

			memset(&bp, 0, sizeof(bp));
			bp.size = loonggpu_vm_bo_size(ldev, level);
			bp.byte_align = LOONGGPU_GPU_PAGE_SIZE;
			bp.domain = LOONGGPU_GEM_DOMAIN_VRAM;
			bp.flags = flags;
			bp.type = ttm_bo_type_kernel;
			bp.resv = resv;
			r = loonggpu_bo_create(ldev, &bp, &pt);
			if (r)
				return r;

			r = loonggpu_vm_clear_bo(ldev, vm, pt, level);
			if (r) {
				loonggpu_bo_unref(&pt->shadow);
				loonggpu_bo_unref(&pt);
				return r;
			}

			if (vm->use_cpu_for_update) {
				r = loonggpu_bo_kmap(pt, NULL);
				if (r) {
					loonggpu_bo_unref(&pt->shadow);
					loonggpu_bo_unref(&pt);
					return r;
				}
			}

			/**
			 * Keep a reference to the root directory to avoid
			 * freeing them up in the wrong order.
			 */
			pt->parent = loonggpu_bo_ref(parent->base.bo);

			loonggpu_vm_bo_base_init(&entry->base, vm, pt);
		}

		if (level < LOONGGPU_VM_DIR2) {
			u64 sub_saddr = (pt_idx == from) ? saddr : 0;
			u64 sub_eaddr = (pt_idx == to) ? eaddr :
				((1 << shift) - 1);
			r = loonggpu_vm_alloc_levels(ldev, vm, entry, sub_saddr,
						   sub_eaddr, level);
			if (r)
				return r;
		}
	}

	return 0;
}

/**
 * loonggpu_vm_alloc_pts - Allocate page tables.
 *
 * @ldev: loonggpu_device pointer
 * @vm: VM to allocate page tables for
 * @saddr: Start address which needs to be allocated
 * @size: size of the range to allocate
 *
 * Make sure the page tables are allocated.
 *
 * Returns:
 * 0 on success, errno otherwise.
 */
int loonggpu_vm_alloc_pts(struct loonggpu_device *ldev,
			struct loonggpu_vm *vm,
			u64 saddr, u64 size)
{
	u64 eaddr;

	/**
	 * validate the parameters
	 */
	if (saddr & LOONGGPU_GPU_PAGE_MASK || size & LOONGGPU_GPU_PAGE_MASK)
		return -EINVAL;

	/* Defence in depth: reject a wrapping range here too, so a future caller
	 * cannot reintroduce the overflow through this path. */
	if (size == 0 || check_add_overflow(saddr, size, &eaddr))
		return -EINVAL;
	eaddr -= 1;

	saddr /= LOONGGPU_GPU_PAGE_SIZE;
	eaddr /= LOONGGPU_GPU_PAGE_SIZE;

	if (eaddr >= ldev->vm_manager.max_pfn) {
		dev_err(ldev->dev, "va above limit (0x%08llX >= 0x%08llX)\n",
			eaddr, ldev->vm_manager.max_pfn);
		return -EINVAL;
	}

	return loonggpu_vm_alloc_levels(ldev, vm, &vm->root, saddr, eaddr,
				      ldev->vm_manager.root_level);
}

/*
 * DOC: vm_tlb_fence (uint)
 *
 * End every page-table update in an acknowledged TLB invalidation.
 *
 * The per-frame flush is a bare register write emitted before the job's
 * indirect buffer, because the command processor fetches that buffer through
 * the vmid's page tables: a page-table update is followed by an invalidation
 * that was ordered before it, and nothing observes the MMU acting on it.
 * The invalidation runs from a work item once the update job retires, and the
 * fence it signals is published on the VM root BO's reservation.  FLUSH_ALL is
 * the only acknowledged form the part exposes, so the fence a page-table update
 * publishes is the flush fence: the root reservation - and with it the next
 * update, the next clear and every submission that syncs vm->last_update -
 * waits for the invalidation and not merely for the job.
 *
 * Correctness does not depend on it: loonggpu_vm_flush() programs the vmid base
 * and emits FLUSH_VMID on every submission, and an update cannot run under live
 * work because it syncs to the root reservation.  The cost is one host
 * FLUSH_ALL per update, invalidating every vmid, so it is off by default.
 */
unsigned int loonggpu_vm_tlb_fence;
module_param_named(vm_tlb_fence, loonggpu_vm_tlb_fence, uint, 0644);
MODULE_PARM_DESC(vm_tlb_fence,
		 "End every page-table update in an acknowledged TLB "
		 "invalidation (default 0)");

struct loonggpu_tlb_fence {
	struct dma_fence	base;
	struct loonggpu_device	*ldev;
	/*
	 * The invalidation runs on a system workqueue and dereferences the
	 * device, so the work owns a device reference for its lifetime: taken
	 * when it is armed, dropped when the fence is released. Without it a
	 * flush armed just before the last reference dropped would run against
	 * freed MMIO.
	 */
	struct drm_device	*ddev;
	struct dma_fence	*dependency;
	struct work_struct	work;
	spinlock_t		lock;
	u64			seq;
};

static const char *loonggpu_tlb_fence_get_driver_name(struct dma_fence *f)
{
	return "loonggpu tlb fence";
}

static const char *loonggpu_tlb_fence_get_timeline_name(struct dma_fence *f)
{
	return "loonggpu tlb timeline";
}

static void loonggpu_tlb_fence_release(struct dma_fence *f)
{
	struct loonggpu_tlb_fence *fence =
		container_of(f, struct loonggpu_tlb_fence, base);
	struct drm_device *ddev = fence->ddev;

	/*
	 * The device reference is dropped last and from its own copy: drm_dev_put()
	 * may free the device, so nothing may dereference fence->ldev afterwards.
	 */
	kfree(fence);
	if (ddev)
		drm_dev_put(ddev);
}

static const struct dma_fence_ops loonggpu_tlb_fence_ops = {
	.get_driver_name = loonggpu_tlb_fence_get_driver_name,
	.get_timeline_name = loonggpu_tlb_fence_get_timeline_name,
	.release = loonggpu_tlb_fence_release,
};

static void loonggpu_tlb_fence_work(struct work_struct *work)
{
	struct loonggpu_tlb_fence *f = container_of(work, typeof(*f), work);
	struct loonggpu_device *ldev = f->ldev;
	int r;

	/*
	 * Order after the job: the PTEs are only in memory once the ring has
	 * executed the writes, and invalidating before that would discard
	 * nothing that matters.  The dependency wait is intentionally unbounded in
	 * this worker: a ring that never retires is handled by the configured
	 * lockup timeout, not by this work item.
	 */
	if (f->dependency) {
		int dep_error;
		int wait_ret;

		wait_ret = dma_fence_wait(f->dependency, false);
		dep_error = READ_ONCE(f->dependency->error);
		if (wait_ret < 0) {
			dev_err_ratelimited(ldev->dev,
					    "tlb fence %llu: dependency wait failed (%d)\n",
					    (unsigned long long)f->seq, wait_ret);
			dma_fence_put(f->dependency);
			f->dependency = NULL;
			dma_fence_set_error(&f->base, wait_ret);
			dma_fence_signal(&f->base);
			dma_fence_put(&f->base);
			return;
		}
		/*
		 * A finished wait only says the dependency reached a terminal
		 * state; what it ended with decides whether the page tables this
		 * invalidation is for were ever written.  Propagate that error
		 * instead of flushing and reporting success over a failed update.
		 */
		dma_fence_put(f->dependency);
		f->dependency = NULL;
		if (dep_error) {
			dev_err_ratelimited(ldev->dev,
					    "tlb fence %llu: page-table update failed (%d), not invalidating\n",
					    (unsigned long long)f->seq, dep_error);
			dma_fence_set_error(&f->base, dep_error);
			dma_fence_signal(&f->base);
			dma_fence_put(&f->base);
			return;
		}
	}

	r = loonggpu_mmu_flush_all_tlb(ldev);
	if (r) {
		/*
		 * The fence carries the error so whoever waited on it (fini, the
		 * next page-table update, the next submission) can decide; rate
		 * limited because a dead MMU would otherwise fill the journal
		 * from a work item that runs on every page-table update.
		 */
		dev_err_ratelimited(ldev->dev,
				    "tlb fence %llu: acknowledged FLUSH_ALL failed (%d)\n",
				    (unsigned long long)f->seq, r);
		dma_fence_set_error(&f->base, r);
	} else {
		/*
		 * Publish monotonically: the work runs on the shared workqueue,
		 * so two of them can finish out of order and a plain store
		 * would move the published generation backwards.
		 */
		u64 cur = READ_ONCE(ldev->tlb_flushed_seq);

		if ((s64)(f->seq - cur) > 0)
			WRITE_ONCE(ldev->tlb_flushed_seq, f->seq);
		/*
		 * Mark the log entries this flush covered. The maximum above
		 * only answers "did one at or after mine run"; the fault dump
		 * needs "did mine". Entries are matched by generation, which
		 * the page-table job claimed before this fence was armed.
		 */
		for (unsigned int i = 0; i < ARRAY_SIZE(ldev->pte_op_log); ++i) {
			if (READ_ONCE(ldev->pte_op_log[i].tlb_seq) == f->seq &&
			    READ_ONCE(ldev->pte_op_log[i].ts_ns))
				WRITE_ONCE(ldev->pte_op_log[i].flush_acked, true);
		}
	}

	dma_fence_signal(&f->base);
	dma_fence_put(&f->base);
}

/**
 * loonggpu_vm_tlb_flush - make @fence also cover the TLB invalidation
 *
 * @ldev: device
 * @vm: VM whose tables just changed
 * @fence: in/out, the page-table job's fence
 *
 * Replaces @fence with a fence that only signals after a synchronous host-side
 * FLUSH_ALL has been executed.  Returns the generation that was claimed, or 0
 * when the mechanism is off; the page-table log records that number so a later
 * fault can say whether an acknowledged invalidation ran after the write.
 */
static u64 loonggpu_vm_tlb_flush(struct loonggpu_device *ldev,
				 struct loonggpu_vm *vm,
				 struct dma_fence **fence)
{
	struct loonggpu_tlb_fence *f;
	unsigned long flags;
	u64 seq;

	if (!READ_ONCE(loonggpu_vm_tlb_fence))
		return 0;

	seq = (u64)atomic64_inc_return(&ldev->tlb_flush_seq);
	f = kmalloc(sizeof(*f), GFP_KERNEL);
	if (!f) {
		/*
		 * Cannot fail the update - the PTEs are already written.  Do what
		 * the fallback path uses when fence allocation fails: wait for the job
		 * and invalidate inline, then publish an already-signalled fence.
		 *
		 * Both steps can fail, and neither may be reported as a successful
		 * invalidation: a job that ended with an error means the writes may
		 * not have landed, and an inline flush can time out.  In either case
		 * leave the caller's fence alone (it carries the job's own result),
		 * claim no generation, and say why.
		 */
		int r = 0;

		if (*fence) {
			r = dma_fence_wait(*fence, false);
			if (!r)
				r = READ_ONCE((*fence)->error);
		}
		if (!r)
			r = loonggpu_mmu_flush_all_tlb(ldev);
		if (r) {
			dev_err_ratelimited(ldev->dev,
					    "tlb flush %llu: no wrapper (ENOMEM) and the inline invalidation failed (%d)\n",
					    (unsigned long long)seq, r);
			return 0;
		}
		WRITE_ONCE(ldev->tlb_flushed_seq, seq);
		dma_fence_put(*fence);
		*fence = dma_fence_get_stub();
		return seq;
	}

	f->ldev = ldev;
	/*
	 * Hold the device for the lifetime of the work, here where the
	 * continuation is created: the drain in loonggpu_device_fini() is only
	 * correct if every queued continuation already owns what it
	 * dereferences.
	 */
	f->ddev = ldev->ddev;
	drm_dev_get(f->ddev);
	f->seq = seq;
	f->dependency = *fence;		/* reference is transferred */
	INIT_WORK(&f->work, loonggpu_tlb_fence_work);
	spin_lock_init(&f->lock);
	dma_fence_init(&f->base, &loonggpu_tlb_fence_ops, &f->lock,
		       ldev->tlb_fence_context, seq);

	/* One reference for the worker, one for the caller. */
	dma_fence_get(&f->base);
	schedule_work(&f->work);
	*fence = &f->base;

	/* Remember it so fini waits for the invalidation, not only for the job. */
	spin_lock_irqsave(&vm->tlb_lock, flags);
	dma_fence_put(vm->last_tlb_flush);
	vm->last_tlb_flush = dma_fence_get(&f->base);
	spin_unlock_irqrestore(&vm->tlb_lock, flags);

	return seq;
}
/**
 * loonggpu_vm_need_pipeline_sync - Check if pipe sync is needed for job.
 *
 * @ring: ring on which the job will be submitted
 * @job: job to submit
 *
 * Returns:
 * True if sync is needed.
 */
bool loonggpu_vm_need_pipeline_sync(struct loonggpu_ring *ring,
				  struct loonggpu_job *job)
{
	struct loonggpu_device *ldev = ring->adev;
	struct loonggpu_vmid_mgr *id_mgr = &ldev->vm_manager.id_mgr;
	struct loonggpu_vmid *id;
	bool vm_flush_needed = job->vm_needs_flush;

	if (job->vmid == 0)
		return false;

	id = &id_mgr->ids[job->vmid];

	if (loonggpu_vmid_had_gpu_reset(ldev, id))
		return true;

	return vm_flush_needed;
}

/*
 * Complete a VMID's TLB invalidation from the host.
 *
 * The per-job flush loonggpu_ring_emit_vm_flush() writes into the frame is a
 * fire-and-forget register write: no ring implements emit_reg_wait() and the
 * MMU exposes no flush-status register, so nothing observes when the
 * invalidation happened.  The host command path is the only one whose
 * completion the driver can see - loonggpu_cmd_exec() waits for it and
 * mmu_flush_gpu_tlb() reports a timeout.  Issued here, inside
 * loonggpu_ib_schedule() and therefore before loonggpu_ring_commit() publishes
 * the frame, the invalidation is ordered before every command of the job.
 *
 * The PD base itself stays with the ring's own flush: loonggpu_mm_wreg() covers
 * only the BAR0 window that carries the host command interface while the MMU
 * registers live at 0x10000+, so only the ring's WREG packet can program them.
 * Order: host invalidate (completed here), then the frame, which programs the
 * PD base and issues its own invalidation - one the driver still cannot
 * observe.
 */
static int loonggpu_vm_flush_tlb_host(struct loonggpu_device *adev,
				      struct loonggpu_job *job)
{
	int i, r = 0;

	for (i = 0; i < 3; ++i) {
		r = loonggpu_gmc_flush_gpu_tlb(adev, job->vmid);
		if (!r)
			return 0;
	}

	dev_err_ratelimited(adev->dev,
			    "VM %u: host TLB invalidation of vmid %u failed (%d); not publishing the submission\n",
			    job->vm ? job->vm->pasid : 0, job->vmid, r);
	return r;
}

/*
 * Page-table change tickets.
 *
 * One increment of vm->pt_gen cannot distinguish "the bytes changed", "the
 * update was published with a fence" and "the TLB invalidation covering it has
 * been performed", and a failed update looks exactly like a successful one.
 * Each change therefore takes a ticket recording the operation kind and its
 * state.  pt_gen keeps its meaning - the published prefix - for existing
 * consumers; terminal_gen is the typed answer, the highest generation whose
 * invalidation has run, which never moves backwards and stops at the first
 * failure.
 */
const char *loonggpu_pt_op_name(enum loonggpu_pt_op op)
{
	static const char *const names[LOONGGPU_PT_OP_MAX] = {
		[LOONGGPU_PT_OP_WRITE] = "write",
		[LOONGGPU_PT_OP_CLEAR] = "clear",
		[LOONGGPU_PT_OP_RELOCATE] = "pde-relocation",
		[LOONGGPU_PT_OP_CPU_UPDATE] = "cpu-update",
		[LOONGGPU_PT_OP_MOVE] = "move",
		[LOONGGPU_PT_OP_RESET] = "reset",
	};

	if ((unsigned int)op >= LOONGGPU_PT_OP_MAX)
		return "?";
	return names[op];
}

static struct loonggpu_vm_pt_ticket *loonggpu_vm_pt_ticket(struct loonggpu_vm *vm,
							   u64 gen)
{
	if (!gen)
		return NULL;
	return &vm->pt_tickets[gen % LOONGGPU_VM_PT_TICKETS];
}

/*
 * The oldest generation whose ticket can still be in the ring.
 *
 * A generation LOONGGPU_VM_PT_TICKETS behind the newest has had its slot
 * reused and cannot be answered for; loonggpu_vm_pt_publish() counts that as
 * evicted and the advance stops at it.  Walking from pt_completed_gen + 1
 * instead would revisit every evicted generation on every scan, and "nothing
 * ever completes" is exactly the state this sits in when a flush fails - in
 * interrupt context, under flush_lock.  Bound the scan by the ring.
 *
 * The caller holds flush_lock.
 */
static u64 loonggpu_vm_pt_window_start(struct loonggpu_vm *vm)
{
	u64 first = vm->pt_completed_gen + 1;
	u64 oldest;

	if (vm->pt_ticket_gen < LOONGGPU_VM_PT_TICKETS)
		return first;

	/* Subtract instead of adding: pt_ticket_gen is u64 and could wrap past it. */
	oldest = vm->pt_ticket_gen - (LOONGGPU_VM_PT_TICKETS - 1);

	return oldest > first ? oldest : first;
}

/* The caller holds flush_lock. */
static void loonggpu_vm_pt_advance_locked(struct loonggpu_vm *vm)
{
	for (;;) {
		struct loonggpu_vm_pt_ticket *ticket =
			loonggpu_vm_pt_ticket(vm, vm->pt_completed_gen + 1);

		if (!ticket || ticket->gen != vm->pt_completed_gen + 1)
			return;
		if (ticket->state != LOONGGPU_PT_TICKET_COMPLETED)
			return;
		vm->pt_completed_gen++;
	}
}

/**
 * loonggpu_vm_pt_publish - record a page-table change and advance the generation
 *
 * @vm: VM
 * @op: which kind of change this is (the caller knows; guessing here is what this
 *      function exists to stop)
 *
 * Returns the generation the change got.  The ticket starts PUBLISHED: the caller
 * completes it once the invalidation covering it has run, or fails it.  A
 * generation that is never completed holds terminal_gen where it is, which is the
 * intended fail-closed direction.
 */
u64 loonggpu_vm_pt_publish(struct loonggpu_vm *vm, enum loonggpu_pt_op op)
{
	struct loonggpu_vm_pt_ticket *ticket;
	unsigned long flags;
	u64 gen;

	if (!vm)
		return 0;

	spin_lock_irqsave(&vm->flush_lock, flags);
	gen = ++vm->pt_ticket_gen;
	ticket = loonggpu_vm_pt_ticket(vm, gen);
	if (ticket->gen && ticket->gen != gen &&
	    ticket->state != LOONGGPU_PT_TICKET_COMPLETED &&
	    ticket->state != LOONGGPU_PT_TICKET_FAILED) {
		/* The ring is a window, not a ledger: an unfinished generation
		 * whose slot is reused can never be completed, so terminal_gen
		 * stops below it.  Count it so the stall is explicable. */
		vm->pt_ticket_evicted++;
	}
	ticket->gen = gen;
	ticket->op = op;
	ticket->state = LOONGGPU_PT_TICKET_PUBLISHED;
	WRITE_ONCE(vm->pt_gen, gen);
	spin_unlock_irqrestore(&vm->flush_lock, flags);

	return gen;
}

void loonggpu_vm_pt_complete(struct loonggpu_vm *vm, u64 gen)
{
	struct loonggpu_vm_pt_ticket *ticket;
	unsigned long flags;

	if (!vm || !gen)
		return;

	spin_lock_irqsave(&vm->flush_lock, flags);
	ticket = loonggpu_vm_pt_ticket(vm, gen);
	if (ticket->gen == gen && ticket->state != LOONGGPU_PT_TICKET_FAILED) {
		ticket->state = LOONGGPU_PT_TICKET_COMPLETED;
		loonggpu_vm_pt_advance_locked(vm);
	}
	spin_unlock_irqrestore(&vm->flush_lock, flags);
}

void loonggpu_vm_pt_fail(struct loonggpu_vm *vm, u64 gen)
{
	struct loonggpu_vm_pt_ticket *ticket;
	unsigned long flags;

	if (!vm || !gen)
		return;

	spin_lock_irqsave(&vm->flush_lock, flags);
	ticket = loonggpu_vm_pt_ticket(vm, gen);
	if (ticket->gen == gen)
		ticket->state = LOONGGPU_PT_TICKET_FAILED;
	spin_unlock_irqrestore(&vm->flush_lock, flags);
}

/*
 * Finish a range of tickets: the flush path learned that the invalidation it
 * submitted has run (@ok) or failed (!@ok).  One invalidation covers every
 * change published before it, so this is one operation, not one per
 * generation.  A failed range stops the terminal generation at its first
 * generation: those page tables are not known to be visible, and vouching for
 * them is what the ticket exists to prevent.
 */
static void loonggpu_vm_pt_finish_locked(struct loonggpu_vm *vm, u64 upto, bool ok)
{
	u64 gen;

	for (gen = loonggpu_vm_pt_window_start(vm);
	     gen <= upto && gen <= vm->pt_ticket_gen; gen++) {
		struct loonggpu_vm_pt_ticket *ticket = loonggpu_vm_pt_ticket(vm, gen);

		if (ticket->gen != gen)
			continue;
		if (ticket->state == LOONGGPU_PT_TICKET_FAILED)
			continue;
		ticket->state = ok ? LOONGGPU_PT_TICKET_COMPLETED
				   : LOONGGPU_PT_TICKET_FAILED;
	}
	loonggpu_vm_pt_advance_locked(vm);
}

void loonggpu_vm_pt_finish(struct loonggpu_vm *vm, u64 upto, bool ok)
{
	unsigned long flags;

	if (!vm || !upto)
		return;

	spin_lock_irqsave(&vm->flush_lock, flags);
	loonggpu_vm_pt_finish_locked(vm, upto, ok);
	spin_unlock_irqrestore(&vm->flush_lock, flags);
}

/**
 * loonggpu_vm_pt_terminal_gen - the highest generation a consumer may act on
 *
 * @vm: VM
 *
 * Every generation up to the returned one has had its TLB invalidation performed.
 * A failed or never-completed generation stops it there, so "terminal_gen equals
 * pt_gen" means "the whole table is visible", never "nothing has moved".
 */
u64 loonggpu_vm_pt_terminal_gen(struct loonggpu_vm *vm)
{
	unsigned long flags;
	u64 gen;

	if (!vm)
		return 0;

	spin_lock_irqsave(&vm->flush_lock, flags);
	loonggpu_vm_pt_advance_locked(vm);
	gen = vm->pt_completed_gen;
	spin_unlock_irqrestore(&vm->flush_lock, flags);

	return gen;
}

/**
 * loonggpu_vm_pt_pending_op - what the oldest unfinished change is
 *
 * @vm: VM
 * @gen: set to that change's generation when one is found
 *
 * Returns LOONGGPU_PT_OP_MAX when nothing is outstanding.  This is what lets a log
 * say "a clear is still pending" instead of "the numbers differ".
 */
enum loonggpu_pt_op loonggpu_vm_pt_pending_op(struct loonggpu_vm *vm, u64 *gen)
{
	unsigned long flags;
	u64 candidate;
	enum loonggpu_pt_op op = LOONGGPU_PT_OP_MAX;

	if (!vm)
		return op;

	spin_lock_irqsave(&vm->flush_lock, flags);
	for (candidate = loonggpu_vm_pt_window_start(vm);
	     candidate <= vm->pt_ticket_gen; candidate++) {
		struct loonggpu_vm_pt_ticket *ticket =
			loonggpu_vm_pt_ticket(vm, candidate);

		if (ticket->gen != candidate)
			continue;
		if (ticket->state == LOONGGPU_PT_TICKET_COMPLETED)
			continue;
		op = ticket->op;
		if (gen)
			*gen = candidate;
		break;
	}
	spin_unlock_irqrestore(&vm->flush_lock, flags);

	return op;
}

bool loonggpu_vm_flush_required(struct loonggpu_vm *vm, unsigned ring,
				unsigned vmid, u64 epoch, u64 required_gen)
{
	struct loonggpu_vm_flush_state *state = &vm->ring_flush[ring];
	unsigned long flags;
	int status;
	bool required;

	spin_lock_irqsave(&vm->flush_lock, flags);
	status = state->fence ? dma_fence_get_status(state->fence) : 0;
	if (status > 0)
		state->completed_gen = state->submitted_gen;
	/*
	 * This is where the driver learns what its own invalidation did: a
	 * signalled flush fence covers every change published before it, an
	 * error leaves them unproven, so the terminal generation stops there.
	 */
	if (status != 0 && state->submitted_gen)
		loonggpu_vm_pt_finish_locked(vm, state->submitted_gen, status > 0);
	required = !state->fence || status < 0 || state->epoch != epoch ||
		state->vmid != vmid || state->submitted_gen < required_gen;
	spin_unlock_irqrestore(&vm->flush_lock, flags);
	return required;
}

/**
 * loonggpu_vm_flush - hardware flush the vm
 *
 * @ring: ring to use for flush
 * @job:  related job
 * @need_pipe_sync: is pipe sync needed
 *
 * Emit a VM flush when it is necessary.
 *
 * Returns:
 * 0 on success, errno otherwise.
 */
int loonggpu_vm_flush(struct loonggpu_ring *ring, struct loonggpu_job *job, bool need_pipe_sync)
{
	struct loonggpu_device *ldev = ring->adev;
	struct loonggpu_vmid_mgr *id_mgr = &ldev->vm_manager.id_mgr;
	struct loonggpu_vmid *id = &id_mgr->ids[job->vmid];
	bool vm_flush_needed = job->vm_needs_flush;

	int r;
	bool pasid_mapping_needed = false;

	/*
	 * Invalidate on vm->pt_gen for every ring, not only for the userq
	 * doorbell. A retired page-table update is not yet a mapping the
	 * firmware can use: the TLB still holds what it learned the last time
	 * it walked that VA, including a stale negative entry from an earlier
	 * fault. A DRM VM's tables are also updated from the userq side while
	 * its graphics jobs run on the DRM ring, and those jobs only flush when
	 * job->vm_needs_flush is set, so they never see such an update.
	 */
	u64 pt_gen = 0;

	if (job->vm) {
		/* Use the submission's exact PT snapshot. A newer CPU mapping
		 * generation can depend on this job and is not its flush prefix. */
		pt_gen = job->vm_required_gen;
		if (loonggpu_vm_flush_required(job->vm, ring->idx, job->vmid,
					       job->admission_epoch, pt_gen))
			vm_flush_needed = true;
	}

	if (loonggpu_vmid_had_gpu_reset(ldev, id)) {
		vm_flush_needed = true;
		pasid_mapping_needed = true;
	}

	mutex_lock(&id_mgr->lock);
	if (id->pasid != job->pasid || !id->pasid_mapping ||
	    !dma_fence_is_signaled(id->pasid_mapping))
		pasid_mapping_needed = true;
	mutex_unlock(&id_mgr->lock);

	/*
	 * Defense in depth for every ring and internal job: a client VM whose
	 * page directory has no GPU offset must never be programmed as this
	 * VMID's PD base, or the MMU walks from address 0 and faults on the
	 * client's first page-table entry, which is unresolvable and fatal to
	 * the pipe. The CS path already refuses such a submission; this catches
	 * the rest.
	 */
	if (job->vm && !job->vm_pd_addr) {
		dev_err_ratelimited(ldev->dev,
				    "VM %u: refusing to submit vmid %u with a zero page-directory base\n",
				    job->vm->pasid, job->vmid);
		return -EINVAL;
	}

	/*
	 * The page-table updates for a VM are submitted on a different ring
	 * (XDMA) than the work that walks those tables (GFX), so ring order
	 * does not order them: every submission that walks them has to carry
	 * the update fence in job->sync, which is why the CS path chains
	 * bo_va->last_pt_update and vm->last_update (loonggpu_cs.c). A job here
	 * without that dependency can read a PTE the update has not written
	 * yet, and from the outside that shows up as a protection fault at the
	 * page-table entry offset of the client's VA window. Print only the
	 * suspicious case, so the report cannot perturb the race it observes.
	 */
	if (loonggpu_vmid_trace && job->vm && job->vm->last_update) {
		unsigned total = 0, client = 0, vm_owned = 0;

		loonggpu_sync_count_owners(&job->sync, &total, &client, &vm_owned);
		if (!job->sync.last_vm_update)
			dev_info_ratelimited(ldev->dev,
					     "vm-walk: ring=%s vmid=%u pid=%d comm=%s walks updated VM page tables without their update fence (sync_total=%u last_vm_update=%d)\n",
					     ring->name, job->vmid, current->pid,
					     current->comm, total,
					     job->sync.last_vm_update ? 1 : 0);
	}

	vm_flush_needed &= !!ring->funcs->emit_vm_flush  &&
			job->vm_pd_addr != LOONGGPU_BO_INVALID_OFFSET;

	pasid_mapping_needed &= ldev->gmc.gmc_funcs->emit_pasid_mapping &&
		ring->funcs->emit_wreg;

	if (!vm_flush_needed && !need_pipe_sync && !pasid_mapping_needed)
		return 0;

	/*
	 * The ordering that is wanted is "the graphics pipe has finished
	 * reading the page tables before this submission reprograms them".
	 * The hardware pipeline-sync primitive is not available on this part;
	 * gfx_ring_emit_pipeline_sync() polls the fence writeback word, which
	 * is command-processor progress and not pipe completion, so emitting it
	 * would wait for the wrong fact.
	 *
	 * The two CPU-side substitutes below both run inside the ring's emit
	 * path and serialise the whole ring behind one submission: a single
	 * stalled draw then holds the next submissions for the whole lockup
	 * timeout and they are refused with -ETIMEDOUT. A gate that turns one
	 * slow draw into a dead device is worse than the race it is papering
	 * over, so the default is off.
	 */
	if (need_pipe_sync && (ldev->family_type == CHIP_LG200 || ldev->family_type == CHIP_LG210)) {
		if (loonggpu_pipe_sync_fence == 1) {
			signed long wait;

			wait = loonggpu_fence_wait_empty_timeout(ring,
						loonggpu_gfx_lockup_timeout);
			if (wait <= 0) {
				dev_err_ratelimited(ldev->dev,
					"pipe sync: the last submission did not finish within %d ms (%ld); refusing this submission\n",
					loonggpu_gfx_lockup_timeout, wait);
				return wait == 0 ? -ETIMEDOUT : (int)wait;
			}
		} else if (loonggpu_pipe_sync_fence >= 2) {
			r = loonggpu_soft_pipeline_sync(ring);
			if (r)
				return r;
		}
	}

	if (pasid_mapping_needed)
		loonggpu_gmc_emit_pasid_mapping(ring, job->vmid, job->pasid);

	if (vm_flush_needed || pasid_mapping_needed) {
		trace_loonggpu_vm_flush(ring, job->vmid, job->vm_pd_addr);
		/*
		 * The host-command invalidate is out of band: it runs
		 * synchronously from the CPU before this job is submitted,
		 * while the VMID may still carry the previous owner's work (a
		 * graphics VMID is recycled between clients, and the idle check
		 * fences work on other rings only). Invalidating then forces
		 * that work to re-walk while this job's page directory is being
		 * programmed. The ring-ordered flush emitted below performs the
		 * same invalidation in submission order, and the generation
	 * guard above emits it whenever the tables changed, so the host path is
	 * redundant.  The loonggpu.host_tlb_flush parameter enables it for
	 * diagnostics.
		 */
		if (loonggpu_host_tlb_flush && job->vm && job->vmid) {
			r = loonggpu_vm_flush_tlb_host(ldev, job);
			if (r)
				return r;
		}
		loonggpu_ring_emit_vm_flush(ring, job->vmid, job->vm_pd_addr);
		/*
		 * Record whose page directory this vmid now names.  The fault dump
		 * compares it with the pasid the hardware reported: equal means the
		 * walk used the right table for the process that faulted, different
		 * means this vmid had already been handed to another client when
		 * the walk happened.
		 */
		if ((job->vmid & 15) < ARRAY_SIZE(ldev->vmid_pgd)) {
			const u32 old_pasid =
				READ_ONCE(ldev->vmid_pgd[job->vmid & 15].vm_pasid);

			/* Remember the handover: the fault dump then says
			 * whether this vmid named somebody else moments ago. */
			if (old_pasid != job->pasid) {
				WRITE_ONCE(ldev->vmid_pgd[job->vmid & 15].prev_ts_ns,
					   READ_ONCE(ldev->vmid_pgd[job->vmid & 15].ts_ns));
				smp_wmb();
				WRITE_ONCE(ldev->vmid_pgd[job->vmid & 15].prev_vm_pasid,
					   old_pasid);
				WRITE_ONCE(ldev->vmid_pgd[job->vmid & 15].handovers,
					   READ_ONCE(ldev->vmid_pgd[job->vmid & 15].handovers) + 1);
			}
			WRITE_ONCE(ldev->vmid_pgd[job->vmid & 15].vm_pasid,
				   job->pasid);
		}
	}

	/*
	 * Record the flushes that changed the tables, not every flush: a
	 * submission that changed nothing cannot invalidate a walk. The fault
	 * dump prints the last entries as the answer to "was this vmid
	 * invalidated recently?", and the record sits here, where every reason
	 * is already known, so a flush asked for by the generation guard is
	 * recorded too.
	 */
	if (vm_flush_needed) {
		const u32 slot = READ_ONCE(ldev->pt_flush_next) & 15;

		ldev->pt_flush_log[slot].vmid = (u32)job->vmid;
		ldev->pt_flush_log[slot].pasid = job->vm ? job->vm->pasid : 0;
		ldev->pt_flush_log[slot].ts_ns = ktime_get_ns();
		ldev->pt_flush_log[slot].pid = current->pid;
		memcpy(ldev->pt_flush_log[slot].comm, current->comm,
		       sizeof(ldev->pt_flush_log[slot].comm));
		WRITE_ONCE(ldev->pt_flush_next, slot + 1);
	}

	if (vm_flush_needed) {
		job->vm_flush_pending = true;
		job->vm_flush_gen = pt_gen;
	}

	if (pasid_mapping_needed) {
		job->pasid_mapping_pending = true;
	}
	if (vm_flush_needed || pasid_mapping_needed)
		job->vm_flush_epoch = job->admission_epoch;
	return 0;
}

void loonggpu_vm_flush_commit(struct loonggpu_job *job)
{
	struct loonggpu_ring *ring;
	struct loonggpu_device *adev;
	struct loonggpu_vmid *id;

	if (!job || !job->vm_flush_fence)
		return;
	ring = job->ring ? job->ring : to_loonggpu_ring(job->base.sched);
	adev = ring->adev;
	if (job->vm_flush_epoch != atomic64_read(&adev->admission_epoch)) {
		loonggpu_vm_flush_abort(job);
		return;
	}
	id = &adev->vm_manager.id_mgr.ids[job->vmid];
	mutex_lock(&adev->vm_manager.id_mgr.lock);
	if (job->vm_flush_pending) {
		dma_fence_put(id->last_flush);
		id->last_flush = dma_fence_get(job->vm_flush_fence);
		id->current_gpu_reset_count = atomic_read(&adev->gpu_reset_counter);
	}
	if (job->pasid_mapping_pending) {
		id->pasid = job->pasid;
		dma_fence_put(id->pasid_mapping);
		id->pasid_mapping = dma_fence_get(job->vm_flush_fence);
	}
	mutex_unlock(&adev->vm_manager.id_mgr.lock);
	if (job->vm_flush_pending && job->vm) {
		struct loonggpu_vm_flush_state *state = &job->vm->ring_flush[ring->idx];
		struct dma_fence *old;
		unsigned long flags;

		spin_lock_irqsave(&job->vm->flush_lock, flags);
		old = state->fence;
		if (state->epoch != job->vm_flush_epoch || state->vmid != job->vmid)
			state->completed_gen = 0;
		else if (old && dma_fence_get_status(old) > 0)
			state->completed_gen = state->submitted_gen;
		state->fence = dma_fence_get(job->vm_flush_fence);
		state->submitted_gen = job->vm_flush_gen;
		state->epoch = job->vm_flush_epoch;
		state->vmid = job->vmid;
		spin_unlock_irqrestore(&job->vm->flush_lock, flags);
		dma_fence_put(old);
		WRITE_ONCE(job->vm->flushed_gen, job->vm_flush_gen);
	}
	dma_fence_put(job->vm_flush_fence);
	job->vm_flush_fence = NULL;
	job->vm_flush_pending = false;
	job->pasid_mapping_pending = false;
}

void loonggpu_vm_flush_abort(struct loonggpu_job *job)
{
	if (!job)
		return;
	dma_fence_put(job->vm_flush_fence);
	job->vm_flush_fence = NULL;
	job->vm_flush_pending = false;
	job->pasid_mapping_pending = false;
}

/**
 * loonggpu_vm_bo_find - find the bo_va for a specific vm & bo
 *
 * @vm: requested vm
 * @bo: requested buffer object
 *
 * Find @bo inside the requested vm.
 * Search inside the @bos vm list for the requested vm
 * Returns the found bo_va or NULL if none is found
 *
 * Object has to be reserved!
 *
 * Returns:
 * Found bo_va or NULL.
 */
struct loonggpu_bo_va *loonggpu_vm_bo_find(struct loonggpu_vm *vm,
				       struct loonggpu_bo *bo)
{
	struct loonggpu_bo_va *bo_va;

	list_for_each_entry(bo_va, &bo->va, base.bo_list) {
		if (bo_va->base.vm == vm) {
			return bo_va;
		}
	}
	return NULL;
}

/**
 * loonggpu_vm_do_set_ptes - helper to call the right asic function
 *
 * @params: see loonggpu_pte_update_params definition
 * @bo: PD/PT to update
 * @pe: addr of the page entry
 * @addr: dst addr to write into pe
 * @count: number of page entries to update
 * @incr: increase next addr by incr bytes
 * @flags: hw access flags
 *
 * Traces the parameters and calls the right asic functions
 * to setup the page table using the DMA.
 */
static void loonggpu_vm_do_set_ptes(struct loonggpu_pte_update_params *params,
				  struct loonggpu_bo *bo,
				  u64 pe, u64 addr,
				  unsigned count, u32 incr,
				  u64 flags)
{
	pe += loonggpu_bo_gpu_offset(bo);
	trace_loonggpu_vm_set_ptes(pe, addr, count, incr, flags);

	loonggpu_vm_set_pte_pde(params->ldev, params->ib, pe, addr,
			      count, incr, flags);
}

/**
 * loonggpu_vm_do_copy_ptes - copy the PTEs from the GART
 *
 * @params: see loonggpu_pte_update_params definition
 * @bo: PD/PT to update
 * @pe: addr of the page entry
 * @addr: dst addr to write into pe
 * @count: number of page entries to update
 * @incr: increase next addr by incr bytes
 * @flags: hw access flags
 *
 * Traces the parameters and calls the DMA function to copy the PTEs.
 */
static void loonggpu_vm_do_copy_ptes(struct loonggpu_pte_update_params *params,
				   struct loonggpu_bo *bo,
				   u64 pe, u64 addr,
				   unsigned count, u32 incr,
				   u64 flags)
{
	u64 src = (params->src +
				(addr >> LOONGGPU_GPU_PAGE_SHIFT) *
				loonggpu_get_pde_pte_size(params->ldev));

	pe += loonggpu_bo_gpu_offset(bo);
	trace_loonggpu_vm_copy_ptes(pe, src, count);

	loonggpu_vm_copy_pte(params->ldev, params->ib, pe, src, count);
}

/**
 * loonggpu_vm_map_gart - Resolve gart mapping of addr
 *
 * @pages_addr: optional DMA address to use for lookup
 * @addr: the unmapped addr
 *
 * Look up the physical address of the page that the pte resolves
 * to.
 *
 * Returns:
 * The pointer for the page table entry.
 */
static u64 loonggpu_vm_map_gart(const dma_addr_t *pages_addr, u64 addr)
{
	u64 result;

	/* page table offset */
	result = pages_addr[addr >> PAGE_SHIFT];

	/* in case cpu page size != gpu page size*/
	result |= addr & (~PAGE_MASK);

	result &= ~((1ULL << LOONGGPU_GPU_PAGE_SHIFT) - 1);

	return result;
}

/**
 * loonggpu_vm_cpu_set_ptes - helper to update page tables via CPU
 *
 * @params: see loonggpu_pte_update_params definition
 * @bo: PD/PT to update
 * @pe: kmap addr of the page entry
 * @addr: dst addr to write into pe
 * @count: number of page entries to update
 * @incr: increase next addr by incr bytes
 * @flags: hw access flags
 *
 * Write count number of PT/PD entries directly.
 */
static void loonggpu_vm_cpu_set_ptes(struct loonggpu_pte_update_params *params,
				   struct loonggpu_bo *bo,
				   u64 pe, u64 addr,
				   unsigned count, u32 incr,
				   u64 flags)
{
	unsigned int i, r;
	void *kptr;
	u64 value;

	r = loonggpu_bo_kmap(bo, &kptr);
	if (r)
		return;
	pe += (u64)kptr;

	trace_loonggpu_vm_set_ptes(pe, addr, count, incr, flags);

	for (i = 0; i < count; i++) {
		value = params->pages_addr ?
			loonggpu_vm_map_gart(params->pages_addr, addr) : addr;
		loonggpu_gmc_set_pte_pde(params->ldev, (void *)(uintptr_t)pe,
				       i, value, flags);
		addr += incr;
	}
}


/**
 * loonggpu_vm_wait_pd - Wait for PT BOs to be free.
 *
 * @ldev: loonggpu_device pointer
 * @vm: related vm
 * @owner: fence owner
 *
 * Returns:
 * 0 on success, errno otherwise.
 */
static int loonggpu_vm_wait_pd(struct loonggpu_device *ldev, struct loonggpu_vm *vm,
			     void *owner)
{
	struct loonggpu_sync sync;
	lg_dma_resv_t *resv = to_dma_resv(vm->root.base.bo);
	int r;

	loonggpu_sync_create(&sync);
	r = loonggpu_sync_resv(ldev, &sync, resv, LOONGGPU_SYNC_ALWAYS, owner, false);
	if (r) {
		/* A dependency that could not be collected is not "nothing to
		 * wait for": waiting on what did get collected would report the
		 * page tables free while a moving BO still touches them. */
		loonggpu_sync_free(&sync);
		return r;
	}
	r = loonggpu_sync_wait(&sync, true);
	loonggpu_sync_free(&sync);

	return r;
}

/*
 * loonggpu_vm_update_pde - update a single level in the hierarchy
 *
 * @param: parameters for the update
 * @vm: requested vm
 * @parent: parent directory
 * @entry: entry to update
 *
 * Makes sure the requested entry in parent is up to date.
 */
static void loonggpu_vm_update_pde(struct loonggpu_pte_update_params *params,
				 struct loonggpu_vm *vm,
				 struct loonggpu_vm_pt *parent,
				 struct loonggpu_vm_pt *entry)
{
	struct loonggpu_bo *bo = parent->base.bo, *pbo;
	u64 pde, pt, flags;
	unsigned level;

	for (level = 0, pbo = bo->parent; pbo; ++level)
		pbo = pbo->parent;

	level += params->ldev->vm_manager.root_level;
	pt = loonggpu_bo_gpu_offset(entry->base.bo);
	flags = LOONGGPU_PTE_PRESENT;
	loonggpu_gmc_get_vm_pde(params->ldev, level, &pt, &flags);
	pde = (entry - parent->entries) * loonggpu_get_pde_pte_size(params->ldev);
	if (bo->shadow)
		params->func(params, bo->shadow, pde, pt, 1, 0, flags);
	params->func(params, bo, pde, pt, 1, 0, flags);
}

/*
 * loonggpu_vm_invalidate_level - mark all PD levels as invalid
 *
 * @ldev: loonggpu_device pointer
 * @vm: related vm
 * @parent: parent PD
 * @level: VMPT level
 *
 * Mark all PD level as invalid after an error.
 */
static void loonggpu_vm_invalidate_level(struct loonggpu_device *ldev,
				       struct loonggpu_vm *vm,
				       struct loonggpu_vm_pt *parent,
				       unsigned level)
{
	unsigned pt_idx, num_entries;

	/*
	 * Recurse into the subdirectories; the hierarchy has at most five
	 * levels.
	 */
	num_entries = loonggpu_vm_num_entries(ldev, level);
	for (pt_idx = 0; pt_idx < num_entries; ++pt_idx) {
		struct loonggpu_vm_pt *entry = &parent->entries[pt_idx];

		if (!entry->base.bo)
			continue;

		if (!entry->base.moved)
			list_move(&entry->base.vm_status, &vm->relocated);
		loonggpu_vm_invalidate_level(ldev, vm, entry, level + 1);
	}
}

/*
 * loonggpu_vm_update_directories - make sure that all directories are valid
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 *
 * Makes sure all directories are up to date.
 *
 * Returns:
 * 0 for success, error for failure.
 */
int loonggpu_vm_update_directories(struct loonggpu_device *ldev,
				 struct loonggpu_vm *vm)
{
	struct loonggpu_pte_update_params params;
	struct loonggpu_job *job;
	unsigned ndw = 0;
	int r = 0;

	if (list_empty(&vm->relocated))
		return 0;

restart:
	memset(&params, 0, sizeof(params));
	params.ldev = ldev;

	if (vm->use_cpu_for_update) {
		struct loonggpu_vm_bo_base *bo_base;

		list_for_each_entry(bo_base, &vm->relocated, vm_status) {
			r = loonggpu_bo_kmap(bo_base->bo, NULL);
			if (unlikely(r))
				return r;
		}

		r = loonggpu_vm_wait_pd(ldev, vm, LOONGGPU_FENCE_OWNER_VM);
		if (unlikely(r))
			return r;

		params.func = loonggpu_vm_cpu_set_ptes;
	} else {
		ndw = 512 * 8; /* TODO */
		r = loonggpu_job_alloc_with_ib(ldev, ndw * LOONGGPU_BYTES_PER_DW, &job);
		if (r)
			return r;
		loonggpu_job_resources_set_vm(job, vm);
		job->resources->vm_root_reserved = true;

		params.ib = &job->ibs[0];
		params.func = loonggpu_vm_do_set_ptes;
	}

	while (!list_empty(&vm->relocated)) {
		struct loonggpu_vm_bo_base *bo_base, *parent;
		struct loonggpu_vm_pt *pt, *entry;
		struct loonggpu_bo *bo;

		bo_base = list_first_entry(&vm->relocated,
					   struct loonggpu_vm_bo_base,
					   vm_status);
		bo_base->moved = false;
		list_del_init(&bo_base->vm_status);

		bo = bo_base->bo->parent;
		if (!bo)
			continue;

		parent = list_first_entry(&bo->va, struct loonggpu_vm_bo_base,
					  bo_list);
		pt = container_of(parent, struct loonggpu_vm_pt, base);
		entry = container_of(bo_base, struct loonggpu_vm_pt, base);

		loonggpu_vm_update_pde(&params, vm, pt, entry);

		if (!vm->use_cpu_for_update &&
		    (ndw - params.ib->length_dw) < 32)
			break;
	}

	if (vm->use_cpu_for_update) {
		/* Flush HDP */
		mb();
		/* TODO make sure cpu write pte is coherent */
	} else if (params.ib->length_dw == 0) {
		loonggpu_job_free(job);
	} else {
		struct loonggpu_bo *root = vm->root.base.bo;
		struct loonggpu_ring *ring;
		struct dma_fence *fence;
		lg_dma_resv_t *resv = to_dma_resv(root);

		ring = container_of(vm->entity.rq->sched, struct loonggpu_ring,
				    sched);

		loonggpu_ring_pad_ib(ring, params.ib);
		/*
		 * The directories are only ready once the memory they point at has
		 * moved: a dependency that could not be collected here would submit
		 * the invalidation anyway and let the engine walk a half-updated
		 * tree.
		 */
		r = loonggpu_sync_resv(ldev, &job->sync, resv, LOONGGPU_SYNC_ALWAYS,
				       LOONGGPU_FENCE_OWNER_VM, false);
		if (r)
			goto error;
		WARN_ON(params.ib->length_dw > ndw);
		r = loonggpu_job_submit(job, &vm->entity, LOONGGPU_FENCE_OWNER_VM, &fence);
		if (r)
			goto error;

		/*
		 * Publish the invalidation, not the job: see DOC: vm_tlb_fence.
		 * With the mechanism off this is a no-op and the job's own fence
		 * is published exactly as before.
		 */
		loonggpu_vm_tlb_flush(ldev, vm, &fence);
		loonggpu_bo_fence(root, fence, true);
		dma_fence_put(vm->last_update);
		vm->last_update = fence;
	}

	if (!list_empty(&vm->relocated))
		goto restart;

	/*
	 * A relocated page directory is a page-table change like any other and
	 * takes a ticket: without one the next submission's required generation
	 * would not cover it, its TLB invalidation could be skipped, and the
	 * walk would use a directory that had moved. Reached only when
	 * something was relocated - the early return keeps an idle submission
	 * from paying for a flush - and the op says which path did the work.
	 */
	loonggpu_vm_pt_publish(vm, vm->use_cpu_for_update ?
			       LOONGGPU_PT_OP_CPU_UPDATE : LOONGGPU_PT_OP_RELOCATE);

	return 0;

error:
	loonggpu_vm_invalidate_level(ldev, vm, &vm->root,
				   ldev->vm_manager.root_level);
	loonggpu_job_free(job);
	return r;
}

/**
 * loonggpu_vm_find_entry - find the entry for an address
 *
 * @p: see loonggpu_pte_update_params definition
 * @addr: virtual address in question
 * @entry: resulting entry or NULL
 * @parent: parent entry
 *
 * Find the vm_pt entry and it's parent for the given address.
 */
void loonggpu_vm_get_entry(struct loonggpu_pte_update_params *p, u64 addr,
			 struct loonggpu_vm_pt **entry,
			 struct loonggpu_vm_pt **parent)
{
	unsigned level = p->ldev->vm_manager.root_level;

	*parent = NULL;
	*entry = &p->vm->root;

	while ((*entry)->entries) {
		unsigned shift = loonggpu_vm_level_shift(p->ldev, level++);

		*parent = *entry;
		*entry = &(*entry)->entries[addr >> shift];
		addr &= (1ULL << shift) - 1;
	}

	if (level != LOONGGPU_VM_DIR2)
		*entry = NULL;
}

/**
 * loonggpu_vm_update_ptes - make sure that page tables are valid
 *
 * @params: see loonggpu_pte_update_params definition
 * @start: start of GPU address range
 * @end: end of GPU address range
 * @dst: destination address to map to, the next dst inside the function
 * @flags: mapping flags
 *
 * Update the page tables in the range @start - @end.
 *
 * Returns:
 * 0 for success, -EINVAL for failure.
 */
static int loonggpu_vm_update_ptes(struct loonggpu_pte_update_params *params,
				  u64 start, u64 end,
				  u64 dst, u64 flags)
{
	struct loonggpu_device *ldev = params->ldev;
	const u64 mask = LOONGGPU_VM_PTE_COUNT(ldev) - 1;

	u64 addr, pe_start;
	struct loonggpu_bo *pt;
	unsigned nptes;

	/**
	 * walk over the address space and update the page tables
	 */
	for (addr = start; addr < end; addr += nptes,
	     dst += nptes * LOONGGPU_GPU_PAGE_SIZE) {
		struct loonggpu_vm_pt *entry, *parent;

		loonggpu_vm_get_entry(params, addr, &entry, &parent);
		if (!entry)
			return -ENOENT;

		if ((addr & ~mask) == (end & ~mask))
			nptes = end - addr;
		else
			nptes = LOONGGPU_VM_PTE_COUNT(ldev) - (addr & mask);

		pt = entry->base.bo;
		pe_start = (addr & mask) * loonggpu_get_pde_pte_size(params->ldev);
		if (pt->shadow)
			params->func(params, pt->shadow, pe_start, dst, nptes,
				     LOONGGPU_GPU_PAGE_SIZE, flags);
		params->func(params, pt, pe_start, dst, nptes,
			     LOONGGPU_GPU_PAGE_SIZE, flags);
	}

	return 0;
}

/**
 * loonggpu_vm_bo_update_mapping - update a mapping in the vm page table
 *
 * @ldev: loonggpu_device pointer
 * @exclusive: fence to sync to
 * @pages_addr: DMA addresses to use for mapping
 * @vm: requested vm
 * @start: start of mapped range
 * @last: last mapped entry
 * @flags: flags for the entries
 * @addr: addr to set the area to
 * @fence: optional resulting fence
 *
 * Fill in the page table entries between @start and @last.
 *
 * Returns:
 * 0 for success, -EINVAL for failure.
 */
int loonggpu_vm_bo_update_mapping(struct loonggpu_device *ldev,
				       struct dma_fence *exclusive,
				       struct dma_fence **gate,
				       unsigned int gate_count,
				       dma_addr_t *pages_addr,
				       struct loonggpu_vm *vm,
				       u64 start, u64 last,
				       u64 flags, u64 addr,
				       struct dma_fence **fence)
{
	struct loonggpu_ring *ring;
	void *owner = LOONGGPU_FENCE_OWNER_VM;
	unsigned nptes, ncmds, ndw;
	struct loonggpu_job *job;
	struct loonggpu_pte_update_params params;
	struct dma_fence *f = NULL;
	lg_dma_resv_t *resv;
	typeof(ldev->pte_op_log[0]) *pte_op = NULL;
	u64 tlb_seq;
	unsigned int i;
	int r;

	memset(&params, 0, sizeof(params));
	params.ldev = ldev;
	params.vm = vm;

	/**
	 * sync to everything on unmapping
	 */
	if (!(flags & LOONGGPU_PTE_PRESENT))
		owner = LOONGGPU_FENCE_OWNER_UNDEFINED;

	if (vm->use_cpu_for_update) {
		unsigned int i;

		/**
		 * params.src is used as flag to indicate system Memory
		 */
		if (pages_addr)
			params.src = ~0;

		/*
		 * A CPU-written clear has no fence to hang the ordering on, so
		 * it has to happen here, before the entries change: waiting
		 * after the store would still let the engine read a
		 * half-cleared page table.
		 */
		for (i = 0; i < gate_count; i++) {
			long waited = dma_fence_wait(gate[i], false);

			if (waited < 0)
				return (int)waited;
		}

		/**
		 * Wait for PT BOs to be free. PTs share the same resv. object
		 * as the root PD BO
		 */
		r = loonggpu_vm_wait_pd(ldev, vm, owner);
		if (unlikely(r))
			return r;

		params.func = loonggpu_vm_cpu_set_ptes;
		params.pages_addr = pages_addr;
		r = loonggpu_vm_update_ptes(&params, start, last + 1,
					   addr, flags);
		/*
		 * CPU-written entries have the same problem the ring jobs have:
		 * nothing orders the walker after these stores.  There is no
		 * fence to hang the invalidation on here (no job is submitted),
		 * so do it inline and let it be acknowledged - this path is only
		 * taken by a compute VM with vm_update_mode set.
		 */
		if (!r && READ_ONCE(loonggpu_vm_tlb_fence)) {
			int fr = loonggpu_mmu_flush_all_tlb(ldev);

			if (fr)
				dev_err_ratelimited(ldev->dev,
						    "cpu pte update: acknowledged FLUSH_ALL failed (%d)\n",
						    fr);
		}
		return r;
	}

	ring = container_of(vm->entity.rq->sched, struct loonggpu_ring, sched);

	nptes = last - start + 1;

	/**
	 * reserve space for two commands every (1 << BLOCK_SIZE)
	 * entries or 2k dwords (whatever is smaller)
     *
     * The second command is for the shadow pagetables.
	 *
	 * formula - loonggpu_vm_update_ptes
	 */
	if (vm->root.base.bo->shadow)
		ncmds = ((nptes >> min(ldev->vm_manager.block_size, 11u)) + 2) * 2;
	else
		ncmds = ((nptes >> min(ldev->vm_manager.block_size, 11u)) + 2);

	/* ib padding, default is 8 bytes, but reserved 64 bytes. */
	ndw = 64;

	if (pages_addr) {
		/**
		 * copy commands needed
		 */
		ndw += ncmds * ldev->vm_manager.vm_pte_funcs->copy_pte_num_dw;

		/**
		 * and also PTEs
		 */
		ndw += nptes * (loonggpu_get_pde_pte_size(ldev) / LOONGGPU_BYTES_PER_DW);

		params.func = loonggpu_vm_do_copy_ptes;

	} else {
		/**
		 * set page commands needed
		 */
		ndw += ncmds * ldev->vm_manager.vm_pte_funcs->set_pte_pde_num_dw;

		params.func = loonggpu_vm_do_set_ptes;
	}

	r = loonggpu_job_alloc_with_ib(ldev, ndw * LOONGGPU_BYTES_PER_DW, &job);
	if (r)
		return r;
	loonggpu_job_resources_set_vm(job, vm);
	job->resources->vm_root_reserved = true;

	params.ib = &job->ibs[0];

	if (pages_addr) {
		u64 *pte;
		unsigned i;

		/*
		 * Put the PTEs at the end of the IB
		 */
		i = ndw - nptes * (loonggpu_get_pde_pte_size(ldev) / LOONGGPU_BYTES_PER_DW);
		pte = (u64 *)&(job->ibs->ptr[i]);
		params.src = job->ibs->gpu_addr + i * LOONGGPU_BYTES_PER_DW;

		for (i = 0; i < nptes; ++i) {
			pte[i] = loonggpu_vm_map_gart(pages_addr, addr + i *
						    LOONGGPU_GPU_PAGE_SIZE);
			pte[i] |= flags;
		}
		addr = 0;
	}

	r = loonggpu_sync_fence(ldev, &job->sync, exclusive, false);
	if (r)
		goto error_free;

	resv = to_dma_resv(vm->root.base.bo);
	r = loonggpu_sync_resv(ldev, &job->sync, resv, LOONGGPU_SYNC_ALWAYS, owner, false);
	if (r)
		goto error_free;

	/*
	 * And the submissions this change must not overtake. They come from the
	 * freed BO's reservation, captured at unmap time while the BO was still
	 * alive; the scheduler will not run this job before they have
	 * signalled, so a clear cannot pass a draw that still names the VA.
	 */
	for (i = 0; i < gate_count; i++) {
		r = loonggpu_sync_fence(ldev, &job->sync, gate[i], false);
		if (r)
			goto error_free;
	}

	r = lg_dma_resv_reserve_shared(resv, 1);
	if (r)
		goto error_free;

	r = loonggpu_vm_update_ptes(&params, start, last + 1, addr, flags);
	if (r)
		goto error_free;

	loonggpu_ring_pad_ib(ring, params.ib);
	WARN_ON(params.ib->length_dw > ndw);
	/* Remember the VA range this page-table job changes. */
	ldev->last_pte_job.start_va = start * LOONGGPU_GPU_PAGE_SIZE;
	ldev->last_pte_job.end_va = (last + 1) * LOONGGPU_GPU_PAGE_SIZE - 1;
	ldev->last_pte_job.is_map = !!(flags & LOONGGPU_PTE_PRESENT);
	ldev->last_pte_job.vmid = job->vmid;
	ldev->last_pte_job.pasid = job->pasid;
	ldev->last_pte_job.pid = job->submitter_pid;
	/*
	 * The caller, not the callee: every page-table update funnels through
	 * here, so the return address is what separates "a freed BO was
	 * cleared", "a BO moved under a client" and "the client unmapped".
	 */
	ldev->last_pte_job.caller = __builtin_return_address(0);
	memcpy(ldev->last_pte_job.comm, job->submitter_comm,
	       sizeof(ldev->last_pte_job.comm));
	ldev->last_pte_job.ts_ns = ktime_get_ns();
	/*
	 * History of page-table updates, so a later fault can see whether its
	 * address was covered by a clear (and by whom) rather than only that
	 * some clear happened last.  ts_ns is written last: a reader that races
	 * this slot then sees either the previous entry or a complete one.
	 */
	{
		unsigned int slot = (unsigned int)atomic_inc_return(&ldev->pte_op_next) &
				   (ARRAY_SIZE(ldev->pte_op_log) - 1);

		pte_op = &ldev->pte_op_log[slot];
		pte_op->start_va = ldev->last_pte_job.start_va;
		pte_op->end_va = ldev->last_pte_job.end_va;
		pte_op->is_map = ldev->last_pte_job.is_map;
		pte_op->vmid = ldev->last_pte_job.vmid;
		pte_op->pasid = ldev->last_pte_job.pasid;
		pte_op->pid = ldev->last_pte_job.pid;
		pte_op->vm_pasid = vm->pasid;
		pte_op->caller = ldev->last_pte_job.caller;
		memcpy(pte_op->comm, ldev->last_pte_job.comm,
		       sizeof(pte_op->comm));
		/*
		 * ts_ns and tlb_seq are written after the fence is published:
		 * ts_ns is the reader's "this entry is complete" marker, and
		 * tlb_seq does not exist until the flush fence has been built.
		 */
	}
	/*
	 * Report what a page-table job actually waits on, for maps as well as
	 * clears. The ordering is supposed to arrive through the VM root PD BO
	 * reservation - the CS submit path installs its fence on every
	 * validated BO, the PD BO included, and this job syncs that reservation
	 * with owner=UNDEFINED and mode=ALWAYS, i.e. to every fence in it - so
	 * a clear submitted while a client submission is in flight that reports
	 * client_owned=0 means that fence never reached the reservation. The
	 * running process is printed because a clear submitted by one client
	 * while another client's work is in flight matters too.
	 */
	if (loonggpu_vm_trace_pte) {
		const bool present = !!(flags & LOONGGPU_PTE_PRESENT);
		unsigned total = 0, client = 0, vm_owned = 0;

		loonggpu_sync_count_owners(&job->sync, &total, &client, &vm_owned);
		dev_info(ldev->dev,
			 "pte-%s: va=0x%llx..0x%llx sync_total=%u client_owned=%u vm_owned=%u last_vm_update=%d owner=%s pid=%d comm=%s\n",
			 present ? "map" : "clear",
			 start * LOONGGPU_GPU_PAGE_SIZE,
			 (last + 1) * LOONGGPU_GPU_PAGE_SIZE - 1,
			 total, client, vm_owned,
			 job->sync.last_vm_update ? 1 : 0,
			 owner == LOONGGPU_FENCE_OWNER_UNDEFINED ? "undefined" : "other",
			 current->pid, current->comm);
	}
	r = loonggpu_job_submit(job, &vm->entity, LOONGGPU_FENCE_OWNER_VM, &f);
	if (r)
		goto error_free;

	/*
	 * DOC: vm_tlb_fence - the fence this update publishes is the flush
	 * fence, so the root BO's reservation (and therefore the next clear,
	 * the next update and every submission that syncs vm->last_update)
	 * waits for an acknowledged invalidation of what was just written.
	 */
	tlb_seq = loonggpu_vm_tlb_flush(ldev, vm, &f);
	ldev->last_pte_job.tlb_seq = tlb_seq;
	if (pte_op) {
		pte_op->tlb_seq = tlb_seq;
		WRITE_ONCE(pte_op->ts_ns, ldev->last_pte_job.ts_ns);
	}
	loonggpu_bo_fence(vm->root.base.bo, f, true);
	dma_fence_put(*fence);
	*fence = f;

	return 0;

error_free:
	loonggpu_job_free(job);
	return r;
}

/**
 * loonggpu_vm_bo_split_mapping - split a mapping into smaller chunks
 *
 * @ldev: loonggpu_device pointer
 * @exclusive: fence to sync to
 * @pages_addr: DMA addresses to use for mapping
 * @vm: requested vm
 * @mapping: mapped range and flags to use for the update
 * @flags: HW flags for the mapping
 * @nodes: array of drm_mm_nodes with the MC addresses
 * @fence: optional resulting fence
 *
 * Split the mapping into smaller chunks so that each update fits
 * into a SDMA IB.
 *
 * Returns:
 * 0 for success, -EINVAL for failure.
 */
static int loonggpu_vm_bo_split_mapping(struct loonggpu_device *ldev,
				      lg_ttm_mem_t *res,
				      struct dma_fence *exclusive,
				      dma_addr_t *pages_addr,
				      struct loonggpu_vm *vm,
				      struct loonggpu_bo_va_mapping *mapping,
				      u64 flags,
				      struct drm_mm_node *nodes,
				      struct dma_fence **fence)
{
	u64 pfn, start = mapping->start;
	int r;

	if (!(mapping->flags & LOONGGPU_PTE_WRITEABLE))
		flags &= ~LOONGGPU_PTE_WRITEABLE;
	trace_loonggpu_vm_bo_update(mapping);
	pfn = mapping->offset >> PAGE_SHIFT;

#if defined(LG_DRM_DRM_BUDDY_H_PRESENT)
	struct loonggpu_res_cursor cursor;
	loonggpu_res_first(pages_addr ? NULL : res, mapping->offset,
			(mapping->last - mapping->start + 1) * LOONGGPU_GPU_PAGE_SIZE, &cursor);

	while (cursor.remaining) {
		dma_addr_t *dma_addr;
		u64 max_entries;
		u64 addr, last;

		if (pages_addr) {
			addr = pfn << PAGE_SHIFT;
			max_entries = LOONGGPU_VM_MAX_UPDATE_SIZE;
			dma_addr = pages_addr;
		} else if (cursor.node) {
			addr = cursor.start;
			addr += ldev->vm_manager.vram_base_offset;
			max_entries = cursor.size / LOONGGPU_GPU_PAGE_SIZE;
			dma_addr = NULL;
		} else {
			addr = 0;
			dma_addr = NULL;
			max_entries = cursor.size / LOONGGPU_GPU_PAGE_SIZE;
		}

		last = min(mapping->last, start + max_entries - 1);
		r = loonggpu_vm_bo_update_mapping(ldev, exclusive, NULL, 0, dma_addr,
						  vm, start, last, flags, addr, fence);
		if (r)
			return r;

		loonggpu_res_next(&cursor, (last - start + 1 ) * LOONGGPU_GPU_PAGE_SIZE);

		pfn += (last - start + 1) / LOONGGPU_GPU_PAGES_IN_CPU_PAGE;

		start = last + 1;

		if (start == mapping->last + 1)
			break;
	}

#else
	/* vram - find the node and pfn with mapping->offset */
	if ((!pages_addr) && nodes) {
		while (pfn >= nodes->size) {
			pfn -= nodes->size;
			++nodes;
		}
	}

	do {
		dma_addr_t *dma_addr;
		u64 max_entries;
		u64 addr, last;

		if (pages_addr) {
			addr = pfn << PAGE_SHIFT;
			max_entries = LOONGGPU_VM_MAX_UPDATE_SIZE;
			dma_addr = pages_addr;
		} else if (nodes) {
			addr = nodes->start << PAGE_SHIFT;
			addr += pfn << PAGE_SHIFT;
			addr += ldev->vm_manager.vram_base_offset;
			max_entries = (nodes->size - pfn) * LOONGGPU_GPU_PAGES_IN_CPU_PAGE;
			dma_addr = NULL;
		} else {
			addr = 0;
			dma_addr = NULL;
			max_entries = mapping->last - mapping->start + 1;
		}

		last = min(mapping->last, start + max_entries - 1);
		r = loonggpu_vm_bo_update_mapping(ldev, exclusive, NULL, 0, dma_addr,
						  vm, start, last, flags, addr, fence);
		if (r)
			return r;

		pfn += (last - start + 1) / LOONGGPU_GPU_PAGES_IN_CPU_PAGE;

		if ((!pages_addr) && nodes && nodes->size == pfn) {
			pfn = 0;
			++nodes;
		}

		start = last + 1;

	} while (unlikely(start != mapping->last + 1));
#endif
	return 0;
}

/**
 * loonggpu_vm_bo_update - update all BO mappings in the vm page table
 *
 * @ldev: loonggpu_device pointer
 * @bo_va: requested BO and VM object
 * @clear: if true clear the entries
 *
 * Fill in the page table entries for @bo_va.
 *
 * Returns:
 * 0 for success, -EINVAL for failure.
 */
int loonggpu_vm_bo_update(struct loonggpu_device *ldev,
			struct loonggpu_bo_va *bo_va,
			bool clear)
{
	struct loonggpu_bo *bo = bo_va->base.bo;
	struct loonggpu_vm *vm = bo_va->base.vm;
	struct loonggpu_bo_va_mapping *mapping;
	dma_addr_t *pages_addr = NULL;
	lg_ttm_mem_t *mem;
	struct drm_mm_node *nodes = NULL;
	struct dma_fence *exclusive, **last_update;
	lg_dma_resv_t *bo_resv, *root_resv;
	u64 flags;
	int r;

	if (clear || !bo) {
		mem = NULL;
		nodes = NULL;
		exclusive = NULL;
	} else {
		mem = lg_tbo_to_mem(&bo->tbo);
	#if !defined(LG_DRM_DRM_BUDDY_H_PRESENT)
		nodes = mem->mm_node;
	#endif
		if (mem->mem_type == TTM_PL_TT) {
			pages_addr = lg_tbo_to_dma_address(&bo->tbo);
		}

		bo_resv = to_dma_resv(bo);
		exclusive = lg_dma_resv_get_excl(bo_resv);
	}

	if (bo)
		flags = loonggpu_ttm_tt_pte_flags(ldev, bo->tbo.ttm, mem);
	else
		flags = 0x0;

	if (bo && bo->flags & LOONGGPU_GEM_CREATE_COMPRESSED_MASK)
		flags |= (bo->flags & LOONGGPU_GEM_CREATE_COMPRESSED_MASK)
				  >> LOONGGPU_PTE_COMPRESSED_SHIFT;

	root_resv = to_dma_resv(vm->root.base.bo);
	/*
	 * A compute VM's page-table updates must be visible through
	 * vm->last_update, because that is the only fence the user-queue
	 * doorbell path waits on (lg_userq_update_vm()). A normal GTT BO - the
	 * compute scratch segment is one - does not share the root reservation,
	 * so its update fence would land in bo_va->last_pt_update and the
	 * doorbell would never wait for it: the firmware can then be pointed at
	 * a dispatch whose scratch mapping is not visible yet.
	 */
	if (clear || (bo && bo_resv == root_resv))
		last_update = &vm->last_update;
	else
		last_update = &bo_va->last_pt_update;

	if (!clear && bo_va->base.moved) {
		bo_va->base.moved = false;
		list_splice_init(&bo_va->valids, &bo_va->invalids);

	} else if (bo_va->cleared != clear) {
		list_splice_init(&bo_va->valids, &bo_va->invalids);
	}

	list_for_each_entry(mapping, &bo_va->invalids, list) {
		r = loonggpu_vm_bo_split_mapping(ldev, mem, exclusive, pages_addr, vm,
						mapping, flags, nodes, last_update);
		if (r)
			return r;
	}

	/*
	 * Mirror every page-table update into vm->last_update, graphics VMs
	 * included. loonggpu_bo_vm_update_pte() syncs each submission on
	 * vm->last_update, but it only walks the BOs the submission listed, so
	 * a VA the IB references without listing it would never be waited for
	 * and the GPU could walk a page table whose PTE write is still queued.
	 * Page-table updates are serialised through the VM root BO's
	 * reservation, so the newest fence covers every earlier one and this
	 * single pointer is a complete barrier for the VM. The per-BO fence is
	 * kept as it was: the CS submit path, sync_vm_fence() and the mapping
	 * cleanup consume it.
	 */
	if (last_update == &bo_va->last_pt_update && bo_va->last_pt_update) {
		dma_fence_put(vm->last_update);
		vm->last_update = dma_fence_get(bo_va->last_pt_update);
	}

	/* The page tables just changed, so the next submission must
	 * invalidate the TLB for this VM before the firmware may walk
	 * them.  This is the publication point, and @clear says which
	 * change it was, so the op recorded here is what this site did. */
	loonggpu_vm_pt_publish(vm, clear ? LOONGGPU_PT_OP_CLEAR : LOONGGPU_PT_OP_WRITE);

	spin_lock(&vm->moved_lock);
	list_del_init(&bo_va->base.vm_status);
	spin_unlock(&vm->moved_lock);

	/*
	 * If the BO is not in its preferred location add it back to
	 * the evicted list so that it gets validated again on the
	 * next command submission.
	 */
	if (bo && bo_resv == root_resv) {
		u32 mem_type = lg_get_bo_mem_type(bo);

		if (!(bo->preferred_domains & loonggpu_mem_type_to_domain(mem_type)))
			list_add_tail(&bo_va->base.vm_status, &vm->evicted);
		else
			list_add(&bo_va->base.vm_status, &vm->idle);
	}

	list_splice_init(&bo_va->invalids, &bo_va->valids);
	bo_va->cleared = clear;

	if (trace_loonggpu_vm_bo_mapping_enabled()) {
		list_for_each_entry(mapping, &bo_va->valids, list)
			trace_loonggpu_vm_bo_mapping(mapping);
	}

	return 0;
}

/**
 * loonggpu_vm_free_mapping - free a mapping
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 * @mapping: mapping to be freed
 * @fence: unused, kept for the call sites that pass one
 *
 * Free a mapping and the submission fences it captured at unmap time.
 */
static void loonggpu_vm_fault_credit_reset(struct work_struct *work);

static void loonggpu_vm_free_mapping(struct loonggpu_device *ldev,
				   struct loonggpu_vm *vm,
				   struct loonggpu_bo_va_mapping *mapping,
				   struct dma_fence *fence)
{
	unsigned int i;

	for (i = 0; i < mapping->gate_fence_count; i++)
		dma_fence_put(mapping->gate_fences[i]);
	kfree(mapping->gate_fences);
	kfree(mapping);
}

/**
 * loonggpu_vm_clear_freed - clear freed BOs in the PT
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 * @fence: optional resulting fence (unchanged if no work needed to be done
 * or if an error occurred)
 *
 * Make sure all freed BOs are cleared in the PT.
 * PTs have to be reserved and mutex must be locked!
 *
 * Returns:
 * 0 for success.
 *
 */
/*
 * DOC: vm_trace_inflight (int)
 *
 * Report every freed-mapping page-table clear that is submitted while a ring
 * still has an unfinished submission, and name that submission.
 *
 * Whether the entry a running pipe is walking was rewritten underneath it, or
 * the draw was simply slow, looks identical in a log: the command processor has
 * consumed the ring, no fault is reported, and the fence arrives late.  The
 * driver has to say which one it is at the moment of the write.
 *
 * Diagnostic only, rate limited to one report per 200 ms.
 */
int loonggpu_vm_trace_inflight = 1;
module_param_named(vm_trace_inflight, loonggpu_vm_trace_inflight, int, 0644);
MODULE_PARM_DESC(vm_trace_inflight,
	"Report page-table clears submitted while a ring still has unfinished work (default 1)");

static void loonggpu_vm_note_inflight(struct loonggpu_device *adev,
				      struct loonggpu_vm *vm,
				      u64 start, u64 last)
{
	static unsigned long last_report;
	unsigned long now = jiffies;
	unsigned int i;

	if (!READ_ONCE(loonggpu_vm_trace_inflight))
		return;
	if (last_report && time_before(now, last_report + HZ / 5))
		return;
	for (i = 0; i < LOONGGPU_MAX_RINGS; i++) {
		struct loonggpu_ring *ring = adev->rings[i];
		u32 signaled;
		typeof(ring->submit_log[0]) *snap = NULL;
		unsigned long flags;
		unsigned int j;

		if (!ring || !ring->fence_drv.initialized)
			continue;
		signaled = (u32)atomic_read(&ring->fence_drv.last_seq);
		if (signaled == READ_ONCE(ring->fence_drv.sync_seq))
			continue;

		/*
		 * Report only when the oldest unfinished submission came from a
		 * client. Reporting any unfinished sequence fires in the steady
		 * state, where the previous page-table job is itself unfinished
		 * on this ring. What matters is whether a client job still
		 * names memory this write is about to take away.
		 */
		spin_lock_irqsave(&ring->submit_log_lock, flags);
		for (j = 0; j < LOONGGPU_RING_SUBMIT_LOG; j++) {
			typeof(ring->submit_log[0]) *e = &ring->submit_log[j];

			if (!e->seq || (s32)(e->seq - (signaled + 1)) < 0)
				continue;
			if (!snap || (s32)(e->seq - snap->seq) < 0)
				snap = e;
		}
		if (snap && snap->from_client) {
			last_report = now;
			dev_info_ratelimited(adev->dev,
				"vm %u: page-table write [0x%llx..0x%llx] while %s seq %u (vmid %u pid %d comm %s ib=0x%llx/%u dw) is unfinished\n",
				vm ? vm->pasid : 0, (unsigned long long)start,
				(unsigned long long)last, ring->name, snap->seq,
				snap->vmid, snap->pid, snap->comm,
				(unsigned long long)snap->ib_addr, snap->ib_len);
			spin_unlock_irqrestore(&ring->submit_log_lock, flags);
			return;
		}
		spin_unlock_irqrestore(&ring->submit_log_lock, flags);
	}
}
/*
 * DOC: vm_clear_grace_us (uint)
 *
 * Delay the first page-table clear of a call by this many microseconds.
 *
 * Why a delay and not a fence: the fence does reach the draw - glFinish() wait
 * grows with the shader work - so a fault that follows a waited submission is
 * an access that outlived the draw that issued it, a read already inside the
 * memory system when the draw completed whose page walk happens after the PTE
 * is gone.  Nothing in this driver observes "no request is in flight any
 * more", so the only ordered guard available is time.  0 (the default) keeps
 * the previous behaviour; the knob exists to find out how much time is enough.
 */
unsigned int loonggpu_vm_clear_grace_us;
module_param_named(vm_clear_grace_us, loonggpu_vm_clear_grace_us, uint, 0644);
MODULE_PARM_DESC(vm_clear_grace_us,
		 "Delay the first page-table clear of a call by this many microseconds (default 0)");

/*
 * Record a cleared VA range in the VM's own window.
 *
 * The shared page-table log is a ring buffer that a burst of unrelated updates
 * evicts within milliseconds, taking the covering clear with it.  This window
 * is per VM and O(1), and it is what a client's own arena teardown leaves
 * behind that survives such a burst.
 */
static void loonggpu_vm_note_cleared(struct loonggpu_vm *vm, u64 start, u64 last)
{
	u64 now = ktime_get_ns();
	u64 window = (u64)max(loonggpu_fault_stale_window_ms, 1) * 1000000ULL;
	unsigned int i;

	if (!vm)
		return;

	/*
	 * Keep the ranges themselves. A union's [lo, hi] would excuse a fault
	 * in a hole between two clears and could call a real fault harmless; an
	 * exact list can only be right about the ranges it holds.
	 */
	if (!vm->clear_win_ts || now - vm->clear_win_ts > window) {
		/* A stale window becomes an empty one. */
		vm->clear_win_count = 0;
		vm->clear_win_dropped = 0;
		WRITE_ONCE(vm->clear_win_ts, now);
	}

	/* Merge into an overlapping (or adjacent) range when there is one: one
	 * arena teardown produces many small clears of the same neighbourhood. */
	for (i = 0; i < vm->clear_win_count; i++) {
		if (start <= vm->clear_win_hi[i] + 1 && last + 1 >= vm->clear_win_lo[i]) {
			WRITE_ONCE(vm->clear_win_lo[i], min(vm->clear_win_lo[i], start));
			WRITE_ONCE(vm->clear_win_hi[i], max(vm->clear_win_hi[i], last));
			return;
		}
	}

	if (vm->clear_win_count < ARRAY_SIZE(vm->clear_win_lo)) {
		WRITE_ONCE(vm->clear_win_lo[vm->clear_win_count], start);
		WRITE_ONCE(vm->clear_win_hi[vm->clear_win_count], last);
		WRITE_ONCE(vm->clear_win_count, vm->clear_win_count + 1);
		return;
	}

	/*
	 * Full: drop the oldest range and count it.  A dropped range costs the
	 * diagnostic an excuse it would otherwise have had - it can never invent
	 * one, which is the direction that matters.
	 */
	memmove(vm->clear_win_lo, vm->clear_win_lo + 1,
		(sizeof(vm->clear_win_lo[0])) * (vm->clear_win_count - 1));
	memmove(vm->clear_win_hi, vm->clear_win_hi + 1,
		(sizeof(vm->clear_win_hi[0])) * (vm->clear_win_count - 1));
	WRITE_ONCE(vm->clear_win_lo[vm->clear_win_count - 1], start);
	WRITE_ONCE(vm->clear_win_hi[vm->clear_win_count - 1], last);
	vm->clear_win_dropped++;
}

/**
 * loonggpu_vm_clear_one_freed - publish the clear of one freed mapping
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 * @mapping: mapping at the head of @vm->freed
 * @fence: optional resulting fence, replaced by this clear's fence
 *
 * The mapping leaves @vm->freed only after its page-table clear was handed to
 * the ring.  On failure it stays queued at the head, so the queue still names
 * the range that must be retried and the caller's fence is left alone - only a
 * published clear replaces it.
 *
 * Returns: 0 when the clear was published, or the error of the clear.
 */
static int loonggpu_vm_clear_one_freed(struct loonggpu_device *ldev,
				       struct loonggpu_vm *vm,
				       struct loonggpu_bo_va_mapping *mapping,
				       struct dma_fence **fence)
{
	struct dma_fence *f = NULL;
	int r;

	loonggpu_vm_note_inflight(ldev, vm, mapping->start, mapping->last);
	loonggpu_vm_note_cleared(vm,
				 mapping->start * LOONGGPU_GPU_PAGE_SIZE,
				 (mapping->last + 1) * LOONGGPU_GPU_PAGE_SIZE - 1);

	if (mapping->gate_fence_count)
		dev_info_ratelimited(ldev->dev,
				     "vm %u: clear of 0x%llx-0x%llx waits for %u submitted fence(s)\n",
				     vm->pasid,
				     mapping->start * LOONGGPU_GPU_PAGE_SIZE,
				     (mapping->last + 1) * LOONGGPU_GPU_PAGE_SIZE - 1,
				     mapping->gate_fence_count);

	/* flags 0 == LOONGGPU_PTE_PRESENT clear, addr 0: nothing is mapped. */
	r = loonggpu_vm_bo_update_mapping(ldev, NULL,
					  mapping->gate_fences,
					  mapping->gate_fence_count,
					  NULL, vm,
					  mapping->start, mapping->last,
					  0, 0, &f);
	if (unlikely(r)) {
		/*
		 * loonggpu_vm_bo_update_mapping() only assigns @f on success, so
		 * this is NULL in practice; keep the put for the contract rather
		 * than for the value.
		 */
		dma_fence_put(f);
		return r;
	}

	/*
	 * This path calls loonggpu_vm_bo_update_mapping() directly and never
	 * passes through loonggpu_vm_bo_update(), so without this the tables
	 * would change with no generation published and a later submission's
	 * TLB invalidation could be skipped. Published only after the update
	 * succeeded: a clear that did not happen must not advance the
	 * generation.
	 */
	loonggpu_vm_pt_publish(vm, LOONGGPU_PT_OP_CLEAR);

	/* Published: only now does the record leave the queue. */
	list_del(&mapping->list);
	loonggpu_vm_free_mapping(ldev, vm, mapping, f);

	if (fence) {
		dma_fence_put(*fence);
		*fence = f;
	} else {
		dma_fence_put(f);
	}

	return 0;
}

/**
 * loonggpu_vm_clear_freed_published - clear freed mappings, requiring publication
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 * @fence: optional resulting fence
 *
 * A deferred clear is not a cleared range: a caller about to publish work that
 * depends on the cleared PTEs must not read "loonggpu_vm_clear_freed() returned
 * 0" as "the queue drained".  On a device that cannot submit the queue is kept
 * intact and the clear simply did not happen; this wrapper reports that instead
 * of hiding it.
 *
 * Returns: 0 when every queued mapping is published (including an empty
 * queue), -EAGAIN when the clear was postponed and nothing was removed, or the
 * error of the page-table clear.
 */
int loonggpu_vm_clear_freed_published(struct loonggpu_device *ldev,
				      struct loonggpu_vm *vm,
				      struct dma_fence **fence)
{
	int r;

	if (list_empty(&vm->freed))
		return 0;

	r = loonggpu_vm_clear_freed(ldev, vm, fence);
	if (r)
		return r;

	if (!list_empty(&vm->freed))
		return -EAGAIN;

	return 0;
}

/*
 * The unmap/clear gate.
 *
 * loonggpu_vm_bo_rmv() takes a mapping out of the interval tree and queues it
 * in vm->freed; loonggpu_vm_clear_freed() later writes the "not present" entry.
 * Nothing on that path waits for work that is already on the ring, so without
 * the gate a clear could be published while a submission naming the same VA was
 * still in flight, and the engine would walk an entry that no longer exists.
 *
 * The mapping records the fences that were in flight when it was unmapped and
 * the clear is ordered after them: nothing is dropped, and nothing waits on
 * hardware that is not already going to retire.
 */
static void loonggpu_vm_gate_capture(struct loonggpu_device *ldev,
				     struct loonggpu_bo *bo,
				     struct loonggpu_bo_va_mapping *mapping)
{
	struct dma_fence **fences = NULL;
	unsigned int count = 0;
	int r;

	if (!bo)
		return;

	r = lg_dma_resv_get_fences_rcu(to_dma_resv(bo), NULL, &count, &fences,
				       LG_DMA_RESV_USAGE_BOOKKEEP);
	if (r) {
		dev_warn_ratelimited(ldev->dev,
				     "cannot collect the fences of a freed mapping (%d); the clear is not ordered after it\n",
				     r);
		return;
	}

	mapping->gate_fences = fences;
	mapping->gate_fence_count = count;
}

int loonggpu_vm_clear_freed(struct loonggpu_device *ldev,
			  struct loonggpu_vm *vm,
			  struct dma_fence **fence)
{
	struct loonggpu_bo_va_mapping *mapping;
	bool grace_done = false;
	int r;

	/*
	 * Nothing can run on a device that cannot submit, so a clear would only
	 * return -EAGAIN - but that is a reason to postpone the clear, not to
	 * forget it. Freeing the queue here would leave the VA range present in
	 * the page tables for good, and if the device is ever recovered the
	 * client writes through a translation into memory it already gave back.
	 * The queue costs one small struct per closed mapping while the device
	 * is dead, and a later drain or loonggpu_vm_fini() disposes of it.
	 */
	if (loonggpu_device_cannot_submit(ldev)) {
		dev_info_ratelimited(ldev->dev,
				     "vm %u: device cannot submit; freed mappings stay queued for a later drain\n",
				     vm ? vm->pasid : 0);
		return 0;
	}

	while (!list_empty(&vm->freed)) {
		mapping = list_first_entry(&vm->freed,
			struct loonggpu_bo_va_mapping, list);

		/*
		 * Debugging option: drop the clear instead of writing it; see
		 * loonggpu_vm_skip_clear_freed in loonggpu_drv.c. This trades
		 * correctness for a yes/no answer about whether a clear is
		 * involved in the address-less fault class, and must stay 0 in
		 * anything shipped. The record is freed on purpose: this knob
		 * chooses not to publish the clear, so there is nothing to
		 * retry.
		 */
		if (loonggpu_vm_skip_clear_freed) {
			list_del(&mapping->list);
			loonggpu_vm_free_mapping(ldev, vm, mapping, NULL);
			continue;
		}

		/*
		 * One grace per call, before the first clear is handed to the ring:
		 * the mappings of one call are cleared back to back, so one wait
		 * covers them all.  It happens before the submission, so a later map
		 * of the same VA still lands behind the clear.
		 */
		if (loonggpu_vm_clear_grace_us && !grace_done) {
			grace_done = true;
			usleep_range(loonggpu_vm_clear_grace_us,
				     loonggpu_vm_clear_grace_us * 2);
		}

		r = loonggpu_vm_clear_one_freed(ldev, vm, mapping, fence);
		if (unlikely(r)) {
			/*
			 * The mappings cleared before this one are published,
			 * and this one is still at the head of the queue with
			 * nothing else moved, so the next call retries exactly
			 * this range.
			 *
			 * Record the failure for callers that only ever see the
			 * queue, or that read the VM from somewhere else.
			 */
			WRITE_ONCE(vm->clear_error, r);
			dev_err_ratelimited(ldev->dev,
					    "vm %u: clear of freed range 0x%llx-0x%llx failed (%d); kept queued for retry\n",
					    vm ? vm->pasid : 0,
					    mapping->start * LOONGGPU_GPU_PAGE_SIZE,
					    (mapping->last + 1) * LOONGGPU_GPU_PAGE_SIZE - 1,
					    r);
			return r;
		}
	}

	WRITE_ONCE(vm->clear_error, 0);
	return 0;

}

/**
 * loonggpu_vm_handle_moved - handle moved BOs in the PT
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 *
 * Make sure all BOs which are moved are updated in the PTs.
 *
 * Returns:
 * 0 for success.
 *
 * PTs have to be reserved!
 */
int loonggpu_vm_handle_moved(struct loonggpu_device *ldev,
			   struct loonggpu_vm *vm)
{
	struct loonggpu_bo_va *bo_va, *tmp;
	struct list_head moved;
	bool clear;
	int r;

	INIT_LIST_HEAD(&moved);
	spin_lock(&vm->moved_lock);
	list_splice_init(&vm->moved, &moved);
	spin_unlock(&vm->moved_lock);

	list_for_each_entry_safe(bo_va, tmp, &moved, base.vm_status) {
		lg_dma_resv_t *resv = to_dma_resv(bo_va->base.bo);
		lg_dma_resv_t *root_resv = to_dma_resv(vm->root.base.bo);
		bool reserved_here = false;

		/* Per VM BOs never need to bo cleared in the page tables */
		if (resv == root_resv) {
			clear = false;
		/* Try to reserve the BO to avoid clearing its ptes */
		} else if (!loonggpu_vm_debug && lg_dma_resv_trylock(resv)) {
			/* Record that *this* call took the reservation.  The unwind
			 * below must not infer it from "clear" (which also covers the
			 * root BO) and must never unlock the caller's root BO. */
			reserved_here = true;
			clear = false;
		/* Somebody else is using the BO right now */
		} else {
			clear = true;
		}

		r = loonggpu_vm_bo_update(ldev, bo_va, clear);

		/* Both paths give back exactly what was taken here. */
		if (reserved_here)
			lg_dma_resv_unlock(resv);

		if (r) {
			spin_lock(&vm->moved_lock);
			list_splice(&moved, &vm->moved);
			spin_unlock(&vm->moved_lock);
			return r;
		}
	}

	return 0;
}

/**
 * loonggpu_vm_bo_add - add a bo to a specific vm
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 * @bo: loonggpu buffer object
 *
 * Add @bo into the requested vm.
 * Add @bo to the list of bos associated with the vm
 *
 * Returns:
 * Newly added bo_va or NULL for failure
 *
 * Object has to be reserved!
 */
struct loonggpu_bo_va *loonggpu_vm_bo_add(struct loonggpu_device *ldev,
				      struct loonggpu_vm *vm,
				      struct loonggpu_bo *bo)
{
	struct loonggpu_bo_va *bo_va;

	bo_va = kzalloc(sizeof(struct loonggpu_bo_va), GFP_KERNEL);
	if (bo_va == NULL) {
		return NULL;
	}
	loonggpu_vm_bo_base_init(&bo_va->base, vm, bo);

	bo_va->ref_count = 1;
	INIT_LIST_HEAD(&bo_va->valids);
	INIT_LIST_HEAD(&bo_va->invalids);

	return bo_va;
}


/**
 * loonggpu_vm_bo_insert_mapping - insert a new mapping
 *
 * @ldev: loonggpu_device pointer
 * @bo_va: bo_va to store the address
 * @mapping: the mapping to insert
 *
 * Insert a new mapping into all structures.
 */
static void loonggpu_vm_bo_insert_map(struct loonggpu_device *ldev,
				    struct loonggpu_bo_va *bo_va,
				    struct loonggpu_bo_va_mapping *mapping)
{
	struct loonggpu_vm *vm = bo_va->base.vm;
	struct loonggpu_bo *bo = bo_va->base.bo;
	lg_dma_resv_t *resv, *root_resv;

	mapping->bo_va = bo_va;
	list_add(&mapping->list, &bo_va->invalids);
	loonggpu_vm_it_insert(mapping, &vm->va);

	if (bo) {
		resv = to_dma_resv(bo);
		root_resv = to_dma_resv(vm->root.base.bo);

		if (resv == root_resv && !bo_va->base.moved) {
			spin_lock(&vm->moved_lock);
			list_move(&bo_va->base.vm_status, &vm->moved);
			spin_unlock(&vm->moved_lock);
		}
	}

	trace_loonggpu_vm_bo_map(bo_va, mapping);
}

/**
 * loonggpu_vm_verify_parameters - validate a VA mapping request
 *
 * @ldev: loonggpu_device pointer
 * @bo: buffer object being mapped, or NULL for PRT/CLEAR-style requests
 * @saddr: GPU virtual address
 * @offset: offset inside @bo
 * @size: mapping size in bytes
 *
 * The ioctl inputs are 64 bit and reach the page-table walk; every range must
 * be checked for wrap before it is turned into an exclusive end.  Mirrors
 * amdgpu_vm_verify_parameters().
 *
 * Returns:
 * 0 when the range is representable and inside both the BO and the device VA
 * limit, -EINVAL otherwise.
 */
static int loonggpu_vm_verify_parameters(struct loonggpu_device *ldev,
					 struct loonggpu_bo *bo,
					 u64 saddr, u64 offset, u64 size)
{
	u64 tmp, lpfn;

	if (saddr & LOONGGPU_GPU_PAGE_MASK || offset & LOONGGPU_GPU_PAGE_MASK ||
	    size & LOONGGPU_GPU_PAGE_MASK)
		return -EINVAL;

	/* size == 0 would make the exclusive end smaller than the start. */
	if (size == 0 ||
	    check_add_overflow(saddr, size, &tmp) ||
	    check_add_overflow(offset, size, &tmp))
		return -EINVAL;

	/* Make sure the object fits at this offset.  Safe: the addition above
	 * already proved that offset + size cannot wrap. */
	if (bo && offset + size > loonggpu_bo_size(bo))
		return -EINVAL;

	/* Ensure the last pfn does not exceed the device VA limit. */
	lpfn = (saddr + size - 1) >> LOONGGPU_GPU_PAGE_SHIFT;
	if (lpfn >= ldev->vm_manager.max_pfn)
		return -EINVAL;

	return 0;
}

/**
 * loonggpu_vm_bo_map - map bo inside a vm
 *
 * @ldev: loonggpu_device pointer
 * @bo_va: bo_va to store the address
 * @saddr: where to map the BO
 * @offset: requested offset in the BO
 * @size: BO size in bytes
 * @flags: attributes of pages (read/write/valid/etc.)
 *
 * Add a mapping of the BO at the specefied addr into the VM.
 *
 * Returns:
 * 0 for success, error for failure.
 *
 * Object has to be reserved and unreserved outside!
 */
int loonggpu_vm_bo_map(struct loonggpu_device *ldev,
		     struct loonggpu_bo_va *bo_va,
		     u64 saddr, u64 offset,
		     u64 size, u64 flags)
{
	struct loonggpu_bo_va_mapping *mapping, *tmp;
	struct loonggpu_bo *bo = bo_va->base.bo;
	struct loonggpu_vm *vm = bo_va->base.vm;
	u64 eaddr;

	/* validate the parameters (page alignment, 64-bit wrap, BO extent,
	 * device VA limit) */
	if (loonggpu_vm_verify_parameters(ldev, bo, saddr, offset, size))
		return -EINVAL;

	eaddr = saddr + size - 1;

	saddr /= LOONGGPU_GPU_PAGE_SIZE;
	eaddr /= LOONGGPU_GPU_PAGE_SIZE;

	tmp = loonggpu_vm_it_iter_first(&vm->va, saddr, eaddr);
	if (tmp) {
		/* bo and tmp overlap, invalid addr.  Name the *owner* of the
		 * occupying range too: a conflict always means an earlier mapping
		 * outlived its BO (a map whose page-table write failed without a
		 * rollback, or an unmap that never ran), and without the owner the
		 * log only ever shows the newcomer that collided with it. */
		struct loonggpu_bo_va *owner = tmp->bo_va;
		dev_err(ldev->dev, "bo %p va 0x%010Lx-0x%010Lx conflict with "
			"0x%010Lx-0x%010Lx (owner bo %p bo_va %p offset 0x%010Lx flags 0x%Lx)\n",
			bo, saddr, eaddr, tmp->start, tmp->last + 1,
			owner ? owner->base.bo : NULL, owner,
			(unsigned long long)tmp->offset,
			(unsigned long long)tmp->flags);
		return -EINVAL;
	}

	/* Zeroed: a record that never reaches vm->freed must still read
	 * gate_fence_count == 0. */
	mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
	if (!mapping)
		return -ENOMEM;

	mapping->start = saddr;
	mapping->last = eaddr;
	mapping->offset = offset;
	mapping->flags = flags;

	loonggpu_vm_bo_insert_map(ldev, bo_va, mapping);

	return 0;
}

/**
 * loonggpu_vm_bo_replace_map - map bo inside a vm, replacing existing mappings
 *
 * @ldev: loonggpu_device pointer
 * @bo_va: bo_va to store the address
 * @saddr: where to map the BO
 * @offset: requested offset in the BO
 * @size: BO size in bytes
 * @flags: attributes of pages (read/write/valid/etc.)
 *
 * Add a mapping of the BO at the specified address into the VM, replacing
 * existing mappings of that range.
 *
 * Returns:
 * 0 for success, error for failure.
 *
 * Object has to be reserved and unreserved outside!
 */
int loonggpu_vm_bo_replace_map(struct loonggpu_device *ldev,
			     struct loonggpu_bo_va *bo_va,
			     u64 saddr, u64 offset,
			     u64 size, u64 flags)
{
	struct loonggpu_bo_va_mapping *mapping;
	struct loonggpu_bo *bo = bo_va->base.bo;
	u64 eaddr;
	int r;

	/* validate the parameters (page alignment, 64-bit wrap, BO extent,
	 * device VA limit); see loonggpu_vm_verify_parameters() */
	if (loonggpu_vm_verify_parameters(ldev, bo, saddr, offset, size))
		return -EINVAL;

	eaddr = saddr + size - 1;

	/* Zeroed: a record that never reaches vm->freed must still read
	 * gate_fence_count == 0. */
	mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
	if (!mapping)
		return -ENOMEM;

	r = loonggpu_vm_bo_clear_mappings(ldev, bo_va->base.vm, saddr, size);
	if (r) {
		kfree(mapping);
		return r;
	}

	saddr /= LOONGGPU_GPU_PAGE_SIZE;
	eaddr /= LOONGGPU_GPU_PAGE_SIZE;

	mapping->start = saddr;
	mapping->last = eaddr;
	mapping->offset = offset;
	mapping->flags = flags;

	loonggpu_vm_bo_insert_map(ldev, bo_va, mapping);

	return 0;
}

/**
 * loonggpu_vm_verify_unmap_address - validate an UNMAP address
 *
 * @ldev: loonggpu_device pointer
 * @saddr: GPU virtual address the operation names
 *
 * UNMAP names one mapping by its start address and has no size, so it cannot
 * go through the MAP/REPLACE range validator.  What it does need are the two
 * properties the lookup depends on: the address has to be page aligned,
 * because the comparison is done in page units and an unaligned address is
 * silently truncated, and it has to be inside the device VA space.
 *
 * Returns: 0 when the address is usable, -EINVAL otherwise.
 */
static int loonggpu_vm_verify_unmap_address(struct loonggpu_device *ldev,
					    u64 saddr)
{
	if (saddr & LOONGGPU_GPU_PAGE_MASK)
		return -EINVAL;

	if ((saddr >> LOONGGPU_GPU_PAGE_SHIFT) >= ldev->vm_manager.max_pfn)
		return -EINVAL;

	return 0;
}

/**
 * loonggpu_vm_bo_unmap - remove bo mapping from vm
 *
 * @ldev: loonggpu_device pointer
 * @bo_va: bo_va to remove the address from
 * @saddr: where to the BO is mapped
 *
 * Remove a mapping of the BO at the specefied addr from the VM.
 *
 * Returns:
 * 0 for success, error for failure.
 *
 * Object has to be reserved and unreserved outside!
 */
int loonggpu_vm_bo_unmap(struct loonggpu_device *ldev,
		       struct loonggpu_bo_va *bo_va,
		       u64 saddr)
{
	struct loonggpu_bo_va_mapping *mapping;
	struct loonggpu_vm *vm = bo_va->base.vm;
	u64 lease_first, lease_last;
	bool valid = true;

	if (loonggpu_vm_verify_unmap_address(ldev, saddr))
		return -EINVAL;

	saddr /= LOONGGPU_GPU_PAGE_SIZE;

	list_for_each_entry(mapping, &bo_va->valids, list) {
		if (mapping->start == saddr)
			break;
	}

	if (&mapping->list == &bo_va->valids) {
		valid = false;

		list_for_each_entry(mapping, &bo_va->invalids, list) {
			if (mapping->start == saddr)
				break;
		}

		if (&mapping->list == &bo_va->invalids)
			return -ENOENT;
	}

	/*
	 * A user queue's ring/index mapping must survive until the firmware has
	 * been told to forget the queue (FREE/close): unmapping it would leave
	 * the CPIPE fetching from a VA that no longer translates.  Reject only
	 * the mapping that overlaps the lease, so another mapping of the same BO
	 * stays removable.
	 */
	if (bo_va->userq_va_mapped && bo_va->userq_va_end) {
		lease_first = bo_va->userq_va_start >> LOONGGPU_GPU_PAGE_SHIFT;
		lease_last = (bo_va->userq_va_end - 1) >> LOONGGPU_GPU_PAGE_SHIFT;
		if (mapping->start <= lease_last && mapping->last >= lease_first)
			return -EBUSY;
	}

	list_del(&mapping->list);
	loonggpu_vm_it_remove(mapping, &vm->va);
	mapping->bo_va = NULL;
	/* Remember what is already in flight here, so the clear can be ordered
	 * after it instead of racing it. */
	loonggpu_vm_gate_capture(ldev, bo_va->base.bo, mapping);
	trace_loonggpu_vm_bo_unmap(bo_va, mapping);

	if (valid)
		list_add(&mapping->list, &vm->freed);
	else
		loonggpu_vm_free_mapping(ldev, vm, mapping,
				       bo_va->last_pt_update);

	return 0;
}

/**
 * loonggpu_vm_bo_clear_mappings - remove all mappings in a specific range
 *
 * @ldev: loonggpu_device pointer
 * @vm: VM structure to use
 * @saddr: start of the range
 * @size: size of the range
 *
 * Remove all mappings in a range, split them as appropriate.
 *
 * Returns:
 * 0 for success, error for failure.
 */
int loonggpu_vm_bo_clear_mappings(struct loonggpu_device *ldev,
				struct loonggpu_vm *vm,
				u64 saddr, u64 size)
{
	struct loonggpu_bo_va_mapping *before, *after, *tmp, *next;
	LIST_HEAD(removed);
	u64 eaddr;
	int r;

	/*
	 * CLEAR is the one VA operation that reaches this function without a
	 * range check: "start + size - 1" below is turned into page-table
	 * clears, and a size of 0, a wrapping range, an unaligned start or a
	 * range past the device VA limit would clear VAs the request never
	 * named. Validate what MAP and REPLACE are validated for, before the
	 * inclusive end exists.
	 */
	r = loonggpu_vm_verify_parameters(ldev, NULL, saddr, 0, size);
	if (unlikely(r)) {
		dev_dbg(ldev->dev,
			"clear range 0x%llx+0x%llx rejected: zero size, alignment, wrap or device VA limit\n",
			saddr, size);
		return r;
	}

	eaddr = saddr + size - 1;
	saddr /= LOONGGPU_GPU_PAGE_SIZE;
	eaddr /= LOONGGPU_GPU_PAGE_SIZE;

	/* Never clear a live user queue's ring/index mapping.  Check before
	 * allocating or modifying anything so a refused CLEAR/REPLACE is a
	 * complete no-op. */
	tmp = loonggpu_vm_it_iter_first(&vm->va, saddr, eaddr);
	while (tmp) {
		if (tmp->bo_va && tmp->bo_va->userq_va_mapped &&
		    tmp->bo_va->userq_va_end) {
			u64 lease_first =
				tmp->bo_va->userq_va_start >> LOONGGPU_GPU_PAGE_SHIFT;
			u64 lease_last =
				(tmp->bo_va->userq_va_end - 1) >> LOONGGPU_GPU_PAGE_SHIFT;

			if (tmp->start <= lease_last && tmp->last >= lease_first)
				return -EBUSY;
		}
		tmp = loonggpu_vm_it_iter_next(tmp, saddr, eaddr);
	}

	/* Allocate all the needed memory */
	before = kzalloc(sizeof(*before), GFP_KERNEL);
	if (!before)
		return -ENOMEM;
	INIT_LIST_HEAD(&before->list);

	after = kzalloc(sizeof(*after), GFP_KERNEL);
	if (!after) {
		kfree(before);
		return -ENOMEM;
	}
	INIT_LIST_HEAD(&after->list);

	/* Now gather all removed mappings */
	tmp = loonggpu_vm_it_iter_first(&vm->va, saddr, eaddr);
	while (tmp) {
		/* Remember mapping split at the start */
		if (tmp->start < saddr) {
			before->start = tmp->start;
			before->last = saddr - 1;
			before->offset = tmp->offset;
			before->flags = tmp->flags;
			before->bo_va = tmp->bo_va;
			list_add(&before->list, &tmp->bo_va->invalids);
		}

		/* Remember mapping split at the end */
		if (tmp->last > eaddr) {
			after->start = eaddr + 1;
			after->last = tmp->last;
			after->offset = tmp->offset;
			after->offset += after->start - tmp->start;
			after->flags = tmp->flags;
			after->bo_va = tmp->bo_va;
			list_add(&after->list, &tmp->bo_va->invalids);
		}

		list_del(&tmp->list);
		list_add(&tmp->list, &removed);

		tmp = loonggpu_vm_it_iter_next(tmp, saddr, eaddr);
	}

	/* And free them up */
	list_for_each_entry_safe(tmp, next, &removed, list) {
		loonggpu_vm_it_remove(tmp, &vm->va);
		list_del(&tmp->list);

		if (tmp->start < saddr)
		    tmp->start = saddr;
		if (tmp->last > eaddr)
		    tmp->last = eaddr;

		tmp->bo_va = NULL;
		list_add(&tmp->list, &vm->freed);
		trace_loonggpu_vm_bo_unmap(NULL, tmp);
	}

	/* Insert partial mapping before the range */
	if (!list_empty(&before->list)) {
		loonggpu_vm_it_insert(before, &vm->va);
	} else {
		kfree(before);
	}

	/* Insert partial mapping after the range */
	if (!list_empty(&after->list)) {
		loonggpu_vm_it_insert(after, &vm->va);
	} else {
		kfree(after);
	}

	return 0;
}

/**
 * loonggpu_vm_bo_lookup_mapping - find mapping by address
 *
 * @vm: the requested VM
 * @addr: the address
 *
 * Find a mapping by it's address.
 *
 * Returns:
 * The loonggpu_bo_va_mapping matching for addr or NULL
 *
 */
struct loonggpu_bo_va_mapping *loonggpu_vm_bo_lookup_mapping(struct loonggpu_vm *vm,
							 u64 addr)
{
	return loonggpu_vm_it_iter_first(&vm->va, addr, addr);
}

/**
 * loonggpu_vm_bo_trace_cs - trace all reserved mappings
 *
 * @vm: the requested vm
 * @ticket: CS ticket
 *
 * Trace all mappings of BOs reserved during a command submission.
 */
void loonggpu_vm_bo_trace_cs(struct loonggpu_vm *vm, struct ww_acquire_ctx *ticket)
{
	struct loonggpu_bo_va_mapping *mapping;

	if (!trace_loonggpu_vm_bo_cs_enabled())
		return;

	for (mapping = loonggpu_vm_it_iter_first(&vm->va, 0, U64_MAX); mapping;
	     mapping = loonggpu_vm_it_iter_next(mapping, 0, U64_MAX)) {
		if (mapping->bo_va && mapping->bo_va->base.bo) {
			struct loonggpu_bo *bo = mapping->bo_va->base.bo;
			lg_dma_resv_t *resv = to_dma_resv(bo);

			if (READ_ONCE(resv->lock.ctx) != ticket)
				continue;
		}

		trace_loonggpu_vm_bo_cs(mapping);
	}
}

/**
 * loonggpu_vm_bo_rmv - remove a bo to a specific vm
 *
 * @ldev: loonggpu_device pointer
 * @bo_va: requested bo_va
 *
 * Remove @bo_va->bo from the requested vm.
 *
 * Object have to be reserved!
 */
void loonggpu_vm_bo_rmv(struct loonggpu_device *ldev,
		      struct loonggpu_bo_va *bo_va)
{
	struct loonggpu_bo_va_mapping *mapping, *next;
	struct loonggpu_vm *vm = bo_va->base.vm;

	/*
	 * The VM root BO's reservation is what serialises every page-table
	 * update, so a mapping may only be taken out of the VM under it:
	 * loonggpu_vm_clear_freed() and loonggpu_vm_bo_update() submit page-table
	 * jobs that read vm->va and vm->freed, and a caller that skips the
	 * reservation races them.  No assertion here: lg_dma_resv_held() expands
	 * to lockdep_is_held(), which modpost cannot resolve in this module,
	 * so the invariant is checked by reading.
	 */

	list_del(&bo_va->base.bo_list);

	spin_lock(&vm->moved_lock);
	list_del(&bo_va->base.vm_status);
	spin_unlock(&vm->moved_lock);

	list_for_each_entry_safe(mapping, next, &bo_va->valids, list) {
		/*
		 * Remember the unmap: a fault at an unmapped address can be an
		 * access that outlived its submission, and this log is what tells
		 * that apart from an address the client never had mapped.
		 */
		{
			struct loonggpu_device *adev = ldev;
			u32 slot = READ_ONCE(adev->va_free_next) & 31;

			adev->va_free_log[slot].start = mapping->start;
			adev->va_free_log[slot].last = mapping->last;
			adev->va_free_log[slot].ts_ns = ktime_get_ns();
			adev->va_free_log[slot].pasid = vm->pasid;
			adev->va_free_log[slot].pid = current->pid;
			memcpy(adev->va_free_log[slot].comm, current->comm,
			       sizeof(adev->va_free_log[slot].comm));
			WRITE_ONCE(adev->va_free_next, slot + 1);
		}
		list_del(&mapping->list);
		loonggpu_vm_it_remove(mapping, &vm->va);
		mapping->bo_va = NULL;
		/* The clear may not overtake the submissions that were in
		 * flight at unmap time; see mapping->gate_fences. */
		loonggpu_vm_gate_capture(ldev, bo_va->base.bo, mapping);
		trace_loonggpu_vm_bo_unmap(bo_va, mapping);
		list_add(&mapping->list, &vm->freed);
	}
	list_for_each_entry_safe(mapping, next, &bo_va->invalids, list) {
		list_del(&mapping->list);
		loonggpu_vm_it_remove(mapping, &vm->va);
		loonggpu_vm_free_mapping(ldev, vm, mapping,
				       bo_va->last_pt_update);
	}

	dma_fence_put(bo_va->last_pt_update);
	kfree(bo_va);
}

/**
 * loonggpu_vm_bo_invalidate - mark the bo as invalid
 *
 * @ldev: loonggpu_device pointer
 * @bo: loonggpu buffer object
 * @evicted: is the BO evicted
 *
 * Mark @bo as invalid.
 */
void loonggpu_vm_bo_invalidate(struct loonggpu_device *ldev,
			     struct loonggpu_bo *bo, bool evicted)
{
	struct loonggpu_vm_bo_base *bo_base;

	/* shadow bo doesn't have bo base, its validation needs its parent */
	if (bo->parent && bo->parent->shadow == bo)
		bo = bo->parent;

	list_for_each_entry(bo_base, &bo->va, bo_list) {
		struct loonggpu_vm *vm = bo_base->vm;
		lg_dma_resv_t *root_resv = to_dma_resv(vm->root.base.bo);
		lg_dma_resv_t *resv = to_dma_resv(bo);
		bool was_moved = bo_base->moved;

		bo_base->moved = true;
		if (evicted && resv == root_resv) {
			if (bo->tbo.type == ttm_bo_type_kernel)
				list_move(&bo_base->vm_status, &vm->evicted);
			else
				list_move_tail(&bo_base->vm_status,
					       &vm->evicted);
			continue;
		}

		if (was_moved)
			continue;

		if (bo->tbo.type == ttm_bo_type_kernel) {
			list_move(&bo_base->vm_status, &vm->relocated);
		} else {
			spin_lock(&bo_base->vm->moved_lock);
			list_move(&bo_base->vm_status, &vm->moved);
			spin_unlock(&bo_base->vm->moved_lock);
		}
	}
}

/**
 * loonggpu_vm_get_block_size - calculate the shift of PTEs a block contains
 *
 * @vm_size: VM size in GB
 *
 * Returns:
 * The shift of PTEs a block contains
 */
static u32 loonggpu_vm_get_block_size(u64 vm_size)
{
	(void)(vm_size);
	return LOONGGPU_PAGE_PTE_SHIFT;
}

/**
 * loonggpu_vm_adjust_size - adjust vm size, block size
 *
 * @ldev: loonggpu_device pointer
 * @min_vm_size: the minimum vm size in GB if it's set auto
 * @max_level: max page table levels
 * @max_bits: max address space size in bits
 *
 */
void loonggpu_vm_adjust_size(struct loonggpu_device *ldev, u32 min_vm_size,
			  unsigned max_level, unsigned max_bits)
{
	unsigned int vm_size;
	u64 tmp;

#if 0
	unsigned int max_size = 1 << (max_bits - 30);

	struct sysinfo si;
	unsigned int phys_ram_gb;

	/* Optimal VM size depends on the amount of physical
	 * RAM available. Underlying requirements and
	 * assumptions:
	 *
	 *  - Need to map system memory and VRAM from all GPUs
	 *     - VRAM from other GPUs not known here
	 *     - Assume VRAM <= system memory
	 *  - On GFX8 and older, VM space can be segmented for
	 *    different MTYPEs
	 *  - Need to allow room for fragmentation, guard pages etc.
	 *
	 * This adds up to a rough guess of system memory x3.
	 * Round up to power of two to maximize the available
	 * VM size with the given page table size.
	 */
	si_meminfo(&si);
	phys_ram_gb = ((uint64_t)si.totalram * si.mem_unit +
		       (1 << 30) - 1) >> 30;
	vm_size = roundup_pow_of_two(min(max(phys_ram_gb * 3, min_vm_size), max_size));

#else
	vm_size = 1 << (max_bits - LOONGGPU_GB_SHIFT_BITS);

#endif
	ldev->vm_manager.pde_pte_bytes = LOONGGPU_VM_PDE_PTE_BYTES;
	ldev->vm_manager.max_pfn = (u64)vm_size <<
				(LOONGGPU_GB_SHIFT_BITS - LOONGGPU_GPU_PAGE_SHIFT);

	tmp = roundup_pow_of_two(ldev->vm_manager.max_pfn);
	if (loonggpu_vm_block_size != -1)
		tmp >>= loonggpu_vm_block_size - LOONGGPU_PAGE_PTE_SHIFT;

	tmp = DIV_ROUND_UP(fls64(tmp), LOONGGPU_PAGE_PTE_SHIFT);
	ldev->vm_manager.num_level = min(max_level, (unsigned)tmp);
	ldev->vm_manager.root_level = LOONGGPU_VM_DIR0;
	ldev->vm_manager.dir2_width = LOONGGPU_PAGE_PTE_SHIFT;
	ldev->vm_manager.dir2_shift = LOONGGPU_GPU_PAGE_SHIFT;
	ldev->vm_manager.dir1_shift = ldev->vm_manager.dir2_shift + ldev->vm_manager.dir2_width;
	ldev->vm_manager.dir1_width = LOONGGPU_PAGE_PTE_SHIFT;
	ldev->vm_manager.dir0_shift = ldev->vm_manager.dir1_shift + ldev->vm_manager.dir1_width;
	ldev->vm_manager.dir0_width = max_bits - ldev->vm_manager.dir0_shift;

	/* block size depends on vm size and hw setup*/
	if (loonggpu_vm_block_size != -1)
		ldev->vm_manager.block_size =
			min((unsigned)loonggpu_vm_block_size, (unsigned)LOONGGPU_PAGE_PTE_SHIFT);
	else if (ldev->vm_manager.num_level > 1)
		ldev->vm_manager.block_size = LOONGGPU_PAGE_PTE_SHIFT;
	else
		ldev->vm_manager.block_size = loonggpu_vm_get_block_size(vm_size);

	DRM_INFO("vm size is %u GB, %u levels, block size is %u-bit\n",
		 vm_size, ldev->vm_manager.num_level + 1,
		 ldev->vm_manager.block_size);
}

/**
 * loonggpu_vm_init - initialize a vm instance
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 * @vm_context: Indicates if it GFX or Compute context
 * @pasid: Process address space identifier
 *
 * Init @vm fields.
 *
 * Returns:
 * 0 for success, error for failure.
 */
int loonggpu_vm_init(struct loonggpu_device *ldev, struct loonggpu_vm *vm,
		   int vm_context, unsigned int pasid)
{
	struct loonggpu_bo_param bp;
	struct loonggpu_bo *root;
	const unsigned align = min((unsigned)LOONGGPU_VM_PTB_ALIGN_SIZE,
		LOONGGPU_VM_PTE_COUNT(ldev) * loonggpu_get_pde_pte_size(ldev));
	unsigned ring_instance;
	struct loonggpu_ring *ring;
	struct drm_sched_rq *rq;
	struct drm_gpu_scheduler *sched;
	unsigned long size;
	u64 flags;
	int r;

	vm->closing = false;
	vm->pasid_published = false;
	spin_lock_init(&vm->flush_lock);
	memset(vm->ring_flush, 0, sizeof(vm->ring_flush));
	vm->userq_flushed_gen = 0;
	vm->userq_flushed_epoch = 0;
	INIT_KFIFO(vm->faults);
	INIT_DELAYED_WORK(&vm->fault_credit_work, loonggpu_vm_fault_credit_reset);
	vm->fault_credit = LOONGGPU_VM_FAULT_CREDIT;
	vm->va = RB_ROOT_CACHED;
	vm->reserved_vmid = NULL;
	INIT_LIST_HEAD(&vm->evicted);
	INIT_LIST_HEAD(&vm->relocated);
	spin_lock_init(&vm->moved_lock);
	INIT_LIST_HEAD(&vm->moved);
	INIT_LIST_HEAD(&vm->idle);
	INIT_LIST_HEAD(&vm->freed);
	vm->clear_error = 0;

	/* create scheduler entity for page table updates */

	ring_instance = atomic_inc_return(&ldev->vm_manager.vm_pte_next_ring);
	ring_instance %= ldev->vm_manager.vm_pte_num_rings;
	ring = ldev->vm_manager.vm_pte_rings[ring_instance];
	rq = lg_sched_to_sched_rq(&ring->sched, DRM_SCHED_PRIORITY_KERNEL);
	sched = &ring->sched;
	if (ldev->family_type != CHIP_NO_GPU) {
		r = lg_drm_sched_entity_init(&vm->entity, DRM_SCHED_PRIORITY_KERNEL,
					&sched, 1, &rq, 1, NULL);
		if (r)
			return r;
	}

	vm->pte_support_ats = false;
	vm->is_compute_context = false;
	vm->compute_owner = LOONGGPU_CPIPE_OWNER_NONE;

	vm->use_cpu_for_update = ldev->vm_manager.vm_update_mode;

	DRM_DEBUG_DRIVER("VM update mode is %s\n",
			 vm->use_cpu_for_update ? "CPU" : "XDMA");
	WARN_ONCE((vm->use_cpu_for_update & !loonggpu_gmc_vram_full_visible(&ldev->gmc)),
		  "CPU update of VM recommended only for large BAR system\n");
	vm->last_update = NULL;
	vm->last_tlb_flush = NULL;
	spin_lock_init(&vm->tlb_lock);

	flags = LOONGGPU_GEM_CREATE_VRAM_CONTIGUOUS;
	if (vm->use_cpu_for_update)
		flags |= LOONGGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
	else if (vm_context != LOONGGPU_VM_CONTEXT_COMPUTE)
		flags |= LOONGGPU_GEM_CREATE_SHADOW;

	size = loonggpu_vm_bo_size(ldev, ldev->vm_manager.root_level);
	memset(&bp, 0, sizeof(bp));
	bp.size = size;
	bp.byte_align = align;
	bp.domain = LOONGGPU_GEM_DOMAIN_VRAM;
	bp.flags = flags;
	bp.type = ttm_bo_type_kernel;
	bp.resv = NULL;
	r = loonggpu_bo_create(ldev, &bp, &root);
	if (r)
		goto error_free_sched_entity;

	r = loonggpu_bo_reserve(root, true);
	if (r)
		goto error_free_root;

	r = loonggpu_vm_clear_bo(ldev, vm, root,
			       ldev->vm_manager.root_level);
	if (r)
		goto error_unreserve;

	loonggpu_vm_bo_base_init(&vm->root.base, vm, root);
	loonggpu_bo_unreserve(vm->root.base.bo);

	if (pasid) {
		unsigned long flags;

		spin_lock_irqsave(&ldev->vm_manager.pasid_lock, flags);
		vm->pasid = pasid;
		r = idr_alloc(&ldev->vm_manager.pasid_idr, vm, pasid, pasid + 1,
			      GFP_ATOMIC);
		vm->pasid_published = r >= 0;
		spin_unlock_irqrestore(&ldev->vm_manager.pasid_lock, flags);
		if (r < 0)
			goto error_free_root;

	}

	/*
	 * No VMID is reserved here. One reservation per VM drains the LRU on a
	 * normal desktop, where Xorg, the compositor and the clients are all
	 * VMs, and every VM created afterwards falls through an empty pool.
	 * What matters is that a VM keeps its VMID, and the LRU already does
	 * that while the VMID stays free: loonggpu_vmid_grab_used() reuses an
	 * id whose owner is this VM's fence context and whose page directory is
	 * this job's. A client that wants a pinned VMID can ask for one through
	 * LOONGGPU_VM_OP_RESERVE_VMID.
	 */

	return 0;

error_unreserve:
	loonggpu_bo_unreserve(root);

error_free_root:
	/* vm->root.base.bo is only assigned once loonggpu_vm_clear_bo() has
	 * succeeded, so these labels must use the local root. */
	loonggpu_bo_unref(&root->shadow);
	loonggpu_bo_unref(&root);
	vm->root.base.bo = NULL;

error_free_sched_entity:
	if (ldev->family_type != CHIP_NO_GPU)
		drm_sched_entity_destroy(&vm->entity);

	return r;
}

/**
 * loonggpu_vm_make_compute - Turn a GFX VM into a compute VM
 *
 * @adev: loonggpu_device pointer
 * @vm: requested vm
 *
 * This only works on GFX VMs that don't have any BOs added and no
 * page tables allocated yet.
 *
 * Changes the following VM parameters:
 * - use_cpu_for_update
 * - pte_supports_ats
 * - pasid (old PASID is released, because compute manages its own PASIDs)
 *
 * Reinitializes the page directory to reflect the changed ATS
 * setting.
 *
 * Returns:
 * 0 for success, -errno for errors.
 */
int loonggpu_vm_make_compute(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	int r;

	r = loonggpu_bo_reserve(vm->root.base.bo, true);
	if (r)
		return r;

	/* Sanity checks */
	if (!RB_EMPTY_ROOT(&vm->va.rb_root) || vm->root.entries) {
		r = -EINVAL;
		goto error;
	}

	/* Check if PD needs to be reinitialized and do it before
	 * changing any other state, in case it fails.
	 */
	r = loonggpu_vm_clear_bo(adev, vm, vm->root.base.bo,
			adev->vm_manager.root_level);
	if (r)
		goto error;

	/* Update VM state */
	vm->use_cpu_for_update = !!adev->vm_manager.vm_update_mode;
	DRM_DEBUG_DRIVER("VM update mode is %s\n",
			 vm->use_cpu_for_update ? "CPU" : "XDMA");
	WARN_ONCE((vm->use_cpu_for_update & !loonggpu_gmc_vram_full_visible(&adev->gmc)),
		  "CPU update of VM recommended only for large BAR system\n");

	WRITE_ONCE(vm->is_compute_context, true);
	r = loonggpu_lgkcd_gpuvm_set_vm_pasid(adev, vm, 0);
	if (r) {
		WRITE_ONCE(vm->is_compute_context, false);
		goto error;
	}
	/* Publish KCD ownership only after the old DRM PASID is unreachable. */
	WRITE_ONCE(vm->compute_owner, LOONGGPU_CPIPE_OWNER_KCD);

	/* Free the shadow bo for compute VM */
	loonggpu_bo_unref(&vm->root.base.bo->shadow);

error:
	loonggpu_bo_unreserve(vm->root.base.bo);
	return r;
}

/**
 * loonggpu_vm_quarantine_compute - make a failed conversion unsubmitable
 * @adev: loonggpu device pointer
 * @vm: partially converted compute VM
 *
 * Compute conversion discards GFX-only state and cannot be rolled back. Keep
 * the compute marker, but remove the PASID and owner so neither frontend can
 * submit the VM until it is destroyed or conversion is explicitly retried.
 */
void loonggpu_vm_quarantine_compute(struct loonggpu_device *adev,
				    struct loonggpu_vm *vm)
{
	loonggpu_vm_set_pasid(adev, vm, 0);
	WRITE_ONCE(vm->compute_owner, LOONGGPU_CPIPE_OWNER_NONE);
	WRITE_ONCE(vm->is_compute_context, true);
}

/**
 * loonggpu_vm_release_compute - release a compute vm
 * @adev: loonggpu_device pointer
 * @vm: a vm turned into compute vm by calling loonggpu_vm_make_compute
 *
 * This is a correspondant of loonggpu_vm_make_compute. It decouples compute
 * pasid from vm. Compute should stop use of vm after this call.
 */
void loonggpu_vm_release_compute(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	loonggpu_vm_set_pasid(adev, vm, 0);
	WRITE_ONCE(vm->compute_owner, LOONGGPU_CPIPE_OWNER_NONE);
	WRITE_ONCE(vm->is_compute_context, false);
}

/**
 * loonggpu_vm_free_levels - free PD/PT levels
 *
 * @ldev: loonggpu device structure
 * @parent: PD/PT starting level to free
 * @level: level of parent structure
 *
 * Free the page directory or page table level and all sub levels.
 */
static void loonggpu_vm_free_levels(struct loonggpu_device *ldev,
				  struct loonggpu_vm_pt *parent,
				  unsigned level)
{
	unsigned i, num_entries = loonggpu_vm_num_entries(ldev, level);

	if (parent->base.bo) {
		list_del(&parent->base.bo_list);
		list_del(&parent->base.vm_status);
		loonggpu_bo_unref(&parent->base.bo->shadow);
		loonggpu_bo_unref(&parent->base.bo);
	}

	if (parent->entries)
		for (i = 0; i < num_entries; i++)
			loonggpu_vm_free_levels(ldev, &parent->entries[i],
					      level + 1);

	kvfree(parent->entries);
}

/**
 * loonggpu_vm_fini - tear down a vm instance
 *
 * @ldev: loonggpu_device pointer
 * @vm: requested vm
 *
 * Tear down @vm.
 * Unbind the VM and remove all bos from the vm bo list
 */
void loonggpu_vm_close(struct loonggpu_device *ldev, struct loonggpu_vm *vm)
{
	unsigned long flags;

	WRITE_ONCE(vm->closing, true);
	spin_lock_irqsave(&ldev->vm_manager.pasid_lock, flags);
	if (vm->pasid_published) {
		idr_remove(&ldev->vm_manager.pasid_idr, vm->pasid);
		vm->pasid_published = false;
	}
	spin_unlock_irqrestore(&ldev->vm_manager.pasid_lock, flags);
	cancel_delayed_work_sync(&vm->fault_credit_work);
}

void loonggpu_vm_fini(struct loonggpu_device *ldev, struct loonggpu_vm *vm)
{
	struct loonggpu_bo_va_mapping *mapping, *tmp;
	struct loonggpu_bo *root;
	int r;

	loonggpu_lgkcd_gpuvm_destroy_cb(ldev, vm);

	/*
	 * Take the PASID out of the idr before the fault-credit work is
	 * cancelled. The interrupt prescreen looks the VM up by PASID under
	 * pasid_lock, so while it is still published a hard IRQ can find this
	 * VM and re-arm fault_credit_work on a work struct that lives in the
	 * fpriv the caller frees as soon as this returns. Once unpublished
	 * nothing can reach the VM, so the cancel that follows is final.
	 */
	loonggpu_vm_close(ldev, vm);
	vm->pasid = 0;
	for (unsigned i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		dma_fence_put(vm->ring_flush[i].fence);
		vm->ring_flush[i].fence = NULL;
	}

	/*
	 * Drain a pending page-table update before the page tables are freed
	 * and the entity that carries those updates is destroyed.  The relevant
	 * fences here are vm->last_update, set
	 * when an update job is submitted on vm->entity, and
	 * vm->last_tlb_flush. Without the wait, fini() destroys that entity and
	 * frees the levels while the ring may still be walking them.
	 *
	 * The wait is bounded: an unbounded dma_fence_wait() in driver context
	 * is how a caller ends up unkillable in D state with nothing in the
	 * log. If it does not complete, the page tables are deliberately left
	 * alone and the leak is reported - a leak is recoverable, a
	 * use-after-free is not.
	 */
	if (vm->last_update || vm->last_tlb_flush) {
		long w = 1;
		int idx;

		/*
		 * Two fences, because they answer different questions:
		 * last_tlb_flush says an *acknowledged* TLB invalidation has run
		 * after the last page-table write, last_update says the last
		 * page-table job retired.  With vm_tlb_fence on they are usually
		 * the same object (the flush fence replaces the job fence when it
		 * is published, see DOC: vm_tlb_fence); with it off only
		 * last_update exists.  Both fences are waited for here for the same
		 * reason.
		 */
		for (idx = 0; idx < 2 && w > 0; idx++) {
			struct dma_fence *pending = idx ? vm->last_update :
							vm->last_tlb_flush;

			if (!pending)
				continue;
			w = dma_fence_wait_timeout(pending, true,
						   msecs_to_jiffies(10000));
		}

		if (w <= 0) {
			/*
			 * destroy_cb() already ran at the top of this function
			 * and must not be called again; stop before the page
			 * tables are freed.
			 */
			dev_err(ldev->dev,
				"VM %u: page-table update or its TLB invalidation did not retire (%ld); keeping the levels mapped\n",
				vm->pasid, w);
			loonggpu_cpipe_retire_resource(ldev, vm->pasid,
						       LOONGGPU_RETIRE_VM_PT_UPDATE_TIMEOUT);
			/*
			 * Keep the levels (a leak is recoverable, a use-after-free
			 * is not) - but nothing else may outlive the VM.  The
			 * caller frees it as soon as this returns, so:
			 *
			 * - the PASID is already unpublished above, so no interrupt
			 *   can reach this VM;
			 * - the scheduler entity has to go: it is linked into the
			 *   ring's run queue through its own rb_node, and that node
			 *   lives inside the freed VM.  Leaving it linked is worse
			 *   than waiting for it here, because the ring's next scan
			 *   walks freed memory;
			 * - the reserved VMID has to be returned, or every timed-out
			 *   teardown burns one until RESERVE_VMID fails outright
			 *   ("Over limitation") and new clients cannot start.
			 */
			if (ldev->family_type != CHIP_NO_GPU)
				drm_sched_entity_destroy(&vm->entity);
			dma_fence_put(vm->last_update);
			vm->last_update = NULL;
			dma_fence_put(vm->last_tlb_flush);
			vm->last_tlb_flush = NULL;
			loonggpu_vmid_free_reserved(ldev, vm);
			loonggpu_sema_free(ldev, vm);
			return;
		}
		dma_fence_put(vm->last_update);
		vm->last_update = NULL;
		dma_fence_put(vm->last_tlb_flush);
		vm->last_tlb_flush = NULL;
	}

	if (vm->pasid) {
		unsigned long flags;

		spin_lock_irqsave(&ldev->vm_manager.pasid_lock, flags);
		idr_remove(&ldev->vm_manager.pasid_idr, vm->pasid);
		spin_unlock_irqrestore(&ldev->vm_manager.pasid_lock, flags);
	}

	if (ldev->family_type != CHIP_NO_GPU)
		drm_sched_entity_destroy(&vm->entity);

	if (!RB_EMPTY_ROOT(&vm->va.rb_root)) {
		dev_err(ldev->dev, "still active bo inside vm\n");
	}
	rbtree_postorder_for_each_entry_safe(mapping, tmp,
					     &vm->va.rb_root, rb) {
		list_del(&mapping->list);
		loonggpu_vm_it_remove(mapping, &vm->va);
		kfree(mapping);
	}
	list_for_each_entry_safe(mapping, tmp, &vm->freed, list) {
		list_del(&mapping->list);
		loonggpu_vm_free_mapping(ldev, vm, mapping, NULL);
	}

	/*
	 * The wait above says the page-table update job retired, which on this
	 * part is a command-processor event: the walker that reads those tables
	 * is CP work and can still be in flight. Ask the CP for idle before the
	 * levels are freed, because a walk that reads freed memory as a
	 * page-table entry faults at whatever that memory happened to hold.
	 *
	 * Bounded and silent; see loonggpu_wait_cp_idle_at_boundary().
	 */
	if (ldev->family_type != CHIP_NO_GPU)
		loonggpu_wait_cp_idle_at_boundary(ldev, "vm fini");

	root = loonggpu_bo_ref(vm->root.base.bo);
	r = loonggpu_bo_reserve(root, true);
	if (r) {
		dev_err(ldev->dev, "Leaking page tables because BO reservation failed\n");
	} else {
		loonggpu_vm_free_levels(ldev, &vm->root,
				      ldev->vm_manager.root_level);
		loonggpu_bo_unreserve(root);
	}
	loonggpu_bo_unref(&root);
	dma_fence_put(vm->last_update);
	loonggpu_vmid_free_reserved(ldev, vm);

	loonggpu_sema_free(ldev, vm);
}

/**
 * loonggpu_vm_fault_credit_reset - restore a VM's fault budget
 *
 * The budget is a burst guard: once it runs out the interrupt prescreen drops
 * this VM's MMU fault interrupts for a while.  That is only safe because the
 * budget comes back - the graceful retry path is driven by those interrupts,
 * and a fault that is never delivered leaves the faulting job stalled until
 * its ring times out.
 */
static void loonggpu_vm_fault_credit_reset(struct work_struct *work)
{
	struct loonggpu_vm *vm = container_of(to_delayed_work(work),
					      struct loonggpu_vm,
					      fault_credit_work);

	vm->fault_credit = LOONGGPU_VM_FAULT_CREDIT;
}

/**
 * loonggpu_vm_pasid_fault_credit - Check fault credit for given PASID
 *
 * @ldev: loonggpu_device pointer
 * @pasid: PASID do identify the VM
 *
 * This function is expected to be called in interrupt context.
 *
 * Returns:
 * True if there was fault credit, false otherwise
 */
bool loonggpu_vm_pasid_fault_credit(struct loonggpu_device *ldev,
				  unsigned int pasid)
{
	struct loonggpu_vm *vm;

	spin_lock(&ldev->vm_manager.pasid_lock);
	vm = idr_find(&ldev->vm_manager.pasid_idr, pasid);
	if (!vm) {
		/* VM not found, can't track fault credit */
		spin_unlock(&ldev->vm_manager.pasid_lock);
		return true;
	}

	/* No lock needed. only accessed by IRQ handler */
	if (!vm->fault_credit) {
		/* Too many faults in this VM: throttle them, and make sure the
		 * budget comes back.  The warning matters as much as the
		 * scheduling - a silently throttled VM is one whose next engine
		 * hang has no explanation in the log. */
		schedule_delayed_work(&vm->fault_credit_work,
				      LOONGGPU_VM_FAULT_CREDIT_INTERVAL);
		dev_warn_ratelimited(ldev->dev,
				     "MMU fault burst from pasid %u: throttling faults for %u ms\n",
				     pasid,
				     jiffies_to_msecs(LOONGGPU_VM_FAULT_CREDIT_INTERVAL));
		spin_unlock(&ldev->vm_manager.pasid_lock);
		return false;
	}

	vm->fault_credit--;
	spin_unlock(&ldev->vm_manager.pasid_lock);
	return true;
}

/**
 * loonggpu_vm_manager_init - init the VM manager
 *
 * @ldev: loonggpu_device pointer
 *
 * Initialize the VM manager structures
 */
void loonggpu_vm_manager_init(struct loonggpu_device *ldev)
{
	unsigned i;

	loonggpu_vmid_mgr_init(ldev);

	ldev->vm_manager.fence_context =
		dma_fence_context_alloc(LOONGGPU_MAX_RINGS);
	/* One context for the page-table flush fences (DOC: vm_tlb_fence). */
	ldev->tlb_fence_context = dma_fence_context_alloc(1);

	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i)
		ldev->vm_manager.seqno[i] = 0;

	atomic_set(&ldev->vm_manager.vm_pte_next_ring, 0);
	spin_lock_init(&ldev->vm_manager.prt_lock);
	atomic_set(&ldev->vm_manager.num_prt_users, 0);

	if (loonggpu_vm_update_mode == -1) {
		/*
		 * LG200/LG210 page tables live in visible VRAM, but the GPU does
		 * not snoop the CPU's cached writes to those tables, and under
		 * high churn the CPU updater leaves individual PTE cache lines
		 * stale, which shows up as repeatable faults at 16 KiB page
		 * tails.  Use the fence-backed XDMA updater by default on these
		 * parts; the module parameter still permits an explicit
		 * CPU-mode override (vm_update_mode=1).
		 */
		if (ldev->family_type == CHIP_LG200 ||
		    ldev->family_type == CHIP_LG210)
			ldev->vm_manager.vm_update_mode = 0;
		else if (loonggpu_gmc_vram_full_visible(&ldev->gmc))
			ldev->vm_manager.vm_update_mode = 1;
		else
			ldev->vm_manager.vm_update_mode = 0;
	} else
		ldev->vm_manager.vm_update_mode = loonggpu_vm_update_mode;

	idr_init(&ldev->vm_manager.pasid_idr);
	spin_lock_init(&ldev->vm_manager.pasid_lock);
}

/**
 * loonggpu_vm_manager_fini - cleanup VM manager
 *
 * @ldev: loonggpu_device pointer
 *
 * Cleanup the VM manager and free resources.
 */
void loonggpu_vm_manager_fini(struct loonggpu_device *ldev)
{
	WARN_ON(!idr_is_empty(&ldev->vm_manager.pasid_idr));
	idr_destroy(&ldev->vm_manager.pasid_idr);

	loonggpu_vmid_mgr_fini(ldev);
}

/**
 * loonggpu_vm_ioctl - Manages VMID reservation.
 *
 * @dev: drm device pointer
 * @data: drm_loonggpu_vm
 * @filp: drm file pointer
 *
 * Returns:
 * 0 for success, -errno for errors.
 */
int loonggpu_vm_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	union drm_loonggpu_vm *args = data;
	struct loonggpu_device *ldev = dev->dev_private;
	struct loonggpu_fpriv *fpriv = filp->driver_priv;
	int r;

	switch (args->in.op) {
	case LOONGGPU_VM_OP_RESERVE_VMID:
		/* Pin a VMID for this file's VM. */
		r = loonggpu_vmid_alloc_reserved(ldev, &fpriv->vm);
		if (r)
			return r;
		break;
	case LOONGGPU_VM_OP_UNRESERVE_VMID:
		/*
		 * A live user queue holds this reservation: it is what keeps
		 * the firmware executing the queue in a VMID whose page
		 * directory this VM has bound, and releasing it here would let
		 * another VM take the VMID while the queue is still published.
		 * userq_lock makes the check and the release atomic against
		 * CREATE/FREE, matching their lock order (userq_lock ->
		 * id_mgr.lock).
		 */
		mutex_lock(&fpriv->userq_lock);
		if (fpriv->userq_count || fpriv->userq_creating) {
			mutex_unlock(&fpriv->userq_lock);
			return -EBUSY;
		}
		loonggpu_vmid_free_reserved(ldev, &fpriv->vm);
		mutex_unlock(&fpriv->userq_lock);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

/**
 * loonggpu_vm_get_task_info - Extracts task info for a PASID.
 *
 * @ldev: loonggpu_device pointer
 * @pasid: PASID identifier for VM
 * @task_info: task_info to fill.
 */
void loonggpu_vm_get_task_info(struct loonggpu_device *ldev, unsigned int pasid,
			 struct loonggpu_task_info *task_info)
{
	struct loonggpu_vm *vm;
	unsigned long flags;

	/*
	 * Always define *task_info. Not every PASID in an interrupt vector has
	 * a VM (a fault can arrive for a PASID that is already gone, or with
	 * pasid 0) and mmu_process_interrupt() prints the structure
	 * unconditionally, so leaving it untouched would print stack residue.
	 */
	memset(task_info, 0, sizeof(*task_info));

	spin_lock_irqsave(&ldev->vm_manager.pasid_lock, flags);

	vm = idr_find(&ldev->vm_manager.pasid_idr, pasid);
	if (vm)
		*task_info = vm->task_info;

	spin_unlock_irqrestore(&ldev->vm_manager.pasid_lock, flags);
}

/**
 * loonggpu_vm_set_task_info - Sets VMs task info.
 *
 * @vm: vm for which to set the info
 */
void loonggpu_vm_set_task_info(struct loonggpu_vm *vm)
{
	if (!vm->task_info.pid) {
		vm->task_info.pid = current->pid;
		get_task_comm(vm->task_info.task_name, current);

		if (current->group_leader->mm == current->mm) {
			vm->task_info.tgid = current->group_leader->pid;
			get_task_comm(vm->task_info.process_name, current->group_leader);
		}
	}
}

/**
 * loonggpu_vm_handle_fault - graceful handling of VM faults.
 * @adev: loonggpu device pointer
 * @pasid: PASID of the VM
 * @vmid: VMID, only used for LG2XX.
 * @node_id: node id received in the IH cookie. Only applicable for LG2XX.
 * @addr: address of the fault
 * @fault_domain: fault domain from the interrupt vector, which selects the
 *                retry flush
 *
 * Try to gracefully handle a VM fault. Returns true when the fault was handled
 * and must not be reported any more, false otherwise.
 */
int loonggpu_vm_handle_fault(struct loonggpu_device *adev, u32 pasid,
			    u32 vmid, u32 node_id, uint64_t addr,
			    u32 fault_domain)
{
	bool is_compute_context = false;
	struct loonggpu_bo *root;
	struct loonggpu_vm *vm;
	spin_lock(&adev->vm_manager.pasid_lock);
	vm = idr_find(&adev->vm_manager.pasid_idr, pasid);
	if (vm) {
		root = loonggpu_bo_ref(vm->root.base.bo);
		is_compute_context = vm->is_compute_context;
	} else {
		root = NULL;
	}
	spin_unlock(&adev->vm_manager.pasid_lock);

	if (!root)
		return false;

	/* Keep the address as reported: the SVM lookup wants the page number
	 * below, but printing that multiplied out loses every sub-page address,
	 * so a fault at 0x800 would read as 0x0. */
	const uint64_t fault_addr = addr;

	addr /= LOONGGPU_GPU_PAGE_SIZE;
	if (is_compute_context && !svm_range_restore_pages(adev, pasid, vmid,
	    node_id, addr, true)) {
		loonggpu_bo_unref(&root);
		loonggpu_gmc_flush_gpu_retry(adev, vmid, fault_domain);
		if (loonggpu_vmid_trace)
			dev_info(adev->dev,
				 "graceful fault: pasid %u vmid %u addr 0x%llx restored and retried (fault_domain %u)\n",
				 pasid, vmid,
				 (unsigned long long)fault_addr,
				 fault_domain);
		return true;
	}

	/*
	 * Say so when the graceful path cannot help: otherwise the only trace
	 * of a fault is the DRM handler's line, and whether the retry ran is
	 * what loonggpu.noretry tells apart.
	 */
	if (loonggpu_vmid_trace)
		dev_info(adev->dev,
			 "graceful fault: pasid %u vmid %u addr 0x%llx NOT handled (is_compute_context=%d)\n",
			 pasid, vmid,
			 (unsigned long long)fault_addr,
			 is_compute_context);

	loonggpu_bo_unref(&root);
	return false;
}

/**
 * loonggpu_vm_fault_is_compute - classify an unresolvable fault as compute/KCD
 * @adev: loonggpu_device pointer
 * @pasid: PASID from the fault vector (already recovered from the VMID when the
 *         vector carried none)
 * @vmid: VMID from the fault vector
 *
 * Only the compute side (KCD/SVM) has a graceful page-restore path; a
 * DRM/graphics VM never has one, so the two must be told apart before deciding
 * how fatal an unresolvable fault is.  The VM found by PASID is authoritative
 * while it still exists - a DRM compute VM has is_compute_context set - and the
 * VMID partition is the fallback for a fault whose VM is already gone.
 */
bool loonggpu_vm_fault_is_compute(struct loonggpu_device *adev, u32 pasid,
				  u32 vmid)
{
	struct loonggpu_vm *vm;
	bool compute;

	spin_lock(&adev->vm_manager.pasid_lock);
	vm = idr_find(&adev->vm_manager.pasid_idr, pasid);
	/*
	 * Both flags answer "is this a compute fault", for different reasons.
	 * is_compute_context marks a VM as KCD/SVM-capable and routes its
	 * faults into the HMM restore path; compute_owner says which CPIPE
	 * frontend owns its queues, and a DRM compute VM has the owner without
	 * the capability. KCD sets both, a quarantined compute VM keeps the
	 * capability with the owner cleared, so either flag naming KCD is the
	 * answer.
	 */
	compute = vm && (READ_ONCE(vm->is_compute_context) ||
			 READ_ONCE(vm->compute_owner) ==
				 LOONGGPU_CPIPE_OWNER_KCD);
	spin_unlock(&adev->vm_manager.pasid_lock);

	/*
	 * The VMID partition is the fallback for a fault whose VM is already
	 * gone, and it has to stay that. Falling back whenever the VM was not
	 * classified as compute labelled every graphics client whose VMID
	 * landed in the KCD half as compute: mmu_process_interrupt() then
	 * returned before printing the vector, ring and in-flight block, and
	 * the fault took a path where a DRM VM has no graceful handler.
	 */
	if (!vm || (loonggpu_fault_class_legacy && !compute))
		compute = loonggpu_lgkcd_is_kcd_vmid(adev, vmid);

	return compute;
}
