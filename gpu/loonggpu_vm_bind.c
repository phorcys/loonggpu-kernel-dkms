// SPDX-License-Identifier: MIT
/*
 * LoongGPU VM_BIND.
 *
 * One ioctl carries an array of operations (MAP/UNMAP/REPLACE), an array of in
 * syncobj handles whose fences must signal before any PTE is written, and an
 * array of out syncobj handles that signal once the PTEs are written and the
 * invalidate has been executed.
 *
 * Default path: accepts the async UAPI's syncobjs but executes synchronously.
 * When async_bind is enabled, DRM_LOONGGPU_VM_BIND_ASYNC selects ordered,
 * dependency-driven PTE installation for the individual request. The default path is not the synchronous
 * VM_BIND interface from drm-vm-bind-async.rst (which accepts no syncobjs).
 * Inputs precede the first PTE edit; output covers the completed invalidate,
 * not DMA drain. Mapping edits consume prepared resources. Ioctl preparation
 * remains fallible for MAP/REPLACE. Pure UNMAP replenishes mandatory small
 * objects outside locks, blocking after reserve exhaustion if needed; async
 * metadata pressure can select synchronous execution before publication.
 *
 * Callbacks retain removed GPUVAs, their BO associations and pins in a
 * journal. Before publication, rollback restores exact nodes and PTEs;
 * it does not re-enter split/merge or allocate resources. A failed restoration
 * bans the VM and retains the remaining journal until explicit recovery.
 */
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>
#include <linux/dma-resv.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/refcount.h>
#include <linux/uaccess.h>

#include <drm/drm_device.h>
#include <drm/drm_exec.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gpuvm.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_print.h>
#include <drm/drm_syncobj.h>
#include <drm/ttm/ttm_bo.h>

#include <drm/loonggpu_drm.h>

#include "loonggpu_drv.h"
#include "loonggpu_fence.h"
#include "loonggpu_ttm.h"
#include "loonggpu_vm.h"
#include "loonggpu_reset.h"
#include "loonggpu_sync.h"
#include "loonggpu_sync_native.h"
#include "loonggpu_vm_bind_internal.h"
#include "loonggpu_vm_update.h"

/* Experimental until queued admission, teardown and PM have hardware coverage. */
static bool loonggpu_async_bind;
module_param_named(async_bind, loonggpu_async_bind, bool, 0444);

/* Keep the capability query symbol available while the proven synchronous
 * bind implementation is restored.  Queued bind remains disabled by default. */
bool loonggpu_vm_bind_async_enabled(void)
{
	return READ_ONCE(loonggpu_async_bind);
}
MODULE_PARM_DESC(async_bind, "allow per-request asynchronous VM_BIND (DRM_LOONGGPU_VM_BIND_ASYNC)");

/* Each generation owns its admission and retained-owner tracking arrays. A request retains its
 * selected generation until the worker and journal have released their users.
 * Replacing the VM's spare generation must not free a live request's arrays.
 * References protect lifetime, not concurrent writes: each generation may be
 * borrowed by only one request, under the capture/admission serialization. */

/*
 * Capture storage that must exist before a resource-pressure UNMAP can be
 * admitted.  The slot is per VM and is held until the request retires; a
 * waiter sleeps without admission, VM, reset or reservation locks. Ordinary
 * requests use private storage; only a pressure borrower retains this slot
 * through retirement. Maintenance fence reserves
 * are independent allocations: arming transfers them out of this reserve.
 */

/*
 * Raw fences have no dma-fence references. Only unused raw storage returns here.
 * Once armed, a fence has no pointer back into the VM and uses core RCU release.
 * The caller owns a VM reference; allocation and replenishment occur before
 * acquiring reset access, the VM writer or BO reservations.
 */
void loonggpu_vm_bind_fence_return(struct loonggpu_vm *vm,
					 struct loonggpu_fence **raw)
{
	struct loonggpu_vm_bind_reserve *reserve = vm->bind_reserve;
	struct loonggpu_fence *fence = *raw;
	unsigned long flags;
	unsigned int i;

	*raw = NULL;
	if (!fence)
		return;
	if (reserve) {
		spin_lock_irqsave(&vm->bind_reserve_lock, flags);
		for (i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
			if (reserve->fences[i])
				continue;
			reserve->fences[i] = fence;
			fence = NULL;
			break;
		}
		spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
	}
	kfree(fence);
}

static void loonggpu_vm_bind_fence_refill(struct loonggpu_vm *vm)
{
	struct loonggpu_vm_bind_reserve *reserve = vm->bind_reserve;
	unsigned int i;

	if (!reserve)
		return;
	for (i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
		struct loonggpu_fence *raw;

		if (READ_ONCE(reserve->fences[i]))
			continue;
		raw = loonggpu_fence_alloc();
		if (!raw)
			break; /* Existing reserves remain usable under pressure. */
		loonggpu_vm_bind_fence_return(vm, &raw);
	}
}

struct loonggpu_fence *loonggpu_vm_bind_fence_take(struct loonggpu_vm *vm,
						 bool unmap_only, gfp_t gfp)
{
	struct loonggpu_vm_bind_reserve *reserve = vm->bind_reserve;
	struct loonggpu_fence *raw = NULL;
	unsigned long flags;
	unsigned int i;

	/* MAP/REPLACE cannot consume the emergency UNMAP reserve. */
	if (unmap_only && reserve) {
		spin_lock_irqsave(&vm->bind_reserve_lock, flags);
		for (i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
			raw = reserve->fences[i];
			if (raw) {
				reserve->fences[i] = NULL;
				break;
			}
		}
		spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
	}
	return raw ?: kzalloc_obj(*raw, gfp);
}

/* Resource release may not fail solely because raw completion storage is
 * exhausted. Shared by synchronous pure UNMAP and final VM withdrawal. Call
 * before reset/VM/BO locks; initialized fences are never recycled or waited on. */
struct loonggpu_fence *loonggpu_vm_bind_fence_take_required(struct loonggpu_vm *vm)
{
	struct loonggpu_fence *raw = loonggpu_vm_bind_fence_take(vm, true, GFP_KERNEL);

	if (!raw) {
		BUILD_BUG_ON(sizeof(*raw) > PAGE_SIZE);
		raw = kzalloc_obj(*raw, GFP_KERNEL | __GFP_NOFAIL);
	}
	return raw;
}

/* Only unpublished chain storage is eligible for return, never syncobj-owned
 * chains. Slots correspond to output indices, including mixed binary outputs. */
static void loonggpu_vm_bind_chains_return(struct loonggpu_vm *vm,
					  struct loonggpu_sync_native *native)
{
	struct loonggpu_vm_bind_reserve *reserve = vm->bind_reserve;
	unsigned long flags;
	u32 i;

	if (!native)
		return;
	for (i = 0; i < native->count; i++) {
		struct dma_fence_chain *raw = native->chains[i];

		native->chains[i] = NULL;
		if (!raw)
			continue;
		if (reserve) {
			spin_lock_irqsave(&vm->bind_reserve_lock, flags);
			if (!reserve->chains[i]) {
				reserve->chains[i] = raw;
				raw = NULL;
			}
			spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
		}
		dma_fence_chain_free(raw);
	}
}

static int loonggpu_vm_bind_sync_prepare(struct loonggpu_vm *vm,
					struct loonggpu_sync_native *native,
					bool unmap_only, bool synchronous)
{
	struct loonggpu_vm_bind_reserve *reserve = vm->bind_reserve;
	unsigned long flags;
	u32 i;

	if (!native || native->count > LOONGGPU_VM_BIND_MAX_SYNCS)
		return -EINVAL;
	if (!unmap_only || !reserve)
		return loonggpu_sync_native_prepare(native);

	for (i = 0; i < native->count; i++) {
		if (!native->points[i] || native->chains[i])
			continue;
		spin_lock_irqsave(&vm->bind_reserve_lock, flags);
		native->chains[i] = reserve->chains[i];
		reserve->chains[i] = NULL;
		spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
		if (!native->chains[i])
			native->chains[i] = dma_fence_chain_alloc();
		if (!native->chains[i] && synchronous) {
			/* Published chains can outlive the VM. Never wait for their
			 * external owners or recycle an initialized chain. */
			BUILD_BUG_ON(sizeof(*native->chains[i]) > PAGE_SIZE);
			native->chains[i] = kzalloc_obj(*native->chains[i],
						      GFP_KERNEL | __GFP_NOFAIL);
		}
		if (!native->chains[i]) {
			loonggpu_vm_bind_chains_return(vm, native);
			return -ENOMEM;
		}
	}
	return 0;
}

/* Best-effort replenishment outside reset/VM/BO locks. A failed refill must
 * neither discard the surviving reserve nor wait for external fence owners. */
static void loonggpu_vm_bind_chains_refill(struct loonggpu_vm *vm)
{
	struct loonggpu_vm_bind_reserve *reserve = vm->bind_reserve;
	unsigned long flags;
	u32 i;

	if (!reserve)
		return;
	for (i = 0; i < LOONGGPU_VM_BIND_MAX_SYNCS; i++) {
		struct dma_fence_chain *raw;

		if (READ_ONCE(reserve->chains[i]))
			continue;
		raw = dma_fence_chain_alloc();
		if (!raw)
			break;
		spin_lock_irqsave(&vm->bind_reserve_lock, flags);
		if (!reserve->chains[i]) {
			reserve->chains[i] = raw;
			raw = NULL;
		}
		spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
		dma_fence_chain_free(raw);
	}
}

int loonggpu_vm_bind_reserve_claim(struct loonggpu_vm *vm,
					 struct loonggpu_vm_bind_reserve **out)
{
	struct loonggpu_vm_bind_reserve *reserve = READ_ONCE(vm->bind_reserve);
	unsigned long flags;
	int ret;

	*out = NULL;
	if (!reserve)
		return -ENOMEM;

	for (;;) {
		spin_lock_irqsave(&vm->bind_reserve_lock, flags);
		if (!reserve->busy) {
			reserve->busy = true;
			spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
			*out = reserve;
			return 0;
		}
		spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);

		if (READ_ONCE(vm->banned))
			return -ENOENT;
		ret = wait_event_killable(vm->bind_reserve_wait,
					  !READ_ONCE(reserve->busy) ||
					  READ_ONCE(vm->banned));
		if (ret)
			return ret;
	}
}

static void loonggpu_vm_bind_reserve_release(struct loonggpu_vm *vm,
					     struct loonggpu_vm_bind_reserve *reserve)
{
	unsigned long flags;

	if (!reserve)
		return;
	spin_lock_irqsave(&vm->bind_reserve_lock, flags);
	WARN_ON_ONCE(!reserve->busy);
	reserve->busy = false;
	spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
	wake_up_all(&vm->bind_reserve_wait);
}

bool loonggpu_vm_bind_ops_unmap_only(
		const struct drm_loonggpu_vm_bind_op *ops, u32 count)
{
	u32 i;

	for (i = 0; i < count; i++)
		if (ops[i].op != DRM_LOONGGPU_VM_BIND_OP_UNMAP)
			return false;
	return true;
}

/* Only nonempty MAP-only batches preserve every existing translation.
 * In particular, an ordered zero-op barrier still waits prior EXECs. */
bool loonggpu_vm_bind_ops_additive(
		const struct drm_loonggpu_vm_bind_op *ops, u32 count)
{
	u32 i;

	if (!count)
		return false;
	for (i = 0; i < count; i++)
		if (ops[i].op != DRM_LOONGGPU_VM_BIND_OP_MAP)
			return false;
	return true;
}

static void loonggpu_vm_bind_owners_put(struct loonggpu_vm_bind_owners *owners)
{
	if (!owners || !refcount_dec_and_test(&owners->refs))
		return;
	kvfree(owners->retained);
	kvfree(owners->admission_objects);
	kfree(owners);
}

/* Caller serializes the spare-pointer lookup/replacement. The reference does
 * not permit two requests to use the same mutable tracking arrays at once. */
static struct loonggpu_vm_bind_owners *
loonggpu_vm_bind_owners_get(struct loonggpu_vm_bind_owners *owners)
{
	if (owners)
		refcount_inc(&owners->refs);
	return owners;
}

/* Allocate a private generation before acquiring reset/VM/BO locks. */
static struct loonggpu_vm_bind_owners *
loonggpu_vm_bind_owners_alloc(unsigned int capacity)
{
	struct loonggpu_vm_bind_owners *owners;

	owners = kzalloc(sizeof(*owners), GFP_KERNEL);
	if (!owners)
		return NULL;
	refcount_set(&owners->refs, 1);
	owners->retained = kvcalloc(capacity, sizeof(*owners->retained), GFP_KERNEL);
	owners->admission_objects = kvcalloc((size_t)capacity + 1,
					 sizeof(*owners->admission_objects), GFP_KERNEL);
	if (!owners->retained || !owners->admission_objects) {
		loonggpu_vm_bind_owners_put(owners);
		return NULL;
	}
	owners->capacity = capacity;
	return owners;
}

/* Admission serialization protects the spare pointer. An old borrower keeps
 * its own generation alive; replacing the spare never replaces its arrays. */
static int loonggpu_vm_bind_reserve_grow(struct loonggpu_vm_bind_reserve *reserve,
					 unsigned int capacity)
{
	struct loonggpu_vm_bind_owners *owners, *old = reserve->owners;

	if (old && capacity <= old->capacity)
		return 0;
	owners = loonggpu_vm_bind_owners_alloc(capacity);
	if (!owners)
		return -ENOMEM;
	reserve->owners = owners;
	loonggpu_vm_bind_owners_put(old);
	return 0;
}

/* The admission mutex prevents a later MAP from publishing new owners between
 * this count and our logical transaction. Workers can retire old generations;
 * any failed rollback bans the VM before another transaction can mutate it. */
static int loonggpu_vm_bind_owner_capacity(struct loonggpu_vm *vm,
					 const struct drm_loonggpu_vm_bind_op *ops,
					 u32 count, unsigned int *out)
{
	struct drm_gpuva *va;
	u64 capacity = 1;
	u32 i;
	int ret;

	lockdep_assert_held(&vm->bind_admission_lock);
	for (i = 0; i < count; i++)
		if (ops[i].op != DRM_LOONGGPU_VM_BIND_OP_UNMAP)
			capacity++;
	ret = down_read_killable(&vm->lock);
	if (ret)
		return ret;
	drm_gpuvm_for_each_va(va, &vm->gpuvm) {
		if (va->gem.obj)
			capacity++;
	}
	up_read(&vm->lock);
	if (capacity > U32_MAX - 1)
		return -E2BIG;
	*out = capacity;
	return 0;
}

static int loonggpu_vm_bind_reserve_prepare(struct loonggpu_vm *vm,
					 struct loonggpu_vm_bind_reserve *reserve,
					 const struct drm_loonggpu_vm_bind_op *ops,
					 u32 count)
{
	unsigned int capacity;
	int ret;

	if (!reserve || loonggpu_vm_bind_ops_unmap_only(ops, count))
		return 0;
	ret = loonggpu_vm_bind_owner_capacity(vm, ops, count, &capacity);
	if (ret || capacity <= reserve->owners->capacity)
		return ret;
	capacity = min_t(u64, max_t(u64, capacity,
				   (u64)reserve->owners->capacity * 2), U32_MAX - 1);
	return loonggpu_vm_bind_reserve_grow(reserve, capacity);
}

static int loonggpu_vm_bind_validate(struct loonggpu_device *adev,
				     struct drm_file *file,
				     const struct drm_loonggpu_vm_bind_op *op,
				     struct drm_gem_object **obj)
{
	u64 end = op->addr + op->range;

	if (end < op->addr)
		return -EINVAL;
	if (op->pad || op->pad2)
		return -EINVAL;
	if (op->flags & ~LOONGGPU_VM_BIND_FLAG_KNOWN)
		return -EINVAL;
	if ((op->addr & (LOONGGPU_PAGE_SIZE - 1)) || !op->range ||
	    (op->range & (LOONGGPU_PAGE_SIZE - 1)))
		return -EINVAL;

	switch (op->op) {
	case DRM_LOONGGPU_VM_BIND_OP_MAP:
	case DRM_LOONGGPU_VM_BIND_OP_REPLACE:
		if (!op->bo_handle)
			return -EINVAL;
		if (op->offset & (LOONGGPU_PAGE_SIZE - 1))
			return -EINVAL;
		*obj = drm_gem_object_lookup(file, op->bo_handle);
		if (!*obj)
			return -ENOENT;
		{
			struct loonggpu_bo *bo =
				loonggpu_bo_from_obj(*obj);

			/*
			 * Wrap-safe: offset + range is UAPI input and a wrapped
			 * comparison would accept a mapping past the end of the
			 * object.
			 */
			if (op->offset > bo->size ||
			    op->range > bo->size - op->offset) {
				drm_gem_object_put(*obj);
				*obj = NULL;
				return -EINVAL;
			}
		}
		return 0;
	case DRM_LOONGGPU_VM_BIND_OP_UNMAP:
		return 0;
	default:
		return -EINVAL;
	}
}

/* ---------------------------------------------------------------- */
/* Bind context: pre-allocated gpuva slots and the undo log          */
/* ---------------------------------------------------------------- */

/*
 * A partial UNMAP can grow the live GPUVA tree by splitting a mapping. Neither
 * its surviving nodes nor externally referenced fences can be recycled merely
 * because a request retired. A finite pool alone cannot guarantee unbind.
 *
 * Only valid, nonempty, pure UNMAP capture uses this path, after ordinary
 * allocation fails. All objects are individually bounded to one page; no VM,
 * BO, reset or spin lock is held and no output has been published. The allocator
 * may block indefinitely; this is an allocation guarantee, not a latency bound.
 * MAP/REPLACE and initial VM creation retain fallible allocation.
 */
static void loonggpu_vm_bind_unmap_slots(struct loonggpu_vm_bind_ctx *ctx)
{
	BUILD_BUG_ON(sizeof(*ctx->prev_va) > PAGE_SIZE);
	BUILD_BUG_ON(sizeof(*ctx->prev_pin) > PAGE_SIZE);
	if (!ctx->prev_va)
		ctx->prev_va = kzalloc_obj(*ctx->prev_va, GFP_KERNEL | __GFP_NOFAIL);
	if (!ctx->next_va)
		ctx->next_va = kzalloc_obj(*ctx->next_va, GFP_KERNEL | __GFP_NOFAIL);
	if (!ctx->prev_pin)
		ctx->prev_pin = kzalloc_obj(*ctx->prev_pin, GFP_KERNEL | __GFP_NOFAIL);
	if (!ctx->next_pin)
		ctx->next_pin = kzalloc_obj(*ctx->next_pin, GFP_KERNEL | __GFP_NOFAIL);
}

/*
 * MAP needs one GPUVA; a split can need two survivor GPUVAs. Reserve these
 * three slots per user operation for the entire batch. A consumed slot is
 * handed to the tree; unconsumed slots are released under the transaction locks.
 * MAP also needs a standalone journal record. Each removed VA already embeds
 * its removal record, so an UNMAP spanning many VAs needs no per-VA allocation.
 * A range has at most two survivors; their pin records are prepared here too.
 */
static int loonggpu_vm_bind_ctx_slots(struct loonggpu_vm_bind_ctx *ctx, bool map)
{
	struct loonggpu_vm_bind_ctx saved = *ctx;

	if (map && !ctx->new_va)
		ctx->new_va = kzalloc(sizeof(*ctx->new_va), GFP_KERNEL);
	if (!ctx->prev_va)
		ctx->prev_va = kzalloc(sizeof(*ctx->prev_va), GFP_KERNEL);
	if (!ctx->next_va)
		ctx->next_va = kzalloc(sizeof(*ctx->next_va), GFP_KERNEL);

	if (map && !ctx->map_undo)
		ctx->map_undo = kzalloc_obj(*ctx->map_undo, GFP_KERNEL);
	if (!ctx->prev_pin)
		ctx->prev_pin = kzalloc_obj(*ctx->prev_pin, GFP_KERNEL);
	if (!ctx->next_pin)
		ctx->next_pin = kzalloc_obj(*ctx->next_pin, GFP_KERNEL);

	if ((map && (!ctx->new_va || !ctx->map_undo)) ||
	    !ctx->prev_va || !ctx->next_va || !ctx->prev_pin || !ctx->next_pin) {
		if (ctx->new_va != saved.new_va)
			kfree(ctx->new_va);
		ctx->new_va = saved.new_va;
		if (ctx->prev_va != saved.prev_va)
			kfree(ctx->prev_va);
		ctx->prev_va = saved.prev_va;
		if (ctx->next_va != saved.next_va)
			kfree(ctx->next_va);
		ctx->next_va = saved.next_va;
		if (ctx->map_undo != saved.map_undo)
			kfree(ctx->map_undo);
		ctx->map_undo = saved.map_undo;
		if (ctx->prev_pin != saved.prev_pin)
			kfree(ctx->prev_pin);
		ctx->prev_pin = saved.prev_pin;
		if (ctx->next_pin != saved.next_pin)
			kfree(ctx->next_pin);
		ctx->next_pin = saved.next_pin;
		return -ENOMEM;
	}

	return 0;
}

static void loonggpu_vm_bind_ctx_slots_free(struct loonggpu_vm_bind_ctx *ctx)
{
	bool reserved = ctx->slots_reserved;

	if (reserved) {
		struct loonggpu_vm_bind_reserve *reserve = ctx->vm->bind_reserve;
		struct loonggpu_vm_bind_ctx *raw =
			&reserve->raw_slots[ctx - reserve->batch];

		/* The capture slot is exclusively owned through retirement. Only
		 * unconsumed objects return; transferred ones have ordinary kfree
		 * lifetimes and never point back into the VM reserve. */
		if (ctx->new_va) {
			WARN_ON_ONCE(raw->new_va);
			raw->new_va = ctx->new_va;
			ctx->new_va = NULL;
		}
		if (ctx->prev_va) {
			WARN_ON_ONCE(raw->prev_va);
			raw->prev_va = ctx->prev_va;
			ctx->prev_va = NULL;
		}
		if (ctx->next_va) {
			WARN_ON_ONCE(raw->next_va);
			raw->next_va = ctx->next_va;
			ctx->next_va = NULL;
		}
		if (ctx->map_undo) {
			WARN_ON_ONCE(raw->map_undo);
			raw->map_undo = ctx->map_undo;
			ctx->map_undo = NULL;
		}
		if (ctx->prev_pin) {
			WARN_ON_ONCE(raw->prev_pin);
			raw->prev_pin = ctx->prev_pin;
			ctx->prev_pin = NULL;
		}
		if (ctx->next_pin) {
			WARN_ON_ONCE(raw->next_pin);
			raw->next_pin = ctx->next_pin;
			ctx->next_pin = NULL;
		}
		ctx->slots_reserved = false;
		return;
	}
	kfree(ctx->new_va);
	kfree(ctx->prev_va);
	kfree(ctx->next_va);
	kfree(ctx->map_undo);
	kfree(ctx->prev_pin);
	kfree(ctx->next_pin);
	ctx->map_undo = NULL;
	ctx->prev_pin = ctx->next_pin = NULL;
	ctx->new_va = NULL;
	ctx->prev_va = NULL;
	ctx->next_va = NULL;
}

/* Raw slots own no GPUVA links, BO associations or pins and need no VM locks. */
static void loonggpu_vm_bind_storage_free(struct loonggpu_vm_bind_ctx *batch,
					 u32 count)
{
	u32 i;
	bool reserved;

	if (!batch)
		return;
	reserved = count && batch[0].slots_reserved;
	for (i = 0; i < count; i++)
		loonggpu_vm_bind_ctx_slots_free(&batch[i]);
	if (!reserved)
		kfree(batch);
}

static void loonggpu_vm_bind_batch_free(struct loonggpu_vm_bind_ctx *batch,
					u32 count)
{
	u32 i;

	if (!batch)
		return;
	for (i = 0; i < count; i++)
		loonggpu_vm_bind_map_fini(&batch[i]);
	loonggpu_vm_bind_storage_free(batch, count);
}

/* Bounded by the captured operation count; allocate before taking any VM/BO lock. */
static int loonggpu_vm_bind_storage_alloc(struct loonggpu_vm *vm,
				 struct loonggpu_vm_pt_plan *pt_plan,
				 const struct drm_loonggpu_vm_bind_op *ops, u32 count,
				 struct loonggpu_vm_bind_reserve *reserve,
				 struct loonggpu_vm_bind_ctx **out)
{
	struct loonggpu_vm_bind_ctx *batch;
	bool use_reserve = reserve;
	bool unmap_only = loonggpu_vm_bind_ops_unmap_only(ops, count);
	u32 i;
	int ret;

	*out = NULL;
	if (!count)
		return 0;
	batch = use_reserve ? reserve->batch :
		kcalloc(count, sizeof(*batch), GFP_KERNEL);
	if (!batch)
		return -ENOMEM;
	if (use_reserve) {
		if (!reserve->objs || !reserve->raw_slots)
			return -ENOMEM;
		/* Refill missing independent objects before any pointer transfers or
		 * VM/BO locks. Failure preserves the existing raw reserve. */
		for (i = 0; i < count; i++) {
			ret = loonggpu_vm_bind_ctx_slots(&reserve->raw_slots[i],
				ops[i].op != DRM_LOONGGPU_VM_BIND_OP_UNMAP);
			if (ret && unmap_only) {
				loonggpu_vm_bind_unmap_slots(&reserve->raw_slots[i]);
				ret = 0;
			}
			if (ret)
				return ret;
		}
	}

	for (i = 0; i < count; i++) {
		struct loonggpu_vm_bind_ctx *ctx = &batch[i];

		if (use_reserve) {
			struct loonggpu_vm_bind_ctx *raw = &reserve->raw_slots[i];

			memset(ctx, 0, sizeof(*ctx));
			ctx->slots_reserved = true;
			if (ops[i].op != DRM_LOONGGPU_VM_BIND_OP_UNMAP) {
				ctx->new_va = raw->new_va;
				raw->new_va = NULL;
			}
			if (ctx->new_va)
				memset(ctx->new_va, 0, sizeof(*ctx->new_va));
			ctx->prev_va = raw->prev_va;
			raw->prev_va = NULL;
			if (ctx->prev_va)
				memset(ctx->prev_va, 0, sizeof(*ctx->prev_va));
			ctx->next_va = raw->next_va;
			raw->next_va = NULL;
			if (ctx->next_va)
				memset(ctx->next_va, 0, sizeof(*ctx->next_va));
			if (ops[i].op != DRM_LOONGGPU_VM_BIND_OP_UNMAP) {
				ctx->map_undo = raw->map_undo;
				raw->map_undo = NULL;
			}
			if (ctx->map_undo)
				memset(ctx->map_undo, 0, sizeof(*ctx->map_undo));
			ctx->prev_pin = raw->prev_pin;
			raw->prev_pin = NULL;
			if (ctx->prev_pin)
				memset(ctx->prev_pin, 0, sizeof(*ctx->prev_pin));
			ctx->next_pin = raw->next_pin;
			raw->next_pin = NULL;
			if (ctx->next_pin)
				memset(ctx->next_pin, 0, sizeof(*ctx->next_pin));
		}
		ctx->vm = vm;
		ctx->pt_plan = pt_plan;
		ctx->pte_flags = loonggpu_vm_bind_pte_flags(ops[i].flags);
		ctx->access_flags = ops[i].flags;
		INIT_LIST_HEAD(&ctx->undo);
		ret = use_reserve ? 0 : loonggpu_vm_bind_ctx_slots(ctx,
						ops[i].op != DRM_LOONGGPU_VM_BIND_OP_UNMAP);
		if (ret) {
			if (!use_reserve)
				loonggpu_vm_bind_storage_free(batch, count);
			return ret;
		}
	}
	*out = batch;
	return 0;
}

/* Residency/associations and shared page-table plans still require VM/BO locks. */
static int loonggpu_vm_bind_prepare_batch(struct loonggpu_vm_bind_ctx *batch,
				 const struct drm_loonggpu_vm_bind_op *ops,
				 struct drm_gem_object **objs, u32 count)
{
	u32 i;
	int ret;

	for (i = 0; i < count; i++) {
		struct drm_gpuva_op_map map = {};

		if (ops[i].op == DRM_LOONGGPU_VM_BIND_OP_UNMAP)
			continue;
		map.va.addr = ops[i].addr;
		map.va.range = ops[i].range;
		map.gem.obj = objs[i];
		map.gem.offset = ops[i].offset;
		ret = loonggpu_vm_bind_prepare_map(&batch[i], &map);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * Copied user request and owned kernel references. No userspace address, GEM
 * handle lookup or syncobj lookup is needed after capture. This is not yet a
 * prepared GPUVA transaction: conflict checks, residency and page-table
 * preparation still belong to execution under the VM/reservation locks.
 */

void loonggpu_vm_bind_admission_end(struct loonggpu_vm_bind_request *req)
{
	if (req->admission_locked) {
		/* The flag is the ownership record of the outermost runtime lock. */
		lockdep_assert_held(&req->vm->bind_admission_lock);
		req->admission_locked = false;
		mutex_unlock(&req->vm->bind_admission_lock);
	}
}

/* Only pressure fallback may wait for the shared capture slot, and that wait
 * must drop admission serialization:
 * its current borrower may still need this mutex to publish and retire. */
int loonggpu_vm_bind_admission_prepare(struct loonggpu_vm_bind_request *req)
{
	struct loonggpu_vm *vm = req->vm;
	unsigned int capacity;
	int ret;

	if (req->admission_locked)
		return 0; /* Prepublication async-to-sync fallback, same task. */
	/* The admission mutex is never re-entered by a task that already owns it;
	 * the ownership flag above is the only recorded exception. */
retry:
	ret = mutex_lock_killable(&vm->bind_admission_lock);
	if (ret)
		return ret;
	req->admission_locked = true;
	if (READ_ONCE(vm->banned)) {
		ret = -ENOENT;
		goto err;
	}
	if (!req->op_count)
		return 0;
	ret = loonggpu_vm_bind_reserve_prepare(vm, vm->bind_reserve,
					     req->ops, req->op_count);
	if (ret)
		goto err;
	if (req->reserve) {
		/* A lock-free fence wait may have allowed another MAP to grow the
		 * spare. Keep at most one reference and select its current version. */
		if (req->owners != req->reserve->owners) {
			loonggpu_vm_bind_owners_put(req->owners);
			req->owners = loonggpu_vm_bind_owners_get(req->reserve->owners);
		}
		return 0;
	}
	ret = loonggpu_vm_bind_owner_capacity(vm, req->ops, req->op_count, &capacity);
	if (ret)
		goto err;
	/* Reentry precedes transaction preparation: no retained GEM references
	 * or live drm_exec ticket use these arrays yet. Reuse sufficient private
	 * storage so rescanning a large dependency set needs no new allocation. */
	if (req->owners && req->owners->capacity >= capacity)
		return 0;
	loonggpu_vm_bind_owners_put(req->owners);
	req->owners = NULL;
	req->owners = loonggpu_vm_bind_owners_alloc(capacity);
	if (req->owners)
		return 0;
	ret = -ENOMEM;
	if (!loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count))
		goto err;
	loonggpu_vm_bind_admission_end(req);
	ret = loonggpu_vm_bind_reserve_claim(vm, &req->reserve);
	if (ret)
		return ret;
	goto retry; /* Recheck ban and select the current prepaid generation. */
err:
	loonggpu_vm_bind_admission_end(req);
	return ret;
}

void loonggpu_vm_bind_request_free(struct loonggpu_vm_bind_request *req)
{
	struct loonggpu_vm_bind_reserve *reserve;
	struct loonggpu_vm *vm;
	bool reserved_request, inflight_retired;
	u32 i;

	if (!req || req->retained)
		return; /* Failed reentry keeps journal, backing and exact owner set. */
	loonggpu_vm_bind_admission_end(req);
	vm = req->vm;
	inflight_retired = req->inflight_retired;
	reserve = req->reserve;
	reserved_request = reserve && reserve->request == req;
	/* Prepared maps/journal/plan must already be retired under their locks. */
	WARN_ON_ONCE(req->txn.logical_started || !list_empty(&req->txn.ctx.undo) ||
		     !list_empty(&req->txn.pt_plan.tables));
	/* Capture/early admission failure may leave only unprepared raw storage. */
	loonggpu_vm_bind_storage_free(req->txn.batch, req->op_count);
	loonggpu_vm_bind_async_free(req);
	dma_fence_put(req->completion);
	dma_fence_put(req->pte_write);
	loonggpu_vm_op_put(req->txn.install_op);
	loonggpu_vm_op_put(req->txn.ctx.withdraw_op);
	loonggpu_vm_bind_fence_return(req->vm, &req->txn.prepared_fence);
	/* Physical unpin runs after publication/rollback and outside VM access.
	 * Quarantine retains this request and its pins on failed restoration. */
	for (i = 0; i < req->txn.rollback_pin_count; i++) {
		struct drm_gem_object *obj = req->owners->retained[i];

		dma_resv_lock(obj->resv, NULL);
		ttm_bo_unpin(&loonggpu_bo_from_obj(obj)->tbo);
		dma_resv_unlock(obj->resv);
		drm_gem_object_put(obj);
	}
	loonggpu_sync_inputs_fini(&req->inputs);
	if (req->native) {
		loonggpu_vm_bind_chains_return(req->vm, req->native);
		loonggpu_sync_native_fini(req->native);
	} else
		loonggpu_sync_outputs_fini(req->outputs, req->output_count);
	if (req->objs) {
		for (i = 0; i < req->op_count; i++)
			if (req->objs[i])
				drm_gem_object_put(req->objs[i]);
		if (reserve && req->objs == reserve->objs)
			memset(req->objs, 0, req->op_count * sizeof(*req->objs));
		else
			kfree(req->objs);
	}
	loonggpu_vm_bind_owners_put(req->owners);
	if (!reserve || req->ops != reserve->ops)
		kfree(req->ops);
	if (!reserved_request)
		kfree(req);
	/* Releasing the slot lets another capture overwrite req immediately.
	 * No request or reserved-array access is valid beyond this handoff. Keep
	 * our VM reference until release/wakeup and inflight retirement are done:
	 * its final put may also free the VM-owned request and reserve storage. */
	if (reserve)
		loonggpu_vm_bind_reserve_release(vm, reserve);
	if (vm) {
		drm_gpuvm_bo_deferred_cleanup(&vm->gpuvm);
		if (!inflight_retired)
			atomic_dec(&vm->bind_inflight);
		drm_gpuvm_put(&vm->gpuvm);
	}
}

/* Allocation failure has left no private operation snapshot. Check only
 * eligibility to wait for emergency storage, using one bounded stack object.
 * This is not an accepted request: the later full copy is authoritative and
 * must still be pure UNMAP. Otherwise userspace could change the operations
 * while the slot's current borrower is waiting for its input producer. */
int loonggpu_vm_bind_capture_unmap_check(
		const struct drm_loonggpu_vm_bind *args)
{
	const struct drm_loonggpu_vm_bind_op __user *ops = u64_to_user_ptr(args->ops);
	struct drm_loonggpu_vm_bind_op op;
	u32 i;

	for (i = 0; i < args->op_count; i++) {
		if (copy_from_user(&op, &ops[i], sizeof(op)))
			return -EFAULT;
		if (op.op != DRM_LOONGGPU_VM_BIND_OP_UNMAP)
			return -ENOMEM;
	}
	return 0;
}

static const char *loonggpu_vm_pte_timeline(struct dma_fence *fence)
{
	return "vm-bind-pte";
}

static const char *loonggpu_vm_bind_fence_driver(struct dma_fence *fence);

static const struct dma_fence_ops loonggpu_vm_pte_ops = {
	.get_driver_name = loonggpu_vm_bind_fence_driver,
	.get_timeline_name = loonggpu_vm_pte_timeline,
};

/* The same fence survives async-to-sync fallback. Allocate before the
 * request takes admission, reset or reservation locks. A synchronous empty
 * barrier may retire ahead of queued binds, so give it its own timeline. */
static int loonggpu_vm_bind_alloc_completion(struct loonggpu_vm_bind_request *req)
{
	bool unmap = req->inputs.required;
	struct loonggpu_vm_bind_fence *done;

	done = loonggpu_vm_bind_completion_take(req->vm, unmap);
	if (!done && unmap)
		done = kzalloc_obj(*done, GFP_KERNEL | __GFP_NOFAIL);
	if (!done)
		return -ENOMEM;
	spin_lock_init(&done->lock);
	dma_fence_init(&done->base, &loonggpu_vm_bind_fence_ops, &done->lock,
		       req->op_count ? req->vm->bind_context : dma_fence_context_alloc(1), 0);
	set_bit(DMA_FENCE_FLAG_SEQNO64_BIT, &done->base.flags);
	req->completion = &done->base;
	if (req->op_count) {
		struct loonggpu_vm_bind_fence *pte;

		pte = kzalloc_obj(*pte, GFP_KERNEL | (unmap ? __GFP_NOFAIL : 0));
		if (!pte)
			return -ENOMEM;
		dma_fence_init(&pte->base, &loonggpu_vm_pte_ops, NULL,
			       dma_fence_context_alloc(1), 1);
		req->pte_write = &pte->base;
	}
	return 0;
}

/* Capture does not wait for users or modify the GPUVA tree/PTEs. */
static int loonggpu_vm_bind_request_capture(struct loonggpu_device *adev,
					    struct drm_file *file,
					    const struct drm_loonggpu_vm_bind *args,
					    struct loonggpu_vm_bind_request **out)
{
	struct loonggpu_fpriv *fpriv = file->driver_priv;
	struct loonggpu_vm_bind_request *req = NULL;
	struct loonggpu_vm_bind_reserve *reserve = NULL;
	struct loonggpu_vm *vm;
	u32 handles[LOONGGPU_VM_BIND_MAX_SYNCS];
	u32 i;
	bool reserve_claimed = false;
	int ret;

	*out = NULL;
	if (args->flags & ~(DRM_LOONGGPU_SUBMIT_SYNCS |
			    DRM_LOONGGPU_VM_BIND_ASYNC) || args->pad ||
	    args->extensions ||
	    args->op_count > LOONGGPU_VM_BIND_MAX_OPS ||
	    !loonggpu_sync_counts_valid(args->flags & DRM_LOONGGPU_SUBMIT_SYNCS,
				       args->in_syncobj_count, args->out_syncobj_count))
		return -EINVAL;

	/*
	 * Asynchronous admission is a per-request choice.  The module parameter
	 * only decides whether the capability exists at all, and therefore
	 * whether the device query advertises DRM_LOONGGPU_FEATURE_ASYNC_BIND.
	 * A request that selects the capability while it is unavailable is
	 * refused here, before any VM, GPUVA or fence state is touched, rather
	 * than degrading to the synchronous path behind the caller's back.
	 */
	if ((args->flags & DRM_LOONGGPU_VM_BIND_ASYNC) &&
	    !loonggpu_vm_bind_async_enabled())
		return -EINVAL;

	/* Count under the lookup lock, before destroy can remove the VM. */
	vm = loonggpu_vm_lookup_bind(fpriv, args->vm_id);
	if (!vm || READ_ONCE(vm->banned)) {
		ret = -ENOENT;
		if (vm) {
			atomic_dec(&vm->bind_inflight);
			drm_gpuvm_put(&vm->gpuvm);
		}
		return ret;
	}

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (req && args->op_count) {
		req->ops = kcalloc(args->op_count, sizeof(*req->ops), GFP_KERNEL);
		if (!req->ops) {
			kfree(req);
			req = NULL;
		}
	}
	if (!req && args->op_count) {
		/* Only resource-releasing requests may wait for this single slot.
		 * MAP/REPLACE must report allocation failure without depending on
		 * the current borrower (which may itself await this caller). */
		ret = loonggpu_vm_bind_capture_unmap_check(args);
		if (ret)
			goto err;
		ret = loonggpu_vm_bind_reserve_claim(vm, &reserve);
		if (ret)
			goto err;
		reserve_claimed = true;
		req = reserve->request;
		if (!req) {
			ret = -ENOMEM;
			goto err;
		}
		memset(req, 0, sizeof(*req));
		req->reserve = reserve;
		req->ops = reserve->ops;
		reserve_claimed = false;
	}
	if (!req) {
		ret = -ENOMEM;
		goto err;
	}

	INIT_LIST_HEAD(&req->txn.ctx.undo);
	INIT_LIST_HEAD(&req->txn.pt_plan.tables);
	/* Synchronous installation snapshots the ticket ledger at the command-port
	 * step.  Async publication replaces this with its exact admission sequence,
	 * including sequence zero when no EXEC was admitted yet. */
	req->txn.ticket_limit = LOONGGPU_VM_TICKET_LIMIT_CURRENT;
	req->txn.ctx.pt_plan = &req->txn.pt_plan;
	req->txn.ctx.vm = vm;
	req->vm = vm;
	if (args->flags & DRM_LOONGGPU_VM_BIND_ASYNC)
		req->op_id = loonggpu_vm_op_alloc_id();
	req->op_count = args->op_count;
	req->output_count = args->out_syncobj_count;
	if (req->op_count && copy_from_user(req->ops, u64_to_user_ptr(args->ops),
					  req->op_count * sizeof(*req->ops))) {
		ret = -EFAULT;
		goto err;
	}
	/* Revalidate the actual owned snapshot, not the pre-wait eligibility read. */
	if (req->reserve && !loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count)) {
		ret = -ENOMEM;
		goto err;
	}

	if (req->op_count) {
		if (req->reserve) {
			req->objs = req->reserve->objs;
			memset(req->objs, 0,
			       req->op_count * sizeof(*req->objs));
		} else if (!loonggpu_vm_bind_ops_unmap_only(req->ops,
							       req->op_count)) {
			req->objs = kcalloc(req->op_count, sizeof(*req->objs), GFP_KERNEL);
			if (!req->objs) {
				ret = -ENOMEM;
				goto err;
			}
		}
	}

	for (i = 0; i < req->op_count; i++) {
		/*
		 * Make the UAPI boundary explicit before any GEM lookup or
		 * transaction preparation.  drm_gpuvm's callbacks also reject
		 * out-of-window ranges, but relying on that later turns a malformed
		 * address into an implementation-dependent allocator error and, in
		 * the asynchronous path, can publish a request that was never valid
		 * for this VM.  The GPUVM range is the single source of truth for the
		 * client VA window (including any reserved kernel node).
		 */
		if (!drm_gpuvm_range_valid(&req->vm->gpuvm,
					  req->ops[i].addr, req->ops[i].range)) {
			ret = -EINVAL;
			goto err;
		}
		{
			struct drm_gem_object *unmap_obj = NULL;
			struct drm_gem_object **obj = req->objs ?
				&req->objs[i] : &unmap_obj;

			ret = loonggpu_vm_bind_validate(adev, file, &req->ops[i], obj);
		}
		if (ret)
			goto err;
	}
	req->inputs.required = req->op_count &&
		loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count);

	if (args->flags & DRM_LOONGGPU_SUBMIT_SYNCS) {
		ret = loonggpu_sync_native_capture_into(file, args->in_syncobjs,
				args->in_syncobj_count, args->out_syncobjs,
				args->out_syncobj_count, &req->inputs,
				&req->sync_storage);
		if (ret)
			goto err;
		req->native = &req->sync_storage;
		req->outputs = req->native->outputs;
		goto capture_storage;
	}

	if (args->in_syncobj_count) {
		if (copy_from_user(handles, u64_to_user_ptr(args->in_syncobjs),
				   args->in_syncobj_count * sizeof(*handles))) {
			ret = -EFAULT;
			goto err;
		}
		ret = loonggpu_sync_inputs_capture(&req->inputs, file, handles,
						   args->in_syncobj_count);
		if (ret)
			goto err;
	}

	/* The same bounded output slots serve either descriptor ABI. */
	req->outputs = req->sync_storage.outputs;
	if (req->output_count) {
		if (copy_from_user(handles, u64_to_user_ptr(args->out_syncobjs),
				   req->output_count * sizeof(*handles))) {
			ret = -EFAULT;
			goto err;
		}
		for (i = 0; i < req->output_count; i++) {
			req->outputs[i] = drm_syncobj_find(file, handles[i]);
			if (!req->outputs[i]) {
				ret = -ENOENT;
				goto err;
			}
		}
	}

capture_storage:
	ret = loonggpu_vm_bind_storage_alloc(req->vm, &req->txn.pt_plan,
					     req->ops, req->op_count, req->reserve,
					     &req->txn.batch);
	if (ret == -ENOMEM && !req->reserve && req->op_count &&
	    loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count)) {
		/* Keep the copied operations and captured sync references. Borrow
		 * only the missing storage; never reread mutable userspace inputs. */
		ret = loonggpu_vm_bind_reserve_claim(vm, &req->reserve);
		if (!ret)
			ret = loonggpu_vm_bind_storage_alloc(req->vm, &req->txn.pt_plan,
				req->ops, req->op_count, req->reserve, &req->txn.batch);
	}
	if (ret)
		goto err;
	ret = loonggpu_vm_bind_alloc_completion(req);
	if (ret)
		goto err;
	/* Capture storage before the VM, reset and reservation locks. If
	 * memory is tight the existing ring frame remains available. */
	if (req->op_count && loonggpu_vm_cmdport_enabled(vm)) {
		req->txn.install_op = loonggpu_vm_op_create_pending(vm);
		loonggpu_vm_op_set_id(req->txn.install_op, req->op_id);
		if (args->flags & DRM_LOONGGPU_VM_BIND_ASYNC)
			req->txn.ctx.withdraw_op = loonggpu_vm_op_create_pending(vm);
	}
	*out = req;
	return 0;

	err:
	if (req) {
		loonggpu_vm_bind_request_free(req);
		if (reserve_claimed)
			loonggpu_vm_bind_reserve_release(vm, reserve);
	} else {
		if (reserve_claimed)
			loonggpu_vm_bind_reserve_release(vm, reserve);
		atomic_dec(&vm->bind_inflight);
		drm_gpuvm_put(&vm->gpuvm);
	}
	return ret;
}

/* Only synchronous reentry needs the exact admission reservation set. */
/* Removed evictable mappings may lack a long-lived pin. After all new MAPs
 * are prepared, stabilize exactly those old BOs for reverse PTE replay.
 * Each record owns one pin and GEM reference, including aliased mappings
 * and different BOs sharing a reservation. The admission snapshot storage
 * is unused after acquire and remains owned by this request.
 */
static int loonggpu_vm_bind_pin_rollback(struct loonggpu_vm_bind_request *req)
{
	struct loonggpu_vm_bind_transaction *txn = &req->txn;
	struct loonggpu_vm_undo *undo;

	list_for_each_entry(undo, &txn->ctx.undo, node) {
		struct drm_gem_object *obj;

		if (!undo->old_va || undo->old_va->pin)
			continue;
		if (WARN_ON_ONCE(txn->rollback_pin_count >= req->owners->capacity))
			return -E2BIG;
		obj = undo->old_va->base.gem.obj;
		ttm_bo_pin(&loonggpu_bo_from_obj(obj)->tbo);
		drm_gem_object_get(obj);
		req->owners->retained[txn->rollback_pin_count++] = obj;
	}
	return 0;
}

static int loonggpu_vm_bind_transaction_prepare(struct loonggpu_vm_bind_request *req,
					       bool synchronous)
{
	struct loonggpu_vm_bind_transaction *txn = &req->txn;
	struct loonggpu_vm *vm = req->vm;
	struct drm_loonggpu_vm_bind_op *ops = req->ops;
	u32 i;
	int ret = 0;

	lockdep_assert_held_write(&vm->lock);
	/* A logical edit is admitted by the publish boundary, not by the writer. */
	lockdep_assert_held(&vm->bind_admission_lock);
	if (WARN_ON_ONCE(txn->rollback_pin_count || txn->logical_started ||
			 (req->op_count && !txn->batch)))
		return -EINVAL;
	/* Raw operation storage is already owned; prepare residency under locks. */
	ret = loonggpu_vm_bind_prepare_batch(txn->batch, ops, req->objs, req->op_count);

	/*
	 * Apply the logical operations while everything is locked. A failure
	 * leaves the locks held, so reverse replay can restore retained resources.
	 */
	if (!ret) {
		txn->logical_started = true;
		for (i = 0; i < req->op_count; i++) {
			struct drm_loonggpu_vm_bind_op *op = &ops[i];
			struct loonggpu_vm_bind_ctx *op_ctx = &txn->batch[i];
			struct drm_gpuvm_map_req map_req;

			if (op->op == DRM_LOONGGPU_VM_BIND_OP_REPLACE) {
				ret = drm_gpuvm_sm_unmap(&vm->gpuvm, op_ctx,
							 op->addr, op->range);
				if (ret)
					goto op_done;
			}

			if (op->op == DRM_LOONGGPU_VM_BIND_OP_UNMAP) {
				ret = drm_gpuvm_sm_unmap(&vm->gpuvm, op_ctx,
							 op->addr, op->range);
			} else {
				/*
				 * A plain MAP must not land on a live mapping: drm_gpuvm
				 * does not check that for the caller, and silently
				 * replacing a translation the client still owns is how a
				 * range ends up mapped by a BO nobody holds a reference
				 * to.  Moving a translation is REPLACE's job, which
				 * unmapped above and therefore passes.
				 */
				if (loonggpu_vm_range_conflict(vm, op->addr,
							       op->range)) {
					ret = -EEXIST;
					goto op_done;
				}

				memset(&map_req, 0, sizeof(map_req));
				map_req.map.va.addr = op->addr;
				map_req.map.va.range = op->range;
				map_req.map.gem.obj = req->objs[i];
				map_req.map.gem.offset = op->offset;
				ret = drm_gpuvm_sm_map(&vm->gpuvm, op_ctx, &map_req);
			}

op_done:
			list_splice_tail_init(&op_ctx->undo, &txn->ctx.undo);
			if (ret)
				break;
		}
	}

	if (!ret && synchronous)
		ret = loonggpu_vm_bind_pin_rollback(req);
	txn->logical_ready = !ret;
	if (!ret) {
		/* The journal now owns every linked mapping and transferred pin.
		 * Drop preparation-only VM_BO references and unused split slots
		 * while the admission reservations are still held. */
		loonggpu_vm_bind_batch_free(txn->batch, req->op_count);
		txn->batch = NULL;
	}
	return ret;
}

/* Replay retained mappings; reclaim checks both logical and installed views. */
int loonggpu_vm_bind_transaction_apply(struct loonggpu_vm_bind_request *req,
					     struct dma_fence **update_fence,
					     struct dma_fence *dependency)
{
	struct loonggpu_vm_bind_transaction *txn = &req->txn;
	struct loonggpu_vm *vm = req->vm;
	u32 i;
	int ret;

	lockdep_assert_held_write(&vm->lock);
	/* The ordered worker owns the published journal. Only logical
	 * publication needs bind_admission_lock; both paths hold the writer. */
	if (WARN_ON_ONCE(!txn->logical_ready))
		return -EINVAL;
	if (!txn->pt_applied) {
		ret = loonggpu_vm_bind_apply_ptes(&txn->ctx);
		if (ret)
			return ret;
		loonggpu_vm_pt_plan_fini(vm, &txn->pt_plan);
		for (i = 0; i < req->op_count; i++)
			if (req->ops[i].op == DRM_LOONGGPU_VM_BIND_OP_UNMAP ||
			    req->ops[i].op == DRM_LOONGGPU_VM_BIND_OP_REPLACE)
				loonggpu_vm_pt_reclaim(vm, req->ops[i].addr,
						       req->ops[i].range);
		loonggpu_vm_pt_reclaim_deferred(vm);
		txn->pt_applied = true;
		loonggpu_vm_bind_done_signal(req->pte_write, 0);
	}
	/*
	 * Installation is always the non-blocking step: every caller runs it with
	 * the VM writer held, so it must never wait for hardware completion.
	 * The caller releases its runtime locks and re-enters when the
	 * returned dependency is signalled, which is what makes the maintenance
	 * wait outside the runtime locks possible at all.
	 */
	return loonggpu_vm_flush_async(vm, &txn->install_op, &txn->prepared_fence,
				       dependency, update_fence,
				       txn->pt_applied && READ_ONCE(vm->banned),
				       txn->ticket_limit);
}

/* The writer protects the journal. Published pin releases go to release_work. */
void loonggpu_vm_bind_transaction_retire(struct loonggpu_vm_bind_request *req,
					       int error)
{
	struct loonggpu_vm_bind_transaction *txn = &req->txn;
	struct loonggpu_vm *vm = req->vm;

	lockdep_assert_held_write(&vm->lock);
	if (error && txn->logical_started) {
		bool pte_started = txn->ctx.pte_started;

		loonggpu_vm_bind_rollback(&txn->ctx);
		if (pte_started)
			loonggpu_vm_tlb_flush(vm);
	}
	/* Failed restoration transfers the journal to GPUVM's quarantine. */
	loonggpu_vm_bind_batch_free(txn->batch, req->op_count);
	txn->batch = NULL;
	loonggpu_vm_pt_plan_fini(vm, &txn->pt_plan);
	loonggpu_vm_bind_ctx_slots_free(&txn->ctx);
	loonggpu_vm_bind_commit(&txn->ctx);
	txn->logical_started = false;
	txn->logical_ready = false;
	txn->pt_applied = false;
}

int loonggpu_vm_bind_exec_init_reserved(
		struct drm_exec *exec, u32 flags,
		struct drm_gem_object **objects, unsigned int capacity)
{
	int ret = 0;

	/* drm_exec owns its tracking array and frees it from drm_exec_fini().
	 * Never replace that pointer with VM-owned storage.  The caller-provided
	 * array remains the admission snapshot and is deliberately kept separate
	 * from the lock/retry bookkeeping. */
	(void)objects;
	drm_exec_init(exec, flags, max_t(unsigned int, capacity, 1));
	if (!exec->objects) {
		/* drm_exec_init() has already initialized its ww context.  Finish that
		 * partial context here so callers can leave the transaction marked
		 * uninitialized and never finalize it a second time. */
		drm_exec_fini(exec);
		ret = -ENOMEM;
	}
	return ret;
}

void loonggpu_vm_bind_exec_fini_reserved(struct drm_exec *exec)
{
	drm_exec_fini(exec);
}

void loonggpu_vm_bind_exec_fini(struct drm_exec *exec, bool reserved)
{
	/* All VM_BIND callers initialize the context through
	 * loonggpu_vm_bind_exec_prepare().  An admission failure can happen
	 * before that helper runs, so do not finalize an uninitialized stack
	 * object when the reservation snapshot was never created. */
	if (reserved)
		loonggpu_vm_bind_exec_fini_reserved(exec);
}

/* Nonempty requests have prepaid owner tracking; zero-op barriers carry their
 * root-only arrays inline. Neither path allocates tracking under runtime locks. */
static int loonggpu_vm_bind_exec_prepare(struct loonggpu_vm_bind_request *req,
					 struct drm_exec *exec)
{
	int ret;

	if (!req->owners && req->op_count)
		return -EINVAL;
	ret = loonggpu_vm_bind_exec_init_reserved(exec,
		DRM_EXEC_INTERRUPTIBLE_WAIT | DRM_EXEC_IGNORE_DUPLICATES,
		req->owners ? req->owners->admission_objects : req->barrier_admission,
		req->owners ? req->owners->capacity + 1 : ARRAY_SIZE(req->barrier_admission));
	if (!ret)
		req->txn.exec_reserved = true;
	return ret;
}

/* Each incoming BO and each overlapping GPUVA contributes at most one slot
 * to this snapshot. It fits the same capacity reserved at admission, even
 * when several operations touch the same VA or several BOs share a resv. */
static bool loonggpu_vm_bind_overlaps(struct loonggpu_vm_bind_request *req,
				     const struct drm_gpuva *va)
{
	u32 i;

	for (i = 0; i < req->op_count; i++) {
		const struct drm_loonggpu_vm_bind_op *op = &req->ops[i];

		if (va->va.addr < op->addr + op->range &&
		    op->addr < va->va.addr + va->va.range)
			return true;
	}
	return false;
}

/* The acquired set contains the root and one representative per affected
 * reservation, including old GPUVAs removed by REPLACE or UNMAP. */
static int loonggpu_vm_bind_reserve_slots(struct drm_exec *exec)
{
	struct drm_gem_object *obj;
	int ret;

	for (unsigned long i = 0; (obj = drm_exec_obj(exec, i)); i++) {
		ret = dma_resv_reserve_fences(obj->resv, 1);
		if (ret)
			return ret;
	}
	return 0;
}

static void loonggpu_vm_bind_publish_resvs(struct loonggpu_vm_bind_request *req,
					  struct drm_exec *exec)
{
	struct dma_resv *root = req->vm->gpuvm.r_obj->resv;
	struct drm_gem_object *obj;

	for (unsigned long i = 0; (obj = drm_exec_obj(exec, i)); i++)
		dma_resv_add_fence(obj->resv, obj->resv == root ?
				   req->pte_write : req->completion, DMA_RESV_USAGE_BOOKKEEP);
}

static int loonggpu_vm_bind_acquire(struct loonggpu_vm_bind_request *req,
				    struct drm_exec *exec)
{
	struct loonggpu_vm *vm = req->vm;
	struct drm_gem_object **objects = req->owners ?
		req->owners->retained : req->barrier_retained;
	unsigned int capacity = req->owners ? req->owners->capacity : 1;
	unsigned int count = 0, i;
	struct drm_gpuva *va;
	u64 logical, installed;
	int ret;

	lockdep_assert_held(&vm->bind_admission_lock);
	ret = down_read_killable(&vm->lock);
	if (ret)
		return ret;
	logical = vm->mapping_seq;
	installed = vm->installed_seq;
	objects[count++] = vm->gpuvm.r_obj;
	for (i = 0; req->objs && i < req->op_count; i++) {
		if (!req->objs[i])
			continue;
		if (count == capacity)
			goto resize;
		objects[count++] = req->objs[i];
	}
	if (req->op_count)
		drm_gpuvm_for_each_va(va, &vm->gpuvm) {
			if (!va->gem.obj || !loonggpu_vm_bind_overlaps(req, va))
				continue;
			if (count == capacity)
				goto resize;
			objects[count++] = va->gem.obj;
		}
	for (i = 0; i < count; i++)
		drm_gem_object_get(objects[i]);
	up_read(&vm->lock);
	loonggpu_vm_bind_admission_end(req);

	/* Fence waiters may hold any of these reservations. Do not exclude
	 * their producers from reset, publication, dispatch or journal work. */
	ret = loonggpu_vm_bind_exec_prepare(req, exec);
	if (ret)
		goto unlock_exec;
	drm_exec_until_all_locked(exec) {
		for (i = 0; i < count; i++) {
			ret = drm_exec_lock_obj(exec, objects[i]);
			drm_exec_retry_on_contention(exec);
			if (ret)
				break;
		}
	}
	if (!ret && req->pte_write)
		ret = loonggpu_vm_bind_reserve_slots(exec);
	if (ret)
		goto unlock_exec;
	ret = -EAGAIN;
	if (!mutex_trylock(&vm->bind_admission_lock))
		goto unlock_exec;
	req->admission_locked = true;
	ret = loonggpu_reset_admission_trylock(vm->adev);
	if (ret)
		goto unlock_admission;
	ret = -EAGAIN;
	if (!down_write_trylock(&vm->lock))
		goto unlock_reset;
	if (READ_ONCE(vm->banned))
		ret = -ENOENT;
	else if (vm->mapping_seq == U64_MAX || vm->bind_fence_seq == U64_MAX)
		ret = -EOVERFLOW;
	else if (!list_empty(&vm->bind_pending) &&
		 list_last_entry(&vm->bind_pending,
				 struct loonggpu_vm_bind_async, node)->cancel_requested)
		/* The worker still owns the tail's logical edits. Publishing
		 * another journal could make its undo records depend on them. */
		ret = -EBUSY;
	else if (logical == vm->mapping_seq && installed == vm->installed_seq) {
		/* Every VA/handle still owns its GEM. The ww set independently
		 * retains one representative for each distinct reservation. */
		for (i = 0; i < count; i++)
			drm_gem_object_put(objects[i]);
		return 0;
	}
	up_write(&vm->lock);
unlock_reset:
	loonggpu_reset_read_unlock(vm->adev);
unlock_admission:
	loonggpu_vm_bind_admission_end(req);
unlock_exec:
	loonggpu_vm_bind_exec_fini(exec, req->txn.exec_reserved);
	req->txn.exec_reserved = false;
	for (i = 0; i < count; i++)
		drm_gem_object_put(objects[i]);
	return ret;
resize:
	up_read(&vm->lock);
	loonggpu_vm_bind_admission_end(req);
	return -EAGAIN;
}

/* Select one wait without allocating a dependency snapshot. The writer and
 * reservation freeze both mapping completion and the accepted EXEC set. */
static int loonggpu_vm_bind_pending_user(struct loonggpu_vm *vm, bool wait_execs,
					struct dma_fence **pending)
{
	struct dma_resv *resv = vm->gpuvm.r_obj->resv;
	struct dma_resv_iter cursor;
	struct dma_fence *fence = vm->mapping_fence;
	int status;

	lockdep_assert_held_write(&vm->lock);
	dma_resv_assert_held(resv);
	*pending = NULL;
	if (fence) {
		status = dma_fence_get_status(fence);
		if (status < 0)
			return status;
		if (!status)
			*pending = dma_fence_get(fence);
	}
	dma_resv_for_each_fence(&cursor, resv, DMA_RESV_USAGE_BOOKKEEP, fence) {
		status = dma_fence_get_status(fence);
		/* Retired lifetime users have no ordering left to enforce.
		 * Emitted DMA errors are checked separately via last_use. */
		if (status && dma_resv_iter_usage(&cursor) == DMA_RESV_USAGE_BOOKKEEP)
			continue;
		if (status < 0) {
			dma_fence_put(*pending);
			*pending = NULL;
			return status;
		}
		if (wait_execs && !status && !*pending)
			*pending = dma_fence_get(fence);
	}
	return *pending ? 1 : 0;
}

/* The writer excludes dispatch between this snapshot and PTE installation. */
int loonggpu_vm_bind_pending_hw(struct loonggpu_vm *vm,
				      struct dma_fence **pending)
{
	int ret;

	lockdep_assert_held_write(&vm->lock);
	mutex_lock(&vm->pt_lock);
	ret = loonggpu_vm_pending_use(vm, pending);
	mutex_unlock(&vm->pt_lock);
	return ret;
}

/* No admission, reset, VM, reservation or PT lock may be held here. */
static int loonggpu_vm_bind_wait_hw(struct dma_fence *fence,
				   unsigned long deadline)
{
	unsigned long now = jiffies;
	long waited;
	int ret;

	/* An EXEC may take up to its watchdog interval. Charge the wait to
	 * the request's existing deadline, including time spent on older users. */
	if (!time_before(now, deadline))
		return -EBUSY;
	waited = dma_fence_wait_timeout(fence, true, deadline - now);
	if (waited <= 0)
		return waited ? (int)waited : -EBUSY;
	ret = dma_fence_get_status(fence);
	/* Admission has not edited a PTE. Keep the exact fence error for this
	 * caller; retirement and reset own the decision to release memory. */
	return ret < 0 ? ret : 0;
}

/*
 * Each retry pass drops every runtime lock and waits for the users it found,
 * so a VM that keeps receiving work can starve a destructive bind forever.
 * Bound the whole wait-retry sequence; when it runs out nothing has been
 * edited yet, so -EBUSY is an honest retryable answer.
 */
#define LOONGGPU_VM_BIND_RETRY_BUDGET_MS	8000u

/* Consume captured state synchronously. Additive mappings preserve accepted
 * EXEC views; destructive edits wait for their completion before installation.
 * Both paths retain preceding bind ordering and emitted-hardware last_use. */
static int loonggpu_vm_bind_request_run(struct loonggpu_vm_bind_request *req,
				       bool wait_users)
{
	struct loonggpu_vm *vm = req->vm;
	struct loonggpu_device *adev = vm->adev;
	struct loonggpu_vm_bind_transaction *txn = &req->txn;
	struct dma_fence *update_fence = NULL;
	struct dma_fence *pending = NULL;
	struct loonggpu_vm_waiter waiter;
	struct drm_exec exec;
	LIST_HEAD(released_pins);
	int ret, active;
	bool hardware_wait, published = false;
	bool vm_locked = false, access_locked = false, exec_ready = false;
	bool additive = loonggpu_vm_bind_ops_additive(req->ops, req->op_count);
	unsigned long retry_deadline =
		jiffies + msecs_to_jiffies(LOONGGPU_VM_BIND_RETRY_BUDGET_MS);

	loonggpu_vm_waiter_init(&waiter);
	ret = loonggpu_sync_inputs_poll(&req->inputs);
	if (ret < 0)
		goto out;
	if (!req->admission_locked || !ret) {
		/* Async fallback has not waited pending explicit inputs. Drop
		 * admission and its owner snapshot before waiting: a producer may
		 * bind in this VM, changing the capacity needed on reentry. An
		 * already-ready fallback can retain its locked preparation. */
		loonggpu_vm_bind_admission_end(req);
		loonggpu_vm_bind_owners_put(req->owners);
		req->owners = NULL;
		ret = loonggpu_sync_inputs_wait(&req->inputs);
		if (ret)
			goto out;
	}
	ret = loonggpu_vm_bind_admission_prepare(req);
	if (ret)
		goto out;
	if (req->native) {
		loonggpu_vm_bind_chains_refill(vm);
		ret = loonggpu_vm_bind_sync_prepare(vm, req->native,
			loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count),
			req->op_count != 0);
		if (ret)
			goto out;
	}

	if (READ_ONCE(vm->banned)) {
		ret = -ENOENT;
		goto out;
	}

	/* A zero-op bind is only a synchronization operation. */
	if (!req->op_count && !wait_users)
		goto signal_out;

	/* Memory failure must precede all mapping edits and sequence allocation. */
	if (req->op_count) {
		loonggpu_vm_bind_fence_refill(vm);
		if (loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count))
			txn->prepared_fence = loonggpu_vm_bind_fence_take_required(vm);
		else
			txn->prepared_fence = loonggpu_vm_bind_fence_take(vm, false, GFP_KERNEL);
		if (!txn->prepared_fence) {
			ret = -ENOMEM;
			goto out;
		}
	}

retry_users:
	/* A prior wait allowed other bind publishers to change the owner set.
	 * Revalidate capacity before taking reset/VM/reservation locks again. */
	ret = loonggpu_vm_bind_admission_prepare(req);
	if (ret)
		goto out;
	/* Every edited request needs an owner across maintenance yields. Pure
	 * UNMAP borrows prepaid storage under pressure, before any edit. */
	if (req->op_count) {
		ret = loonggpu_vm_bind_sync_storage(req);
		if (ret)
			goto out;
	}
	ret = loonggpu_vm_bind_acquire(req, &exec);
	/* A valid pure unmap must survive slot allocation pressure. Acquire
	 * has released the ww ticket and runtime locks, so the allocator and
	 * previous fence producers can progress. Revalidate the whole snapshot.
	 */
	if (ret == -ENOMEM && req->inputs.required) {
		if (msleep_interruptible(20)) {
			ret = -EINTR;
			goto out;
		}
		goto retry_users;
	}
	if (ret == -EAGAIN && time_before(jiffies, retry_deadline)) {
		usleep_range(50, 100);
		goto retry_users;
	}
	if (ret)
		goto out;
	access_locked = true;
	vm_locked = true;
	exec_ready = true;
	active = 0;
	hardware_wait = false;
	if (!ret && wait_users) {
		active = loonggpu_vm_wait_prepare(vm->wait_state, &waiter);
		ret = active < 0 ? active :
			loonggpu_vm_bind_pending_user(vm, !additive, &pending);
	}
	if (!ret && req->op_count) {
		ret = loonggpu_vm_bind_pending_hw(vm, &pending);
		hardware_wait = ret > 0;
	}
	if (ret >= 0 && (ret || (!additive && active))) {
		/* Both completion relays and emitted users may need reset/BO
		 * access to finish. Keep only request storage and fence refs. */
		loonggpu_vm_bind_exec_fini(&exec, txn->exec_reserved);
		txn->exec_reserved = false;
		exec_ready = false;
		up_write(&vm->lock);
		vm_locked = false;
		loonggpu_reset_read_unlock(adev);
		access_locked = false;
		loonggpu_vm_bind_admission_end(req);
		ret = hardware_wait ? loonggpu_vm_bind_wait_hw(pending, retry_deadline) :
			loonggpu_vm_wait_sleep(&waiter);
		dma_fence_put(pending);
		pending = NULL;
		if (ret)
			goto out;
		if (time_after(jiffies, retry_deadline)) {
			/* Progress is not established: report a retryable busy
			 * rather than looping on a VM that keeps gaining work. */
			ret = -EBUSY;
			goto out;
		}
		/* New publishers/users may have appeared while all locks were
		 * dropped. Revalidate owner capacity and hardware before edits. */
		goto retry_users;
	}

	if (!ret && !req->op_count) {
		loonggpu_vm_bind_exec_fini(&exec, txn->exec_reserved);
		txn->exec_reserved = false;
		exec_ready = false;
		goto signal_out;
	}

	if (!ret)
		ret = loonggpu_vm_bind_transaction_prepare(req, true);
	if (!ret) {
		/* After the first BO edge becomes visible, every path must
		 * terminate that exact fence. A failed install does not advance
		 * the installed mapping generation or replace the user's output.
		 */
		req->completion->seqno = ++vm->bind_fence_seq;
		loonggpu_vm_bind_publish_resvs(req, &exec);
		published = true;
		txn->ctx.released_pins = &released_pins;
		ret = loonggpu_vm_bind_install_sync(req, &exec, &update_fence,
						  &access_locked);
	}
	loonggpu_vm_bind_finish_sync(req, &exec, ret, &access_locked, update_fence);
	txn->ctx.released_pins = NULL;
	if (ret && req->pte_write)
		loonggpu_vm_bind_done_signal(req->pte_write, ret);
	if (ret && published)
		loonggpu_vm_bind_done_signal(req->completion, ret);
	loonggpu_vm_bind_exec_fini(&exec, txn->exec_reserved);
	txn->exec_reserved = false;
	exec_ready = false;
	if (ret && txn->post_install_preserved) {
		/* The PTEs and logical GPUVA state are already visible. Keep sequence
		 * admission monotonic, but leave the dirty generation for a later
		 * maintenance retry and keep the failed completion out of mapping_fence. */
		vm->mapping_seq++;
		vm->installed_seq = vm->mapping_seq;
		if (!additive)
			vm->last_destructive_seq = vm->installed_seq;
		loonggpu_vm_publish_range_fence(vm, req->pte_write,
					       req->ops, req->op_count);
	}
	if (ret)
		goto out;
	/* Maintenance and journal retirement succeeded; publish under the writer. */
	vm->mapping_seq++;
	vm->installed_seq = vm->mapping_seq;
	if (!additive)
		vm->last_destructive_seq = vm->installed_seq;
	/* The PTE-write completion is the first, conservative whole-VM range
	 * dependency. Keep it distinct from the canonical mapping fence below.
	 * It is published only after the transaction has installed its PTEs, so a
	 * failed pre-install admission cannot poison the previous range owner. */
	loonggpu_vm_publish_range_fence(vm, req->pte_write,
					 req->ops, req->op_count);
	dma_fence_put(vm->mapping_fence);
	vm->mapping_fence = dma_fence_get(req->completion);

signal_out:
	loonggpu_vm_bind_done_signal(req->completion, 0);
	loonggpu_sync_publish(req->outputs, req->output_count, req->native, req->completion);

out:
	loonggpu_vm_wait_finish(vm->wait_state, &waiter);
	if (exec_ready) {
		loonggpu_vm_bind_exec_fini(&exec, txn->exec_reserved);
		txn->exec_reserved = false;
	}
	if (vm_locked)
		up_write(&vm->lock);
	if (access_locked)
		loonggpu_reset_read_unlock(adev);
	dma_fence_put(update_fence);
	loonggpu_vm_bind_admission_end(req);
	loonggpu_vm_release_pins(&released_pins);

	return ret;
}

/* Completion owns no request or VM reference: users may retain it after close. */


static const char *loonggpu_vm_bind_fence_driver(struct dma_fence *fence)
{
	return "loonggpu";
}

static const char *loonggpu_vm_bind_fence_timeline(struct dma_fence *fence)
{
	return "vm-bind";
}

const struct dma_fence_ops loonggpu_vm_bind_fence_ops = {
	.get_driver_name = loonggpu_vm_bind_fence_driver,
	.get_timeline_name = loonggpu_vm_bind_fence_timeline,
	/* base is first; default release lets the core detach ops on signal. */
};

/* The independent completion drops its notification owner before exposing a
 * signaled fence that may outlive the VM. Repeated abort signaling is harmless. */
void loonggpu_vm_bind_done_signal(struct dma_fence *fence, int error)
{
	struct loonggpu_vm_bind_fence *done =
		container_of(fence, struct loonggpu_vm_bind_fence, base);
	struct loonggpu_vm_wait_state *state;
	unsigned long flags;

	dma_fence_lock_irqsave(fence, flags);
	if (dma_fence_is_signaled_locked(fence)) {
		dma_fence_unlock_irqrestore(fence, flags);
		return;
	}
	if (error == -EAGAIN || error == -ESTALE)
		error = -ECANCELED;
	if (error)
		dma_fence_set_error(fence, error);
	state = done->wait_state;
	done->wait_state = NULL;
	dma_fence_signal_locked(fence);
	dma_fence_unlock_irqrestore(fence, flags);
	if (state)
		loonggpu_vm_wait_source_end(state, error);
}

int loonggpu_vm_bind_init(struct loonggpu_vm *vm)
{
	unsigned int i;

	INIT_LIST_HEAD(&vm->bind_pending);
	INIT_DELAYED_WORK(&vm->bind_work, loonggpu_vm_bind_work);
	init_completion(&vm->bind_drained);
	vm->bind_context = dma_fence_context_alloc(1);
	mutex_init(&vm->bind_admission_lock);
	spin_lock_init(&vm->bind_reserve_lock);
	init_waitqueue_head(&vm->bind_reserve_wait);
	vm->bind_reserve = kzalloc(sizeof(*vm->bind_reserve), GFP_KERNEL);
	if (!vm->bind_reserve)
		return -ENOMEM;
	vm->wait_state = loonggpu_vm_wait_alloc();
	if (!vm->wait_state) {
		loonggpu_vm_bind_fini(vm);
		return -ENOMEM;
	}
	vm->bind_reserve->batch = kvcalloc(LOONGGPU_VM_BIND_MAX_OPS,
						   sizeof(*vm->bind_reserve->batch), GFP_KERNEL);
	vm->bind_reserve->objs = kvcalloc(LOONGGPU_VM_BIND_MAX_OPS,
						   sizeof(*vm->bind_reserve->objs), GFP_KERNEL);
	vm->bind_reserve->raw_slots = kvcalloc(LOONGGPU_VM_BIND_MAX_OPS,
					 sizeof(*vm->bind_reserve->raw_slots), GFP_KERNEL);
	if (loonggpu_vm_bind_reserve_grow(vm->bind_reserve, LOONGGPU_VM_BIND_INITIAL_RESV)) {
		loonggpu_vm_bind_fini(vm);
		return -ENOMEM;
	}
	vm->bind_reserve->users = kvcalloc(LOONGGPU_VM_BIND_MAX_DEPS,
					 sizeof(*vm->bind_reserve->users), GFP_KERNEL);
	vm->bind_reserve->user_waits = kvcalloc(LOONGGPU_VM_BIND_MAX_DEPS,
					 sizeof(*vm->bind_reserve->user_waits), GFP_KERNEL);
	for (i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
		vm->bind_reserve->fences[i] = loonggpu_fence_alloc();
		if (!vm->bind_reserve->fences[i]) {
			loonggpu_vm_bind_fini(vm);
			return -ENOMEM;
		}
	}
	vm->bind_reserve->completion = kzalloc_obj(*vm->bind_reserve->completion,
						   GFP_KERNEL);
	if (!vm->bind_reserve->completion) {
		loonggpu_vm_bind_fini(vm);
		return -ENOMEM;
	}
	for (i = 0; i < LOONGGPU_VM_BIND_MAX_SYNCS; i++) {
		vm->bind_reserve->chains[i] = dma_fence_chain_alloc();
		if (!vm->bind_reserve->chains[i]) {
			loonggpu_vm_bind_fini(vm);
			return -ENOMEM;
		}
	}
	vm->bind_reserve->request = kzalloc(sizeof(*vm->bind_reserve->request),
						    GFP_KERNEL);
	vm->bind_reserve->async = kzalloc(sizeof(*vm->bind_reserve->async),
						  GFP_KERNEL);
	if (!vm->bind_reserve->batch || !vm->bind_reserve->objs ||
	    !vm->bind_reserve->raw_slots || !vm->bind_reserve->owners ||
	    !vm->bind_reserve->request || !vm->bind_reserve->async ||
	    !vm->bind_reserve->users || !vm->bind_reserve->user_waits) {
		loonggpu_vm_bind_fini(vm);
		return -ENOMEM;
	}
	for (i = 0; i < LOONGGPU_VM_BIND_MAX_OPS; i++) {
		if (loonggpu_vm_bind_ctx_slots(&vm->bind_reserve->raw_slots[i], false)) {
			loonggpu_vm_bind_fini(vm);
			return -ENOMEM;
		}
	}
	return 0;
}

void loonggpu_vm_bind_fini(struct loonggpu_vm *vm)
{
	struct loonggpu_vm_bind_reserve *reserve = vm->bind_reserve;
	unsigned int i;
	unsigned long flags;

	loonggpu_vm_wait_put(vm->wait_state);
	vm->wait_state = NULL;

	if (!reserve)
		return;
	spin_lock_irqsave(&vm->bind_reserve_lock, flags);
	WARN_ON_ONCE(reserve->busy);
	spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
	vm->bind_reserve = NULL;
	kvfree(reserve->batch);
	kvfree(reserve->objs);
	if (reserve->raw_slots) {
		for (i = 0; i < LOONGGPU_VM_BIND_MAX_OPS; i++)
			loonggpu_vm_bind_ctx_slots_free(&reserve->raw_slots[i]);
		kvfree(reserve->raw_slots);
	}
	loonggpu_vm_bind_owners_put(reserve->owners);
	kvfree(reserve->users);
	kvfree(reserve->user_waits);
	for (i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++)
		kfree(reserve->fences[i]);
	kfree(reserve->completion);
	for (i = 0; i < LOONGGPU_VM_BIND_MAX_SYNCS; i++)
		dma_fence_chain_free(reserve->chains[i]);
	kfree(reserve->request);
	kfree(reserve->async);
	kfree(reserve);
}

/* Caller retains the IDR/lookup reference until this embedded work is drained. */
static int loonggpu_vm_bind_drain_timeout(struct loonggpu_vm *vm, unsigned long timeout)
{
	lockdep_assert_held(&vm->bind_admission_lock);
	WARN_ON_ONCE(!READ_ONCE(vm->banned));
	reinit_completion(&vm->bind_drained);
	wake_up_all(&vm->bind_reserve_wait);
	loonggpu_vm_bind_wake(vm);
	if (!wait_for_completion_timeout(&vm->bind_drained, timeout))
		return -EBUSY;

	/* The worker observed an empty or retained FIFO after ban. Join its
	 * return and remove redundant callback wakes before releasing the VM. */
	cancel_delayed_work_sync(&vm->bind_work);
	return list_empty(&vm->bind_pending) ? 0 : -EBUSY;
}

int loonggpu_vm_bind_drain(struct loonggpu_vm *vm)
{
	return loonggpu_vm_bind_drain_timeout(vm,
				msecs_to_jiffies(LOONGGPU_VM_TICKET_WAIT_MS));
}

/*
 * A pure UNMAP has no incoming BO to prepare. It is therefore safe to retry
 * it through the synchronous path when an async-only admission allocation
 * fails before the logical GPUVA transaction starts. MAP and REPLACE cannot
 * use this fallback: their preparation may allocate a new mapping/plan and
 * must retain the normal resource-error semantics.
 */
bool loonggpu_vm_bind_unmap_only(const struct loonggpu_vm_bind_request *req)
{
	return loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count);
}

/* Drop async admission state that was never published, preserving req->batch. */
static void loonggpu_vm_bind_async_cancel_unpublished(
	struct loonggpu_vm_bind_request *req)
{
	if (req->async) {
		loonggpu_vm_bind_async_free(req);
		req->async = NULL;
	}
	loonggpu_vm_bind_fence_return(req->vm, &req->txn.prepared_fence);
}

static int loonggpu_vm_bind_async_submit(struct loonggpu_vm_bind_request *req)
{
	struct loonggpu_vm *vm = req->vm;
	struct loonggpu_device *adev = vm->adev;
	struct loonggpu_vm_bind_async *async;
	struct drm_exec exec;
	bool prepare_called = false, exec_ready = false;
	bool dependency_error = false;
	bool unmap_only = loonggpu_vm_bind_unmap_only(req);
	unsigned long retry_deadline = jiffies + msecs_to_jiffies(LOONGGPU_VM_BIND_RETRY_BUDGET_MS);
	unsigned int needed = 0;
	int ret;

	/*
	 * Capture accepts only dma-fences, which may gate an asynchronous bind.
	 * The upstream synchronous-input requirement applies to memory fences;
	 * this UAPI has no such fence or long-running VM mode. Reject observed
	 * errors now, but leave pending dependencies to the callback worker.
	 */
	ret = loonggpu_sync_inputs_poll(&req->inputs);
	if (ret < 0)
		return ret;
	ret = loonggpu_vm_bind_admission_prepare(req);
	if (ret)
		return ret;
	if (req->native) {
		loonggpu_vm_bind_chains_refill(vm);
		ret = loonggpu_vm_bind_sync_prepare(vm, req->native,
			loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count), false);
		if (ret)
			return unmap_only ? LOONGGPU_VM_BIND_ASYNC_FALLBACK : ret;
	}

	if (req->reserve && req->reserve->async) {
		async = req->reserve->async;
		memset(async, 0, sizeof(*async));
	} else {
		async = kzalloc_obj(*async, GFP_KERNEL);
		if (!async)
			return unmap_only ? LOONGGPU_VM_BIND_ASYNC_FALLBACK : -ENOMEM;
	}
	req->async = async;
	async->req = req;
	/* Keep the userspace-visible id on the queued owner so
	 * VM_BIND_CANCEL can find this request before PTE publication. */
	async->op_id = req->op_id;
	INIT_LIST_HEAD(&async->node);
	async->done = dma_fence_get(req->completion);
	loonggpu_vm_bind_fence_refill(vm);
	req->txn.prepared_fence = loonggpu_vm_bind_fence_take(vm, unmap_only, GFP_KERNEL);
	if (!req->txn.prepared_fence)
		goto resource_fallback;
	async->abort_fence = loonggpu_vm_bind_fence_take(vm, unmap_only, GFP_KERNEL);
	if (!async->abort_fence)
		goto resource_fallback;
	if (req->reserve && req->reserve->users) {
		async->users = req->reserve->users;
		async->user_waits = req->reserve->user_waits;
		async->users_reserved = true;
		async->user_waits_reserved = true;
		async->user_capacity = LOONGGPU_VM_BIND_MAX_DEPS;
	}
retry_users:
	needed = 0;
	ret = loonggpu_vm_bind_admission_prepare(req);
	if (ret)
		goto out;
	ret = loonggpu_vm_bind_acquire(req, &exec);
	if (ret == -EAGAIN && time_before(jiffies, retry_deadline)) {
		usleep_range(50, 100);
		goto retry_users;
	}
	if (ret)
		goto out;
	exec_ready = true;
	if (!ret) {
		/* Before publishing ourselves: never capture future EXECs or self-depend. */
		ret = loonggpu_vm_bind_async_users_capture(async,
						 vm->gpuvm.r_obj->resv,
			!loonggpu_vm_bind_ops_additive(req->ops, req->op_count),
			&dependency_error, &needed);
		if (!ret)
			async->previous = dma_fence_get(vm->mapping_fence);
	}
	if (!ret) {
		ret = loonggpu_sync_inputs_poll(&req->inputs);
		dependency_error = ret < 0;
		if (ret > 0)
			ret = 0;
	}
	if (!ret) {
		prepare_called = true;
		ret = loonggpu_vm_bind_transaction_prepare(req, false);
	}
	if (ret) {
		/* Keep raw capture storage only for the pre-prepare fallback. */
		if (prepare_called)
			loonggpu_vm_bind_transaction_retire(req, ret);
		loonggpu_vm_bind_exec_fini(&exec, req->txn.exec_reserved);
		req->txn.exec_reserved = false;
		exec_ready = false;
		goto out_vm;
	}

	/* No fallible operation remains. Queue ownership precedes external publication. */
	INIT_LIST_HEAD(&async->released_pins);
	req->txn.ctx.released_pins = &async->released_pins;
	/* The command-port worker may run after later EXECs have been admitted.
	 * Freeze the exact ticket boundary of this logical publication so those
	 * consumers depend on this bind instead of becoming its predecessors. */
	req->txn.ticket_limit = atomic64_read(&vm->ticket_seq);
	async->sequence = ++vm->mapping_seq;
	async->done->seqno = ++vm->bind_fence_seq;
	if (req->pte_write)
		loonggpu_vm_bind_publish_resvs(req, &exec);
	list_add_tail(&async->node, &vm->bind_pending);
	dma_fence_put(vm->mapping_fence);
	loonggpu_vm_wait_source_begin(vm->wait_state);
	container_of(async->done, struct loonggpu_vm_bind_fence, base)->wait_state = vm->wait_state;
	vm->mapping_fence = dma_fence_get(async->done);
	/* Later EXECs capture this exact completion; later binds retain it as
	 * previous. bind_inflight and mapping_fence protect VM destruction. */
	loonggpu_sync_publish(req->outputs, req->output_count, req->native, async->done);
	loonggpu_vm_bind_admission_end(req);
	loonggpu_vm_bind_wake(vm);
	loonggpu_vm_bind_exec_fini(&exec, req->txn.exec_reserved);
	req->txn.exec_reserved = false;
	exec_ready = false;
out_vm:
	up_write(&vm->lock);
	loonggpu_reset_read_unlock(adev);
out:
	if (exec_ready) {
		loonggpu_vm_bind_exec_fini(&exec, req->txn.exec_reserved);
		req->txn.exec_reserved = false;
		exec_ready = false;
	}
	if (needed) {
		/* No logical edit, dependency reference or published fence exists.
		 * Finalize tracking before admission may replace its owner generation. */
		loonggpu_vm_bind_admission_end(req);
		ret = loonggpu_vm_bind_async_users_grow(async, needed);
		if (!ret)
			goto retry_users;
	}
	if ((ret == -ENOMEM || ret == -E2BIG) && unmap_only &&
	    !prepare_called && !dependency_error) {
		loonggpu_vm_bind_async_cancel_unpublished(req);
		return LOONGGPU_VM_BIND_ASYNC_FALLBACK;
	}
	return ret;

resource_fallback:
	loonggpu_vm_bind_async_cancel_unpublished(req);
	return unmap_only ? LOONGGPU_VM_BIND_ASYNC_FALLBACK : -ENOMEM;
}

int loonggpu_vm_bind_ioctl(struct drm_device *dev, void *data,
			   struct drm_file *file)
{
	const struct drm_loonggpu_vm_bind *args = data;
	struct loonggpu_vm_bind_request *req;
	int ret;

	ret = loonggpu_vm_bind_request_capture(to_loonggpu(dev), file, data, &req);
	if (ret)
		return ret;
	/* Capture already proved the capability exists for this flag. */
	if (args->flags & DRM_LOONGGPU_VM_BIND_ASYNC) {
		ret = loonggpu_vm_bind_async_submit(req);
		if (ret == LOONGGPU_VM_BIND_ASYNC_FALLBACK &&
		    loonggpu_vm_bind_unmap_only(req)) {
			ret = loonggpu_vm_bind_request_run(req, true);
			if (!ret) {
				loonggpu_vm_bind_request_free(req);
				return 0;
			}
		}
		if (!ret)
			return 0; /* Published queue now owns the request. */
	} else {
		/* A queued EXEC already owns this mapping generation even before
		 * hardware dispatch. Do not install a newer view under that job.
		 * Empty default binds keep their explicit-input-only semantics. */
		ret = loonggpu_vm_bind_request_run(req, req->op_count != 0);
	}
	loonggpu_vm_bind_request_free(req);
	return ret;
}

int loonggpu_vm_bind2_ioctl(struct drm_device *dev, void *data,
				   struct drm_file *file)
{
	struct drm_loonggpu_vm_bind2 *args = data;
	struct drm_loonggpu_vm_bind bind = {
		.vm_id = args->vm_id,
		.flags = args->flags,
		.ops = args->ops,
		.op_count = args->op_count,
		.pad = args->pad,
		.in_syncobjs = args->in_syncobjs,
		.in_syncobj_count = args->in_syncobj_count,
		.out_syncobj_count = args->out_syncobj_count,
		.out_syncobjs = args->out_syncobjs,
		.extensions = args->extensions,
	};
	struct loonggpu_vm_bind_request *req;
	u64 op_id;
	int ret;

	args->op_id = 0;
	ret = loonggpu_vm_bind_request_capture(to_loonggpu(dev), file,
					       &bind, &req);
	if (ret)
		return ret;
	if (!(bind.flags & DRM_LOONGGPU_VM_BIND_ASYNC)) {
		ret = loonggpu_vm_bind_request_run(req, req->op_count != 0);
		loonggpu_vm_bind_request_free(req);
		return ret;
	}
	op_id = req->op_id;
	ret = loonggpu_vm_bind_async_submit(req);
	if (ret == LOONGGPU_VM_BIND_ASYNC_FALLBACK &&
	    loonggpu_vm_bind_unmap_only(req)) {
		ret = loonggpu_vm_bind_request_run(req, true);
		if (!ret) {
			loonggpu_vm_bind_request_free(req);
			return 0;
		}
	}
	if (!ret) {
		args->op_id = op_id;
		return 0;
	}
	loonggpu_vm_bind_request_free(req);
	return ret;
}

int loonggpu_vm_bind_cancel_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file)
{
	struct loonggpu_fpriv *fpriv = file->driver_priv;
	struct drm_loonggpu_vm_bind_cancel *args = data;
	struct loonggpu_vm_bind_async *async;
	struct loonggpu_vm *vm;
	bool wake = false;
	int ret = -ENOENT;

	if (args->pad || args->extensions || !args->op_id)
		return -EINVAL;
	vm = loonggpu_vm_lookup(fpriv, args->vm_id);
	if (!vm)
		return -ENOENT;

	down_write(&vm->lock);
	list_for_each_entry(async, &vm->bind_pending, node) {
		struct loonggpu_vm_bind_request *req = async->req;

		if (async->op_id != args->op_id)
			continue;
		if (async->cancel_requested) {
			ret = 0;
			break;
		}
		if (async->retiring) {
			ret = -EBUSY;
			break;
		}
		/* A later published request may already depend on this completion.
		 * Rewriting that dependency is outside the cancel transaction, so keep
		 * cancellation tail-only until a rebase protocol exists. */
		if (async->node.next != &vm->bind_pending) {
			ret = -EBUSY;
			break;
		}
		if (req->txn.pt_applied ||
		    (req->pte_write && dma_fence_get_status(req->pte_write) > 0)) {
			ret = -EBUSY;
			break;
		}
		/* The worker owns rollback and the sole completion signal. Do not
		 * signal either fence or unlink the request from this ioctl. */
		async->cancel_requested = true;
		async->retiring = true;
		async->retire_error = -ECANCELED;
		async->resume_error = -ECANCELED;
		wake = true;
		ret = 0;
		break;
	}
	up_write(&vm->lock);
	if (wake)
		loonggpu_vm_bind_wake(vm);
	drm_gpuvm_put(&vm->gpuvm);
	return ret;
}

/* Called after drm_dev_unplug() drained ioctl/postclose entry points. */
void loonggpu_vm_bind_stop_all(struct loonggpu_device *adev)
{
	struct loonggpu_vm *vm;
	unsigned long index = 0;
	int ret;

	while ((vm = loonggpu_vm_next(adev, &index))) {
		down_write(&vm->lock);
		loonggpu_vm_stop_dispatch(vm);
		up_write(&vm->lock);
		drm_gpuvm_put(&vm->gpuvm);
	}
	index = 0;
	while ((vm = loonggpu_vm_next(adev, &index))) {
		mutex_lock(&vm->bind_admission_lock);
		ret = loonggpu_vm_bind_drain_timeout(vm, MAX_SCHEDULE_TIMEOUT);
		mutex_unlock(&vm->bind_admission_lock);
		if (ret)
			dev_err(adev->drm.dev,
				"VM %u: bind work stopped, requests retained (%d)\n",
				vm->id, ret);
		drm_gpuvm_put(&vm->gpuvm);
	}
}

/* Distinct from CPU completion: a bind worker may wait for that queue's fences. */
int loonggpu_vm_bind_wq_init(struct loonggpu_device *adev)
{
	adev->vm_bind_wq = alloc_workqueue("loonggpu-vm-bind",
			WQ_UNBOUND | WQ_FREEZABLE | WQ_MEM_RECLAIM, 0);
	if (!adev->vm_bind_wq)
		return -ENOMEM;
	adev->vm_bind_release_wq = alloc_workqueue("loonggpu-bind-release",
						  WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!adev->vm_bind_release_wq) {
		destroy_workqueue(adev->vm_bind_wq);
		adev->vm_bind_wq = NULL;
		return -ENOMEM;
	}
	return 0;
}

/* Unplug/file close must first detach all bind callbacks and delayed retries,
 * including quarantined VMs outside file IDRs. A queue flush alone cannot stop
 * a future dependency callback from requeueing work onto freed storage. */
void loonggpu_vm_bind_wq_fini(struct loonggpu_device *adev)
{
	if (adev->vm_bind_wq) {
		destroy_workqueue(adev->vm_bind_wq);
		adev->vm_bind_wq = NULL;
	}
	/* Keep teardown idempotent even when initialization stopped after one
	 * queue allocation.  The release queue may outlive the bind queue during
	 * retained-device shutdown, so handle the two lifetimes independently. */
	if (adev->vm_bind_release_wq) {
		destroy_workqueue(adev->vm_bind_release_wq);
		adev->vm_bind_release_wq = NULL;
	}
}
