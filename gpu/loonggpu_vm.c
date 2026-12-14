// SPDX-License-Identifier: MIT
/*
 * LoongGPU VM create/destroy.
 *
 * A VM is a drm_gpuvm over the LG200 VA space.  The gpuvm holds a reference on
 * a dummy reservation object (the shared dma_resv of the VM) and on the device;
 * our .vm_free callback releases the tables, pins and container.
 */
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/jiffies.h>

#include <drm/ttm/ttm_tt.h>
#include <linux/idr.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gpuvm.h>
#include <drm/drm_ioctl.h>

#include <drm/loonggpu_drm.h>

#include "loonggpu_cpipe.h"
#include "loonggpu_drv.h"
#include "loonggpu_fence.h"
#include "loonggpu_gart.h"
#include "loonggpu_ids.h"
#include "loonggpu_mmu.h"
#include "loonggpu_ttm.h"
#include "loonggpu_vm.h"
#include "loonggpu_reset.h"
#include "loonggpu_vm_update.h"

#ifdef __KERNEL__
#define LOONGGPU_VM_PGD_READY(vm) READ_ONCE((vm)->pgd_ready)
#define LOONGGPU_VM_PGD_READY_SET(vm, value) WRITE_ONCE((vm)->pgd_ready, (value))
#else
/* Host fixtures intentionally model the pre-PGD-readiness ABI. */
#define LOONGGPU_VM_PGD_READY(vm) false
#define LOONGGPU_VM_PGD_READY_SET(vm, value) do { } while (0)
#endif

#define LOONGGPU_VM_CREATE_KNOWN_FLAGS	DRM_LOONGGPU_VM_CREATE_LOW_VA

/*
 * Per-VMID page tables, opt-in for bring-up.
 *
 * The page-table machinery (root/leaf BOs, PTE encoding including the VRAM
 * window bit, per-VMID UPG programming in run_job and the TLB flush on
 * loonggpu_vm_flush) was written for this mode, but VM_CREATE always selected
 * the flat VMID0 GART window, so the client-page-table path had never run.
 * With per_vmid (the default) a VM gets VA == GPU address and can bind VRAM
 * the identity window cannot express.  It stays a module parameter until the
 * GPU has walked a client page table on hardware: the window contract changes
 * (va_gpu_base 0, va_size = VA range) and nothing above the kernel has
 * exercised it yet.
 */
/*
 * Default: per-VMID client page tables (VA == GPU address, VRAM bindable).
 * The identity GART window remains available as the bring-up fallback
 * (per_vmid=0) for hardware bring-up if the page-table address encoding
 * (E-PD) turns out to need a different form.
 */
static bool loonggpu_per_vmid = true;
module_param_named(per_vmid, loonggpu_per_vmid, bool, 0444);
MODULE_PARM_DESC(per_vmid,
		 "give VMs their own page tables (VA == GPU address; default on)");

/* Only the flat client mode shares VMID0 PTEs with TTM allocations. */
u64 loonggpu_vm_gtt_end(void)
{
	return loonggpu_per_vmid ? LOONGGPU_GART_WINDOW : LOONGGPU_VM_GART_BASE;
}

/* Diagnostic only: force a new GPUVM maintenance completion for each use. */
static bool loonggpu_vm_flush_every_job;
module_param_named(vm_flush_every_job, loonggpu_vm_flush_every_job, bool, 0644);
MODULE_PARM_DESC(vm_flush_every_job, "force GPUVM maintenance before every use");

/* Experimental B' carrier.  Keep the command-port path opt-in until the
 * first-install, reset recovery and hardware admission cases are complete.
 * The default preserves the validated ring maintenance path. */
static bool loonggpu_vm_cmdport_enable;
module_param_named(vm_cmdport, loonggpu_vm_cmdport_enable, bool, 0644);
MODULE_PARM_DESC(vm_cmdport,
		 "use the experimental per-VM command-port maintenance worker");

bool loonggpu_vm_cmdport_enabled(struct loonggpu_vm *vm)
{
	return READ_ONCE(loonggpu_vm_cmdport_enable) && !vm->gart_identity;
}

static int loonggpu_vm_update_dependency(struct loonggpu_vm *vm,
					struct dma_fence *dependency,
					struct dma_fence **out_fence);
static int loonggpu_vm_flush_step(struct loonggpu_vm *vm,
				  struct loonggpu_vm_op **cmd_op,
				  struct loonggpu_fence **prepared,
				  struct dma_fence *dependency,
				  struct dma_fence **out_fence, bool retirement,
				  u64 ticket_limit);

static void loonggpu_vm_pt_free_all(struct loonggpu_vm *vm);
static struct loonggpu_vm *loonggpu_vm_next_owner(struct loonggpu_device *adev,
						  unsigned long *index,
						  unsigned int *live);
static int loonggpu_vm_register_vmid(struct loonggpu_device *adev,
				      struct loonggpu_vm *vm);
static void loonggpu_vm_unregister_vmid(struct loonggpu_device *adev,
					struct loonggpu_vm *vm);
static int loonggpu_vm_lock_retirement(struct loonggpu_vm *vm,
				       struct loonggpu_fence **prepared);

/* Page tables keep their CPU mapping until GPUVM has retired the BO. */
static int loonggpu_vm_pt_bo_alloc(struct loonggpu_vm *vm,
				   struct loonggpu_bo **out)
{
	struct loonggpu_bo *bo;

	bo = loonggpu_bo_create_pt(vm->adev);
	if (IS_ERR(bo))
		return PTR_ERR(bo);

	if (bo->is_iomem)
		memset_io(bo->kptr, 0, LOONGGPU_PAGE_SIZE);
	else
		memset(bo->kptr, 0, LOONGGPU_PAGE_SIZE);
	/* Zero entries must reach memory before a parent PDE exposes this BO. */
	loonggpu_bo_flush_writes(bo, LOONGGPU_PTE_COUNT - 1);
	*out = bo;
	return 0;
}

static void loonggpu_vm_pt_bo_free(struct loonggpu_bo *bo)
{
	loonggpu_bo_kunmap(bo);
	loonggpu_bo_unpin(bo);
	loonggpu_bo_free(bo);
}

/* The node owns its BO. Only detach an unreachable, unreferenced table;
 * TTM unpin takes a reservation that a fence waiter may already hold. */
static void loonggpu_vm_pt_release_work(struct work_struct *work)
{
	struct loonggpu_vm_pt_bo *node =
		container_of(work, struct loonggpu_vm_pt_bo, release_work);

	loonggpu_vm_pt_bo_free(node->bo);
	kfree(node);
}

static void loonggpu_vm_pt_release(struct loonggpu_vm *vm,
				  struct loonggpu_vm_pt_bo *node)
{
	INIT_WORK(&node->release_work, loonggpu_vm_pt_release_work);
	queue_work(vm->adev->vm_bind_release_wq, &node->release_work);
}

static int loonggpu_vm_root_create(struct loonggpu_vm *vm)
{
	struct loonggpu_bo *bo;
	int ret;

	ret = loonggpu_vm_pt_bo_alloc(vm, &bo);
	if (ret)
		return ret;

	vm->root_bo = bo;
	/* The value PGD[vmid] takes: an MC-aperture address, the same form the
	 * sealed VMID bind programs (loonggpu-drm_userq.c, lg_vmid_bind_job). */
	vm->pd_addr = loonggpu_bo_gpu_offset(bo);
	LOONGGPU_VM_PGD_READY_SET(vm, false);
	if (loonggpu_bringup_debug)
		dev_info(vm->adev->drm.dev,
			 "pt: vm %u root pd 0x%llx (mt %u start 0x%llx vram_start 0x%llx)\n",
			 vm->id, (unsigned long long)vm->pd_addr,
			 bo->tbo.resource ? bo->tbo.resource->mem_type : 99,
			 bo->tbo.resource ?
				(unsigned long long)bo->tbo.resource->start : 0ull,
			 (unsigned long long)vm->adev->vram_start);

	return 0;
}

/*
 * Residency model switch.  Off (default) keeps the historical behaviour: a
 * committed mapping pins its BO until the mapping is torn down.  On, a
 * committed mapping stops pinning: TTM may move or evict the BO, this file
 * rebinds the leaf PTEs before the next submission
 * (loonggpu_vm_sync_mappings), and an evicted BO is validated through
 * drm_gpuvm_validate() -> loonggpu_vm_bo_validate() first.
 */
static bool loonggpu_residency_evict;
module_param_named(residency_evict, loonggpu_residency_evict, bool, 0644);
MODULE_PARM_DESC(residency_evict,
		 "committed mappings stop pinning their BO (experimental residency model)");

/* Consume a prepared pin record under the BO reservation. */
static void loonggpu_vm_pin_attach(struct loonggpu_vm *vm,
				   struct loonggpu_bo *bo,
				   struct loonggpu_vm_pin *pin)
{
	dma_resv_assert_held(bo->tbo.base.resv);
	ttm_bo_pin(&bo->tbo);
	pin->bo = bo;
	pin->obj = &bo->tbo.base;
	drm_gem_object_get(pin->obj);

	/* Submission and CPU completion walk the same VM-owned pin list. */
	mutex_lock(&vm->pins_lock);
	list_add_tail(&pin->node, &vm->pins);
	mutex_unlock(&vm->pins_lock);
}

/* A prepared MAP owns the exact record until it transfers it to a GPUVA.
 * All callers hold the BO reservation; no lookup by BO may consume another
 * mapping's record when aliases, split survivors or journals coexist.
 */
static int loonggpu_vm_pin_add(struct loonggpu_vm *vm, struct loonggpu_bo *bo,
			       struct loonggpu_vm_pin **out)
{
	struct loonggpu_vm_pin *pin;

	dma_resv_assert_held(bo->tbo.base.resv);
	pin = kzalloc(sizeof(*pin), GFP_KERNEL);
	if (!pin)
		return -ENOMEM;
	loonggpu_vm_pin_attach(vm, bo, pin);
	*out = pin;
	return 0;
}

/* Consume only this owner's handle. The VM list also retains records for
 * detached journal mappings and preparations, independently of the live tree.
 */
static void loonggpu_vm_pin_remove(struct loonggpu_vm *vm,
				  struct loonggpu_vm_pin **owner)
{
	struct loonggpu_vm_pin *pin = *owner;

	/*
	 * A NULL slot is a legal state in the residency model: commit released the
	 * pin when the mapping stopped pinning its BO, while teardown still passes
	 * the same slot.  Double-release is impossible because the slot is the only
	 * owner and it is cleared below.
	 */
	if (!pin)
		return;
	dma_resv_assert_held(pin->obj->resv);
	mutex_lock(&vm->pins_lock);
	list_del(&pin->node);
	ttm_bo_unpin(&pin->bo->tbo);
	mutex_unlock(&vm->pins_lock);
	*owner = NULL;
	drm_gem_object_put(pin->obj);
	kfree(pin);
}

/* The pin owns its GEM reference until physical unpin. After DMA retirement
 * only the pin list changes under the VM writer; a reservation waiter can
 * finish its fence before either cleanup path acquires the reservation. */
static void loonggpu_vm_detach_pin(struct loonggpu_vm *vm,
				   struct loonggpu_vm_pin **owner,
				   struct list_head *released)
{
	struct loonggpu_vm_pin *pin = *owner;

	if (!pin)
		return;
	mutex_lock(&vm->pins_lock);
	list_move_tail(&pin->node, released);
	mutex_unlock(&vm->pins_lock);
	*owner = NULL;
}

void loonggpu_vm_release_pins(struct list_head *released)
{
	struct loonggpu_vm_pin *pin, *next;

	list_for_each_entry_safe(pin, next, released, node) {
		list_del(&pin->node);
		dma_resv_lock(pin->obj->resv, NULL);
		ttm_bo_unpin(&pin->bo->tbo);
		dma_resv_unlock(pin->obj->resv);
		drm_gem_object_put(pin->obj);
		kfree(pin);
	}
}

static int loonggpu_vm_get_leaf(struct loonggpu_vm *vm, u64 va,
				struct loonggpu_bo **leaf);
static u64 loonggpu_bo_pte_base(struct loonggpu_bo *bo);
static int loonggpu_vm_sg_page_dma(struct sg_table *sgt, u64 index,
				   dma_addr_t *dma);

/* Resolve a client VA the way the tree records it: drm_gpuva_find() does not
 * return these mappings on this kernel, iteration is the reliable lookup. */
static struct drm_gpuva *loonggpu_vm_va_find(struct loonggpu_vm *vm, u64 va)
{
	struct drm_gpuva *v;

	lockdep_assert_held(&vm->lock);
	drm_gpuvm_for_each_va(v, &vm->gpuvm) {
		if (v->va.addr <= va && va - v->va.addr < v->va.range)
			return v;
	}

	return NULL;
}

/* TDR already owns an immutable IB snapshot. Compare it with the installed
 * page tables without mapping client storage or blocking reset on a writer. */
void loonggpu_vm_dump_translation(struct loonggpu_vm *vm,
				  const struct loonggpu_vm_ib_snapshot *snapshot)
{
	/* Keep the four-page common case complete and longer dumps bounded. */
	u32 samples = min(snapshot->page_count, 4U);
	u32 mismatches = 0;

	if (!down_read_trylock(&vm->lock))
		goto busy;
	if (!mutex_trylock(&vm->pt_lock)) {
		up_read(&vm->lock);
		goto busy;
	}
	for (u32 i = 0; i < samples; i++) {
		u32 page = i == samples - 1 ? snapshot->page_count - 1 : i;
		u64 addr = snapshot->addr + (u64)page * LOONGGPU_PAGE_SIZE;
		u64 actual = loonggpu_vm_read_pte(vm, addr);
		u64 expected = snapshot->pages[page].pte_at_capture;

		if (actual == expected)
			continue;
		mismatches++;
		if (mismatches == 1)
			dev_info(vm->adev->drm.dev,
				 "vm %u: IB VA 0x%llx installed PTE 0x%llx captured 0x%llx\n",
				 vm->id, addr, actual, expected);
	}
	mutex_unlock(&vm->pt_lock);
	up_read(&vm->lock);
	dev_info(vm->adev->drm.dev, "vm %u: IB VA 0x%llx sampled %u/%u pages, %u PTE mismatches\n",
		 vm->id, snapshot->addr, samples, snapshot->page_count, mismatches);
	return;

busy:
	dev_info(vm->adev->drm.dev, "vm %u: translation dump skipped, VM busy\n",
		 vm->id);
}

/* Resolve a captured BO identity against its current backing. The caller must
 * freeze residency (currently VM pins, later BO reservations plus rebind).
 * This does not establish residency or own an installation generation.
 */
static u64 loonggpu_vm_bo_pte(struct loonggpu_bo *bo, u64 off, u64 flags)
{
	struct ttm_resource *res = bo->tbo.resource;
	u64 addr;

	if (off >= bo->size)
		return 0;

	/* TT/imported PTEs name DMA pages, not the BO's GART virtual address. */
	if (res && res->mem_type != TTM_PL_VRAM) {
		u64 index = off >> PAGE_SHIFT;
		dma_addr_t dma = 0;
		bool ok = false;

		if (bo->tbo.ttm && bo->tbo.ttm->dma_address &&
		    index < bo->tbo.ttm->num_pages) {
			dma = bo->tbo.ttm->dma_address[index];
			ok = dma != 0;
		} else if (bo->tbo.ttm && bo->tbo.ttm->pages &&
			   index < bo->tbo.ttm->num_pages) {
			dma = page_to_phys(bo->tbo.ttm->pages[index]);
			ok = dma != 0;
		} else if (bo->tbo.ttm &&
			   !loonggpu_vm_sg_page_dma(bo->tbo.ttm->sg, index, &dma)) {
			ok = dma != 0;
		}
		if (!ok)
			return 0;
		addr = dma;
	} else {
		addr = loonggpu_bo_pte_base(bo) + off;
	}

	return loonggpu_pte_encode(addr, flags | LOONGGPU_PTE_VALID);
}

/* Current logical mapping expectation, for diagnostics and mapping checks. */
u64 loonggpu_vm_expected_pte(struct loonggpu_vm *vm, u64 va)
{
	struct drm_gpuva *gpuva = loonggpu_vm_va_find(vm, va);
	struct loonggpu_vm_gpuva *mapping;
	u64 off;

	if (!gpuva || !gpuva->gem.obj)
		return 0;
	off = gpuva->gem.offset + (va - gpuva->va.addr);
	if (off < gpuva->gem.offset)
		return 0;
	mapping = container_of(gpuva, struct loonggpu_vm_gpuva, base);
	return loonggpu_vm_bo_pte(loonggpu_bo_from_obj(gpuva->gem.obj),
				 off, mapping->pte_flags);
}

static void loonggpu_vm_free(struct drm_gpuvm *gpuvm)
{
	struct loonggpu_vm *vm = container_of(gpuvm, struct loonggpu_vm, gpuvm);
	/*
	 * The VM is going away with mappings still in place: release every pin
	 * it still owns.  The list is the VM's own bookkeeping, so this does
	 * not depend on whether drm_gpuvm has already destroyed its VAs.
	 */
	{
		struct loonggpu_vm_pin *pin, *tmp;

		list_for_each_entry_safe(pin, tmp, &vm->pins, node) {
			list_del(&pin->node);
			/*
			 * Teardown holds no reservation: take it so the pin is
			 * dropped under the lock TTM requires.  A contended
			 * buffer keeps its pin rather than violating the
			 * contract.
			 */
			if (ttm_bo_reserve(&pin->bo->tbo, true, false, NULL)) {
				WARN_ON_ONCE(1);
			} else {
				ttm_bo_unpin(&pin->bo->tbo);
				ttm_bo_unreserve(&pin->bo->tbo);
			}
			drm_gem_object_put(pin->obj);
			kfree(pin);
		}
	}

	if (vm->mq_cpu) {
		dma_free_coherent(vm->adev->drm.dev, LOONGGPU_MQ_SIZE, vm->mq_cpu, vm->mq_dma);
		ida_free(&vm->adev->compute_pasids, vm->pasid);
	}
	loonggpu_vm_pt_free_all(vm);
	dma_fence_put(vm->mapping_fence);
	dma_fence_put(vm->range_fence);
	{
		struct loonggpu_vm_range_fence *entry, *tmp;

		list_for_each_entry_safe(entry, tmp, &vm->range_fences, node) {
			list_del(&entry->node);
			dma_fence_put(entry->fence);
			kfree(entry);
		}
	}
	dma_fence_put(vm->update_fence);
	for (unsigned int i = 0; i < LOONGGPU_RING_COUNT; i++)
		dma_fence_put(vm->last_use[i]);
	loonggpu_vm_pt_bo_free(vm->root_bo);
	loonggpu_vm_bind_fini(vm);
#ifdef __KERNEL__
	if (vm->update_wq)
		destroy_workqueue(vm->update_wq);
#endif
	if (vm->gart_slice >= 0)
		clear_bit(vm->gart_slice, &vm->adev->vm_gart_used);
	kfree(vm);
}


/*
 * Read the leaf entry the engine will walk for @va, or 0 when there is no
 * entry (a missing leaf table is reported the same way). The caller keeps the
 * page table alive under the VM lock. The EXEC admission check compares the
 * table against what the bind path says should be there.
 */
/*
 * The buffer behind @va and the byte offset inside it, or NULL.  Debug paths
 * only: no reference is taken, the caller must already hold whatever keeps the
 * mapping alive.
 */
struct loonggpu_bo *loonggpu_vm_va_bo(struct loonggpu_vm *vm, u64 va,
				      u64 *bo_offset)
{
	struct drm_gpuva *gpuva = loonggpu_vm_va_find(vm, va);

	if (!gpuva || !gpuva->gem.obj)
		return NULL;

	if (bo_offset)
		*bo_offset = gpuva->gem.offset + (va - gpuva->va.addr);

	return loonggpu_bo_from_obj(gpuva->gem.obj);
}

/*
 * A/B knob for the leaf reclaim.  The reclaim frees a page table after an
 * invalidate has been executed, which is correct only if the invalidate really
 * retired on the pipe the engine walks with; a boot that paints its first
 * submission and then never again makes this the first suspect, so it can be
 * taken out without reverting the tree.
 */
static bool loonggpu_vm_pt_reclaim_enable = true;
module_param_named(vm_pt_reclaim, loonggpu_vm_pt_reclaim_enable, bool, 0644);
MODULE_PARM_DESC(vm_pt_reclaim,
		 "release leaf page tables an unmap has emptied (1 = on, 0 = leak them for an A/B)");

/*
 * Does [va, va + range) overlap a mapping that is already in the tree?  drm_gpuvm
 * does not check this for the caller: a MAP over an existing mapping has to be an
 * explicit REPLACE, otherwise the client silently loses the old translation.
 * REPLACE works because it unmaps before it maps.
 */
bool loonggpu_vm_range_conflict(struct loonggpu_vm *vm, u64 va, u64 range)
{
	struct drm_gpuva *v;
	u64 end = va + range;

	if (end < va)
		return true;

	drm_gpuvm_for_each_va(v, &vm->gpuvm) {
		if (v->va.addr + v->va.range <= va)
			continue;
		if (v->va.addr >= end)
			break;
		return true;
	}

	return false;
}

u64 loonggpu_vm_read_pte(struct loonggpu_vm *vm, u64 va)
{
	struct loonggpu_bo *leaf = NULL;
	unsigned int idx = (va >> LOONGGPU_PAGE_SHIFT) &
			   (LOONGGPU_PTE_COUNT - 1);

	if (vm->gart_identity) {
		if (va >= LOONGGPU_VM_GART_SLICE)
			return 0;
		return loonggpu_gart_read_pte(vm->adev, vm->gart_base + va);
	}

	if (loonggpu_vm_get_leaf(vm, va, &leaf) || !leaf)
		return 0;

	return loonggpu_bo_read64(leaf, idx);
}

/* ---------------------------------------------------------------- */
/* Page tables                                                       */
/* ---------------------------------------------------------------- */

static const unsigned int loonggpu_level_shift[LOONGGPU_LEVELS] = {
	LOONGGPU_DIR0_SHIFT,
	LOONGGPU_DIR1_SHIFT,
	LOONGGPU_DIR2_SHIFT,
};

static unsigned int loonggpu_level_mask(unsigned int level)
{
	return level ? (LOONGGPU_PTE_COUNT - 1) :
		       ((1u << LOONGGPU_DIR0_BITS) - 1);
}

static struct loonggpu_bo *loonggpu_vm_pt_by_addr(struct loonggpu_vm *vm,
						  u64 addr)
{
	struct loonggpu_vm_pt_bo *node;

	list_for_each_entry(node, &vm->pt_list, list) {
		if (loonggpu_bo_gpu_offset(node->bo) == addr)
			return node->bo;
	}

	return NULL;
}

/* One reference per distinct table in a plan, in parent-before-child order. */
static int loonggpu_vm_pt_plan_hold(struct loonggpu_vm_pt_plan *plan,
				    struct loonggpu_vm_pt_bo *node)
{
	struct loonggpu_vm_pt_ref *ref;

	list_for_each_entry(ref, &plan->tables, list)
		if (ref->table == node)
			return 0;
	if (node->plan_users == U32_MAX)
		return -EOVERFLOW;
	ref = kzalloc(sizeof(*ref), GFP_KERNEL);
	if (!ref)
		return -ENOMEM;
	ref->table = node;
	node->plan_users++;
	list_add_tail(&ref->list, &plan->tables);
	return 0;
}

static int loonggpu_vm_pt_create(struct loonggpu_vm *vm,
				struct loonggpu_vm_pt_plan *plan,
				struct loonggpu_bo *parent, unsigned int index,
				unsigned int level, struct loonggpu_vm_pt_bo **out)
{
	struct loonggpu_vm_pt_bo *node;
	int ret;

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	ret = loonggpu_vm_pt_bo_alloc(vm, &node->bo);
	if (ret) {
		kfree(node);
		return ret;
	}

	node->level = level;
	node->parent = parent;
	node->parent_index = index;
	node->parent_entry = loonggpu_pte_encode(loonggpu_bo_gpu_offset(node->bo),
						LOONGGPU_PTE_VALID);
	ret = loonggpu_vm_pt_plan_hold(plan, node);
	if (ret) {
		loonggpu_vm_pt_release(vm, node);
		return ret;
	}
	list_add_tail(&node->list, &vm->pt_reserved);
	*out = node;
	return 0;
}

/* Find the node that owns a page-table BO (its GPU offset is its identity). */
static struct loonggpu_vm_pt_bo *
loonggpu_vm_pt_node_by_addr(struct loonggpu_vm *vm, u64 addr)
{
	struct loonggpu_vm_pt_bo *node;

	list_for_each_entry(node, &vm->pt_list, list) {
		if (loonggpu_bo_gpu_offset(node->bo) == addr)
			return node;
	}

	return NULL;
}

static void loonggpu_vm_pt_free_all(struct loonggpu_vm *vm)
{
	struct loonggpu_vm_pt_bo *node, *tmp;

	/* Every plan owner holds a VM reference until its references are released. */
	WARN_ON_ONCE(!list_empty(&vm->pt_reserved));
	list_for_each_entry_safe(node, tmp, &vm->pt_list, list) {
		WARN_ON_ONCE(node->plan_users);
		list_del(&node->list);
		loonggpu_vm_pt_bo_free(node->bo);
		kfree(node);
	}

	list_for_each_entry_safe(node, tmp, &vm->pt_free_pending, list) {
		list_del(&node->list);
		loonggpu_vm_pt_bo_free(node->bo);
		kfree(node);
	}
}

/* The GPUVA tree is the single authority for live mapping intervals. */
static bool loonggpu_vm_range_any_mapped(struct loonggpu_vm *vm, u64 addr,
					 u64 range)
{
	struct drm_gpuva *va;
	u64 end = addr + range;

	lockdep_assert_held(&vm->lock);
	if (!range || end < addr)
		return false;

	drm_gpuvm_for_each_va_range(va, &vm->gpuvm, addr, end) {
		if (va->gem.obj)
			return true;
	}
	return false;
}

/*
 * Release the leaf tables an unmap has emptied.
 *
 * A client VM gets one pinned VRAM BO per leaf table, and
 * without this every map/unmap cycle that crosses a window leaks one: the
 * reference trees only free the whole tree at VM destruction, which is fine for
 * a context that never rebinds and a leak for this one.  The window is released
 * only when both the logical GPUVA tree and the installed leaf are empty.
 * The tree can describe a newer pending UNMAP while older installed PTEs are
 * still needed by an EXEC between binds. Plan references separately protect
 * future MAPs whose PTEs have not been installed. The parent entry is cleared so
 * the table is unreachable even if a stale translation exists.
 *
 * The leaf BO itself is NOT freed here: the engine may still hold a translation
 * that ends in it until the invalidate that follows is executed.  The node goes
 * on @pt_free_pending. GPUVM releases it under pt_lock after completing the
 * update, so another detach cannot be covered by an older completion.
 */
void loonggpu_vm_pt_reclaim(struct loonggpu_vm *vm, u64 va, u64 range)
{
	const u64 window = (u64)LOONGGPU_PAGE_SIZE * LOONGGPU_PTE_COUNT;
	u64 start;

	lockdep_assert_held_write(&vm->lock);
	if (!range || vm->gart_identity || !loonggpu_vm_pt_reclaim_enable)
		return;

	start = va & ~(window - 1);

	mutex_lock(&vm->pt_lock);
	for (; start < va + range; start += window) {
		struct loonggpu_bo *mid, *leaf;
		struct loonggpu_vm_pt_bo *node;
		unsigned int idx0, idx1, i;
		u64 entry;

		if (loonggpu_vm_range_any_mapped(vm, start, window))
			continue;

		idx0 = (start >> loonggpu_level_shift[0]) &
		       loonggpu_level_mask(0);
		entry = loonggpu_bo_read64(vm->root_bo, idx0);
		if (!(entry & LOONGGPU_PTE_VALID))
			continue;

		mid = loonggpu_vm_pt_by_addr(vm, loonggpu_pte_addr(entry));
		if (!mid)
			continue;

		idx1 = (start >> loonggpu_level_shift[1]) &
		       loonggpu_level_mask(1);
		entry = loonggpu_bo_read64(mid, idx1);
		if (!(entry & LOONGGPU_PTE_VALID))
			continue;

		leaf = loonggpu_vm_pt_by_addr(vm, loonggpu_pte_addr(entry));
		node = loonggpu_vm_pt_node_by_addr(vm,
						   loonggpu_pte_addr(entry));
		if (!leaf || !node)
			continue;

		node->reclaim_va = start;
		/* A queued plan must retain both the table and its installed path. */
		if (node->plan_users) {
			node->reclaim_deferred = true;
			continue;
		}
		node->reclaim_deferred = false;
		/*
		 * Do not confuse a later logical UNMAP with completed PTE removal.
		 * Inspect the entire installed leaf, including entries outside this
		 * request's range. Treat any nonzero entry conservatively as in use.
		 * The writer excludes PTE changes through detach and maintenance.
		 */
		for (i = 0; i < LOONGGPU_PTE_COUNT; i++)
			if (loonggpu_bo_read64(leaf, i))
				break;
		if (i != LOONGGPU_PTE_COUNT)
			continue;
		node->installed = false;
		node->retiring = true;
		/* Save the exact link before detaching; rollback must not allocate. */
		node->parent = mid;
		node->parent_index = idx1;
		node->parent_entry = entry;
		vm->needs_flush = true;
		vm->pt_gen++;
		loonggpu_bo_write64(mid, idx1, 0);
		loonggpu_bo_flush_writes(mid, idx1);

		list_del(&node->list);
		list_add_tail(&node->list, &vm->pt_free_pending);
		if (vm->pt_leaves_live)
			vm->pt_leaves_live--;
	}
	mutex_unlock(&vm->pt_lock);
}

/* Revisit leaves retained by other plans, on the next successful transaction. */
void loonggpu_vm_pt_reclaim_deferred(struct loonggpu_vm *vm)
{
	struct loonggpu_vm_pt_bo *node, *tmp;
	const u64 window = (u64)LOONGGPU_PAGE_SIZE * LOONGGPU_PTE_COUNT;

	lockdep_assert_held_write(&vm->lock);
	if (vm->gart_identity || !loonggpu_vm_pt_reclaim_enable)
		return;
	/* The writer excludes topology changes while reclaim takes pt_lock. */
	list_for_each_entry_safe(node, tmp, &vm->pt_list, list) {
		if (!node->reclaim_deferred || node->plan_users)
			continue;
		node->reclaim_deferred = false;
		loonggpu_vm_pt_reclaim(vm, node->reclaim_va, window);
	}
}

/* Admission and retirement wait on owned fence snapshots outside runtime
 * locks. Recheck before touching a PTE: a fence signaller can need reset
 * access and pt_lock, even if a caller expects all users to be idle.
 */
static int loonggpu_vm_require_idle_locked(struct loonggpu_vm *vm)
{
	struct dma_fence *pending;
	int ret;

	ret = loonggpu_vm_pending_use(vm, &pending);
	dma_fence_put(pending);
	return ret > 0 ? -EBUSY : ret;
}

/* Reattach tables before replaying old mappings after a failed bind. */
static int loonggpu_vm_pt_restore_pending(struct loonggpu_vm *vm)
{
	struct loonggpu_vm_pt_bo *node, *tmp;
	int ret;

	lockdep_assert_held_write(&vm->lock);
	mutex_lock(&vm->pt_lock);
	/* A failed/unfinished maintenance frame is not permission to edit. */
	ret = loonggpu_vm_require_idle_locked(vm);
	if (ret)
		goto out_unlock;

	list_for_each_entry_safe(node, tmp, &vm->pt_free_pending, list) {
		if (WARN_ON_ONCE(!node->parent ||
				 loonggpu_bo_read64(node->parent, node->parent_index))) {
			ret = -EINVAL;
			goto out_unlock;
		}
		vm->needs_flush = true;
		vm->pt_gen++;
		loonggpu_bo_write64(node->parent, node->parent_index, node->parent_entry);
		loonggpu_bo_flush_writes(node->parent, node->parent_index);
		node->installed = true;
		node->retiring = false;
		node->reclaim_deferred = true;
		list_move_tail(&node->list, &vm->pt_list);
		vm->pt_leaves_live++;
	}

out_unlock:
	mutex_unlock(&vm->pt_lock);
	return ret;
}

/* Release the leaves an executed invalidate has made unreachable.  */
void loonggpu_vm_pt_free_pending_locked(struct loonggpu_vm *vm)
{
	struct loonggpu_vm_pt_bo *node, *tmp;

	lockdep_assert_held(&vm->pt_lock);
	list_for_each_entry_safe(node, tmp, &vm->pt_free_pending, list) {
		node->retiring = false;
		/* A later logical MAP may have reserved this empty leaf while the
		 * previous invalidate was pending. Transfer it to that plan only
		 * now; no new physical link was installed during preparation. */
		if (node->plan_users) {
			list_move_tail(&node->list, &vm->pt_reserved);
			continue;
		}
		list_del(&node->list);
		loonggpu_vm_pt_release(vm, node);
		vm->pt_leaves_freed++;
	}
}

/* Hardware walkers and diagnostics only see installed directories. */
static int loonggpu_vm_walk(struct loonggpu_vm *vm, u64 va,
				struct loonggpu_bo **leaf, u64 *pde)
{
	struct loonggpu_bo *cur = vm->root_bo;
	unsigned int lvl;

	for (lvl = 0; lvl < LOONGGPU_LEVELS - 1; lvl++) {
		unsigned int idx = (va >> loonggpu_level_shift[lvl]) &
				   loonggpu_level_mask(lvl);
		u64 entry = loonggpu_bo_read64(cur, idx);

		if (pde)
			pde[lvl] = entry;
		if (!(entry & LOONGGPU_PTE_VALID))
			return -ENOENT;
		cur = loonggpu_vm_pt_by_addr(vm, loonggpu_pte_addr(entry));
		if (!cur)
			return -ENOENT;
	}
	*leaf = cur;
	return 0;
}

static int loonggpu_vm_get_leaf(struct loonggpu_vm *vm, u64 va,
				struct loonggpu_bo **leaf)
{
	return loonggpu_vm_walk(vm, va, leaf, NULL);
}

u64 loonggpu_vm_snapshot_pt(struct loonggpu_vm *vm, u64 va, u64 pde[2])
{
	struct loonggpu_bo *leaf;

	lockdep_assert_held(&vm->pt_lock);
	BUILD_BUG_ON(LOONGGPU_LEVELS != 3);
	if (!vm->root_bo || vm->gart_identity || va >= LOONGGPU_VA_RANGE ||
	    loonggpu_vm_walk(vm, va, &leaf, pde))
		return 0;
	return loonggpu_bo_read64(leaf, (va >> LOONGGPU_PAGE_SHIFT) &
				  (LOONGGPU_PTE_COUNT - 1));
}

/* Reserve every path component in GPUVM, without any PDE/PTE writes. */
static int loonggpu_vm_pt_prepare_leaf(struct loonggpu_vm *vm,
				      struct loonggpu_vm_pt_plan *plan, u64 va)
{
	struct loonggpu_bo *cur = vm->root_bo;
	unsigned int lvl;
	int ret;

	lockdep_assert_held_write(&vm->lock);
	lockdep_assert_held(&vm->pt_lock);
	for (lvl = 0; lvl < LOONGGPU_LEVELS - 1; lvl++) {
		unsigned int idx = (va >> loonggpu_level_shift[lvl]) &
				   loonggpu_level_mask(lvl);
		struct loonggpu_vm_pt_bo *node = NULL, *reserved;
		u64 entry = loonggpu_bo_read64(cur, idx);

		if (entry & LOONGGPU_PTE_VALID) {
			node = loonggpu_vm_pt_node_by_addr(vm, loonggpu_pte_addr(entry));
			if (!node)
				return -ENOENT;
		} else {
			if (entry)
				return -EINVAL;
			/* Reuse the retained empty leaf, not a competing table for the
			 * same parent slot. Its pending-maintenance ownership survives
			 * cancellation of every new plan. Preparation never reattaches it. */
			list_for_each_entry(reserved, &vm->pt_free_pending, list) {
				if (reserved->parent == cur && reserved->parent_index == idx) {
					node = reserved;
					break;
				}
			}
			if (!node) {
				list_for_each_entry(reserved, &vm->pt_reserved, list) {
					if (reserved->parent == cur && reserved->parent_index == idx) {
						node = reserved;
						break;
					}
				}
			}
		}
		if (node && (node->parent != cur || node->parent_index != idx ||
			     node->level != lvl + 1 ||
			     node->installed != !!(entry & LOONGGPU_PTE_VALID) ||
			     (node->installed && entry != node->parent_entry)))
			return -EINVAL;
		if (!node) {
			ret = loonggpu_vm_pt_create(vm, plan, cur, idx, lvl + 1, &node);
			if (ret)
				return ret;
		} else {
			ret = loonggpu_vm_pt_plan_hold(plan, node);
			if (ret)
				return ret;
		}
		cur = node->bo;
	}
	return 0;
}

/* Cancel references in reverse path order; never change a hardware link. */
void loonggpu_vm_pt_plan_fini(struct loonggpu_vm *vm,
			    struct loonggpu_vm_pt_plan *plan)
{
	struct loonggpu_vm_pt_ref *ref, *tmp;

	lockdep_assert_held_write(&vm->lock);
	mutex_lock(&vm->pt_lock);
	list_for_each_entry_safe_reverse(ref, tmp, &plan->tables, list) {
		struct loonggpu_vm_pt_bo *node = ref->table;

		list_del(&ref->list);
		if (!--node->plan_users && !node->installed && !node->retiring) {
			list_del(&node->list);
			loonggpu_vm_pt_release(vm, node);
		}
		kfree(ref);
	}
	mutex_unlock(&vm->pt_lock);
}

static int loonggpu_vm_pt_plan_install(struct loonggpu_vm *vm,
				      struct loonggpu_vm_pt_plan *plan)
{
	struct loonggpu_vm_pt_ref *ref;
	int ret = 0;

	lockdep_assert_held_write(&vm->lock);
	if (list_empty(&plan->tables))
		return 0;
	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_require_idle_locked(vm);
	if (ret)
		goto out;
	/* Validate the entire plan before publishing even the first directory. */
	list_for_each_entry(ref, &plan->tables, list) {
		struct loonggpu_vm_pt_bo *node = ref->table;
		u64 expected = node->installed ? node->parent_entry : 0;

		/* FIFO bind completion must retire the prior detach first. This
		 * also protects direct callers from installing a still-owned leaf. */
		if (node->retiring) {
			ret = -EAGAIN;
			goto out;
		}
		if (WARN_ON_ONCE(loonggpu_bo_read64(node->parent,
						 node->parent_index) != expected)) {
			ret = -EINVAL;
			goto out;
		}
	}
	/* Another plan may already have installed any shared part of this path. */
	list_for_each_entry(ref, &plan->tables, list) {
		struct loonggpu_vm_pt_bo *node = ref->table;

		if (node->installed)
			continue;
		vm->needs_flush = true;
		vm->pt_gen++;
		loonggpu_bo_write64(node->parent, node->parent_index, node->parent_entry);
		loonggpu_bo_flush_writes(node->parent, node->parent_index);
		node->installed = true;
		list_move_tail(&node->list, &vm->pt_list);
		if (node->level == LOONGGPU_LEVELS - 1)
			vm->pt_leaves_live++;
	}
out:
	mutex_unlock(&vm->pt_lock);
	return ret;
}

/* Observe only published software state. In particular, get_status() may
 * invoke a fence's signaled callback; that is not allowed in this dump. */
static void loonggpu_vm_dump_fence(struct seq_file *m, const char *name,
				 struct dma_fence *fence)
{
	if (!fence)
		seq_printf(m, "  %s absent\n", name);
	else if (!test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &fence->flags))
		seq_printf(m, "  %s pending\n", name);
	else
		seq_printf(m, "  %s signaled error %d\n", name,
			   READ_ONCE(fence->error));
}

/* Bound diagnostics even when a client has accumulated many references. */
#define LOONGGPU_VM_DUMP_LIMIT 4096u

static void loonggpu_vm_dump_pt_owners(struct seq_file *m, const char *name,
				     struct list_head *head)
{
	struct loonggpu_vm_pt_bo *node;
	unsigned int count = 0;
	u64 bytes = 0;
	bool truncated = false;

	list_for_each_entry(node, head, list) {
		if (count == LOONGGPU_VM_DUMP_LIMIT) {
			truncated = true;
			break;
		}
		count++;
		bytes += node->bo->tbo.base.size;
	}
	seq_printf(m, "  %s owners %u bytes %llu truncated %d\n",
		   name, count, (unsigned long long)bytes, truncated);
}

/* Caller holds the DRM unplug guard, NOT reset access. All data is host-side;
 * no BO/PTE content, MMIO, fence ops, waits, reaping or recovery are permitted.
 * file_lock excludes retained publication and final removal, preserving each
 * retained owner across our final put (which must not run VM/TTM destruction).
 * A reaper may prepare withdrawal concurrently; the per-section locks below
 * protect that mutable state. Live VMs are omitted:
 * their last put could otherwise turn a diagnostic read into BO teardown.
 * Trylocks avoid waiting behind a stuck transaction. This is a per-section
 * sample, not a global snapshot or proof of DMA retirement. Pin bytes count
 * references, not unique
 * physical backing: multiple mappings may retain the same GEM object.
 */
void loonggpu_vm_dump_retirement(struct loonggpu_device *adev, struct seq_file *m)
{
	unsigned long index = 0;
	unsigned int live = 0;

	seq_printf(m, "dma_retained %d retained_vmids %d\n",
		   READ_ONCE(adev->dma_retained), atomic_read(&adev->vmid_mgr.leaked));
	seq_puts(m, "software observations only; signaled is not DMA retirement\n");
	if (!mutex_trylock(&adev->file_lock)) {
		seq_puts(m, "retained registry busy; details unavailable\n");
		return;
	}
	for (;;) {
		struct loonggpu_vm *vm;
		struct loonggpu_vm_pin *pin;
		unsigned int count = 0, ring;
		u64 bytes = 0;
		bool truncated = false;

		vm = loonggpu_vm_next_owner(adev, &index, &live);
		if (!vm)
			break;

		seq_printf(m, "vmid %u vm %u retained %d banned %d binds %d tickets %d\n",
			   READ_ONCE(vm->vmid), vm->id, READ_ONCE(vm->retained), READ_ONCE(vm->banned),
			   atomic_read(&vm->bind_inflight), atomic_read(&vm->ticket_count));
#ifdef __KERNEL__
		seq_printf(m, "  dead_reason %u last_error %d last_error_op %llu state %u\n",
			   READ_ONCE(vm->dead_reason), READ_ONCE(vm->last_error),
			   (unsigned long long)READ_ONCE(vm->last_error_op),
			   loonggpu_vm_state(vm));
#endif
		seq_printf(m, "  close_stage %s close_error %d\n",
			   vm->retained_stage, vm->retained_error);
		if (!down_read_trylock(&vm->lock)) {
			seq_puts(m, "  vm busy; details unavailable\n");
			goto put;
		}
		seq_printf(m, "  mapping_seq %llu installed_seq %llu\n",
			   (unsigned long long)vm->mapping_seq,
			   (unsigned long long)vm->installed_seq);
		loonggpu_vm_dump_fence(m, "mapping", vm->mapping_fence);
		if (mutex_trylock(&vm->pins_lock)) {
			list_for_each_entry(pin, &vm->pins, node) {
				if (count == LOONGGPU_VM_DUMP_LIMIT) {
					truncated = true;
					break;
				}
				count++;
				bytes += pin->obj->size;
			}
			mutex_unlock(&vm->pins_lock);
			seq_printf(m, "  pin_refs %u referenced_bytes %llu truncated %d\n",
				   count, (unsigned long long)bytes, truncated);
		} else {
			seq_puts(m, "  pins busy; totals unavailable\n");
		}
		if (mutex_trylock(&vm->pt_lock)) {
			seq_printf(m, "  rollback_failed %d update_pending %d pt_gen %llu update_pt_gen %llu update_reset_gen %u\n",
				   vm->rollback_failed, vm->update_pending,
				   (unsigned long long)vm->pt_gen,
				   (unsigned long long)vm->update_pt_gen,
				   vm->update_reset_gen);
			seq_printf(m, "  root_bytes %llu\n",
				   vm->root_bo ? (unsigned long long)vm->root_bo->tbo.base.size : 0);
			loonggpu_vm_dump_pt_owners(m, "pt_installed", &vm->pt_list);
			loonggpu_vm_dump_pt_owners(m, "pt_reserved", &vm->pt_reserved);
			loonggpu_vm_dump_pt_owners(m, "pt_detached", &vm->pt_free_pending);
			loonggpu_vm_dump_fence(m, "update", vm->update_fence);
			for (ring = 0; ring < LOONGGPU_RING_COUNT; ring++) {
				seq_printf(m, "  ring %u\n", ring);
				loonggpu_vm_dump_fence(m, "last_use", vm->last_use[ring]);
			}
			mutex_unlock(&vm->pt_lock);
		} else {
			seq_puts(m, "  pt busy; details unavailable\n");
		}
		up_read(&vm->lock);
put:
		drm_gpuvm_put(&vm->gpuvm);
	}
	seq_printf(m, "live_vms_omitted %u\n", live);
	mutex_unlock(&adev->file_lock);
}

/*
 * Debugfs dump of the page tables every live VM has installed.
 *
 * The timeout path prints what one IB's address translates to.  This prints each
 * VM's whole table: the mappings the GPUVA tree records, the entry the bind path
 * says should be there, and the entry the leaf table actually holds.  The two
 * disagreeing is what "the bind wrote a table the engine does not walk" looks
 * like, and it is invisible from userspace.
 *
 * The dump takes a gpuvm reference before touching a VM (the per-VMID table is
 * cleared before the VM is freed, so the pointer is either absent or kept alive
 * by that reference) and reads under the two locks the mutators use.
 */
void loonggpu_vm_dump_page_tables(struct loonggpu_device *adev,
				  struct seq_file *m)
{
	unsigned long index = 0;
	struct loonggpu_vm *vm;

	while ((vm = loonggpu_vm_next(adev, &index))) {
		struct drm_gpuva *r;
		struct loonggpu_vm_pin *pin;
		unsigned int pins = 0;

		down_read(&vm->lock);
		mutex_lock(&vm->pins_lock);
		list_for_each_entry(pin, &vm->pins, node)
			pins++;
		mutex_unlock(&vm->pins_lock);

		seq_printf(m,
			   "vmid %u vm %u pd 0x%llx identity %d banned %d needs_flush %d programmed %d pgd_ready %d first_pending %d first_credit %d first_owner %llu first_hw %u gen %u pins %u pt_leaves %u freed %u\n",
			   vm->vmid, vm->id,
			   (unsigned long long)vm->pd_addr,
			   vm->gart_identity, vm->banned, vm->needs_flush,
			   vm->vmid_programmed, LOONGGPU_VM_PGD_READY(vm),
			   vm->first_install_pending, vm->first_install_credit_reserved,
			   (unsigned long long)vm->first_install_owner_epoch,
			   vm->first_install_hardware_epoch,
			   vm->programmed_gen, pins,
			   vm->pt_leaves_live, vm->pt_leaves_freed);
#ifdef __KERNEL__
		seq_printf(m, "  dead_reason %u last_error %d last_error_op %llu state %u\n",
			   READ_ONCE(vm->dead_reason), READ_ONCE(vm->last_error),
			   (unsigned long long)READ_ONCE(vm->last_error_op),
			   loonggpu_vm_state(vm));
#endif

		/*
		 * The GPUVA tree needs the VM transaction lock; the leaf list
		 * additionally needs pt_lock.
		 * Lock order: VM lock -> pt_lock.
		 */
		mutex_lock(&vm->pt_lock);
		seq_printf(m, "  mapping_seq %llu installed_seq %llu\n",
			   (unsigned long long)vm->mapping_seq,
			   (unsigned long long)vm->installed_seq);
		if (vm->mapping_seq != vm->installed_seq) {
			seq_puts(m, "  pending logical view; PTE comparison deferred\n");
			goto out_unlock;
		}
		drm_gpuvm_for_each_va(r, &vm->gpuvm) {
			u64 va, pages = r->va.range >> LOONGGPU_PAGE_SHIFT;
			unsigned int checked = 0, bad = 0;

			if (!r->gem.obj)
				continue;
			/* The VM lock stabilizes VAs, not TTM placements. Avoid
			 * inspecting a resource or DMA page array during a move. */
			if (!dma_resv_trylock(r->gem.obj->resv)) {
				seq_printf(m, "  range 0x%llx+0x%llx backing busy; PTE comparison deferred\n",
					   r->va.addr, r->va.range);
				continue;
			}

			for (va = r->va.addr; va < r->va.addr + r->va.range;
			     va += LOONGGPU_PAGE_SIZE) {
				struct loonggpu_bo *leaf = NULL;
				u64 expected, actual = 0;
				unsigned int idx =
					(va >> LOONGGPU_PAGE_SHIFT) &
					(LOONGGPU_PTE_COUNT - 1);

				if (!loonggpu_vm_get_leaf(vm, va, &leaf) && leaf)
					actual = loonggpu_bo_read64(leaf, idx);
				expected = loonggpu_vm_expected_pte(vm, va);
				checked++;

				if (expected && actual != expected && bad < 8)
					seq_printf(m,
						   "  MISMATCH va 0x%llx expected 0x%llx actual 0x%llx\n",
						   (unsigned long long)va,
						   (unsigned long long)expected,
						   (unsigned long long)actual);

				if (actual != expected)
					bad++;
			}

			dma_resv_unlock(r->gem.obj->resv);
			seq_printf(m,
				   "  range 0x%llx+0x%llx pages %llu checked %u mismatches %u%s\n",
				   (unsigned long long)r->va.addr,
				   (unsigned long long)r->va.range,
				   (unsigned long long)pages, checked, bad,
				   bad ? "  CHECK FAILED" : "  ok");
		}
out_unlock:
		mutex_unlock(&vm->pt_lock);

		up_read(&vm->lock);
		drm_gpuvm_put(&vm->gpuvm);
	}
}

/*
 * Data PTEs for VRAM pages carry the VRAM window base (bit 48), not the MC
 * aperture address the page-table structures use.  The prototype keeps the two
 * apart explicitly: loonggpu_vm_bo_update() adds vm_manager.vram_base_offset
 * (= 0x1000000000000 when VRAM is not system memory) to the page frame, while
 * PD/PT BOs are addressed through gmc.vram_start.  Without the bit the walker
 * translates the IB to an address outside the VRAM window and the pipe stalls.
 */
/*
 * VRAM leaf PTEs carry this bit on top of the allocation offset.  It is the
 * driver's current encoding of "this address is VRAM, not GTT", and it is a
 * hardware-contract assumption (E-PD in
 * analysis/lg200-joint-refactor/experiments/GRAPHICS-HW-EXPERIMENTS.md):
 * whether the pipe expects vram_start+offset or 2^48+offset has never been
 * confirmed on this part.  Do not extend it to a "using_ram" variant without
 * that experiment; the two encodings are mutually exclusive.
 */
#define LOONGGPU_VRAM_WINDOW	0x1000000000000ull

static u64 loonggpu_bo_pte_base(struct loonggpu_bo *bo)
{
	struct ttm_resource *res = bo->tbo.resource;

	if (res && res->mem_type == TTM_PL_VRAM)
		return LOONGGPU_VRAM_WINDOW +
		       ((u64)res->start << PAGE_SHIFT);

	return loonggpu_bo_gpu_offset(bo);
}

/*
 * DMA address of CPU page @index in a scatter-gather table.
 *
 * A PRIME import is a ttm_bo_type_sg buffer: ttm->pages is NULL and the address
 * array is normally filled by loonggpu_ttm_tt_populate() from the sg table.
 * This is the fallback for the case where only the (dma-mapped) sg table is
 * available.  The dma-buf/drm_prime helpers lay the entries out in CPU pages,
 * so the index resolves by page count.
 */
static int loonggpu_vm_sg_page_dma(struct sg_table *sgt, u64 index,
				   dma_addr_t *dma)
{
	struct scatterlist *s;
	unsigned int i;
	u64 page = 0;

	if (!sgt || !sgt->sgl)
		return -EINVAL;

	for_each_sgtable_dma_sg(sgt, s, i) {
		u64 pages = sg_dma_len(s) >> PAGE_SHIFT;

		if (index < page + pages) {
			*dma = sg_dma_address(s) + (index - page) * PAGE_SIZE;
			return 0;
		}
		page += pages;
	}

	return -ENOENT;
}

/* Resolve an address under the BO reservation, with residency pinned. */
static int loonggpu_vm_pte_address(struct loonggpu_bo *bo, u64 offset,
				   u64 *addr)
{
	struct ttm_tt *tt = bo->tbo.ttm;
	u64 index = offset >> PAGE_SHIFT;
	dma_addr_t dma = 0;

	if (!bo->tbo.resource)
		return -EINVAL;
	if (bo->tbo.resource->mem_type == TTM_PL_VRAM) {
		*addr = loonggpu_bo_pte_base(bo) + offset;
		return 0;
	}
	if (bo->tbo.resource->mem_type != TTM_PL_TT || !tt)
		return -EINVAL;

	/* DMA/sg arrays use CPU page indices. Prefer the populated DMA array. */
	if (tt->dma_address && index < tt->num_pages)
		dma = tt->dma_address[index];
	else if (tt->pages && index < tt->num_pages && tt->pages[index])
		dma = page_to_phys(tt->pages[index]);
	else if (loonggpu_vm_sg_page_dma(tt->sg, index, &dma))
		return -EINVAL;
	if (!dma)
		return -EINVAL;

	*addr = dma;
	return 0;
}

/*
 * Prepare a new mapping without writing any leaf PTEs. The caller holds the
 * VM writer, pt_lock and the BO reservation. The returned pin stabilizes
 * addresses until apply or cancellation. Missing tables stay in GPUVM shared
 * reservations; no directory or leaf write and no wait for prior VM users occurs here.
 */
static int loonggpu_vm_pte_prepare_locked(struct loonggpu_vm *vm,
					struct loonggpu_vm_pt_plan *plan, u64 va,
					struct loonggpu_bo *bo, u64 offset,
					u64 range, struct loonggpu_vm_pin **pin)
{
	u64 addr, off;
	int ret;

	if (!range || (va & (LOONGGPU_PAGE_SIZE - 1)) ||
	    (offset & (LOONGGPU_PAGE_SIZE - 1)) ||
	    (range & (LOONGGPU_PAGE_SIZE - 1)))
		return -EINVAL;
	if (va > LOONGGPU_VA_RANGE || range > LOONGGPU_VA_RANGE - va)
		return -EINVAL;
	if (offset > bo->size || range > bo->size - offset)
		return -EINVAL;
	if (vm->gart_identity &&
	    (va > LOONGGPU_VM_GART_SLICE || range > LOONGGPU_VM_GART_SLICE - va))
		return -EINVAL;

	/* TTM cannot move a pinned SYSTEM BO: validate before taking the pin. */
	if (!bo->tbo.resource || bo->tbo.resource->mem_type == TTM_PL_SYSTEM) {
		ret = loonggpu_bo_validate_gtt(bo, true);
		if (ret)
			return ret == -EBUSY ? -EAGAIN : ret;
	}
	if (!bo->tbo.resource || bo->tbo.resource->mem_type == TTM_PL_SYSTEM)
		return -EINVAL;
	if (vm->gart_identity && bo->tbo.resource->mem_type != TTM_PL_TT)
		return -EINVAL;

	ret = loonggpu_vm_pin_add(vm, bo, pin);
	if (ret)
		return ret;

	/* Reject an invalid address anywhere in the BO range before any edit. */
	for (off = 0; off < range; off += LOONGGPU_PAGE_SIZE) {
		ret = loonggpu_vm_pte_address(bo, offset + off, &addr);
		if (ret)
			goto err_unpin;
	}

	if (vm->gart_identity) {
		struct loonggpu_gart *gart = &vm->adev->gart;
		u64 start = (vm->gart_base + va) >> LOONGGPU_PAGE_SHIFT;
		u64 count = range >> LOONGGPU_PAGE_SHIFT;
		u64 capacity = gart->usable_ptes;

		/* reset access excludes GART teardown/reconfiguration until apply. */
		if (!gart->ready || !gart->bo || start > capacity ||
		    count > capacity - start) {
			ret = -EINVAL;
			goto err_unpin;
		}
		return 0;
	}

	/* Reserve all child tables before the first leaf entry is changed. */
	for (addr = va; addr < va + range; addr += LOONGGPU_PAGE_SIZE) {
		ret = loonggpu_vm_pt_prepare_leaf(vm, plan, addr);
		if (ret)
			goto err_unpin;
	}
	return 0;

err_unpin:
	loonggpu_vm_pin_remove(vm, pin);
	return ret;
}

/*
 * Write a mapping using only prepared resources. Forward MAP fills a hole;
 * reverse replay may also cover surviving pieces of the retained mapping.
 * A failed reverse replay must keep its pins and quarantine the VM. No allocation,
 * migration, pin acquisition or CPU mapping is permitted here. The caller
 * retains the preparation locks and pin; it owns the pin on either outcome.
 * Checks below diagnose broken preparation/lifetime invariants, not ordinary
 * resource shortages. With those invariants intact this cannot fail.
 */
static int loonggpu_vm_pte_write_locked(struct loonggpu_vm *vm, u64 va,
				      struct loonggpu_bo *bo, u64 offset,
				      u64 range, u64 flags)
{
	u64 off;
	int ret;

	for (off = 0; off < range; off += LOONGGPU_PAGE_SIZE) {
		struct loonggpu_bo *leaf;
		u64 addr;
		unsigned int idx = ((va + off) >> LOONGGPU_PAGE_SHIFT) &
				   (LOONGGPU_PTE_COUNT - 1);

		ret = loonggpu_vm_pte_address(bo, offset + off, &addr);
		if (ret)
			goto err_clear;
		if (vm->gart_identity) {
			dma_addr_t dma = addr;

			ret = loonggpu_gart_bind(vm->adev, vm->gart_base + va + off,
						1, &dma);
			if (ret)
				goto err_clear;
			continue;
		}

		ret = loonggpu_vm_get_leaf(vm, va + off, &leaf);
		if (ret)
			goto err_clear;
		loonggpu_bo_write64(leaf, idx,
			loonggpu_pte_encode(addr, flags | LOONGGPU_PTE_VALID));
		/* Order the VRAM store before a later kick through another BAR. */
		loonggpu_bo_flush_writes(leaf, idx);
	}
	wmb();
	return 0;

err_clear:
	/* Withdraw entries already written if a preparation invariant broke. */
	if (vm->gart_identity) {
		if (off)
			loonggpu_gart_unbind(vm->adev, vm->gart_base + va,
					     off >> LOONGGPU_PAGE_SHIFT);
	} else {
		for (u64 undo = 0; undo < off; undo += LOONGGPU_PAGE_SIZE) {
			struct loonggpu_bo *leaf;
			unsigned int idx = ((va + undo) >> LOONGGPU_PAGE_SHIFT) &
					   (LOONGGPU_PTE_COUNT - 1);

			if (loonggpu_vm_get_leaf(vm, va + undo, &leaf)) {
#ifdef __KERNEL__
				loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_ROLLBACK,
						       -EIO);
#else
				loonggpu_vm_ban(vm);
#endif
				continue;
			}
			loonggpu_bo_write64(leaf, idx, 0);
			loonggpu_bo_flush_writes(leaf, idx);
		}
	}
	wmb();
	return ret;
}

static int loonggpu_vm_pte_clear_locked(struct loonggpu_vm *vm, u64 va,
				 u64 range)
{
	u64 addr;
	int ret;

	if (!range || (va & (LOONGGPU_PAGE_SIZE - 1)) ||
	    (range & (LOONGGPU_PAGE_SIZE - 1)))
		return -EINVAL;
	/* Same wrap-safe bounds rule as the update path. */
	if (va > LOONGGPU_VA_RANGE || range > LOONGGPU_VA_RANGE - va)
		return -EINVAL;

	/*
	 * The identity window lives in the flat VMID0 GART: clearing a mapping
	 * has to remove its GART entries, otherwise the range stays readable
	 * and writable after UNMAP and, once the pages are reused, aliases
	 * another client's memory.
	 */
	if (vm->gart_identity) {
		if (va > LOONGGPU_VM_GART_SLICE ||
		    range > LOONGGPU_VM_GART_SLICE - va)
			return -EINVAL;
		loonggpu_gart_unbind(vm->adev, vm->gart_base + va,
				     range >> PAGE_SHIFT);
		wmb();
		return 0;
	}

	for (addr = va; addr < va + range; addr += LOONGGPU_PAGE_SIZE) {
		struct loonggpu_bo *leaf;

		ret = loonggpu_vm_get_leaf(vm, addr, &leaf);
		if (ret == -ENOENT)
			continue;	/* nothing mapped: unbind must not fail */
		if (ret)
			return ret;

		loonggpu_bo_write64(leaf,
			(addr >> LOONGGPU_PAGE_SHIFT) &
			(LOONGGPU_PTE_COUNT - 1), 0);
		loonggpu_bo_flush_writes(leaf,
			(addr >> LOONGGPU_PAGE_SHIFT) & (LOONGGPU_PTE_COUNT - 1));
	}

	/* Same rule as the update path: the cleared entries must be visible
	 * before the invalidation that follows. */
	wmb();

	return 0;
}

/*
 * Page-table mutation entry points.
 *
 * Two conditions have to hold before an entry may change:
 *
 *  - previously emitted work must retire. A bind or unmap waits for every
 *    engine recorded in @last_use. The VM writer excludes new dispatch while
 *    entries change; queued jobs recheck mappings under the VM reader before
 *    emission. Userspace supplies ordering against its previous submissions.
 *  - the stores have to be ordered before the invalidation that covers them.
 *    The write barrier is in the helper, and the invalidation itself is
 *    executed by GPUVM maintenance before any consumer is emitted.
 */
static int loonggpu_vm_pte_map(struct loonggpu_vm *vm, u64 va,
			     struct loonggpu_bo *bo, u64 offset, u64 range,
			     u64 flags)
{
	int ret;

	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_require_idle_locked(vm);
	if (!ret) {
		/* Partial edits and rollback writes also require invalidation. */
		vm->needs_flush = true;
		vm->pt_gen++;
		ret = loonggpu_vm_pte_write_locked(vm, va, bo, offset, range,
						 flags);
	}
	mutex_unlock(&vm->pt_lock);

	return ret;
}

/* The fixed kernel window lies in one leaf. Install the device DMA
 * addresses of the coherent queue, using the regular GPUVM table plan.
 */
static int loonggpu_vm_install_mq_ptes(struct loonggpu_vm *vm, dma_addr_t dma)
{
	const u64 va = vm->gpuvm.kernel_alloc_node.va.addr;
	const unsigned int first = (va >> LOONGGPU_PAGE_SHIFT) & (LOONGGPU_PTE_COUNT - 1);
	struct loonggpu_vm_pt_plan plan;
	struct loonggpu_bo *leaf;
	int ret;

	if (!IS_ALIGNED(dma, LOONGGPU_PAGE_SIZE) ||
	    first + LOONGGPU_MQ_SIZE / LOONGGPU_PAGE_SIZE > LOONGGPU_PTE_COUNT)
		return -EINVAL;

	INIT_LIST_HEAD(&plan.tables);
	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_pt_prepare_leaf(vm, &plan, va);
	mutex_unlock(&vm->pt_lock);
	if (!ret)
		ret = loonggpu_vm_pt_plan_install(vm, &plan);
	loonggpu_vm_pt_plan_fini(vm, &plan);
	if (ret)
		return ret;

	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_require_idle_locked(vm);
	if (!ret)
		ret = loonggpu_vm_get_leaf(vm, va, &leaf);
	if (!ret) {
		vm->needs_flush = true;
		vm->pt_gen++;
		for (u32 off = 0; off < LOONGGPU_MQ_SIZE; off += LOONGGPU_PAGE_SIZE) {
			u32 index = first + (off >> LOONGGPU_PAGE_SHIFT);
			u64 flags = LOONGGPU_PTE_VALID;

			if (off >= LOONGGPU_MQ_WRITEBACK_OFFSET)
				flags |= LOONGGPU_PTE_WRITEABLE;
			loonggpu_bo_write64(leaf, index, loonggpu_pte_encode(dma + off, flags));
			loonggpu_bo_flush_writes(leaf, index);
		}
		wmb();
	}
	mutex_unlock(&vm->pt_lock);
	return ret;
}

/* The VM writer and reset reader protect creation. The allocation remains
 * installed until firmware has released the VM and VM retirement finishes.
 */
int loonggpu_vm_prepare_mq(struct loonggpu_vm *vm)
{
	dma_addr_t dma;
	void *cpu;
	int ret, pasid;

	lockdep_assert_held_write(&vm->lock);
	if (vm->mq_cpu)
		return -EBUSY;
	if (vm->gpuvm.kernel_alloc_node.va.range != LOONGGPU_MQ_SIZE || !vm->root_bo)
		return -EOPNOTSUPP;
	pasid = ida_alloc_range(&vm->adev->compute_pasids, 0x8000, 0xffff, GFP_KERNEL);
	if (pasid < 0)
		return pasid;

	/* Firmware and the CPU access the indices while the MQ is live. A
	 * streaming DMA map would require exclusive ownership at each handoff.
	 */
	cpu = dma_alloc_coherent(vm->adev->drm.dev, LOONGGPU_MQ_SIZE, &dma, GFP_KERNEL);
	if (!cpu) {
		ret = -ENOMEM;
		goto err_pasid;
	}
	ret = loonggpu_vm_install_mq_ptes(vm, dma);
	if (ret) {
		dma_free_coherent(vm->adev->drm.dev, LOONGGPU_MQ_SIZE, cpu, dma);
		goto err_pasid;
	}
	vm->mq_cpu = cpu;
	vm->mq_dma = dma;
	vm->pasid = pasid;
	vm->pgd_ready = false;
	return 0;

err_pasid:
	ida_free(&vm->adev->compute_pasids, pasid);
	return ret;
}

/*
 * Prepare forward MAP resources before the batch changes the GPUVA tree.
 * The BO reservation and VM writer protect each apply/rollback/cleanup step;
 * a maintenance yield retains the request's exact owner set and admission.
 * Holding the VM_BO prevents earlier UNMAPs in this batch from destroying the
 * association, and the preparation pin keeps later MAP addresses resident.
 */
int loonggpu_vm_bind_prepare_map(struct loonggpu_vm_bind_ctx *ctx,
				 const struct drm_gpuva_op_map *map)
{
	struct loonggpu_vm *vm = ctx->vm;
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(map->gem.obj);
	struct drm_gpuvm_bo *vm_bo;
	int ret;

	lockdep_assert_held_write(&vm->lock);
	mutex_lock(&map->gem.obj->gpuva.lock);
	vm_bo = drm_gpuvm_bo_find(&vm->gpuvm, map->gem.obj);
	mutex_unlock(&map->gem.obj->gpuva.lock);
	if (!vm_bo) {
		vm_bo = drm_gpuvm_bo_create(&vm->gpuvm, map->gem.obj);
		if (!vm_bo)
			return -ENOMEM;
		vm_bo = drm_gpuvm_bo_obtain_prealloc(vm_bo);
	}

	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_pte_prepare_locked(vm, ctx->pt_plan, map->va.addr, bo,
					     map->gem.offset, map->va.range,
					     &ctx->map_pin);
	mutex_unlock(&vm->pt_lock);
	if (ret) {
		drm_gpuvm_bo_put_deferred(vm_bo);
		return ret;
	}

	ctx->map_vm_bo = vm_bo;
	ctx->prepared_map = *map;
	return 0;
}

void loonggpu_vm_bind_map_fini(struct loonggpu_vm_bind_ctx *ctx)
{
	if (!ctx->map_vm_bo)
		return;
	lockdep_assert_held_write(&ctx->vm->lock);
	if (ctx->map_pin)
		loonggpu_vm_pin_remove(ctx->vm, &ctx->map_pin);
	drm_gpuvm_bo_put_deferred(ctx->map_vm_bo);
	ctx->map_vm_bo = NULL;
}

int loonggpu_vm_pte_clear(struct loonggpu_vm *vm, u64 va, u64 range)
{
	int ret;

	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_require_idle_locked(vm);
	if (!ret) {
		vm->needs_flush = true;
		vm->pt_gen++;
		ret = loonggpu_vm_pte_clear_locked(vm, va, range);
	}
	mutex_unlock(&vm->pt_lock);

	return ret;
}

void loonggpu_vm_note_use(struct loonggpu_vm *vm, struct loonggpu_ring *ring,
			  struct dma_fence *fence)
{
	struct dma_fence *old;

	lockdep_assert_held(&vm->pt_lock);
	old = vm->last_use[ring->type];
	vm->last_use[ring->type] = dma_fence_get(fence);
	dma_fence_put(old);
}

/* Report the exact error and retain the hardware owner. Only an explicitly
 * VM-local ring failure justifies a permanent VM state change. */
static int loonggpu_vm_use_error(struct loonggpu_vm *vm,
				 struct dma_fence *fence, int error)
{
#ifdef __KERNEL__
	if (loonggpu_fence_error_source(vm->adev, fence) == LOONGGPU_FENCE_ERROR_JOB)
		loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_RETIREMENT, error);
#else
	if (error != -ETIMEDOUT && error != -ENODEV && error != -ECANCELED)
		WRITE_ONCE(vm->banned, true);
#endif
	return error;
}

/* Refuse to overwrite a failed submission with a newer successful fence. */
int loonggpu_vm_check_last_use(struct loonggpu_vm *vm)
{
	unsigned int i;
	int ret;

	lockdep_assert_held(&vm->pt_lock);
	for (i = 0; i < LOONGGPU_RING_COUNT; i++) {
		if (!vm->last_use[i])
			continue;
		ret = dma_fence_get_status(vm->last_use[i]);
		if (ret < 0)
			return loonggpu_vm_use_error(vm, vm->last_use[i], ret);
	}
	return 0;
}

/* Snapshot one pending emitted user, checking every engine for errors first.
 * The caller owns the returned reference and must recheck under the VM writer
 * after waiting outside runtime locks: new users may have been emitted. */
int loonggpu_vm_pending_use(struct loonggpu_vm *vm, struct dma_fence **pending)
{
	unsigned int i;
	int ret;

	lockdep_assert_held(&vm->pt_lock);
	*pending = NULL;
	ret = loonggpu_vm_check_last_use(vm);
	if (ret)
		return ret;
	for (i = 0; i < LOONGGPU_RING_COUNT; i++) {
		struct dma_fence *fence = vm->last_use[i];

		if (!fence)
			continue;
		ret = dma_fence_get_status(fence);
		if (ret < 0) {
			dma_fence_put(*pending);
			*pending = NULL;
			return loonggpu_vm_use_error(vm, fence, ret);
		}
		if (!ret && !*pending)
			*pending = dma_fence_get(fence);
	}
	return *pending ? 1 : 0;
}

/*
 * Tear every mapping down.  drm_gpuva_insert() takes a reference on the gpuvm,
 * so a VA left in the tree after VM_DESTROY keeps both the gpuvm and this
 * container alive (drm_gpuvm_fini() also warns about a non-empty tree); and the
 * identity slice is about to be handed to another VM, so its GART entries must
 * stop translating before that happens.
 *
 * The GPUVA tree and its BO associations are removed together after retirement.
 */
int loonggpu_vm_unmap_all(struct loonggpu_vm *vm)
{
	struct drm_gpuva *va, *tmp;
	struct loonggpu_fence *prepared;
	LIST_HEAD(released_pins);
	bool mapped = false;
	int ret = 0;

	/* Callers have banned dispatch and drained bind work/tickets. Empty VMs
	 * need no hardware access, including close during suspend/device loss. */
	lockdep_assert_held(&vm->bind_admission_lock);
	if (WARN_ON_ONCE(!READ_ONCE(vm->banned)))
		return -EINVAL;
	if (vm->mq_users)
		return -EBUSY;
	if (vm->mq_claimed) {
		ret = loonggpu_cpipe_retire(vm);
		if (ret)
			return ret;
	}
	down_write(&vm->lock);
	if (vm->rollback_failed || vm->mq_mapped)
		ret = -EIO;
	else
		drm_gpuvm_for_each_va(va, &vm->gpuvm) {
			if (!va->gem.obj)
				continue;
			mapped = true;
			break;
		}
	up_write(&vm->lock);
	if (ret || !mapped)
		return ret;

	/* PTE clears only access the VM-owned page tables under pt_lock.
	 * Keep every GPUVA/association/pin until all clears and invalidation have
	 * succeeded. Partial clears leave a banned, retryable owned tree. */
	prepared = loonggpu_vm_bind_fence_take_required(vm);
	ret = loonggpu_reset_read_lock(vm->adev);
	if (ret)
		goto out_fence;
	down_write(&vm->lock);
	if (vm->rollback_failed) {
		ret = -EIO;
		goto out;
	}
	drm_gpuvm_for_each_va(va, &vm->gpuvm) {
		if (!va->gem.obj)
			continue;
		ret = loonggpu_vm_pte_clear(vm, va->va.addr, va->va.range);
		if (ret)
			goto out;
	}
	/* The caller serializes withdrawal of this banned, drained VM. Keep the
	 * owned tree intact while maintenance yields reset/VM/PT and BO locks. */
	up_write(&vm->lock);
	loonggpu_reset_read_unlock(vm->adev);
	ret = loonggpu_vm_lock_retirement(vm, &prepared);
	if (ret)
		goto out_fence;

	/* Invalidation has completed. Unlink takes the GEM GPUVA mutex;
	 * each detached pin keeps its backing alive across the unlock. */
	drm_gpuvm_for_each_va_safe(va, tmp, &vm->gpuvm) {
		struct loonggpu_vm_gpuva *gpuva;

		if (!va->gem.obj)
			continue;
		gpuva = container_of(va, struct loonggpu_vm_gpuva, base);
		drm_gpuva_remove(va);
		drm_gpuva_unlink_defer(va);
		loonggpu_vm_detach_pin(vm, &gpuva->pin, &released_pins);
		kfree(gpuva);
	}
out:
	up_write(&vm->lock);
	loonggpu_reset_read_unlock(vm->adev);
out_fence:
	/* An armed fence was transferred and cleared by prepare_update, even
	 * when its completion failed. Only never-published raw storage returns. */
	loonggpu_vm_bind_fence_return(vm, &prepared);
	loonggpu_vm_release_pins(&released_pins);
	drm_gpuvm_bo_deferred_cleanup(&vm->gpuvm);
	return ret;
}


/*
 * Present is observed; write is what the prototype programs for the same UAPI
 * flag (PTE_WRITEABLE, bit 3).  Exec and the cache-policy bits remain
 * UNRESOLVED and are not invented here.  A read-only binding that is encoded
 * writable would let a shader store through a mapping the API forbids.
 */
u64 loonggpu_vm_bind_pte_flags(u32 flags)
{
	return (flags & DRM_LOONGGPU_VM_BIND_WRITE) ?
		LOONGGPU_PTE_WRITEABLE : 0;
}

/*
 * A removed VA retains its VM_BO link and pin in the journal. The writer
 * protects GPUVA edits, and GPUVA unlink takes the GEM GPUVA mutex. A
 * published journal can retire under the writer even if a fence waiter
 * holds the BO reservation. Transfer its exact pin to the release worker.
 */
static void loonggpu_vm_bind_release_pin(struct loonggpu_vm_bind_ctx *ctx,
					struct loonggpu_vm_pin **owner)
{
	if (ctx->released_pins)
		loonggpu_vm_detach_pin(ctx->vm, owner, ctx->released_pins);
	else
		loonggpu_vm_pin_remove(ctx->vm, owner);
}

static void loonggpu_vm_bind_free_va(struct loonggpu_vm_bind_ctx *ctx,
				     struct loonggpu_vm_gpuva *gpuva)
{
	drm_gpuva_unlink_defer(&gpuva->base);
	loonggpu_vm_bind_release_pin(ctx, &gpuva->pin);
	kfree(gpuva);
}

static void loonggpu_vm_bind_quarantine(struct loonggpu_vm *vm)
{
	mutex_lock(&vm->pt_lock);
#ifdef __KERNEL__
	loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_ROLLBACK, -EIO);
#else
	WRITE_ONCE(vm->banned, true);
#endif
	vm->rollback_failed = true;
	mutex_unlock(&vm->pt_lock);
}

/*
 * The logical tree already describes the complete transaction. The journal
 * retains old and new mappings, including nodes removed by later operations
 * in the same batch. Replay never resolves an address through that new tree.
 * All backing resources were prepared before the first logical mutation.
 */
int loonggpu_vm_bind_apply_ptes(struct loonggpu_vm_bind_ctx *ctx)
{
	struct loonggpu_vm_undo *undo;
	int ret;

	lockdep_assert_held_write(&ctx->vm->lock);
	if (WARN_ON_ONCE(ctx->pte_started))
		return -EINVAL;
	ret = loonggpu_vm_pt_plan_install(ctx->vm, ctx->pt_plan);
	if (ret)
		return ret;
	ctx->pte_started = true;
	list_for_each_entry(undo, &ctx->undo, node) {
		/* Even a failed write may require withdrawal/restoration. */
		undo->pte_touched = true;
		if (undo->old_va) {
			ret = loonggpu_vm_pte_clear(ctx->vm, undo->pte_addr, undo->pte_range);
		} else {
			struct loonggpu_vm_gpuva *gpuva = undo->new_va[0];
			struct drm_gpuva *va = &gpuva->base;

			ret = loonggpu_vm_pte_map(ctx->vm, va->va.addr,
				loonggpu_bo_from_obj(va->gem.obj), va->gem.offset,
				va->va.range, gpuva->pte_flags);
		}
		if (ret)
			return ret;
	}
	return 0;
}

void loonggpu_vm_bind_commit(struct loonggpu_vm_bind_ctx *ctx)
{
	struct loonggpu_vm_undo *undo, *tmp;

	lockdep_assert_held_write(&ctx->vm->lock);
	list_for_each_entry_safe(undo, tmp, &ctx->undo, node) {
		list_del(&undo->node);
		if (undo->old_va) {
			/* The removal record is embedded in this old VA. */
			loonggpu_vm_bind_free_va(ctx, undo->old_va);
		} else {
			/*
			 * The transaction pinned while PTEs were prepared and rolled
			 * back; in the residency model that pin ends at commit.  With the
			 * model off the pin stays for the mapping's lifetime.
			 */
			if (loonggpu_residency_evict)
				for (unsigned int i = 0; i < 2; i++)
					if (undo->new_va[i])
						loonggpu_vm_bind_release_pin(ctx,
							&undo->new_va[i]->pin);
			kfree(undo);
		}
	}
	ctx->pte_started = false;
	ctx->withdrawal_cleared = false;
}

/* Poll before rollback while the caller holds admission, reset access, the
 * writer and exact reservations. No PTE/journal mutation or fence wait here.
 * Those locks exclude any new note_use between success and reverse replay. */
int loonggpu_vm_bind_rollback_ready(struct loonggpu_vm_bind_ctx *ctx,
				    struct dma_fence *dependency,
				    struct dma_fence **pending)
{
	struct loonggpu_vm *vm = ctx->vm;
	int ret;

	lockdep_assert_held_write(&vm->lock);
	*pending = NULL;
	if (!ctx->pte_started)
		return 0;
	ret = loonggpu_vm_update_dependency(vm, dependency, pending);
	if (ret)
		return ret;
	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_pending_use(vm, pending);
	mutex_unlock(&vm->pt_lock);
	return ret > 0 ? LOONGGPU_VM_UPDATE_WAIT : ret;
}

void loonggpu_vm_bind_rollback(struct loonggpu_vm_bind_ctx *ctx)
{
	struct loonggpu_vm *vm = ctx->vm;
	int ret;

	lockdep_assert_held_write(&vm->lock);
	if (ctx->pte_started) {
		ret = loonggpu_vm_pt_restore_pending(vm);
		if (ret)
			goto err_retain;
	}
	while (!list_empty(&ctx->undo)) {
		struct loonggpu_vm_undo *undo =
			list_last_entry(&ctx->undo, struct loonggpu_vm_undo, node);
		struct loonggpu_vm_gpuva *old = undo->old_va;
		struct drm_gpuva *va = old ? &old->base : &undo->new_va[0]->base;

		/* A logical-only edit must not rewrite the still-installed mapping. */
		if (undo->pte_touched) {
			if (old)
				ret = loonggpu_vm_pte_map(vm, va->va.addr,
					loonggpu_bo_from_obj(va->gem.obj), va->gem.offset,
					va->va.range, old->pte_flags);
			else
				ret = loonggpu_vm_pte_clear(vm, va->va.addr, va->va.range);
			if (ret)
				goto err_retain;
		}

		for (unsigned int i = 0; i < ARRAY_SIZE(undo->new_va); i++) {
			struct loonggpu_vm_gpuva *gpuva = undo->new_va[i];

			if (!gpuva)
				continue;
			drm_gpuva_remove(&gpuva->base);
			loonggpu_vm_bind_free_va(ctx, gpuva);
			undo->new_va[i] = NULL;
		}
		if (old) {
			ret = drm_gpuva_insert(&vm->gpuvm, &old->base);
			if (ret)
				goto err_retain;
		}
		list_del(&undo->node);
		if (!old)
			kfree(undo);
	}
	ctx->pte_started = false;
	return;

err_retain:
	/*
	 * Broken invariants or failed prior users are not ordinary ENOMEM.
	 * Keep every remaining detached VA, BO association and pin. Neither
	 * commit nor destroy may discard these until recovery proves safety.
	 */
	list_splice_tail_init(&ctx->undo, &vm->failed_bind);
	loonggpu_vm_bind_quarantine(vm);
	dev_err(vm->adev->drm.dev,
		"VM %u: bind rollback failed (%d), retaining resources\n",
		vm->id, ret);
}

/*
 * Retire a published transaction only in FIFO order. The VM is banned before
 * entry, excluding new hardware users; queued EXECs must reject that ban.
 * Clear every retained interval, including mappings absent from the latest
 * logical tree, then invalidate before dropping old pins. This is withdrawal,
 * never reverse GPUVA replay: later transactions may already refer to its nodes.
 */
int loonggpu_vm_bind_discard(struct loonggpu_vm_bind_ctx *ctx,
			    struct loonggpu_fence **prepared, bool hardware_access,
			    struct dma_fence *dependency, struct dma_fence **out_fence)
{
	struct loonggpu_vm *vm = ctx->vm;
	struct loonggpu_vm_undo *undo;
	int ret = -EIO;

	lockdep_assert_held_write(&vm->lock);
	*out_fence = NULL;
	if (WARN_ON_ONCE(!READ_ONCE(vm->banned)))
		return -EINVAL;
	if (!hardware_access || vm->rollback_failed)
		goto retain;
	ret = loonggpu_vm_update_dependency(vm, dependency, out_fence);
	if (ret)
		goto result;
	if (!ctx->withdrawal_cleared) {
		/* The ban and writer exclude new users. Snapshot all engines before
		 * editing; an unfinished old user must never turn into a lock wait. */
		mutex_lock(&vm->pt_lock);
		ret = loonggpu_vm_pending_use(vm, out_fence);
		mutex_unlock(&vm->pt_lock);
		if (ret) {
			if (ret > 0)
				ret = LOONGGPU_VM_UPDATE_WAIT;
			goto result;
		}
		list_for_each_entry(undo, &ctx->undo, node) {
			u64 addr = undo->old_va ? undo->pte_addr : undo->new_va[0]->base.va.addr;
			u64 range = undo->old_va ? undo->pte_range : undo->new_va[0]->base.va.range;

			ret = loonggpu_vm_pte_clear(vm, addr, range);
			if (ret)
				goto retain;
		}
		ctx->withdrawal_cleared = true;
	}
	ret = loonggpu_vm_flush_step(vm, &ctx->withdraw_op, prepared, NULL, out_fence,
					 true, LOONGGPU_VM_TICKET_LIMIT_SKIP);
result:
	if (ret > 0)
		return ret;
	if (ret)
		goto retain;
	loonggpu_vm_bind_commit(ctx);
	return 0;

retain:
	list_splice_tail_init(&ctx->undo, &vm->failed_bind);
	loonggpu_vm_bind_quarantine(vm);
	return ret;
}

static void loonggpu_vm_link_va(struct drm_gpuva *va, struct drm_gpuvm_bo *vm_bo)
{
	mutex_lock(&vm_bo->obj->gpuva.lock);
	drm_gpuva_link(va, vm_bo);
	mutex_unlock(&vm_bo->obj->gpuva.lock);
}

static int loonggpu_sm_step_map(struct drm_gpuva_op *op, void *priv)
{
	struct loonggpu_vm_bind_ctx *ctx = priv;
	struct drm_gem_object *obj = op->map.gem.obj;
	struct loonggpu_vm_gpuva *gpuva = ctx->new_va;
	const struct drm_gpuva_op_map *map = &ctx->prepared_map;
	struct drm_gpuvm_bo *vm_bo = ctx->map_vm_bo;
	struct loonggpu_vm_undo *undo = ctx->map_undo;

	lockdep_assert_held_write(&ctx->vm->lock);
	if (WARN_ON_ONCE(!gpuva || !undo || !vm_bo || !ctx->map_pin ||
			 map->gem.obj != obj || map->gem.offset != op->map.gem.offset ||
			 map->va.addr != op->map.va.addr || map->va.range != op->map.va.range))
		return -EINVAL;

	drm_gpuva_map(&ctx->vm->gpuvm, &gpuva->base, &op->map);
	if (WARN_ON_ONCE(gpuva->base.vm != &ctx->vm->gpuvm))
		return -EINVAL;

	drm_gpuvm_bo_extobj_add(vm_bo);
	loonggpu_vm_link_va(&gpuva->base, vm_bo);
	gpuva->pte_flags = ctx->pte_flags;
	gpuva->access_flags = ctx->access_flags;
	ctx->new_va = NULL;
	ctx->map_undo = NULL;
	gpuva->pin = ctx->map_pin;
	gpuva->bo_move_seq = loonggpu_bo_from_obj(obj)->move_seq;
	ctx->map_pin = NULL;
	undo->new_va[0] = gpuva;
	undo->pte_addr = gpuva->base.va.addr;
	undo->pte_range = gpuva->base.va.range;
	list_add_tail(&undo->node, &ctx->undo);
	return 0;
}

static int loonggpu_sm_step_remap(struct drm_gpuva_op *op, void *priv)
{
	struct loonggpu_vm_bind_ctx *ctx = priv;
	struct drm_gpuva_op_remap *r = &op->remap;
	struct drm_gpuva *unmap_va = r->unmap->va;
	struct loonggpu_vm_gpuva *old =
		container_of(unmap_va, struct loonggpu_vm_gpuva, base);
	struct loonggpu_bo *prev_bo = r->prev ?
		loonggpu_bo_from_obj(r->prev->gem.obj) : NULL;
	struct loonggpu_bo *next_bo = r->next ?
		loonggpu_bo_from_obj(r->next->gem.obj) : NULL;
	struct loonggpu_vm_gpuva *prev = NULL, *next = NULL;
	struct loonggpu_vm_undo *undo = &old->unmap_undo;
	bool prev_pinned = false, next_pinned = false;
	u64 unmap_start, unmap_range;
	int ret;

	lockdep_assert_held_write(&ctx->vm->lock);
	/* A VA can be removed only once before it is restored or committed. */
	memset(undo, 0, sizeof(*undo));
	/* Each survivor takes a pin; the journal keeps the old mapping's pin. */
	if (r->prev) {
		prev = ctx->prev_va;
		if (WARN_ON_ONCE(!prev || !prev_bo || !ctx->prev_pin)) {
			ret = -EINVAL;
			goto err_unpin;
		}
		loonggpu_vm_pin_attach(ctx->vm, prev_bo, ctx->prev_pin);
		prev->pin = ctx->prev_pin;
		ctx->prev_pin = NULL;
		prev_pinned = true;
	}
	if (r->next) {
		next = ctx->next_va;
		if (WARN_ON_ONCE(!next || !next_bo || !ctx->next_pin)) {
			ret = -EINVAL;
			goto err_unpin;
		}
		loonggpu_vm_pin_attach(ctx->vm, next_bo, ctx->next_pin);
		next->pin = ctx->next_pin;
		ctx->next_pin = NULL;
		next_pinned = true;
	}

	/* Base-page survivors keep their original translations and flags. */
	drm_gpuva_op_remap_to_unmap_range(r, &unmap_start, &unmap_range);

	drm_gpuva_remap(prev ? &prev->base : NULL, next ? &next->base : NULL, r);
	if (prev) {
		loonggpu_vm_link_va(&prev->base, unmap_va->vm_bo);
		prev->pte_flags = old->pte_flags;
		prev->bo_move_seq = old->bo_move_seq;
		prev->access_flags = old->access_flags;
		ctx->prev_va = NULL;
	}
	if (next) {
		loonggpu_vm_link_va(&next->base, unmap_va->vm_bo);
		next->pte_flags = old->pte_flags;
		next->bo_move_seq = old->bo_move_seq;
		next->access_flags = old->access_flags;
		ctx->next_va = NULL;
	}
	undo->old_va = old;
	undo->pte_addr = unmap_start;
	undo->pte_range = unmap_range;
	undo->new_va[0] = prev;
	undo->new_va[1] = next;
	list_add_tail(&undo->node, &ctx->undo);
	return 0;

err_unpin:
	if (next_pinned)
		loonggpu_vm_pin_remove(ctx->vm, &next->pin);
	if (prev_pinned)
		loonggpu_vm_pin_remove(ctx->vm, &prev->pin);
	return ret;
}

static int loonggpu_sm_step_unmap(struct drm_gpuva_op *op, void *priv)
{
	struct loonggpu_vm_bind_ctx *ctx = priv;
	struct drm_gpuva *va = op->unmap.va;
	struct loonggpu_vm_gpuva *old = container_of(va, struct loonggpu_vm_gpuva, base);
	struct loonggpu_vm_undo *undo = &old->unmap_undo;

	lockdep_assert_held_write(&ctx->vm->lock);
	memset(undo, 0, sizeof(*undo));

	drm_gpuva_unmap(&op->unmap);
	undo->old_va = old;
	undo->pte_addr = va->va.addr;
	undo->pte_range = va->va.range;
	list_add_tail(&undo->node, &ctx->undo);
	return 0;
}

static int loonggpu_vm_bo_validate(struct drm_gpuvm_bo *vm_bo,
				  struct drm_exec *exec);

static const struct drm_gpuvm_ops loonggpu_vm_ops = {
	.vm_free = loonggpu_vm_free,
	.vm_bo_validate = loonggpu_vm_bo_validate,
	.sm_step_map = loonggpu_sm_step_map,
	.sm_step_remap = loonggpu_sm_step_remap,
	.sm_step_unmap = loonggpu_sm_step_unmap,
};


/* I6: a VM is destroyed only after every bind fence signalled. */
static bool loonggpu_vm_idle(struct loonggpu_vm *vm)
{
	struct dma_resv *resv = vm->gpuvm.r_obj->resv;
	bool bind_idle, update_idle = true;
	int update_status;

	/*
	 * A bind that waits on an in-fence has not touched the page table yet,
	 * so the reservation object cannot tell destroy about it: the
	 * maintenance fence is not available until the update is submitted.  The
	 * in-flight count is what makes this check real, and it is what keeps a
	 * late bind from programming a vmid that destroy has already handed
	 * back to the pool.
	 */
	if (atomic_read(&vm->bind_inflight))
		return false;
#ifdef __KERNEL__
	if (loonggpu_vm_update_ticket_count(vm))
		return false;
	/* The update ticket callback can retire just before the producer
	 * consumes the single shared slot.  A signalled fence is safe to keep
	 * as the stale slot value, but an unsignalled one still owns the VMID
	 * and its command-port worker.  Reject the early idle observation before
	 * destroy can stop dispatch or return the VMID. */
	mutex_lock(&vm->pt_lock);
	if (vm->update_pending && vm->update_fence) {
		update_status = dma_fence_get_status(vm->update_fence);
		update_idle = update_status != 0;
	}
	mutex_unlock(&vm->pt_lock);
	if (!update_idle)
		return false;
#endif

	/* Request cleanup precedes signaling its independent completion. Keep
	 * that final window busy too; bind fences are not in the EXEC resv. */
	down_read(&vm->lock);
	bind_idle = !vm->mapping_fence || dma_fence_is_signaled(vm->mapping_fence);
	up_read(&vm->lock);
	if (!bind_idle)
		return false;

	return dma_resv_test_signaled(resv, DMA_RESV_USAGE_BOOKKEEP);
}

u32 loonggpu_vm_capacity(const struct loonggpu_device *adev)
{
	/* Logical VMs use positive registry IDs. Identity VMs also need a
	 * permanent slice and host slot. */
	u32 capacity = adev->vmid_mgr.host_limit - 1;

	return loonggpu_per_vmid ? INT_MAX :
		min_t(u32, capacity, LOONGGPU_VM_GART_SLICES);
}

/* Each fallback VM must own a distinct window in the shared VMID0 GART. */
static int loonggpu_vm_gart_slice_alloc(struct loonggpu_device *adev)
{
	unsigned int slice;

	for (slice = 0; slice < LOONGGPU_VM_GART_SLICES; slice++)
		if (!test_and_set_bit(slice, &adev->vm_gart_used))
			return slice;

	return -ENOSPC;
}

int loonggpu_vm_create_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct loonggpu_device *adev = to_loonggpu(dev);
	struct loonggpu_fpriv *fpriv = file->driver_priv;
	struct drm_loonggpu_vm_create *args = data;
	struct drm_gem_object *r_obj;
	struct loonggpu_vm *vm;
	u64 range, private_size;
	int id, ret;

	if (args->flags & ~LOONGGPU_VM_CREATE_KNOWN_FLAGS)
		return -EINVAL;
	if (args->pad || args->extensions)
		return -EINVAL;

	/* A closed VM whose normal retirement now succeeds can return scarce
	 * VMID/GART capacity. The live ioctl pins the device and module. */
	loonggpu_device_reap_retained(adev);

	range = (args->flags & DRM_LOONGGPU_VM_CREATE_LOW_VA) ?
		LOONGGPU_LOW_VA_RANGE : LOONGGPU_VA_RANGE;

	vm = kzalloc(sizeof(*vm), GFP_KERNEL);
	if (!vm)
		return -ENOMEM;

	vm->adev = adev;
	vm->file = file;
	INIT_LIST_HEAD(&vm->pt_list);
	INIT_LIST_HEAD(&vm->range_fences);
	vm->range_fence_count = 0;
	INIT_LIST_HEAD(&vm->pt_reserved);
	INIT_LIST_HEAD(&vm->pt_free_pending);
	INIT_LIST_HEAD(&vm->pins);
	INIT_LIST_HEAD(&vm->failed_bind);
	atomic_set(&vm->bind_inflight, 0);
	INIT_LIST_HEAD(&vm->tickets);
	spin_lock_init(&vm->tickets_lock);
	atomic_set(&vm->ticket_count, 0);
	atomic64_set(&vm->ticket_seq, 0);
#ifdef __KERNEL__
	INIT_LIST_HEAD(&vm->update_tickets);
	spin_lock_init(&vm->update_tickets_lock);
	vm->update_context = dma_fence_context_alloc(1);
	atomic64_set(&vm->update_ticket_seq, 0);
	atomic_set(&vm->update_ticket_count, 0);
	init_waitqueue_head(&vm->update_tickets_wait);
	mutex_init(&vm->update_mutex);
	spin_lock_init(&vm->consumed_gen_lock);
#endif
	init_rwsem(&vm->lock);
	mutex_init(&vm->pt_lock);
	mutex_init(&vm->pins_lock);
	ret = loonggpu_vm_bind_init(vm);
	if (ret) {
		kfree(vm);
		return ret;
	}
	/* No engine has installed this VM's directory yet, and its tables are
	 * empty: the first job must program and invalidate before it runs. */
	vm->vmid_programmed = -1;
	vm->needs_flush = true;
	vm->pt_gen++;
#ifdef __KERNEL__
	vm->invalidated_gen = 0;
#endif

	vm->gart_identity = !loonggpu_per_vmid;
	vm->gart_slice = -1;
	if (vm->gart_identity) {
		vm->gart_slice = loonggpu_vm_gart_slice_alloc(adev);
		if (vm->gart_slice < 0) {
			loonggpu_vm_bind_fini(vm);
			kfree(vm);
			return -ENOSPC;
		}
		vm->gart_base = LOONGGPU_VM_GART_BASE +
				vm->gart_slice * LOONGGPU_VM_GART_SLICE;
	}
	if (vm->gart_identity)
		vm->vmid = loonggpu_vmid_alloc(&adev->vmid_mgr);
	if (vm->vmid < 0) {
		dev_dbg(adev->drm.dev, "all %u host VMIDs in use (%d retained)\n",
			adev->vmid_mgr.host_limit - 1, atomic_read(&adev->vmid_mgr.leaked));
		ret = vm->vmid;
		if (vm->gart_slice >= 0)
			clear_bit(vm->gart_slice, &adev->vm_gart_used);
		loonggpu_vm_bind_fini(vm);
		kfree(vm);
		return ret;
	}
#ifdef __KERNEL__
	vm->owner_epoch = atomic64_inc_return(&adev->vmid_owner_epoch);
#endif

	ret = loonggpu_vm_root_create(vm);
	if (ret) {
		loonggpu_vmid_free(&adev->vmid_mgr, vm->vmid);
		if (vm->gart_slice >= 0)
			clear_bit(vm->gart_slice, &adev->vm_gart_used);
		loonggpu_vm_bind_fini(vm);
		kfree(vm);
		return ret;
	}

	/*
	 * This dummy GEM supplies the VM's reservation object. It does not
	 * change mapped BOs' reservations: our TTM BOs keep their own resv,
	 * and imported BOs use the dma-buf reservation.
	 */
	r_obj = drm_gpuvm_resv_object_alloc(dev);
	if (!r_obj) {
		loonggpu_vmid_free(&adev->vmid_mgr, vm->vmid);
		loonggpu_vm_pt_bo_free(vm->root_bo);
		if (vm->gart_slice >= 0)
			clear_bit(vm->gart_slice, &adev->vm_gart_used);
		loonggpu_vm_bind_fini(vm);
		kfree(vm);
		return -ENOMEM;
	}

	/* One native MQ per LG200 VM: ring, byte indices and completion. */
	private_size = !vm->gart_identity && adev->family == LOONGGPU_FAMILY_LG200 ?
		       LOONGGPU_MQ_SIZE : 0;
	if (vm->gart_identity)
		range = LOONGGPU_VM_GART_SLICE;
	drm_gpuvm_init(&vm->gpuvm, "loonggpu-vm",
		       DRM_GPUVM_IMMEDIATE_MODE | DRM_GPUVM_RESV_PROTECTED,
		       dev, r_obj, 0, range, private_size ? range - private_size : 0,
		       private_size, &loonggpu_vm_ops);
	/* drm_gpuvm_init took its own reference. */
	drm_gem_object_put(r_obj);

#ifdef __KERNEL__
	/* Keep command-port operations ordered per VM while retaining the
	 * device-wide command-port mutex as the hardware serialization point. */
	vm->update_wq = alloc_workqueue("loonggpu-vm-update",
					WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!vm->update_wq) {
		loonggpu_vmid_free(&adev->vmid_mgr, vm->vmid);
		drm_gpuvm_put(&vm->gpuvm);
		return -ENOMEM;
	}
#endif

	/*
	 * VA contract: a client VA v < va_size is translated by the GPU as
	 * va_gpu_base + v.
	 *
	 * The default mode is per-VMID client page tables: va_gpu_base is 0,
	 * va_size is the user VA span, below the reserved node and client VA == GPU address.
	 *
	 * The bring-up fallback (per_vmid=0) uses the flat VMID0 GART window:
	 * va_gpu_base is the window's GART base, never zero (zero would collide
	 * with the kernel GART range), and a client must not map outside
	 * [0, va_size).
	 */
	args->va_gpu_base = vm->gart_identity ? vm->gart_base : 0;
	args->va_size = range - private_size;

	mutex_lock(&fpriv->vm_lock);
	id = idr_alloc(&fpriv->vm_ids, vm, 1, 0, GFP_KERNEL);
	if (id >= 0) {
		vm->id = id;
		ret = loonggpu_vm_register_vmid(adev, vm);
		if (ret) {
			idr_remove(&fpriv->vm_ids, id);
			id = ret;
		} else {
			args->vm_id = id;
		}
	}
	mutex_unlock(&fpriv->vm_lock);
	if (id < 0) {
		loonggpu_vmid_free(&adev->vmid_mgr, vm->vmid);
#ifdef __KERNEL__
		destroy_workqueue(vm->update_wq);
		vm->update_wq = NULL;
#endif
		drm_gpuvm_put(&vm->gpuvm);
		return id;
	}

	return 0;
}

/*
 * Submission tickets.
 *
 * A VM hands a job to the ring and the engine may still be walking that VM's
 * page tables and reading its buffers for a while after the job's fence
 * signals - and, more importantly, the job cannot be assumed to have finished
 * at all when the VM is torn down.  The reference orders teardown with the
 * pages' reservation objects. Submission-time GPUVM/resv fences also track
 * queued work; mapped BOs retain separate reservations. The ticket list is
 * transitional teardown bookkeeping, not proof of DMA retirement.
 *
 * The wait is bounded: an unbounded wait in a close path is how a task ends up
 * unkillable in D state, and the timeout is reported instead of freeing page
 * tables the engine may still walk.
 */
/*
 * Read one VM's lifecycle facts.  The object is pinned before the collection
 * lock is dropped so a concurrent destroy cannot turn this into a
 * use-after-free. The lock keeps the lifecycle state and its permanent
 * error coherent. The most recent operation failure ID is independent.
 */
int loonggpu_vm_query_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *file)
{
	struct loonggpu_fpriv *fpriv = file->driver_priv;
	struct drm_loonggpu_vm_query *args = data;
	struct loonggpu_vm *vm;
	unsigned long flags;

	if (args->extensions)
		return -EINVAL;

	mutex_lock(&fpriv->vm_lock);
	vm = idr_find(&fpriv->vm_ids, args->vm_id);
	if (!vm) {
		mutex_unlock(&fpriv->vm_lock);
		return -ENOENT;
	}
	drm_gpuvm_get(&vm->gpuvm);
	mutex_unlock(&fpriv->vm_lock);

	spin_lock_irqsave(&vm->tickets_lock, flags);
	args->state = vm->state;
	args->reason = (__s32)loonggpu_vm_dead_reason(vm);
	args->last_error = (__s32)loonggpu_vm_last_error(vm);
	args->last_op_id = READ_ONCE(vm->last_error_op);
	spin_unlock_irqrestore(&vm->tickets_lock, flags);
	args->extensions = 0;

	drm_gpuvm_put(&vm->gpuvm);
	return 0;
}

static void loonggpu_vm_ticket_unlink(struct loonggpu_vm_ticket *t)
{
	lockdep_assert_held(&t->vm->tickets_lock);
	if (!list_empty(&t->node)) {
		list_del_init(&t->node);
		atomic_dec(&t->vm->ticket_count);
	}
}

static void loonggpu_vm_ticket_cb(struct dma_fence *fence,
				 struct dma_fence_cb *cb)
{
	struct loonggpu_vm_ticket *t =
		container_of(cb, struct loonggpu_vm_ticket, cb);
	unsigned long flags;

	spin_lock_irqsave(&t->vm->tickets_lock, flags);
	loonggpu_vm_ticket_unlink(t);
	spin_unlock_irqrestore(&t->vm->tickets_lock, flags);
}

/* The job owns the ticket, GPUVM and completion until ticket_fini. */
int loonggpu_vm_ticket_admit(struct loonggpu_vm_ticket *t,
			     struct loonggpu_vm *vm, struct dma_fence *done)
{
	unsigned long flags;
	int ret;

	lockdep_assert_held(&vm->lock);
	spin_lock_irqsave(&vm->tickets_lock, flags);
	if (vm->state != LOONGGPU_VM_STATE_LIVE) {
		spin_unlock_irqrestore(&vm->tickets_lock, flags);
		return -ENOENT;
	}
	t->vm = vm;
	t->fence = done;
	t->seq = atomic64_inc_return(&vm->ticket_seq);
	list_add_tail(&t->node, &vm->tickets);
	atomic_inc(&vm->ticket_count);
	spin_unlock_irqrestore(&vm->tickets_lock, flags);
	ret = dma_fence_add_callback(done, &t->cb, loonggpu_vm_ticket_cb);
	if (WARN_ON_ONCE(ret)) {
		/* The submitting thread still owns the unpublished out fence. */
		loonggpu_vm_ticket_cb(done, &t->cb);
		t->fence = NULL;
	}
	return ret;
}

void loonggpu_vm_ticket_fini(struct loonggpu_vm_ticket *t)
{
	/* Join the callback before dropping either the job or its VM. A
	 * refused admission never armed it. */
	if (t->fence && dma_fence_remove_callback(t->fence, &t->cb))
		loonggpu_vm_ticket_cb(t->fence, &t->cb);
}

void loonggpu_vm_ticket_issue(struct loonggpu_vm_ticket *ticket)
{
	/* Dispatch and permanent admission shutdown serialize on pt_lock.
	 * Once shutdown has passed that mutex, issued can no longer change. */
	lockdep_assert_held(&ticket->vm->pt_lock);
	WRITE_ONCE(ticket->issued, true);
}

int loonggpu_vm_wait_tickets(struct loonggpu_vm *vm, unsigned long timeout)
{
	unsigned long deadline = jiffies + timeout;

	if (!vm)
		return 0;

	for (;;) {
		struct loonggpu_vm_ticket *t;
		struct dma_fence *fence = NULL;
		unsigned long flags, left;
		int remaining;

		/* A callback decrements before unlocking its last VM access. Seeing
		 * zero without this lock does not yet permit freeing that lock/VM. */
		spin_lock_irqsave(&vm->tickets_lock, flags);
		remaining = atomic_read(&vm->ticket_count);
		t = list_first_entry_or_null(&vm->tickets,
					     struct loonggpu_vm_ticket, node);
		/* Close has barred dispatch under pt_lock. A queued job can
		 * still await an external dependency in scheduler kill work,
		 * but it can never issue DMA. The job retains its VM and
		 * callback across VMID reuse until its own output is terminal. */
		if (t && READ_ONCE(vm->banned) && !READ_ONCE(t->issued)) {
			loonggpu_vm_ticket_unlink(t);
			spin_unlock_irqrestore(&vm->tickets_lock, flags);
			cond_resched();
			continue;
		}
		if (t)
			fence = dma_fence_get(t->fence);
		spin_unlock_irqrestore(&vm->tickets_lock, flags);

		if (!fence)
			return remaining;

		left = time_after(deadline, jiffies) ? deadline - jiffies : 0;
		if (!left) {
			dma_fence_put(fence);
			/*
			 * Returning the count is the contract: the callback for
			 * each remaining ticket still runs in interrupt context
			 * and touches this VM, so a caller that frees the VM after
			 * a timed-out wait turns a slow submission into a
			 * use-after-free in the interrupt path.
			 */
			dev_err(vm->adev->drm.dev,
				"VM %u: %d submission(s) still in flight after %lu ms\n",
				vm->id, remaining,
				(unsigned long)jiffies_to_msecs(timeout));
			return remaining;
		}

		dma_fence_wait_timeout(fence, false, left);
		dma_fence_put(fence);

		/*
		 * The fence can be signalled before its callback has run, and then
		 * dma_fence_wait_timeout() returns immediately while the ticket is
		 * still counted: looping on that spins a core for the rest of the
		 * timeout.  If the count did not move, sleep a tick instead.
		 */
		if (atomic_read(&vm->ticket_count) >= remaining)
			usleep_range(50, 200);

		if (time_after(jiffies, deadline)) {
			/* The timeout path may also observe the final callback's zero. */
			spin_lock_irqsave(&vm->tickets_lock, flags);
			remaining = atomic_read(&vm->ticket_count);
			spin_unlock_irqrestore(&vm->tickets_lock, flags);
			if (remaining)
				dev_err(vm->adev->drm.dev,
					"VM %u: %d submission(s) still in flight after %lu ms\n",
					vm->id, remaining,
					(unsigned long)jiffies_to_msecs(timeout));
			return remaining;
		}
	}
}

/* The ticket lock serializes the drain with final EXEC admission and fault IRQs.
 * Jobs accepted before DRAINING can still run until dispatch is withdrawn. */
static void loonggpu_vm_begin_drain(struct loonggpu_vm *vm)
{
	unsigned long flags;

	spin_lock_irqsave(&vm->tickets_lock, flags);
	if (vm->state == LOONGGPU_VM_STATE_LIVE)
		WRITE_ONCE(vm->state, LOONGGPU_VM_STATE_DRAINING);
	spin_unlock_irqrestore(&vm->tickets_lock, flags);
}

/* Serialize the last possible kick with close, destroy or unplug. */
void loonggpu_vm_stop_dispatch(struct loonggpu_vm *vm)
{
	mutex_lock(&vm->pt_lock);
	loonggpu_vm_begin_drain(vm);
	WRITE_ONCE(vm->banned, true);
	mutex_unlock(&vm->pt_lock);
}

static void loonggpu_vm_drain_error(struct loonggpu_vm *vm, int error)
{
	unsigned long flags;

	spin_lock_irqsave(&vm->tickets_lock, flags);
	if (vm->state == LOONGGPU_VM_STATE_DRAINING)
		WRITE_ONCE(vm->last_error, error);
	spin_unlock_irqrestore(&vm->tickets_lock, flags);
}

int loonggpu_vm_destroy_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	struct loonggpu_fpriv *fpriv = file->driver_priv;
	struct drm_loonggpu_vm_destroy *args = data;
	struct loonggpu_vm *vm;
	int ret;

	if (args->pad || args->extensions)
		return -EINVAL;

	mutex_lock(&fpriv->vm_lock);
	vm = idr_find(&fpriv->vm_ids, args->vm_id);
	if (!vm) {
		mutex_unlock(&fpriv->vm_lock);
		return -ENOENT;
	}
	/* Own the object before dropping the collection lock. Even the idle
	 * check can wait for a VM writer; neither it nor the PT ban may block
	 * lookups and destruction of independent VMs in this file. A competing
	 * destroy may remove/reuse the ID; recheck its identity below. */
	drm_gpuvm_get(&vm->gpuvm);
	mutex_unlock(&fpriv->vm_lock);

	/* Queue creation holds admission while reserving a logical MQ user and
	 * while checking LIVE. A busy destroy must leave the VM usable. An
	 * owner left by the last close may retry its normal withdrawal here.
	 */
	mutex_lock(&vm->bind_admission_lock);
	if (vm->mq_users || (vm->mq_claimed && loonggpu_cpipe_retire(vm))) {
		mutex_unlock(&vm->bind_admission_lock);
		drm_gpuvm_put(&vm->gpuvm);
		return -EBUSY;
	}
	loonggpu_vm_begin_drain(vm);
	mutex_unlock(&vm->bind_admission_lock);
	/* I6: refuse an outstanding bind fence without waiting on that fence. */
	if (atomic_read(&vm->ticket_count) || !loonggpu_vm_idle(vm)) {
		ret = -EBUSY;
		goto out_put;
	}
	loonggpu_vm_stop_dispatch(vm);

	/*
	 * Drain the ring and wait for everything this VM has already handed to
	 * it, *before* anything is removed.  Each outstanding ticket's callback
	 * runs in interrupt context and touches this VM, so freeing it after a
	 * timeout would be a use-after-free in the interrupt path - and freeing
	 * the page tables under a submission that is still on its way is the
	 * cross-VM corruption the review describes.
	 */
	ret = loonggpu_vm_wait_idle(vm);
	if (ret)
		goto out_put;
	if (loonggpu_vm_wait_tickets(vm,
				     msecs_to_jiffies(LOONGGPU_VM_TICKET_WAIT_MS))) {
		dev_err(vm->adev->drm.dev,
			"VM %u: refusing to destroy while submissions are in flight\n",
			vm->id);
		ret = -EBUSY;
		goto out_put;
	}
#ifdef __KERNEL__
	if (loonggpu_vm_update_wait_tickets(vm,
				   msecs_to_jiffies(LOONGGPU_VM_TICKET_WAIT_MS))) {
		dev_err(vm->adev->drm.dev,
			"VM %u: refusing to destroy while update operations are in flight\n",
			vm->id);
		ret = -EBUSY;
		goto out_put;
	}
#endif

	/* Ban plus the lookup reference excludes new bind admission and keeps
	 * this VM alive. Serialize competing destroy callers on the VM, not on
	 * the file's collection: withdrawal can wait for hardware or allocation.
	 * No reset/VM/reservation lock is held while acquiring this mutex. */
	mutex_lock(&vm->bind_admission_lock);
	ret = loonggpu_vm_bind_drain(vm);
	if (ret)
		goto out_admission;

	mutex_lock(&fpriv->vm_lock);
	if (idr_find(&fpriv->vm_ids, args->vm_id) != vm) {
		mutex_unlock(&fpriv->vm_lock);
		ret = -ENOENT;
		goto out_admission;
	}
	mutex_unlock(&fpriv->vm_lock);
	/* The IDR owner remains installed until withdrawal succeeds. Another
	 * destroy of this VM must pass the same admission lock and recheck its
	 * IDR identity; other VMs may still be looked up or created meanwhile. */
	ret = loonggpu_vm_unmap_all(vm);
	if (ret)
		goto out_admission;
	mutex_lock(&fpriv->vm_lock);
	idr_remove(&fpriv->vm_ids, args->vm_id);
	mutex_unlock(&fpriv->vm_lock);

	loonggpu_vm_unregister_vmid(vm->adev, vm);
	loonggpu_vmid_free(&vm->adev->vmid_mgr, vm->vmid);
	drm_gpuvm_put(&vm->gpuvm); /* IDR ownership. */
	ret = 0;
out_admission:
	mutex_unlock(&vm->bind_admission_lock);
out_put:
	if (ret)
		loonggpu_vm_drain_error(vm, ret);
	drm_gpuvm_put(&vm->gpuvm); /* Lookup reference. */
	return ret;
}

void loonggpu_vm_close_all(struct loonggpu_fpriv *fpriv)
{
	struct loonggpu_vm *vm;
	const char *stage;
	int id, ret;

	idr_for_each_entry(&fpriv->vm_ids, vm, id) {
		/*
		 * Same ordering as destroy: ban before the waits (a queued job is
		 * invisible to them), and only then drain and empty the tables.
		 */
		/* No file-wide lock: serialize the removal stop pass on this VM. */
		mutex_lock(&vm->bind_admission_lock);
		loonggpu_vm_stop_dispatch(vm);
		stage = "bind";
		ret = loonggpu_vm_bind_drain(vm);
		if (!ret) {
			stage = "use";
			ret = loonggpu_vm_wait_idle(vm);
		}
		if (!ret) {
			stage = "tickets";
			ret = loonggpu_vm_wait_tickets(vm,
					 msecs_to_jiffies(LOONGGPU_VM_TICKET_WAIT_MS));
		}
#ifdef __KERNEL__
		if (!ret) {
			stage = "update-tickets";
			ret = loonggpu_vm_update_wait_tickets(vm,
					 msecs_to_jiffies(LOONGGPU_VM_TICKET_WAIT_MS));
		}
#endif
		if (!ret) {
			stage = "unmap";
			ret = loonggpu_vm_unmap_all(vm);
		}
		if (ret) {
			/*
			 * There is no caller to refuse here (the file is going
			 * away), so retain the VM: a failed/unfinished hardware fence
			 * is not DMA retirement, and outstanding ticket callbacks can
			 * still touch it. Recovery must prove quiescence before these
			 * pages and the VMID can be reclaimed.
			 */
			/* Publish the retained owner atomically with the device pin and
			 * accounting, excluding the reaper's final device-pin release. */
			mutex_lock(&vm->adev->file_lock);
			loonggpu_device_retain_dma(vm->adev);
			vm->retained_stage = stage;
			vm->retained_error = ret;
			loonggpu_vm_drain_error(vm, ret < 0 ? ret : -EBUSY);
			/* Transfer the IDR's reference to the retained VMID entry. */
			WRITE_ONCE(vm->retained, true);
			dev_err(vm->adev->drm.dev,
				"VM %u: retaining tables/VMID after failed retirement (%d), %d tickets\n",
				vm->id, ret, atomic_read(&vm->ticket_count));
			/* Its VMID stays allocated with it; count it so an exhausted
			 * pool later reads as a consequence, not a mystery. */
			atomic_inc(&vm->adev->vmid_mgr.leaked);
			/* Reaping can drop the transferred owner after file_lock is
			 * released; finish every VM access before that publication. */
			mutex_unlock(&vm->bind_admission_lock);
			mutex_unlock(&vm->adev->file_lock);
			continue;
		}
		loonggpu_vm_unregister_vmid(vm->adev, vm);
		loonggpu_vmid_free(&vm->adev->vmid_mgr, vm->vmid);
		mutex_unlock(&vm->bind_admission_lock);
		drm_gpuvm_put(&vm->gpuvm);
	}
	idr_destroy(&fpriv->vm_ids);
}

/* Called by a live, unplug-guarded file or bound-device worker.
 * Never wait for an external producer or clear an error to make progress.
 * Successful normal withdrawal is the only route to releasing the orphan.
 * Collection locks cover lookup/publication only. Per-VM admission serializes
 * withdrawal with another reaper and the removal stop pass. */
void loonggpu_vm_reap_retained(struct loonggpu_device *adev)
{
	unsigned long id = 0;
	unsigned int live = 0;

	if (!atomic_read(&adev->vmid_mgr.leaked))
		return;

	for (;;) {
		struct loonggpu_vm *vm;
		unsigned int ring;
		int ret;

		mutex_lock(&adev->file_lock);
		vm = loonggpu_vm_next_owner(adev, &id, &live);
		mutex_unlock(&adev->file_lock);
		if (!vm)
			break;

		/* A busy VM must not delay this pass over other retained VMs. */
		if (!mutex_trylock(&vm->bind_admission_lock))
			goto put;
		/* Another reaper may have retired this lookup before we got here;
		 * its numerical VMID could already belong to a different VM. */
		if (!READ_ONCE(vm->retained))
			goto next;
		if (!READ_ONCE(vm->banned) || !loonggpu_vm_idle(vm))
			goto next;
		mutex_lock(&vm->pt_lock);
		ret = vm->rollback_failed ? -EIO : 0;
		for (ring = 0; !ret && ring < LOONGGPU_RING_COUNT; ring++) {
			if (vm->last_use[ring]) {
				ret = dma_fence_get_status(vm->last_use[ring]);
				ret = ret > 0 ? 0 : ret ?: -EBUSY;
			}
		}
		mutex_unlock(&vm->pt_lock);
		if (ret || loonggpu_vm_wait_tickets(vm, 0))
			goto next;
		/* Drain the embedded work tail even after completion/counts retired. */
		ret = loonggpu_vm_bind_drain(vm);
		if (!ret)
			ret = loonggpu_vm_wait_idle(vm);
		if (!ret)
			ret = loonggpu_vm_unmap_all(vm);
		if (ret)
			goto next;

		/* Diagnostic readers hold file_lock through their put. Keep the
		 * retained owner until they finish, so read-only diagnostics can
		 * never perform the final VM/TTM destruction. */
		mutex_lock(&adev->file_lock);
		loonggpu_vm_unregister_vmid(adev, vm);
		loonggpu_vmid_free(&adev->vmid_mgr, vm->vmid);
		WRITE_ONCE(vm->retained, false);
		atomic_dec(&adev->vmid_mgr.leaked);
		mutex_unlock(&adev->file_lock);
		drm_gpuvm_put(&vm->gpuvm); /* Former file/retained owner. */
next:
		mutex_unlock(&vm->bind_admission_lock);
put:
		drm_gpuvm_put(&vm->gpuvm); /* Stable registry lookup. */
	}
}

struct loonggpu_vm *loonggpu_vm_lookup(struct loonggpu_fpriv *fpriv, u32 id)
{
	struct loonggpu_vm *vm;

	mutex_lock(&fpriv->vm_lock);
	vm = idr_find(&fpriv->vm_ids, id);
	if (vm)
		drm_gpuvm_get(&vm->gpuvm);
	mutex_unlock(&fpriv->vm_lock);

	return vm;
}

/*
 * Count capture under the IDR lookup lock while acquiring a stable reference.
 * Destroy's initial idle gate observes existing captures. A later capture may
 * race that gate, but ban plus bind_admission_lock excludes its publication:
 * admission rechecks banned before touching mappings. The lookup reference
 * preserves the old VM even if destroy has removed/reused its numeric ID.
 */
struct loonggpu_vm *loonggpu_vm_lookup_bind(struct loonggpu_fpriv *fpriv, u32 id)
{
	struct loonggpu_vm *vm;

	mutex_lock(&fpriv->vm_lock);
	vm = idr_find(&fpriv->vm_ids, id);
	if (vm && loonggpu_vm_state(vm) != LOONGGPU_VM_STATE_LIVE)
		vm = NULL;
	if (vm) {
		drm_gpuvm_get(&vm->gpuvm);
		atomic_inc(&vm->bind_inflight);
	}
	mutex_unlock(&fpriv->vm_lock);

	return vm;
}

/*
 * Is [addr, addr + range) fully covered by mappings with the requested access?
 * Access intent is software metadata, not a claim of hardware NX. EXEC uses
 * this to reject an indirect buffer whose VA was never bound (or was unmapped):
 * the pipe would otherwise fetch from a hole, stall until the job timeout and
 * force a reset instead of returning -EINVAL to the caller.
 */
bool loonggpu_vm_range_has_access(struct loonggpu_vm *vm, u64 addr,
					u64 range, u32 access_flags)
{
	struct drm_gpuva *va;
	u64 end = addr + range;

	lockdep_assert_held(&vm->lock);
	if (!range || end < addr)
		return false;

	/* Adjacent mappings may cover one IB; a hole or reserved VA cannot. */
	drm_gpuvm_for_each_va_range(va, &vm->gpuvm, addr, end) {
		struct loonggpu_vm_gpuva *mapping;

		if (!va->gem.obj || va->va.addr > addr)
			return false;
		mapping = container_of(va, struct loonggpu_vm_gpuva, base);
		if ((mapping->access_flags & access_flags) != access_flags)
			return false;
		addr = va->va.addr + va->va.range;
		if (addr >= end)
			return true;
	}
	return false;
}

bool loonggpu_vm_range_mapped(struct loonggpu_vm *vm, u64 addr, u64 range)
{
	return loonggpu_vm_range_has_access(vm, addr, range, 0);
}

void loonggpu_vm_ib_fini(struct loonggpu_vm_ib_snapshot *snapshot)
{
	u32 i;

	if (snapshot->inline_bo)
		drm_gem_object_put(&snapshot->inline_bo->tbo.base);
	if (snapshot->pages) {
		for (i = 0; i < snapshot->page_count; i++)
			if (snapshot->pages[i].bo)
				drm_gem_object_put(&snapshot->pages[i].bo->tbo.base);
		if (snapshot->pages != &snapshot->first_page)
			kvfree(snapshot->pages);
	}
	memset(snapshot, 0, sizeof(*snapshot));
}

int loonggpu_vm_ib_check(struct loonggpu_vm *vm,
			const struct loonggpu_vm_ib_snapshot *snapshot)
{
	u32 i;

	lockdep_assert_held(&vm->lock);
	lockdep_assert_held(&vm->pt_lock);
	if (!snapshot->pages || !snapshot->page_count)
		return -EINVAL;
	for (i = 0; i < snapshot->page_count; i++) {
		const struct loonggpu_vm_ib_page *page = &snapshot->pages[i];
		u64 va = snapshot->addr + (u64)i * LOONGGPU_PAGE_SIZE;
		u64 expected;

		if (!page->bo)
			return -EINVAL;
		/* Never resolve through a newer logical VA tree. A compatible
		 * migration keeps this object/offset/permission tuple while its
		 * backing address changes. The capture-time PTE is diagnostic only.
		 */
		expected = loonggpu_vm_bo_pte(page->bo, page->offset, page->pte_flags);
		if (!expected || loonggpu_vm_read_pte(vm, va) != expected)
			return -EINVAL;
	}
	return 0;
}

/* No installed-PTE requirement for a newer, pending logical mapping view. */
int loonggpu_vm_ib_capture(struct loonggpu_vm *vm, u64 addr, u32 size_dw,
			  struct loonggpu_vm_ib_snapshot *snapshot)
{
	struct drm_gpuva *va;
	u64 bytes = (u64)size_dw * sizeof(u32);
	u32 i;
	int ret = 0;

	lockdep_assert_held(&vm->lock);
	if (WARN_ON_ONCE(snapshot->pages || snapshot->inline_bo))
		return -EINVAL;
	if (!size_dw || size_dw > LOONGGPU_VM_IB_MAX_DW ||
	    (addr & (LOONGGPU_PAGE_SIZE - 1)) ||
	    !loonggpu_vm_range_has_access(vm, addr, bytes,
					 DRM_LOONGGPU_VM_BIND_EXEC))
		return -EINVAL;

	snapshot->addr = addr;
	snapshot->size_dw = size_dw;
	snapshot->page_count = DIV_ROUND_UP_ULL(bytes, LOONGGPU_PAGE_SIZE);
	snapshot->pages = snapshot->page_count == 1 ? &snapshot->first_page :
		kvcalloc(snapshot->page_count, sizeof(*snapshot->pages), GFP_KERNEL);
	if (!snapshot->pages) {
		ret = -ENOMEM;
		goto err;
	}

	mutex_lock(&vm->pt_lock);
	for (i = 0; i < snapshot->page_count; i++) {
		struct loonggpu_vm_ib_page *page = &snapshot->pages[i];
		struct loonggpu_vm_gpuva *mapping;
		struct loonggpu_bo *bo;
		u64 relative = (u64)i * LOONGGPU_PAGE_SIZE;
		u64 page_va = addr + relative;
		u64 span = min_t(u64, bytes - relative, LOONGGPU_PAGE_SIZE);
		u64 offset;

		va = loonggpu_vm_va_find(vm, page_va);
		if (!va || !va->gem.obj) {
			ret = -EINVAL;
			break;
		}
		bo = loonggpu_bo_from_obj(va->gem.obj);
		offset = va->gem.offset + (page_va - va->va.addr);
		if (offset < va->gem.offset || offset > bo->size || span > bo->size - offset) {
			ret = -EINVAL;
			break;
		}
		mapping = container_of(va, struct loonggpu_vm_gpuva, base);
		page->pte_flags = mapping->pte_flags;
		page->offset = offset;
		page->pte_at_capture = loonggpu_vm_bo_pte(bo, offset, page->pte_flags);
		if (!page->pte_at_capture) {
			ret = -EINVAL;
			break;
		}
		drm_gem_object_get(va->gem.obj);
		page->bo = bo;
	}
	/* Preserve immediate rejection when this logical generation is installed. */
	if (!ret && vm->mapping_seq == vm->installed_seq)
		ret = loonggpu_vm_ib_check(vm, snapshot);
	mutex_unlock(&vm->pt_lock);
	if (ret)
		goto err;

	va = drm_gpuva_find(&vm->gpuvm, addr, bytes);
	if (va && va->gem.obj) {
		struct loonggpu_bo *bo = loonggpu_bo_from_obj(va->gem.obj);
		u64 offset = va->gem.offset + (addr - va->va.addr);

		if (offset < va->gem.offset || offset > bo->size || bytes > bo->size - offset) {
			ret = -EINVAL;
			goto err;
		}
		drm_gem_object_get(va->gem.obj);
		snapshot->inline_bo = bo;
		snapshot->inline_offset = offset;
	}
	return 0;
err:
	loonggpu_vm_ib_fini(snapshot);
	return ret;
}

/*
 * Capture the scoped GPUVA set under the VM reader. Logical rollback can
 * mutate the tree without holding the root reservation. The retained VM_BO
 * references keep the objects alive while drm_exec waits with no VM locks.
 */
static int loonggpu_vm_lock_scope(struct loonggpu_vm *vm,
				  struct drm_gpuvm_exec *vm_exec,
				  const struct loonggpu_vm_exec_scope *scope)
{
	struct drm_gpuvm_bo **objects = NULL;
	size_t capacity = 0;
	struct drm_gpuva *va;
	int ret;

	for (;;) {
		size_t count = 0, index = 0;
		u64 logical, installed;
		bool cleanup = false;

		ret = down_read_killable(&vm->lock);
		if (ret)
			break;
		logical = vm->mapping_seq;
		installed = vm->installed_seq;
		for (u32 i = 0; i < scope->count; i++)
			drm_gpuvm_for_each_va_range(va, &vm->gpuvm, scope->ranges[i].addr,
				scope->ranges[i].addr + scope->ranges[i].range)
				if (va->vm_bo)
					count++;

		if (count > capacity) {
			up_read(&vm->lock);
			kvfree(objects);
			objects = kvmalloc_array(count, sizeof(*objects), GFP_KERNEL);
			if (!objects)
				return -ENOMEM;
			capacity = count;
			continue;
		}
		for (u32 i = 0; i < scope->count; i++)
			drm_gpuvm_for_each_va_range(va, &vm->gpuvm, scope->ranges[i].addr,
				scope->ranges[i].addr + scope->ranges[i].range)
				if (va->vm_bo)
					objects[index++] = drm_gpuvm_bo_get(va->vm_bo);
		up_read(&vm->lock);

		drm_exec_init(&vm_exec->exec, vm_exec->flags, 0);
		drm_exec_until_all_locked(&vm_exec->exec) {
			/* The root owns the private BOOKKEEP fence. */
			ret = drm_gpuvm_prepare_vm(vm_exec->vm, &vm_exec->exec,
						   vm_exec->num_fences);
			drm_exec_retry_on_contention(&vm_exec->exec);
			if (ret)
				break;
			for (index = 0; index < count; index++) {
				ret = drm_exec_prepare_obj(&vm_exec->exec, objects[index]->obj,
							   vm_exec->num_fences);
				drm_exec_retry_on_contention(&vm_exec->exec);
				if (ret)
					break;
			}
			if (ret)
				break;
		}
		if (!ret) {
			for (index = 0; index < count; index++) {
				ret = loonggpu_vm_bo_validate(objects[index], &vm_exec->exec);
				if (ret)
					break;
			}
		}
		if (!ret && mutex_trylock(&vm->bind_admission_lock)) {
			if (down_read_trylock(&vm->lock)) {
				/* Cancel can restore a tree without changing the issued
				 * mapping sequence. Its installed sequence still advances. */
				if (logical == vm->mapping_seq && installed == vm->installed_seq) {
					for (index = 0; index < count; index++)
						drm_gpuvm_bo_put(objects[index]);
					kvfree(objects);
					return 0;
				}
				up_read(&vm->lock);
			}
			mutex_unlock(&vm->bind_admission_lock);
		}
		drm_gpuvm_exec_unlock(vm_exec);
		for (index = 0; index < count; index++)
			cleanup |= drm_gpuvm_bo_put_deferred(objects[index]);
		if (cleanup)
			drm_gpuvm_bo_deferred_cleanup(&vm->gpuvm);
		if (ret)
			break;

		/* Let the publisher finish without reservations held. */
		ret = mutex_lock_killable(&vm->bind_admission_lock);
		if (ret)
			break;
		ret = down_read_killable(&vm->lock);
		if (!ret)
			up_read(&vm->lock);
		mutex_unlock(&vm->bind_admission_lock);
		if (ret)
			break;
		cond_resched();
	}
	kvfree(objects);
	return ret;
}

/* Freeze the transaction boundary before inspecting the logical GPUVA tree.
 * Pending synchronous inputs/users drop admission before waiting, so an EXEC
 * producer can still be captured. No reset access is held during this wait. */
int loonggpu_vm_lock_capture(struct loonggpu_vm *vm,
			     struct drm_gpuvm_exec *vm_exec,
			     const struct loonggpu_vm_exec_scope *scope)
{
	int ret;

	vm_exec->vm = &vm->gpuvm;
	vm_exec->flags = DRM_EXEC_INTERRUPTIBLE_WAIT | DRM_EXEC_IGNORE_DUPLICATES;
	vm_exec->num_fences = 1;

	if (scope) {
		if (!scope->count)
			return -EINVAL;
		return loonggpu_vm_lock_scope(vm, vm_exec, scope);
	}

	for (;;) {
		ret = drm_gpuvm_exec_lock(vm_exec);
		if (ret)
			return ret;
		ret = drm_gpuvm_validate(vm_exec->vm, &vm_exec->exec);
		if (ret)
			break;
		if (mutex_trylock(&vm->bind_admission_lock)) {
			if (down_read_trylock(&vm->lock))
				return 0;
			mutex_unlock(&vm->bind_admission_lock);
		}
		drm_gpuvm_exec_unlock(vm_exec);
		/* Wait without any BO, VM or reset lock; the next pass obtains
		 * the current full set from DRM, including newly published maps. */
		ret = mutex_lock_killable(&vm->bind_admission_lock);
		if (ret)
			return ret;
		ret = down_read_killable(&vm->lock);
		if (!ret)
			up_read(&vm->lock);
		mutex_unlock(&vm->bind_admission_lock);
		if (ret)
			return ret;
		cond_resched();
	}
	drm_gpuvm_exec_unlock(vm_exec);
	return ret;
}

void loonggpu_vm_unlock_capture(struct loonggpu_vm *vm)
{
	up_read(&vm->lock);
	mutex_unlock(&vm->bind_admission_lock);
}

int loonggpu_vm_tlb_flush(struct loonggpu_vm *vm)
{
	/* Mark rollback edits too; only GPUVM preparation consumes this state. */
	mutex_lock(&vm->pt_lock);
	vm->needs_flush = true;
	vm->pt_gen++;
	if (vm->gart_identity)
		atomic64_inc(&vm->adev->gart.table_gen);
	mutex_unlock(&vm->pt_lock);
	return 0;
}

/*
 * Establish translation updates for all consumers. Synchronous callers wait
 * here; the async bind worker uses nonblocking steps and releases its runtime
 * locks between them. GPUVM owns both paths' installation records.
 *
 * Lock order: VM pt_lock -> kernel address-space update_lock -> emit_lock.
 * Completion processing needs none of these locks. A successful capacity check
 * keeps emit_lock through staging/kick, excluding other producers. Drop emit_lock
 * before waiting for completion. Drop update_lock across old-consumer and
 * completion waits, retaining the exact fence; later producers may replace the
 * shared fence but cannot overwrite an older caller's completion reference.
 * Capacity retry sleeps also release both producer locks and revalidate shared
 * state. pt_lock protects each step and the captured PTE generation protects
 * async completion accounting. Synchronous callers still retain their outer
 * reset/VM/PT/reservation locks; that path remains separate governance work.
 */
/* Exact producer bounds: the optional VM_BIND + PGD lo/hi + flush, then the
 * largest GPIPE fence frame (including its optional VMID switch).  The kernel
 * window (VMID 0) is invalidated through the command port, never inside the
 * frame, so it takes no room here.  The combined ring/MMU host fixture checks
 * these against the real builders. */
#define LOONGGPU_VM_FLUSH_DW	(7)
#define LOONGGPU_VM_UPDATE_DW	(4 + 3 + 3 + 3 + 7)

/* Caller owns the fence across this wait. No shared GART update_lock is held;
 * per-VM topology and reset exclusion remain the caller's responsibility. */
static int loonggpu_vm_wait_update(struct loonggpu_ring *ring,
				   struct dma_fence *fence,
				   unsigned long timeout)
{
	long wait;
	int ret;

	wait = dma_fence_wait_timeout(fence, false, timeout);
	if (!wait) {
		/* A lost interrupt may hide successful hardware completion. */
		loonggpu_bo_dma_sync(ring->wb_bo, DMA_FROM_DEVICE);
		loonggpu_fence_process(ring);
	}
	ret = wait < 0 ? (int)wait : dma_fence_get_status(fence);
	return ret > 0 ? 0 : ret ?: -ETIMEDOUT;
}

/* Completion accounting belongs to GPUVM, not the publishing task. The
 * captured state is paired with its owned fence before kick and can therefore
 * be consumed by another preparer after the original caller has returned. */
static void loonggpu_vm_complete_gart_locked(struct loonggpu_device *adev)
{
	struct loonggpu_gart *gart = &adev->gart;
	int status;

	lockdep_assert_held(&gart->update_lock);
	if (!gart->update_pending)
		return;
	status = dma_fence_get_status(gart->update_fence);
	if (status < 0) {
		/* The failed fence remains available to its existing owners, but the
		 * shared publication slot must be reusable after this operation error.
		 * Otherwise every later VM inherits one terminal GART result forever. */
		gart->update_pending = false;
		return;
	}
	if (status == 0)
		return;
	if (gart->update_reset_gen == atomic_read(&adev->vmid_gen)) {
		gart->flushed_gen = gart->update_table_gen;
		gart->programmed_gen = gart->update_reset_gen;
	}
	gart->update_pending = false;
}

static int loonggpu_vm_complete_update_locked(struct loonggpu_vm *vm)
{
	int ret;

	lockdep_assert_held(&vm->pt_lock);
	if (!vm->update_pending)
		return 0;
	ret = dma_fence_get_status(vm->update_fence);
	if (ret == 0)
		return ret ?: 1;
	if (ret < 0) {
		/* Consume the failed legacy ring publication. Keep its terminal fence
		 * for the caller and diagnostics, while leaving the dirty generation
		 * available for a fresh maintenance frame. */
		vm->update_pending = false;
		vm->update_program = false;
		vm->needs_flush = true;
#ifdef __KERNEL__
		if (vm->first_install_pending) {
			vm->first_install_pending = false;
			vm->first_install_credit_reserved = false;
			LOONGGPU_VM_PGD_READY_SET(vm, false);
		}
		/* The exact waiter observes the failed fence independently. A
		 * fresh step may now install the dirty generation, including
		 * the first GPIPE frame after a command-port-triggered reset. */
		if (loonggpu_vm_update_error_is_classified(vm, vm->update_fence))
			return 0;
#endif
		return ret;
	}
	vm->update_pending = false;
	if (vm->update_reset_gen != atomic_read(&vm->adev->vmid_gen))
		goto stale_update; /* Reinstall from dirty/programmed state. */
	/* A reset can complete an old frame after the VMID has already lost its
	 * hardware association.  Retire the first-install ledger without making
	 * that old completion establish pgd_ready for the new epoch. */
#ifdef __KERNEL__
	if (vm->first_install_pending &&
	    (vm->first_install_owner_epoch != vm->owner_epoch ||
	     vm->first_install_hardware_epoch !=
	     atomic_read(&vm->adev->vmid_gen))) {
		vm->first_install_pending = false;
		vm->first_install_credit_reserved = false;
		LOONGGPU_VM_PGD_READY_SET(vm, false);
	}
#endif
	/* A later PTE edit is not covered by an earlier completion. */
	if (vm->pt_gen == vm->update_pt_gen) {
		vm->needs_flush = false;
#ifdef __KERNEL__
		vm->invalidated_gen = vm->update_pt_gen;
#endif
	}
	if (vm->update_program) {
		vm->vmid_programmed = vm->vmid;
#ifdef __KERNEL__
		if (vm->first_install_pending) {
			/* Only the frame captured for this owner/epoch may establish the
			 * association used by the command-port path. */
			if (vm->first_install_owner_epoch == vm->owner_epoch &&
			    vm->first_install_hardware_epoch ==
			    atomic_read(&vm->adev->vmid_gen))
				WRITE_ONCE(vm->pgd_ready, true);
			else
				WRITE_ONCE(vm->pgd_ready, false);
			vm->first_install_pending = false;
			vm->first_install_credit_reserved = false;
		} else {
			WRITE_ONCE(vm->pgd_ready, true);
		}
#endif
		vm->programmed_gen = vm->update_reset_gen;
	}
	return 0;

stale_update:
#ifdef __KERNEL__
	if (vm->first_install_pending) {
		vm->first_install_pending = false;
		vm->first_install_credit_reserved = false;
		LOONGGPU_VM_PGD_READY_SET(vm, false);
	}
#endif
	return 0; /* Reinstall from dirty/programmed state, not a fence error. */
}

/* One synchronous invocation owns one maintenance wait budget. Slot changes,
 * capacity retries and its own completion cannot restart it. A zero remainder
 * still permits wait_update to observe completion (including a lost IRQ), but
 * never authorizes publishing another frame. Consumer draining has its separate
 * existing budget; neither deadline bounds mutex acquisition or allocation. */
static unsigned long loonggpu_vm_update_remaining(bool *started,
						 unsigned long *deadline)
{
	unsigned long now = jiffies;

	if (!*started) {
		*started = true;
		*deadline = now + msecs_to_jiffies(LOONGGPU_VM_FLUSH_TIMEOUT_MS);
	}
	return time_before(now, *deadline) ? *deadline - now : 0;
}

static int loonggpu_vm_prepare_update(struct loonggpu_device *adev,
				      struct loonggpu_vm *vm,
				      struct loonggpu_fence **prepared,
				      struct dma_fence **out_fence,
				      bool retirement, bool nonblock,
				      struct dma_fence *dependency)
{
	struct loonggpu_gart *gart = &adev->gart;
	struct loonggpu_ring *ring = &adev->gpipe;
	struct dma_fence *fence;
	struct loonggpu_fence *pending = NULL;
	u64 gart_gen;
	u32 reset_gen;
	bool update_vm, users_ready = false, wait_started = false;
	bool pgd_ready = false;
	unsigned long wait_deadline = 0;
	int ret;

	loonggpu_reset_assert_held(adev);
	if (out_fence)
		*out_fence = NULL;
	if (vm)
		lockdep_assert_held(&vm->pt_lock);
	if (vm && vm->banned && !retirement)
		return -ENOENT;
#ifdef __KERNEL__
	if (vm && vm->handover_pending) {
		if (vm->handover_generation == atomic_read(&adev->vmid_gen) &&
		    (s32)((u32)atomic_read(&ring->fence_drv.last_seq) - vm->handover_seq) < 0)
			return retirement ? LOONGGPU_VM_UPDATE_RETRY : LOONGGPU_VM_WAIT_SLOT;
		vm->handover_pending = false;
	}
#endif
	if (!ring->ready)
		return -ENODEV;
	ret = vm ? loonggpu_vm_check_last_use(vm) : 0;
	if (ret)
		return ret;

retry_gart:
	mutex_lock(&gart->update_lock);
	/* A failed kernel-space update cannot be hidden by another VM's use. */
	if (gart->update_fence) {
		ret = dma_fence_get_status(gart->update_fence);
		if (ret < 0) {
			/* Consume the shared publication slot after reporting this exact
			 * terminal fence. A later VM must be able to publish a new GART
			 * update instead of inheriting one stale error forever. */
			gart->update_pending = false;
			goto out_gart;
		}
		if (!ret) {
			unsigned long timeout;

			if (nonblock) {
				ret = LOONGGPU_VM_UPDATE_WAIT;
				goto out_gart;
			}

			timeout = loonggpu_vm_update_remaining(&wait_started, &wait_deadline);
			if (!timeout) {
				ret = -ETIMEDOUT;
				goto out_gart;
			}
			fence = dma_fence_get(gart->update_fence);
			mutex_unlock(&gart->update_lock);
			ret = loonggpu_vm_wait_update(ring, fence, timeout);
			if (ret) {
				/* Return the failed/pending completion we actually waited
				 * for, even if another publisher has since replaced it. */
				if (out_fence)
					*out_fence = dma_fence_get(fence);
				dma_fence_put(fence);
				if (!prepared)
					kfree(pending);
				return ret;
			}
			dma_fence_put(fence);
			goto retry_gart;
		}
	}
	loonggpu_vm_complete_gart_locked(adev);
	if (vm) {
		ret = loonggpu_vm_complete_update_locked(vm);
		/* A successful pre-reset frame cannot establish the new epoch.
		 * Reinstall below; failed/pending frames retain their owners. */
		if (ret) {
			/* VM completion is independent of the current shared slot.
			 * Never return a positive pending status or the wrong fence. */
			fence = dma_fence_get(vm->update_fence);
			mutex_unlock(&gart->update_lock);
			if (ret > 0)
				ret = nonblock ? LOONGGPU_VM_UPDATE_WAIT :
					loonggpu_vm_wait_update(ring, fence,
						loonggpu_vm_update_remaining(&wait_started, &wait_deadline));
			if (ret && out_fence)
				*out_fence = dma_fence_get(fence);
			dma_fence_put(fence);
			if (!ret)
				goto retry_gart;
			if (!prepared)
				kfree(pending);
			return ret;
		}
	}
	reset_gen = atomic_read(&adev->vmid_gen);
	gart_gen = atomic64_read_acquire(&gart->table_gen);
#ifdef __KERNEL__
	pgd_ready = vm && READ_ONCE(vm->pgd_ready);
#else
	/* The fixture's legacy VM model uses vmid_programmed as its only
	 * first-install indicator.  Keep the new field transparent there. */
	pgd_ready = true;
#endif
	/* A step resuming its exact frame has already satisfied the diagnostic
	 * force request. Dirty tables/reset epochs still require reinstalling;
	 * a fresh caller without that dependency still forces a new frame. */
	update_vm = vm && !vm->gart_identity &&
		((loonggpu_vm_flush_every_job &&
		  (!dependency || dependency != vm->update_fence)) || vm->needs_flush ||
		 !pgd_ready ||
		 vm->vmid_programmed != vm->vmid || vm->programmed_gen != reset_gen);
	if (gart->update_fence && gart->flushed_gen == gart_gen &&
	    gart->programmed_gen == reset_gen &&
	    (!vm || (!update_vm && !vm->needs_flush && vm->update_fence))) {
		ret = 0;
		goto out_gart;
	}

	/* One VM's old consumers must not hold up another VM's maintenance.
	 * pt_lock still excludes new consumers of this VM. Recompute the GART
	 * generations after dropping the shared lock, without losing errors. */
	if (vm && !users_ready) {
		mutex_unlock(&gart->update_lock);
		if (nonblock) {
			ret = loonggpu_vm_pending_use(vm, out_fence);
			if (ret) {
				if (!prepared)
					kfree(pending);
				return ret > 0 ? LOONGGPU_VM_UPDATE_WAIT : ret;
			}
		} else {
			ret = loonggpu_vm_require_idle_locked(vm);
			if (ret) {
				mutex_lock(&gart->update_lock);
				goto out_gart;
			}
		}
		users_ready = true;
		goto retry_gart;
	}
	if (!pending && !nonblock && wait_started && !time_before(jiffies, wait_deadline)) {
		ret = -ETIMEDOUT;
		goto out_gart;
	}
	if (!pending)
		pending = prepared ? *prepared : loonggpu_fence_alloc();
	if (!pending) {
		/* A resumed async request may have consumed its prepaid frame.
		 * Ask for replenishment only if another frame is actually needed. */
		ret = nonblock && prepared ? LOONGGPU_VM_UPDATE_ALLOC : -ENOMEM;
		goto out_gart;
	}
	/* Invalidate the kernel window (VMID 0) through the command port, and only
	 * when the GART page table it walks actually changed.
	 *
	 * The GPIPE fetches every ring packet and lands every fence writeback
	 * through VMID 0's page directory, so a VMID-0 FTLB emitted *inside* a
	 * ring frame makes the pipe invalidate the translations of the very frame
	 * it is executing; here that frame then goes on to write MMU registers for
	 * a client VMID in the same frame.  Each packet group is hardware-proven on
	 * its own on this part (vmid_test: VM_BIND + PGD + FLUSH + client-VA
	 * writeback; ib_test: the same frame plus a client IB; the bpipe fence
	 * control: FLUSH(0) + fence), but never in that composition - and the
	 * vendor never composes it either.  Its kernel-window invalidation is a
	 * command-port FTLB issued from the GART update path
	 * (loonggpu-dkms-vendor/loonggpu/loonggpu_gart.c:228,310 ->
	 * mmu_flush_gpu_tlb() -> loonggpu_cmd_exec(FTLB)), while the only
	 * ring-ordered invalidation it emits targets the job's own client VMID
	 * (loonggpu_gfx.c:767 -> mmu_emit_flush_gpu_tlb()).  With the VMID-0
	 * packet in the frame the pipe stops fetching (rptr frozen, maintenance
	 * fence never lands) and the driver's next register access stalls that CPU
	 * with interrupts disabled: the whole-machine hard lockup.
	 *
	 * A synchronous command-port invalidation is at least as strong as the
	 * ring-ordered one it replaces: it is complete before this frame is
	 * published, so any later ring work already sees the new tables.
	 */
	if (gart_gen != READ_ONCE(gart->flushed_gen)) {
		ret = loonggpu_mmu_flush_vmid(adev, 0);
		if (ret) {
			dev_err_ratelimited(adev->drm.dev,
					    "vm %u: kernel window invalidation failed: %d\n",
					    vm ? vm->id : 0, ret);
			goto out_gart;
		}
		/* The window now reflects this table generation; a later frame
		 * completion must not make a stale window look flushed. */
		WRITE_ONCE(gart->flushed_gen, gart_gen);
	}

	mutex_lock(&ring->emit_lock);
	/* No packet or completion is published until the entire padded frame fits.
	 * A full ring releases both producer locks before retrying. No command
	 * has been staged and the same raw fence remains owned across retries. */
	ret = loonggpu_ring_check_space(ring,
		update_vm ? LOONGGPU_VM_UPDATE_DW : LOONGGPU_VM_FLUSH_DW);
	if (ret == -EAGAIN) {
		if (nonblock) {
			ret = LOONGGPU_VM_UPDATE_RETRY;
			goto out_undo;
		}
		if (!loonggpu_vm_update_remaining(&wait_started, &wait_deadline)) {
			ret = -ETIMEDOUT;
			goto out_undo;
		}
		mutex_unlock(&ring->emit_lock);
		mutex_unlock(&gart->update_lock);
		usleep_range(50, 100);
		goto retry_gart;
	}
	if (ret)
		goto out_undo;
	/* The frame is now fully admitted.  Record the credit before any packet
	 * is emitted, so a future scheduler conversion cannot retry ring space
	 * from inside a timed job. */
	#ifdef __KERNEL__
	if (vm && update_vm && !pgd_ready) {
		vm->first_install_credit_reserved = true;
		vm->first_install_owner_epoch = vm->owner_epoch;
		vm->first_install_hardware_epoch = reset_gen;
	}
	#endif
	/* Capacity becoming available cannot grant a new publication budget. */
	if (!nonblock && wait_started && !time_before(jiffies, wait_deadline)) {
		ret = -ETIMEDOUT;
		goto out_undo;
	}
	/* The client association, in the vendor's exact frame shape: VM_BIND,
	 * PGD lo/hi, invalidate that VMID (loonggpu-dkms-vendor/loonggpu/
	 * loonggpu_mmu.c:140-152), then the fence.  No kernel-window packet: that
	 * invalidation already completed on the command port above. */
	if (update_vm) {
		ret = loonggpu_mmu_ring_program_vmid(ring, vm->vmid, vm->pasid, vm->pd_addr);
		if (ret)
			goto out_undo;
	}
	ret = loonggpu_ring_emit_fence(ring, ring->fence_drv.sync_seq + 1);
	if (ret)
		goto out_undo;

	if (loonggpu_bringup_debug)
		dev_info(adev->drm.dev,
			 "prepare_update: vm %u update_vm %u frame %u dw, publishing\n",
			 vm ? vm->id : 0, update_vm ? 1 : 0, ring->frame_dw);

	fence = loonggpu_fence_arm(ring, pending);
	pending = NULL;
	if (prepared)
		*prepared = NULL;
	/* Own every reference before kick: completion can interrupt immediately. */
	dma_fence_get(fence);
	if (vm) {
		dma_fence_put(vm->update_fence);
		vm->update_fence = dma_fence_get(fence);
		vm->update_pt_gen = vm->pt_gen;
		vm->update_reset_gen = reset_gen;
		vm->update_program = update_vm;
		vm->update_pending = true;
		#ifdef __KERNEL__
		if (update_vm && !pgd_ready) {
			vm->first_install_pending = true;
			vm->first_install_credit_reserved = false;
		}
		#endif
		loonggpu_vm_note_use(vm, ring, fence);
	}
	dma_fence_put(gart->update_fence);
	gart->update_fence = dma_fence_get(fence);
	gart->update_table_gen = gart_gen;
	gart->update_reset_gen = reset_gen;
	gart->update_pending = true;
	/* A/B checkpoint: the last thing before the write pointer is published. */
	if (loonggpu_bringup_debug)
		dev_info(adev->drm.dev, "prepare_update: vm %u kicking wptr %u\n",
			 vm ? vm->id : 0, ring->wptr);
	loonggpu_ring_kick(ring);
	mutex_unlock(&ring->emit_lock);
	if (loonggpu_bringup_debug)
		dev_info(adev->drm.dev, "prepare_update: vm %u kicked wptr %u\n",
			 vm ? vm->id : 0, ring->wptr);

	mutex_unlock(&gart->update_lock);
	if (nonblock) {
		*out_fence = fence; /* Transfer the caller's exact owned reference. */
		return LOONGGPU_VM_UPDATE_WAIT;
	}
	ret = loonggpu_vm_wait_update(ring, fence,
		loonggpu_vm_update_remaining(&wait_started, &wait_deadline));
	mutex_lock(&gart->update_lock);
	if (ret) {
		/* Error signalling alone does not permit freeing tables or VMIDs. */
		if (vm)
			loonggpu_vm_use_error(vm, fence, ret);
		dev_err_ratelimited(adev->drm.dev,
				    "vm %u: invalidate completion failed: %d\n",
				    vm ? vm->id : 0, ret);
	} else {
		/* Account the current shared frame without overwriting a successor
		 * with this caller's older snapshot. VM state stays under pt_lock. */
		loonggpu_vm_complete_gart_locked(adev);
		if (vm)
			ret = loonggpu_vm_complete_update_locked(vm);
		if (!ret && reset_gen != atomic_read(&adev->vmid_gen))
			ret = -EAGAIN;
	}
	/* The caller depends on this exact frame, not a later shared update. */
	if (out_fence)
		*out_fence = dma_fence_get(fence);
	dma_fence_put(fence);
	mutex_unlock(&gart->update_lock);
	return ret;

out_gart:
	/* ALLOC/RETRY have not submitted this request. Do not label an old
	 * completed frame as its dependency: a forced-refresh retry could then
	 * mistake that frame for fulfillment of its own request. Failures still
	 * expose the retained update; WAIT returns its exact owned fence above. */
	if (out_fence && ret != LOONGGPU_VM_UPDATE_ALLOC &&
	    ret != LOONGGPU_VM_UPDATE_RETRY)
		*out_fence = dma_fence_get(gart->update_fence);
	if (!prepared)
		kfree(pending);
	mutex_unlock(&gart->update_lock);
	return ret;

out_undo:
	#ifdef __KERNEL__
	if (vm && update_vm && !pgd_ready)
		vm->first_install_credit_reserved = false;
	#endif
	loonggpu_ring_undo(ring);
	mutex_unlock(&ring->emit_lock);
	goto out_gart;
}

static bool loonggpu_vm_range_overlaps(u64 addr, u64 range,
					       u64 other_addr, u64 other_range)
{
	u64 end = addr + range;
	u64 other_end = other_addr + other_range;

	return range && other_range && end >= addr && other_end >= other_addr &&
		addr < other_end && other_addr < end;
}

static void loonggpu_vm_exec_add_range_fence(
		struct loonggpu_vm_exec_state *state, struct dma_fence *fence)
{
	if (!fence)
		return;
	for (u32 i = 0; i < state->range_fence_count; i++)
		if (state->range_fences[i] == fence)
			return;
	if (state->range_fence_count < LOONGGPU_VM_EXEC_MAX_RANGES)
		state->range_fences[state->range_fence_count++] = dma_fence_get(fence);
}

void loonggpu_vm_exec_capture(struct loonggpu_vm *vm,
			      struct loonggpu_vm_exec_state *state,
			      const struct loonggpu_vm_exec_scope *scope)
{
	struct dma_fence *update;
	struct dma_fence *range;
	u64 mapping_seq;
	u64 pte_gen = 0;
	u64 invalidated_gen = 0;
	u64 owner_epoch = 0;
	u32 hardware_epoch = 0;

	lockdep_assert_held(&vm->lock);
	mutex_lock(&vm->pt_lock);
	state->mapping_seq = vm->mapping_seq;
	update = vm->mapping_fence;
	range = vm->range_fence;
	state->update = dma_fence_get(update);
	state->range = dma_fence_get(range);
	state->range_fence_count = 0;
	if (scope && scope->count) {
		for (u32 i = 0; i < scope->count; i++) {
			struct loonggpu_vm_range_fence *entry;
			struct loonggpu_vm_range_fence *best = NULL;

			list_for_each_entry(entry, &vm->range_fences, node) {
				if (!loonggpu_vm_range_overlaps(scope->ranges[i].addr,
						scope->ranges[i].range, entry->addr,
						entry->range))
					continue;
				if (!best || entry->seq > best->seq)
					best = entry;
			}
			/* A range with no interval history is conservatively ordered
			 * by the whole-VM fence. This covers pre-ledger mappings and a
			 * ledger collapse without pretending to have VA precision. */
			loonggpu_vm_exec_add_range_fence(state,
				best ? best->fence : range);
		}
	} else {
		loonggpu_vm_exec_add_range_fence(state, range);
	}
#ifdef __KERNEL__
	state->pte_gen = vm->pt_gen;
	state->invalidated_gen = vm->invalidated_gen;
	state->owner_epoch = vm->owner_epoch;
	state->hardware_epoch = atomic_read(&vm->adev->vmid_gen);
	state->reset_epoch = atomic_read(&vm->adev->exec_reset_gen);
#endif
	mapping_seq = state->mapping_seq;
#ifdef __KERNEL__
	pte_gen = state->pte_gen;
	invalidated_gen = state->invalidated_gen;
	owner_epoch = state->owner_epoch;
	hardware_epoch = state->hardware_epoch;
#endif
	mutex_unlock(&vm->pt_lock);
	if (loonggpu_bringup_debug)
		dev_info(vm->adev->drm.dev,
			 "exec capture vm %u vmid %d map %llu pte %llu invalidated %llu "
			 "owner %llu hw %u update %llu/%llu range %llu/%llu\n",
			 vm->id, vm->vmid, (unsigned long long)mapping_seq,
			 (unsigned long long)pte_gen,
			 (unsigned long long)invalidated_gen,
			 (unsigned long long)owner_epoch, hardware_epoch,
			 update ? (unsigned long long)update->context : 0,
			 update ? (unsigned long long)update->seqno : 0,
			 range ? (unsigned long long)range->context : 0,
			 range ? (unsigned long long)range->seqno : 0);
}

/*
 * Publish the PTE-write side of the whole-VM range ledger after the logical
 * transaction and its PTE edits have succeeded.  The canonical completion
 * remains the mapping dependency for EXEC and userspace.  Keeping this fence
 * separate is what allows a future VA-overlap ledger to replace this single
 * conservative key without changing the admission contract.
 */
void loonggpu_vm_publish_range_fence(struct loonggpu_vm *vm,
				     struct dma_fence *fence,
				     const struct drm_loonggpu_vm_bind_op *ops,
				     u32 op_count)
{
	struct dma_fence *old;
	struct loonggpu_vm_range_fence *pending, *pending_tmp;
	LIST_HEAD(pending_ranges);
	bool ledger_alloc_ok = ops && op_count <= 256;
	u64 mapping_seq;
	u64 pte_gen;

	if (!vm || !fence)
		return;
	/* Allocate interval records before taking pt_lock. Publication may run
	 * from the ordered bind worker while reclaim needs that lock to make
	 * progress. Allocation failure simply selects the conservative fallback. */
	if (ops && op_count <= 256) {
		for (u32 i = 0; i < op_count; i++) {
			u64 end = ops[i].addr + ops[i].range;

			if (!ops[i].range || end < ops[i].addr)
				continue;
			pending = kzalloc(sizeof(*pending), GFP_KERNEL);
			if (!pending) {
				ledger_alloc_ok = false;
				break;
			}
			pending->addr = ops[i].addr;
			pending->range = ops[i].range;
			list_add_tail(&pending->node, &pending_ranges);
		}
	}
	mutex_lock(&vm->pt_lock);
	old = vm->range_fence;
	vm->range_fence = dma_fence_get(fence);
	/* Several later requests may already own logical sequence numbers. */
	mapping_seq = vm->installed_seq;
	pte_gen = vm->pt_gen;
	if (ops && op_count && ledger_alloc_ok &&
		vm->range_fence_count + op_count <= 256 &&
		!list_empty(&pending_ranges)) {
		list_for_each_entry_safe(pending, pending_tmp, &pending_ranges, node) {
			list_del_init(&pending->node);
			pending->seq = mapping_seq;
			pending->fence = dma_fence_get(fence);
			list_add_tail(&pending->node, &vm->range_fences);
			vm->range_fence_count++;
		}
	} else if (ops && op_count) {
		/* Bounded history is an optimization. Retaining the latest whole-VM
		 * fence preserves the dependency contract after compaction. */
		struct loonggpu_vm_range_fence *entry, *tmp;

		list_for_each_entry_safe(entry, tmp, &vm->range_fences, node) {
			list_del(&entry->node);
			dma_fence_put(entry->fence);
			kfree(entry);
		}
		vm->range_fence_count = 0;
	}
	mutex_unlock(&vm->pt_lock);
	list_for_each_entry_safe(pending, pending_tmp, &pending_ranges, node) {
		list_del(&pending->node);
		kfree(pending);
	}
	if (loonggpu_bringup_debug)
		dev_info(vm->adev->drm.dev,
			 "range publish vm %u vmid %d map %llu pte %llu fence %llu/%llu\n",
			 vm->id, vm->vmid, (unsigned long long)mapping_seq,
			 (unsigned long long)pte_gen,
			 (unsigned long long)fence->context,
			 (unsigned long long)fence->seqno);
	dma_fence_put(old);
}

int loonggpu_vm_sync_mappings(struct loonggpu_vm *vm,
			      const struct loonggpu_vm_exec_scope *scope)
{
	struct drm_gpuva *va;
	u64 gen;
	bool changed = false;
	u32 visited = 0;
	u32 rebound = 0;
	u64 final_rebind_seq;
	int ret = 0;

	lockdep_assert_held(&vm->lock);
	mutex_lock(&vm->pt_lock);
	gen = atomic64_read(&vm->adev->bo_move_seq);
	if (gen == vm->rebind_seq)
		goto out;
	if (!scope) {
		drm_gpuvm_for_each_va(va, &vm->gpuvm) {
		struct loonggpu_vm_gpuva *mapping;
		struct loonggpu_bo *bo;

		if (!va->gem.obj)
			continue;
		mapping = container_of(va, struct loonggpu_vm_gpuva, base);
		bo = loonggpu_bo_from_obj(va->gem.obj);
		visited++;
		/*
		 * A staged REPLACE already appears in the logical tree. Only
		 * its bind journal may install it. Its BO is pinned at the
		 * captured placement until commit. A move of some other BO
		 * is no reason to overwrite the still-installed translation.
		 */
		dma_resv_assert_held(va->gem.obj->resv);
		if (mapping->bo_move_seq == bo->move_seq)
			continue;
		changed = true;
		ret = loonggpu_vm_pte_write_locked(vm, va->va.addr, bo,
						   va->gem.offset, va->va.range,
						   mapping->pte_flags);
		if (ret) {
			dev_warn_ratelimited(vm->adev->drm.dev,
					     "VM %u: rebinding VA 0x%llx failed (%d)\n",
					     vm->id,
					     (unsigned long long)va->va.addr, ret);
			break;
		}
		mapping->bo_move_seq = bo->move_seq;
		rebound++;
		}
	} else {
		for (u32 i = 0; i < scope->count; i++) {
			drm_gpuvm_for_each_va_range(va, &vm->gpuvm,
						scope->ranges[i].addr,
						scope->ranges[i].addr + scope->ranges[i].range) {
				struct loonggpu_vm_gpuva *mapping =
					container_of(va, struct loonggpu_vm_gpuva, base);
				struct loonggpu_bo *bo = loonggpu_bo_from_obj(va->gem.obj);
				visited++;

				if (mapping->bo_move_seq == bo->move_seq)
					continue;
				dma_resv_assert_held(va->gem.obj->resv);
				changed = true;
				ret = loonggpu_vm_pte_write_locked(vm, va->va.addr, bo,
						va->gem.offset, va->va.range,
						mapping->pte_flags);
				if (ret)
					break;
				mapping->bo_move_seq = bo->move_seq;
				rebound++;
			}
			if (ret)
				break;
		}
	}
	if (changed) {
		vm->needs_flush = true;
		vm->pt_gen++;
		if (vm->gart_identity)
			atomic64_inc(&vm->adev->gart.table_gen);
	}
	/* A scoped walk may leave a moved BO outside its lock set. Do not advance
	 * the VM-wide watermark in that case. The next scoped or legacy submission
	 * must revisit the untouched mapping rather than treating it as rebound. */
	if (!ret && !scope)
		vm->rebind_seq = gen;
out:
	final_rebind_seq = vm->rebind_seq;
	mutex_unlock(&vm->pt_lock);
	if (loonggpu_bringup_debug)
		dev_info(vm->adev->drm.dev,
			 "sync mappings vm %u scope %u move_seq %llu rebind_seq %llu "
			 "visited %u rebound %u changed %u ret %d\n",
			 vm->id, scope ? scope->count : 0,
			 (unsigned long long)gen,
			 (unsigned long long)final_rebind_seq,
			 visited, rebound, changed, ret);
	return ret;
}

static int loonggpu_vm_bo_validate(struct drm_gpuvm_bo *vm_bo,
				  struct drm_exec *exec)
{
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(vm_bo->obj);
	int ret;

	/*
	 * Residency is the BO's reservation: a committed mapping does not pin it,
	 * so TTM may evict it.  Bring it back before an engine can read it; the
	 * move advances bo_move_seq and the submission then rebinds the PTEs.
	 */
	if (bo->tbo.resource && bo->tbo.resource->mem_type != TTM_PL_SYSTEM) {
		drm_gpuvm_bo_evict(vm_bo, false);
		return 0;
	}
	ret = loonggpu_bo_validate_gtt(bo, true);
	if (ret == -EBUSY)
		return -EAGAIN;
	if (ret) {
		dev_warn_ratelimited(bo->adev->drm.dev,
				     "residency: validating an evicted BO failed (%d)\n",
				     ret);
		return ret;
	}
	drm_gpuvm_bo_evict(vm_bo, false);
	return 0;
}

int loonggpu_vm_exec_check(struct loonggpu_vm *vm,
			   const struct loonggpu_vm_exec_state *state)
{
	int status;
	int result = 0;
	u64 consumed = 0;
	u64 current_pte_gen = 0;
	u64 current_invalidated_gen = 0;
	unsigned int ring_type = 0;

	lockdep_assert_held(&vm->lock);
	lockdep_assert_held(&vm->pt_lock);
	/* EXEC snapshots are immutable. A reset or VMID reuse between capture
	 * and dispatch must invalidate the snapshot before it can inspect the
	 * generation ledger or publish an IB. */
#ifdef __KERNEL__
	if (state->owner_epoch != vm->owner_epoch ||
	    state->reset_epoch != atomic_read(&vm->adev->exec_reset_gen))
		result = -ESTALE;
#endif
	if (!result && state->update) {
		status = dma_fence_get_status(state->update);
		if (status <= 0)
			result = status ?: -EAGAIN;
	}
	if (!result && state->range) {
		status = dma_fence_get_status(state->range);
		if (status <= 0)
			result = status ?: -EAGAIN;
	}
#ifdef __KERNEL__
	ring_type = state->ring_type;
	if (!result && state->ring_type < LOONGGPU_RING_COUNT) {
		unsigned long flags;

		spin_lock_irqsave(&vm->consumed_gen_lock, flags);
		consumed = vm->consumed_gen[state->ring_type];
		spin_unlock_irqrestore(&vm->consumed_gen_lock, flags);
		/* A ring that has not retired the required invalidation must
		 * continue to depend on this operation's canonical completion. */
		if (consumed < state->invalidated_gen && state->update) {
			status = dma_fence_get_status(state->update);
			if (status <= 0)
				result = status ?: -EAGAIN;
		}
	}
#endif
	/* Later logical publication must not invalidate the still-installed view. */
	if (!result && state->mapping_seq > vm->installed_seq)
		result = -EAGAIN;
	/* MAP-only installs preserve old translations. The exact IB PTE snapshot
	 * remains independently checked before any engine can emit work. */
	if (!result && state->mapping_seq < vm->last_destructive_seq)
		result = -ESTALE;
	current_pte_gen = vm->pt_gen;
	current_invalidated_gen = vm->invalidated_gen;
	if (loonggpu_bringup_debug)
		dev_info(vm->adev->drm.dev,
			 "exec check vm %u vmid %d ring %u result %d map %llu/%llu "
			 "pte %llu/%llu invalidated %llu/%llu consumed %llu\n",
			 vm->id, vm->vmid, ring_type, result,
			 (unsigned long long)state->mapping_seq,
			 (unsigned long long)vm->installed_seq,
			 (unsigned long long)state->pte_gen,
			 (unsigned long long)current_pte_gen,
			 (unsigned long long)state->invalidated_gen,
			 (unsigned long long)current_invalidated_gen,
			 (unsigned long long)consumed);
	return result;
}

int loonggpu_vm_prepare_kernel(struct loonggpu_device *adev,
			       struct dma_fence **out_fence)
{
	return loonggpu_vm_prepare_update(adev, NULL, NULL, out_fence, false, false,
					 NULL);
}

/* Nonblocking install step. GPUVM owns the submitted snapshot; callers own
 * the returned dependency and release ALL runtime locks before waiting.
 * WAIT supplies an owned dependency, RETRY means capacity retry, and ALLOC
 * requests raw fence storage replenishment outside runtime locks. Negative
 * errno values always mean failure, even if a fence reports -EAGAIN.
 * A reset invalidates installation but never erases failed-use ownership. */
static int loonggpu_vm_update_dependency(struct loonggpu_vm *vm,
					struct dma_fence *dependency,
					struct dma_fence **out_fence)
{
	int ret;

	loonggpu_reset_assert_held(vm->adev);
	*out_fence = NULL;
	if (!vm->adev->gpipe.ready)
		return -ENODEV;
	/* Poll completion as well as IRQ delivery, without a blocking wait. */
	loonggpu_bo_dma_sync(vm->adev->gpipe.wb_bo, DMA_FROM_DEVICE);
	loonggpu_fence_process(&vm->adev->gpipe);
	/* The previous dependency can outlive replacement of the shared slot
	 * or a reset. Check this owned snapshot before accounting/freeing any
	 * newer installation; a late error must never disappear with its slot. */
	if (dependency) {
		ret = dma_fence_get_status(dependency);
		if (ret <= 0) {
			*out_fence = dma_fence_get(dependency);
			return ret ?: LOONGGPU_VM_UPDATE_WAIT;
		}
	}
	return 0;
}

/* The manager mutex protects the victim pointer through the trylocks and
 * handover. Never block on a second VM. Queued jobs hold logical references
 * and recheck residency under their own pt_lock at final publication. */
static bool loonggpu_vm_slot_idle(struct loonggpu_vm *vm)
{
	unsigned int ring;

	if (vm->gart_identity || READ_ONCE(vm->banned) || READ_ONCE(vm->retained) ||
	    vm->mq_claimed ||
	    vm->rollback_failed || atomic_read(&vm->dispatch_preparing) ||
	    loonggpu_vm_update_ticket_count(vm))
		return false;
	if (vm->update_fence && dma_fence_get_status(vm->update_fence) <= 0)
		return false;
	for (ring = 0; ring < LOONGGPU_RING_COUNT; ring++)
		if (vm->last_use[ring] && dma_fence_get_status(vm->last_use[ring]) <= 0)
			return false;
	return true;
}

static int loonggpu_vm_acquire_vmid(struct loonggpu_vm *vm)
{
	struct loonggpu_device *adev = vm->adev;
	struct loonggpu_vmid_mgr *mgr = &adev->vmid_mgr;
	unsigned long flags;
	unsigned int i, slots = mgr->host_limit - 1;
	int id;

	lockdep_assert_held(&vm->lock);
	lockdep_assert_held(&vm->pt_lock);
	if (vm->vmid)
		return 0;
	id = loonggpu_vmid_alloc(mgr);
	if (id > 0) {
		spin_lock_irqsave(&adev->vmid_lock, flags);
		vm->vmid = id;
		vm->residency_epoch++;
		adev->vmid_vm[id] = vm;
		spin_unlock_irqrestore(&adev->vmid_lock, flags);
		return 0;
	}

	mutex_lock(&mgr->lock);
	for (i = 0; i < slots; i++) {
		struct loonggpu_vm *victim;
		bool idle;

		id = 1 + (mgr->evict_cursor + i) % slots;
		spin_lock_irqsave(&adev->vmid_lock, flags);
		victim = adev->vmid_vm[id];
		spin_unlock_irqrestore(&adev->vmid_lock, flags);
		if (!victim || !down_write_trylock(&victim->lock))
			continue;
		if (!mutex_trylock(&victim->pt_lock)) {
			up_write(&victim->lock);
			continue;
		}
		idle = loonggpu_vm_slot_idle(victim);
		if (idle) {
			spin_lock_irqsave(&adev->vmid_lock, flags);
			idle = !READ_ONCE(victim->banned);
			if (idle) {
				victim->vmid = 0;
				vm->vmid = id;
				vm->residency_epoch++;
				adev->vmid_vm[id] = vm;
			}
			spin_unlock_irqrestore(&adev->vmid_lock, flags);
		}
		if (idle) {
			/* Mirror LG200 soft_pipeline_sync: snapshot the published
			 * GPIPE tail once. Later unrelated draws must not move the
			 * goal while the new owner waits to install its directory. */
			vm->handover_seq = READ_ONCE(adev->gpipe.fence_drv.sync_seq);
			vm->handover_generation = atomic_read(&adev->vmid_gen);
			vm->handover_pending = true;
			victim->vmid_programmed = -1;
			victim->pgd_ready = false;
			victim->needs_flush = true;
			victim->update_pending = false;
			victim->first_install_pending = false;
			victim->first_install_credit_reserved = false;
			mgr->evict_cursor = id % slots;
		}
		mutex_unlock(&victim->pt_lock);
		up_write(&victim->lock);
		if (idle)
			break;
	}
	mutex_unlock(&mgr->lock);
	return vm->vmid ? 0 : LOONGGPU_VM_WAIT_SLOT;
}

int loonggpu_vm_prepare_step_locked(struct loonggpu_vm *vm,
				    struct loonggpu_fence **prepared,
				    struct dma_fence *dependency,
				    struct dma_fence **out_fence)
{
	int ret;

	lockdep_assert_held(&vm->lock);
	lockdep_assert_held(&vm->pt_lock);
	ret = loonggpu_vm_update_dependency(vm, dependency, out_fence);
	if (ret)
		return ret;
	ret = loonggpu_vm_acquire_vmid(vm);
	if (ret)
		return ret;
	return loonggpu_vm_prepare_update(vm->adev, vm, prepared, out_fence,
					 false, true, dependency);
}

static int loonggpu_vm_flush_step(struct loonggpu_vm *vm,
				  struct loonggpu_vm_op **cmd_op,
				  struct loonggpu_fence **prepared,
				  struct dma_fence *dependency,
				  struct dma_fence **out_fence, bool retirement,
				  u64 ticket_limit)
{
	int ret;

	ret = loonggpu_vm_update_dependency(vm, dependency, out_fence);
	if (ret)
		return ret;

#ifdef __KERNEL__
	/* A nonresident VM has no hardware page walker. The VM writer
	 * excludes acquisition while these private edits retire. Its next
	 * dispatch installs the whole directory and invalidates that slot. */
	if (!vm->vmid && !vm->gart_identity) {
		mutex_lock(&vm->pt_lock);
		loonggpu_vm_pt_free_pending_locked(vm);
		mutex_unlock(&vm->pt_lock);
		return 0;
	}
	/* B' still needs one ring frame after VMID allocation or reset.  That
	 * frame installs the PGD and ring-typed EMBIND association.  Command-port
	 * UDIR/FTLB is only valid after this first-install boundary. */
	if (loonggpu_vm_cmdport_enabled(vm) && LOONGGPU_VM_PGD_READY(vm)) {
		ret = loonggpu_vm_cmdport_step(vm, cmd_op, dependency, out_fence,
					       retirement, ticket_limit);
		/* No command was issued if operation storage was unavailable.
		 * The prepaid ring fence can still retire a pressure UNMAP. */
		if (ret != LOONGGPU_VM_UPDATE_NO_CMD_STORAGE)
			return ret;
	}
#endif

	if (loonggpu_bringup_debug)
		dev_info(vm->adev->drm.dev,
			 "flush_step: vm %u pgd_ready %u needs_flush %u dependency %d\n",
			 vm->id, LOONGGPU_VM_PGD_READY(vm) ? 1 : 0,
			 vm->needs_flush ? 1 : 0,
			 dependency ? dma_fence_get_status(dependency) : 0);
	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_prepare_update(vm->adev, vm, prepared, out_fence,
					 retirement, true, dependency);
	if (ret == LOONGGPU_VM_WAIT_SLOT)
		ret = LOONGGPU_VM_UPDATE_RETRY;
	if (loonggpu_bringup_debug)
		dev_info(vm->adev->drm.dev,
			 "flush_step: vm %u prepare_update ret %d\n", vm->id, ret);
	if (!ret) {
		/* Success covers the current dirty generation, not just an old
		 * fence. No new detach enters while pt_lock is held. */
		loonggpu_vm_pt_free_pending_locked(vm);
		dma_fence_put(*out_fence);
		*out_fence = dma_fence_get(vm->update_fence);
	}
	mutex_unlock(&vm->pt_lock);
	return ret;
}

/* Final withdrawal starts with no runtime locks. Success returns with reset
 * reader and VM writer held through unlink/unpin; failures hold neither. The
 * caller serializes this banned/drained VM's teardown. GPUVA/BO owners remain
 * intact while the exact maintenance dependency is pending or failed. */
static int loonggpu_vm_lock_retirement(struct loonggpu_vm *vm,
				       struct loonggpu_fence **prepared)
{
	struct dma_fence *dependency = NULL;
	unsigned long deadline = 0;
	bool started = false;
#ifdef __KERNEL__
	bool command_budget = false;
#endif
	int ret;

	for (;;) {
		struct dma_fence *next = NULL;

		/* Preserve the exact prior error even if reset/PM now refuses us. */
		ret = dependency ? dma_fence_get_status(dependency) : 0;
		if (ret < 0)
			break;
		ret = loonggpu_reset_read_lock(vm->adev);
		if (ret)
			break;
		down_write(&vm->lock);
		if (WARN_ON_ONCE(!READ_ONCE(vm->banned)) || vm->rollback_failed)
			ret = -EIO;
		else
			ret = loonggpu_vm_flush_step(vm, NULL, prepared, dependency, &next,
					       true, LOONGGPU_VM_TICKET_LIMIT_SKIP);
		dma_fence_put(dependency);
		dependency = next;
		if (!ret)
			break;
		up_write(&vm->lock);
		loonggpu_reset_read_unlock(vm->adev);
		if (ret < 0)
			break;
		if (!started) {
			started = true;
			deadline = jiffies + msecs_to_jiffies(LOONGGPU_VM_FLUSH_TIMEOUT_MS);
		}
#ifdef __KERNEL__
		if (!command_budget && loonggpu_vm_update_is_cmdport(vm, dependency)) {
			command_budget = true;
			deadline = jiffies + msecs_to_jiffies(LOONGGPU_VM_CMDPORT_BUDGET_MS);
		}
#endif
		if (!time_before(jiffies, deadline)) {
			ret = -ETIMEDOUT;
			break;
		}
		if (ret == LOONGGPU_VM_UPDATE_ALLOC) {
			/* The guaranteed final UNMAP path replenishes only on demand,
			 * outside reset/VM/reservation/PT; no old owner is released. */
			*prepared = loonggpu_vm_bind_fence_take_required(vm);
		} else if (ret == LOONGGPU_VM_UPDATE_WAIT || ret == LOONGGPU_VM_UPDATE_RETRY) {
			usleep_range(50, 100);
		} else {
			ret = -EIO;
			break;
		}
	}
	dma_fence_put(dependency);
	return ret;
}

int loonggpu_vm_flush_async(struct loonggpu_vm *vm,
			    struct loonggpu_vm_op **cmd_op,
			    struct loonggpu_fence **prepared,
			    struct dma_fence *dependency,
			    struct dma_fence **out_fence,
			    bool retirement,
			    u64 ticket_limit)
{
	return loonggpu_vm_flush_step(vm, cmd_op, prepared, dependency, out_fence,
				      retirement, ticket_limit);
}

/*
 * Called before hardware state can be lost, including failed reset/rebuild.
 * The lifecycle owner excludes runtime readers (or has not published the
 * device yet). Keep all update/use fences and table ownership: invalidating
 * an installation is not completion of the work that used it.
 */
void loonggpu_vm_invalidate_hw(struct loonggpu_device *adev)
{
#ifdef __KERNEL__
	unsigned int i;
	unsigned long flags;
#endif

	atomic_inc(&adev->vmid_gen);
#ifdef __KERNEL__
	spin_lock_irqsave(&adev->vmid_lock, flags);
	for (i = 0; i < ARRAY_SIZE(adev->vmid_vm); i++)
		if (adev->vmid_vm[i]) {
			LOONGGPU_VM_PGD_READY_SET(adev->vmid_vm[i], false);
			WRITE_ONCE(adev->vmid_vm[i]->first_install_pending, false);
			WRITE_ONCE(adev->vmid_vm[i]->first_install_credit_reserved, false);
			WRITE_ONCE(adev->vmid_vm[i]->invalidated_gen, 0);
			spin_lock(&adev->vmid_vm[i]->consumed_gen_lock);
			memset(adev->vmid_vm[i]->consumed_gen, 0,
			       sizeof(adev->vmid_vm[i]->consumed_gen));
			spin_unlock(&adev->vmid_vm[i]->consumed_gen_lock);
		}
	spin_unlock_irqrestore(&adev->vmid_lock, flags);
#endif
}

#ifdef __KERNEL__
void loonggpu_vm_note_consumed_generation(struct loonggpu_vm *vm,
					  const struct loonggpu_vm_exec_state *state)
{
	unsigned long flags;

	if (state->ring_type >= LOONGGPU_RING_COUNT)
		return;
	spin_lock_irqsave(&vm->consumed_gen_lock, flags);
	/* The hardware epoch identifies a reset generation, while owner_epoch
	 * identifies the VMID owner captured by this job.  Both are required by
	 * the ledger contract before a retirement callback may advance it. */
	if (state->owner_epoch == READ_ONCE(vm->owner_epoch) &&
	    state->hardware_epoch == atomic_read(&vm->adev->vmid_gen) &&
	    vm->consumed_gen[state->ring_type] < state->pte_gen)
		vm->consumed_gen[state->ring_type] = state->pte_gen;
	spin_unlock_irqrestore(&vm->consumed_gen_lock, flags);
}
#endif

/* Called only after hardware rebuild and the ring liveness checks succeeded. */
void loonggpu_vm_reset_completed(struct loonggpu_device *adev)
{
	struct loonggpu_gart *gart = &adev->gart;

	loonggpu_reset_assert_exclusive(adev);
	mutex_lock(&gart->update_lock);
	dma_fence_put(gart->update_fence);
	gart->update_fence = NULL;
	gart->update_pending = false;
	gart->flushed_gen = 0;
	gart->programmed_gen = 0;
	mutex_unlock(&gart->update_lock);
	/* Client last_use errors remain owned: recovery is not DMA retirement. */
}

/* The registry borrows the file or retained owner's reference. Removal
 * erases the entry before dropping that reference. Retained diagnostics
 * skip live owners without ever taking their final reference. */
static struct loonggpu_vm *loonggpu_vm_next_owner(struct loonggpu_device *adev,
						  unsigned long *index,
						  unsigned int *live)
{
	struct loonggpu_vm *vm;

	xa_lock(&adev->logical_vms);
	while ((vm = xa_find(&adev->logical_vms, index, INT_MAX, XA_PRESENT))) {
		(*index)++;
		if (!live || READ_ONCE(vm->retained)) {
			drm_gpuvm_get(&vm->gpuvm);
			break;
		}
		(*live)++;
	}
	xa_unlock(&adev->logical_vms);
	return vm;
}

struct loonggpu_vm *loonggpu_vm_next(struct loonggpu_device *adev, unsigned long *index)
{
	return loonggpu_vm_next_owner(adev, index, NULL);
}

static int loonggpu_vm_register_vmid(struct loonggpu_device *adev,
				    struct loonggpu_vm *vm)
{
	unsigned long flags;
	int ret;

	ret = xa_alloc(&adev->logical_vms, &vm->registry_id, vm,
		       XA_LIMIT(1, INT_MAX), GFP_KERNEL);
	if (!ret && vm->vmid) {
		spin_lock_irqsave(&adev->vmid_lock, flags);
		adev->vmid_vm[vm->vmid] = vm;
		spin_unlock_irqrestore(&adev->vmid_lock, flags);
	}
	return ret;
}

static void loonggpu_vm_unregister_vmid(struct loonggpu_device *adev,
					struct loonggpu_vm *vm)
{
	unsigned long flags;

	/*
	 * Only this VMID is being returned, after its owner was banned and its
	 * consumers retired. A fresh VM starts with vmid_programmed == -1 and
	 * must install its own directory; queued jobs retain the banned old VM.
	 * Do not invalidate the device's hardware epoch here: unrelated VMs may
	 * be waiting for maintenance and would mistake this release for reset,
	 * returning -EAGAIN after a successful update. Actual hardware state loss
	 * is tracked exclusively by loonggpu_vm_invalidate_hw().
	 */
	xa_erase(&adev->logical_vms, vm->registry_id);
	mutex_lock(&adev->vmid_mgr.lock);
	spin_lock_irqsave(&adev->vmid_lock, flags);
	if (adev->vmid_vm[vm->vmid] == vm)
		adev->vmid_vm[vm->vmid] = NULL;
	spin_unlock_irqrestore(&adev->vmid_lock, flags);
	mutex_unlock(&adev->vmid_mgr.lock);
	spin_lock_irqsave(&vm->tickets_lock, flags);
	WRITE_ONCE(vm->state, LOONGGPU_VM_STATE_RETIRED);
	spin_unlock_irqrestore(&vm->tickets_lock, flags);
}

void loonggpu_vm_ban_reason(struct loonggpu_vm *vm,
			    enum loonggpu_vm_dead_reason reason, int error)
{
	unsigned long flags;

	if (!vm)
		return;

	spin_lock_irqsave(&vm->tickets_lock, flags);
	if (vm->state == LOONGGPU_VM_STATE_LIVE ||
	    vm->state == LOONGGPU_VM_STATE_DRAINING) {
		WRITE_ONCE(vm->dead_reason, reason);
		WRITE_ONCE(vm->last_error, error);
		WRITE_ONCE(vm->state, LOONGGPU_VM_STATE_DEAD);
		WRITE_ONCE(vm->banned, true);
	}
	spin_unlock_irqrestore(&vm->tickets_lock, flags);
}

void loonggpu_vm_ban(struct loonggpu_vm *vm)
{
	loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_EXPLICIT, -EIO);
}

enum loonggpu_vm_dead_reason
loonggpu_vm_dead_reason(const struct loonggpu_vm *vm)
{
	return vm ? READ_ONCE(vm->dead_reason) : LOONGGPU_VM_DEAD_NONE;
}

enum loonggpu_vm_state loonggpu_vm_state(const struct loonggpu_vm *vm)
{
	if (!vm)
		return LOONGGPU_VM_STATE_RETIRED;
	return READ_ONCE(vm->state);
}

int loonggpu_vm_last_error(const struct loonggpu_vm *vm)
{
	return vm ? READ_ONCE(vm->last_error) : 0;
}


/*
 * Historical conservative delay after last_use completion.  It was introduced
 * during texture corruption investigation; the later investigation did not
 * establish CP-fence/native-pipeline lag as that defect's cause.  In particular,
 * 5 ms is not a documented DMA drain bound or a substitute for retirement.
 * Keep the existing behavior until the native-engine retirement contract is
 * established independently.  Failed last_use never reaches this delay.
 */
/*
 * Default 0, same reasoning as bo_destroy_wait_ms: the delay supplies no
 * retirement proof, so the default path trusts the fences it already waited
 * for.  Set the parameter to reproduce the historical 5 ms behaviour; the
 * native-engine retirement contract remains UNRESOLVED.
 */
static uint loonggpu_vm_close_delay_ms = 0;
module_param_named(vm_close_delay_ms, loonggpu_vm_close_delay_ms, uint, 0644);
MODULE_PARM_DESC(vm_close_delay_ms,
		 "extra milliseconds after the rings report idle (0 default, historical 5); no completion proof");

int loonggpu_vm_wait_idle(struct loonggpu_vm *vm)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(2000);
	int ret;

	/* The caller owns the VM throughout retirement. Only snapshot emitted
	 * users under pt_lock: completion/reset bookkeeping must not be blocked
	 * by this wait. Recheck every engine and rollback state after each slice,
	 * so one pending engine cannot hide a later error from another engine. */
	for (;;) {
		struct dma_fence *pending = NULL;
		unsigned long left;
		long waited;

		mutex_lock(&vm->pt_lock);
		ret = vm->rollback_failed ? -EIO : loonggpu_vm_pending_use(vm, &pending);
		mutex_unlock(&vm->pt_lock);
		if (ret <= 0) {
			if (ret)
				return ret;
			break;
		}
		left = time_before(jiffies, deadline) ? deadline - jiffies : 0;
		if (!left) {
			dma_fence_put(pending);
			return -ETIMEDOUT;
		}
		if (left > msecs_to_jiffies(20))
			left = msecs_to_jiffies(20);
		waited = dma_fence_wait_timeout(pending, false, left);
		/* Inspect our owned snapshot before dropping it: a replacement
		 * last_use slot must not hide an error on the fence we waited for. */
		ret = dma_fence_get_status(pending);
		if (ret < 0) {
			loonggpu_vm_use_error(vm, pending, ret);
			dma_fence_put(pending);
			return ret;
		}
		dma_fence_put(pending);
		if (waited < 0)
			return waited;
	}

	/* Preserve the historical delay; it supplies no extra retirement proof. */
	if (loonggpu_vm_close_delay_ms)
		msleep(loonggpu_vm_close_delay_ms);

	return 0;
}
