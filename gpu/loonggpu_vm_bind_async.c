/* SPDX-License-Identifier: MIT */
/*
 * LoongGPU VM_BIND installation engine.
 *
 * Queued admission, dependency arming, the asynchronous installation steps and
 * the worker that drives them live here.  The ioctl front end owns capture and
 * admission; this file owns everything that can outlive the ioctl call.
 *
 * Every fence wait in this file happens with reset access and the VM writer
 * dropped; see the lock order table in docs/vm-bind-transaction.md.
 */
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>
#include <linux/dma-resv.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/refcount.h>

#include <drm/drm_device.h>
#include <drm/drm_exec.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gpuvm.h>
#include <drm/drm_print.h>

#include <drm/loonggpu_drm.h>

#include "loonggpu_drv.h"
#include "loonggpu_fence.h"
#include "loonggpu_exec_fence.h"
#include "loonggpu_ttm.h"
#include "loonggpu_vm.h"
#include "loonggpu_reset.h"
#include "loonggpu_sync.h"
#include "loonggpu_sync_native.h"
#include "loonggpu_vm_bind_internal.h"
#include "loonggpu_vm_update.h"

/*
 * The legacy 200 ms install budget covers a nonblocking ring maintenance
 * frame.  A ready B' VM instead waits on an asynchronous command-port worker.
 * Keep the request owner and its journal alive for that worker's complete
 * bounded budget, including both UDIR and FTLB and the two permitted resends.
 * Withdrawal can also publish a command-port operation. Select its budget
 * from the dependency, since it can fall back to the ring under pressure.
 */
static unsigned long loonggpu_vm_bind_install_timeout(struct loonggpu_vm *vm,
							 bool retiring,
							 struct dma_fence *update)
{
	if (loonggpu_vm_update_is_cmdport(vm, update))
		return msecs_to_jiffies(LOONGGPU_VM_CMDPORT_BUDGET_MS);
	if (retiring)
		return msecs_to_jiffies(2000);
	if (loonggpu_vm_cmdport_enabled(vm) && READ_ONCE(vm->pgd_ready))
		return msecs_to_jiffies(LOONGGPU_VM_CMDPORT_BUDGET_MS);
	return msecs_to_jiffies(LOONGGPU_VM_FLUSH_TIMEOUT_MS);
}

/* Raw completion storage becomes independently reference counted at init.
 * Never recycle an initialized fence, even if admission later fails. */
struct loonggpu_vm_bind_fence *
loonggpu_vm_bind_completion_take(struct loonggpu_vm *vm, bool unmap_only)
{
	struct loonggpu_vm_bind_reserve *reserve = vm->bind_reserve;
	struct loonggpu_vm_bind_fence *raw = NULL;
	unsigned long flags;

	if (reserve && !READ_ONCE(reserve->completion)) {
		raw = kzalloc_obj(*raw, GFP_KERNEL);
		if (raw) {
			spin_lock_irqsave(&vm->bind_reserve_lock, flags);
			if (!reserve->completion) {
				reserve->completion = raw;
				raw = NULL;
			}
			spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
			kfree(raw);
		}
	}
	raw = NULL;
	if (unmap_only && reserve) {
		spin_lock_irqsave(&vm->bind_reserve_lock, flags);
		raw = reserve->completion;
		reserve->completion = NULL;
		spin_unlock_irqrestore(&vm->bind_reserve_lock, flags);
	}
	return raw ?: kzalloc_obj(*raw, GFP_KERNEL);
}

void loonggpu_vm_bind_async_free(struct loonggpu_vm_bind_request *req)
{
	struct loonggpu_vm_bind_async *async = req->async;
	bool reserved_async;
	unsigned int i;

	if (!async)
		return;
	reserved_async = req->reserve && req->reserve->async == async;
	WARN_ON_ONCE(async->dependencies_armed || async->hardware ||
		     !list_empty(&async->node));
	for (i = 0; i < async->user_count; i++)
		dma_fence_put(async->users[i]);
	if (!async->user_waits_reserved)
		kvfree(async->user_waits);
	if (!async->users_reserved)
		kvfree(async->users);
	async->users = NULL;
	async->users_reserved = false;
	dma_fence_put(async->previous);
	dma_fence_put(async->done);
	loonggpu_vm_bind_fence_return(req->vm, &async->abort_fence);
	if (!reserved_async)
		kfree(async);
}

/* Grow only before reference capture, outside admission/reset/VM/resv locks.
 * Allocation failure leaves both old arrays intact for cancellation/fallback. */
int loonggpu_vm_bind_async_users_grow(struct loonggpu_vm_bind_async *async,
					   unsigned int needed)
{
	struct loonggpu_sync_wait_cb *waits;
	struct dma_fence **users;
	unsigned int capacity;

	if (WARN_ON_ONCE(async->user_count || async->users_reserved ||
			 async->user_waits_reserved))
		return -EINVAL;
	capacity = min_t(u64, max_t(u64, needed, (u64)async->user_capacity * 2), U32_MAX);
	users = kvcalloc(capacity, sizeof(*users), GFP_KERNEL);
	if (!users)
		return -ENOMEM;
	waits = kvcalloc(capacity, sizeof(*waits), GFP_KERNEL);
	if (!waits) {
		kvfree(users);
		return -ENOMEM;
	}
	kvfree(async->users);
	kvfree(async->user_waits);
	async->users = users;
	async->user_waits = waits;
	async->user_capacity = capacity;
	return 0;
}

/* Admission holds the VM writer. Only retirement may shrink the ticket list.
 * Copy references under its IRQ lock, then match VA ranges outside it. The VM
 * root reservation can already hold a newer disjoint job on the same queue. */
static void loonggpu_vm_bind_capture_ranges(struct loonggpu_vm_bind_async *async)
{
	struct loonggpu_vm_bind_request *req = async->req;
	struct loonggpu_vm *vm = req->vm;
	struct loonggpu_vm_ticket *ticket;
	unsigned long flags;
	unsigned int count = 0;

	lockdep_assert_held_write(&vm->lock);
	spin_lock_irqsave(&vm->tickets_lock, flags);
	list_for_each_entry(ticket, &vm->tickets, node)
		async->users[count++] = dma_fence_get(ticket->fence);
	spin_unlock_irqrestore(&vm->tickets_lock, flags);

	for (unsigned int i = 0; i < count; i++) {
		struct dma_fence *fence = async->users[i];

		if (!dma_fence_is_signaled(fence) &&
		    loonggpu_exec_fence_affected(fence, req->ops, req->op_count)) {
			async->users[async->user_count++] = fence;
			if (loonggpu_bringup_debug)
				dev_info(vm->adev->drm.dev,
					 "bind range op %llu vmid %u exec %llu/%llu\n",
					 req->op_id, vm->vmid, fence->context, fence->seqno);
		} else {
			dma_fence_put(fence);
		}
	}
}

/* Keep kernel dependency errors and pending users. Completed BOOKKEEP users
 * only ordered their own submissions. dma_resv_get_fences() uses
 * the unlocked iterator, which drops signaled fences even under our lock.
 * The reservation lock keeps both passes on the same list; signaling may still
 * race, so check status again while adopting each reference. */
int loonggpu_vm_bind_async_users_capture(
		struct loonggpu_vm_bind_async *async, struct dma_resv *resv,
		bool capture_users, bool *dependency_error, unsigned int *needed)
{
	struct dma_resv_iter cursor;
	struct dma_fence *fence;
	unsigned int count = 0;
	int status;

	dma_resv_for_each_fence(&cursor, resv, DMA_RESV_USAGE_BOOKKEEP, fence) {
		status = dma_fence_get_status(fence);
		if (status && dma_resv_iter_usage(&cursor) == DMA_RESV_USAGE_BOOKKEEP)
			continue;
		if (status < 0) {
			*dependency_error = true;
			return status;
		}
		if (!capture_users)
			continue;
		if (count == U32_MAX)
			return -E2BIG;
		count++;
	}
	/* Additions do not depend on queued EXECs, but observed errors above
	 * still reject admission. PTE installation separately waits last_use. */
	if (!capture_users)
		return 0;
	if (async->req->op_count &&
	    check_add_overflow(count, (unsigned int)atomic_read(&async->req->vm->ticket_count),
			       &count))
		return -E2BIG;
	if (count > async->user_capacity) {
		if (async->users_reserved)
			return -E2BIG;
		/* No references have been adopted. Drop locks, grow and rescan:
		 * another publisher may change both dependencies and owner capacity. */
		*needed = count;
		return 1;
	}

	if (async->req->op_count)
		loonggpu_vm_bind_capture_ranges(async);
	/* The root users independently guard VMID-wide installation. Keep a
	 * separate callback slot even when a range also captured that fence. */

	dma_resv_for_each_fence(&cursor, resv, DMA_RESV_USAGE_BOOKKEEP, fence) {
		status = dma_fence_get_status(fence);
		if (status && dma_resv_iter_usage(&cursor) == DMA_RESV_USAGE_BOOKKEEP)
			continue;
		if (status < 0) {
			*dependency_error = true;
			return status;
		}
		/* async_free owns every adopted reference, including partial capture. */
		async->users[async->user_count++] = dma_fence_get(fence);
	}
	return 0;
}

void loonggpu_vm_bind_wake(struct loonggpu_vm *vm)
{
	mod_delayed_work(vm->adev->vm_bind_wq, &vm->bind_work, 0);
}

void loonggpu_vm_bind_ready(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct loonggpu_sync_wait_cb *wait =
		container_of(cb, struct loonggpu_sync_wait_cb, cb);

	loonggpu_vm_bind_wake(wait->data);
}

static struct loonggpu_sync_wait_cb *
loonggpu_vm_bind_input_waits(struct loonggpu_vm_bind_async *async, unsigned int i)
{
	return i < LOONGGPU_SYNC_MAX_INPUTS ? &async->input_waits[2 * i] :
		loonggpu_sync_input_extra(&async->req->inputs, i)->waits;
}

static void loonggpu_vm_bind_dependency_remove(struct loonggpu_sync_wait_cb *wait)
{
	if (wait->fence) {
		/* Also joins an already executing callback before its owner/storage
		 * can disappear. A signaled fence may have unlinked cb already. */
		dma_fence_remove_callback(wait->fence, &wait->cb);
		wait->fence = NULL;
	}
}

static void loonggpu_vm_bind_hardware_disarm(struct loonggpu_vm_bind_async *async)
{
	loonggpu_vm_bind_dependency_remove(&async->hardware_wait);
	dma_fence_put(async->hardware);
	async->hardware = NULL;
}

static void loonggpu_vm_bind_dependencies_disarm(struct loonggpu_vm_bind_async *async)
{
	unsigned int i;

	if (!async->dependencies_armed)
		return;
	for (i = 0; i < async->req->inputs.count; i++) {
		struct loonggpu_sync_wait_cb *pair = loonggpu_vm_bind_input_waits(async, i);

		loonggpu_vm_bind_dependency_remove(&pair[0]);
		loonggpu_vm_bind_dependency_remove(&pair[1]);
	}
	loonggpu_vm_bind_dependency_remove(&async->previous_wait);
	for (i = 0; i < async->user_count; i++)
		loonggpu_vm_bind_dependency_remove(&async->user_waits[i]);
	async->dependencies_armed = false;
}

/* Never occupy a worker or hold a VM/reset/reservation lock waiting for users.
 * The snapshot owns fence references; cb/data are immutable until disarm.
 * Same-VM delayed work is non-reentrant on its one dedicated workqueue, so a
 * callback racing registration queues a later pass rather than freeing us. */
static int loonggpu_vm_bind_dependency(struct loonggpu_vm *vm,
				       struct loonggpu_sync_wait_cb *wait,
				       struct dma_fence *fence)
{
	int ret;

	if (!fence)
		return 0;
	for (;;) {
		ret = dma_fence_get_status(fence);
		if (ret)
			return ret < 0 ? ret : 0;
		wait->data = vm;
		ret = dma_fence_add_callback(fence, &wait->cb, loonggpu_vm_bind_ready);
		if (!ret) {
			wait->fence = fence;
			return 1;
		}
		if (ret != -ENOENT)
			return ret;
	}
}

static int loonggpu_vm_bind_dependencies(struct loonggpu_vm_bind_request *req)
{
	struct loonggpu_vm_bind_async *async = req->async;
	unsigned int i;
	int ret, pending = 0;

	/* Register every pending source. Sequential waits can hide a later
	 * failed payload, mapping or EXEC behind an unrelated unsignaled fence.
	 * Success still requires all chain/ordering fences, never just payloads. */
	ret = loonggpu_sync_inputs_poll(&req->inputs);
	if (ret < 0)
		return ret;
	async->dependencies_armed = true;
	for (i = 0; i < req->inputs.count; i++) {
		struct loonggpu_sync_wait_cb *pair = loonggpu_vm_bind_input_waits(async, i);
		struct dma_fence *fence = loonggpu_sync_input_fence(&req->inputs, i);
		struct dma_fence *error = loonggpu_sync_input_error(&req->inputs, i);

		ret = loonggpu_vm_bind_dependency(req->vm, &pair[0], fence);
		if (ret < 0)
			goto error;
		pending |= ret;
		if (error == fence)
			continue;
		ret = loonggpu_vm_bind_dependency(req->vm, &pair[1], error);
		if (ret < 0)
			goto error;
		pending |= ret;
	}
	ret = loonggpu_vm_bind_dependency(req->vm, &async->previous_wait, async->previous);
	if (ret < 0)
		goto error;
	pending |= ret;
	for (i = 0; i < async->user_count; i++) {
		ret = loonggpu_vm_bind_dependency(req->vm, &async->user_waits[i], async->users[i]);
		if (ret < 0)
			goto error;
		pending |= ret;
	}
	if (!pending)
		loonggpu_vm_bind_dependencies_disarm(async);
	return pending;
error:
	loonggpu_vm_bind_dependencies_disarm(async);
	return ret;
}

/* Reuse the pending-request owner on exceptional synchronous reentry failure.
 * No completion allocation is needed: the stub is a private terminal marker
 * for drain, never a successful output fence or an installation generation. */
int loonggpu_vm_bind_sync_storage(struct loonggpu_vm_bind_request *req)
{
	struct loonggpu_vm_bind_async *async;
	int ret;

	if (req->async)
		return 0;
	if (req->reserve && req->reserve->async) {
		async = req->reserve->async;
		memset(async, 0, sizeof(*async));
	} else {
		async = kzalloc_obj(*async, GFP_KERNEL);
		if (!async) {
			if (!loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count))
				return -ENOMEM;
			/* The current reserve borrower may need admission to retire.
			 * Drop it before claiming the slot, then revalidate capacity
			 * and ban state; no logical/PTE edits or owner capture yet. */
			loonggpu_vm_bind_admission_end(req);
			ret = loonggpu_vm_bind_reserve_claim(req->vm, &req->reserve);
			if (ret)
				return ret;
			ret = loonggpu_vm_bind_admission_prepare(req);
			if (ret)
				return ret;
			async = req->reserve->async;
			memset(async, 0, sizeof(*async));
		}
	}
	async->req = req;
	async->op_id = req->op_id;
	INIT_LIST_HEAD(&async->node);
	async->done = dma_fence_get_stub();
	req->async = async;
	return 0;
}

static void loonggpu_vm_bind_retain_sync(struct loonggpu_vm_bind_request *req, int error)
{
	struct loonggpu_vm *vm = req->vm;

	loonggpu_vm_ban(vm);
	req->retained = true;
	req->async->retire_error = error;
	list_add_tail(&req->async->node, &vm->bind_pending);
	dev_err(vm->adev->drm.dev,
		"VM %u: synchronous bind reentry failed (%d), retaining request\n",
		vm->id, error);
}

/* The PTEs are installed before the first yield. Polling maintenance needs
 * only the VM writer and reset access. Reverse replay may need old backing. */
static int loonggpu_vm_bind_sync_reenter(struct loonggpu_vm_bind_request *req,
					 bool *access, int error,
					 struct dma_fence *dependency, unsigned long deadline)
{
	struct loonggpu_vm *vm = req->vm;
	int locked, status;

	for (;;) {
		locked = loonggpu_reset_read_lock(vm->adev);
		if (locked != -EBUSY || !time_before(jiffies, deadline))
			break;
		usleep_range(1000, 2000);
	}
	*access = !locked;
	status = dependency ? dma_fence_get_status(dependency) : 0;
	if (status < 0)
		error = status;
	if (!error && locked)
		error = locked;
	down_write(&vm->lock);
	if (!*access)
		loonggpu_vm_bind_retain_sync(req, error);
	return error;
}

/* Entry and return hold the VM writer and an initialized drm_exec. Only the
 * reset reader may be refused on reentry; the caller tracks it via access.
 * Admission excludes capture, dispatch and other publishers across each yield.
 * GPUVM alone owns installation, including exact prior maintenance errors. */
int loonggpu_vm_bind_install_sync(struct loonggpu_vm_bind_request *req,
				       struct drm_exec *exec,
				       struct dma_fence **out, bool *access)
{
	struct loonggpu_vm *vm = req->vm;
	struct dma_fence *dependency = NULL;
	unsigned long deadline = 0;
	unsigned long access_deadline;
	bool started = false;
	bool command_budget = false;
	int ret;

	if (WARN_ON_ONCE(!req->async))
		return -EINVAL;
	lockdep_assert_held_write(&vm->lock);
	lockdep_assert_held(&vm->bind_admission_lock);
	/* A ready VM uses the ring-free B' worker.  Its reset reader remains held
	 * across the bounded command-port transaction, so synchronous compatibility
	 * re-entry must use the same owner budget.  A fresh VM still uses the short
	 * ring-frame budget until pgd_ready is established. */
	if (loonggpu_vm_cmdport_enabled(vm) && READ_ONCE(vm->pgd_ready)) {
		unsigned long budget = msecs_to_jiffies(LOONGGPU_VM_CMDPORT_BUDGET_MS);

		deadline = jiffies + budget;
		access_deadline = jiffies + budget;
		command_budget = true;
	} else {
		deadline = jiffies + msecs_to_jiffies(LOONGGPU_VM_FLUSH_TIMEOUT_MS);
		access_deadline = jiffies + msecs_to_jiffies(2000);
	}
	for (;;) {
		struct drm_gem_object **objects;
		unsigned int capacity;

		ret = loonggpu_vm_bind_transaction_apply(req, out, dependency);
		dma_fence_put(dependency);
		dependency = NULL;
		if (ret <= 0)
			break;
		if (ret != LOONGGPU_VM_UPDATE_WAIT && ret != LOONGGPU_VM_UPDATE_RETRY &&
		    ret != LOONGGPU_VM_UPDATE_ALLOC) {
			ret = -EIO;
			break;
		}
		if (!started) {
			started = true;
			if (!command_budget) {
				deadline = jiffies +
					msecs_to_jiffies(LOONGGPU_VM_FLUSH_TIMEOUT_MS);
				access_deadline = jiffies + msecs_to_jiffies(2000);
			}
		}
		dependency = *out;
		*out = NULL;
		objects = exec->objects;
		capacity = exec->max_objects;
		/* End the task-owned ww ticket before releasing VM/reset access. */
		loonggpu_vm_bind_exec_fini_reserved(exec);
		up_write(&vm->lock);
		loonggpu_reset_read_unlock(vm->adev);
		*access = false;
		if (!time_before(jiffies, deadline)) {
			ret = -ETIMEDOUT;
		} else if (ret == LOONGGPU_VM_UPDATE_ALLOC) {
			req->txn.prepared_fence =
				loonggpu_vm_bind_ops_unmap_only(req->ops, req->op_count) ?
				loonggpu_vm_bind_fence_take_required(vm) : loonggpu_fence_alloc();
			ret = req->txn.prepared_fence ? 0 : -ENOMEM;
		} else {
			/* GPUVM's next step polls hardware completion too (lost IRQ).
			 * Never wait with reset/VM/reservation/PT locks held. */
			usleep_range(50, 100);
			ret = 0;
		}
		ret = loonggpu_vm_bind_exec_init_reserved(exec,
						   DRM_EXEC_IGNORE_DUPLICATES,
						   objects, capacity);
		if (ret)
			req->txn.exec_reserved = false;
		if (!ret && !time_before(jiffies, deadline))
			ret = -ETIMEDOUT;
		ret = loonggpu_vm_bind_sync_reenter(req, access, ret,
						 dependency, access_deadline);
		if (ret < 0 && dependency &&
		    dma_fence_get_status(dependency) == ret)
			*out = dma_fence_get(dependency);
		/* The first ring frame may have established pgd_ready while this
		 * request yielded.  Extend the remaining owner lifetime exactly once
		 * before the next loop can observe the old ring-only deadline. */
		if (!command_budget && loonggpu_vm_cmdport_enabled(vm) &&
		    READ_ONCE(vm->pgd_ready)) {
			unsigned long budget =
				msecs_to_jiffies(LOONGGPU_VM_CMDPORT_BUDGET_MS);

			deadline = jiffies + budget;
			access_deadline = jiffies + budget;
			command_budget = true;
		}
		if (!ret && !time_before(jiffies, deadline))
			ret = -ETIMEDOUT;
		if (!ret && READ_ONCE(vm->banned))
			ret = -ECANCELED;
		if (ret)
			break;
	}
	dma_fence_put(dependency);
	return ret;
}

/* A failed install may still have a pending maintenance last_use. Do not
 * reenter the old blocking rollback until all users are known successful.
 * Admission excludes new publishers/dispatch across each cleanup yield. */
void loonggpu_vm_bind_finish_sync(struct loonggpu_vm_bind_request *req,
				 struct drm_exec *exec, int error, bool *access,
				 struct dma_fence *update)
{
	struct loonggpu_vm *vm = req->vm;
	struct dma_fence *dependency = NULL;
	unsigned long deadline = jiffies + msecs_to_jiffies(2000);
	bool pte_published = req->pte_write &&
		dma_fence_get_status(req->pte_write) > 0;

	/* The PTE-write fence is the publication boundary. A classified
	 * command-port/reset/stale/retry error after that point cannot safely
	 * replay the old PTEs. Keep the logical transaction and let the caller
	 * report the operation error while a later update retries the dirty gen. */
	if (error && req->txn.ctx.pte_started && pte_published &&
	    (loonggpu_vm_update_error_is_classified(vm, update) ||
	     error == -ETIMEDOUT)) {
		loonggpu_vm_bind_commit(&req->txn.ctx);
		req->txn.post_install_preserved = true;
		error = 0;
	}

	while (error && req->async && !req->retained && req->txn.ctx.pte_started) {
		struct dma_fence *next = NULL;
		struct drm_gem_object **objects;
		unsigned int capacity;
		int ret;

		ret = loonggpu_vm_bind_rollback_ready(&req->txn.ctx, dependency, &next);
		dma_fence_put(dependency);
		dependency = next;
		if (!ret)
			break;
		if (ret < 0 || !time_before(jiffies, deadline)) {
			struct dma_fence *unused = NULL;

			/* Error or expiry is not DMA retirement. Transfer the journal
			 * to GPUVM's quarantine without touching PTEs or dropping pins.
			 * The prepared journal keeps every unretired backing reference. */
			loonggpu_vm_ban(vm);
			loonggpu_vm_bind_discard(&req->txn.ctx,
				&req->txn.prepared_fence, false, NULL, &unused);
			dma_fence_put(unused);
			error = 0; /* Journal already quarantined; never reverse replay. */
			break;
		}
		objects = exec->objects;
		capacity = exec->max_objects;
		loonggpu_vm_bind_exec_fini_reserved(exec);
		up_write(&vm->lock);
		loonggpu_reset_read_unlock(vm->adev);
		*access = false;
		usleep_range(50, 100);
		ret = loonggpu_vm_bind_exec_init_reserved(exec,
						   DRM_EXEC_IGNORE_DUPLICATES,
						   objects, capacity);
		if (ret)
			req->txn.exec_reserved = false;
		/* Cleanup errors cannot erase the failure that led to rollback. */
		loonggpu_vm_bind_sync_reenter(req, access, error, NULL, deadline);
	}
	dma_fence_put(dependency);
	if (req->retained)
		return;
	loonggpu_vm_bind_transaction_retire(req, error);
	if (vm->rollback_failed && req->txn.rollback_pin_count)
		loonggpu_vm_bind_retain_sync(req, error ?: -EIO);
}

static void loonggpu_vm_bind_release_work(struct work_struct *work)
{
	struct loonggpu_vm_bind_async *async =
		container_of(work, struct loonggpu_vm_bind_async, release_work);

	loonggpu_vm_release_pins(&async->released_pins);
	loonggpu_vm_bind_request_free(async->req);
}

static void loonggpu_vm_bind_release_async(struct loonggpu_vm_bind_async *async)
{
	/* The GEM and GPUVM references keep backing alive until physical cleanup.
	 * This queue may wait on a BO reservation held by a fence waiter. */
	INIT_WORK(&async->release_work, loonggpu_vm_bind_release_work);
	queue_work(async->req->vm->adev->vm_bind_release_wq, &async->release_work);
}

/* The worker has observed a pre-install failure before the first PTE change. Later
 * journals may refer to nodes in earlier journals, so undo the whole published
 * suffix newest first while the writer excludes new admissions and dispatch.
 * Admission transferred the affected mappings and pins into these journals.
 */
static void loonggpu_vm_bind_cancel_uninstalled(struct loonggpu_vm *vm,
					       int error, struct list_head *release)
{
	struct loonggpu_vm_bind_async *async, *next;
	struct dma_fence *installed;

	lockdep_assert_held_write(&vm->lock);
	async = list_first_entry(&vm->bind_pending, typeof(*async), node);
	installed = dma_fence_get(async->previous);
	list_for_each_entry_safe_reverse(async, next, &vm->bind_pending, node) {
		struct loonggpu_vm_bind_request *req = async->req;

		loonggpu_vm_bind_transaction_retire(req, error);
		if (vm->rollback_failed) {
			/* Preserve every remaining owner until teardown can account
			 * for it. Replaying an older journal would touch its nodes. */
			loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_ROLLBACK, -EIO);
			list_for_each_entry(async, &vm->bind_pending, node) {
				async->req->retained = true;
				if (async->req->pte_write)
					loonggpu_vm_bind_done_signal(async->req->pte_write, error);
				loonggpu_vm_bind_done_signal(async->done, error);
			}
			break;
		}
		list_move(&async->node, release);
	}

	if (list_empty(&vm->bind_pending)) {
		dma_fence_put(vm->mapping_fence);
		vm->mapping_fence = installed;
		installed = NULL;
		/* Never reuse an issued sequence. Each canceled snapshot keeps
		 * the failed fence it captured. The installed PTEs never changed. */
		vm->installed_seq = vm->mapping_seq;
	}
	dma_fence_put(installed);
	/* The externally visible timeline is always completed oldest first.
	 * Drain joins this worker before VMID release. Keep the GPUVM refs
	 * until final GEM/syncobj puts outside the writer and reset reader. */
	list_for_each_entry(async, release, node) {
		async->req->inflight_retired = true;
		atomic_dec(&vm->bind_inflight);
		if (async->req->pte_write)
			loonggpu_vm_bind_done_signal(async->req->pte_write, error);
		loonggpu_vm_bind_done_signal(async->done, error);
	}
}

void loonggpu_vm_bind_work(struct work_struct *work)
{
	struct loonggpu_vm *vm =
		container_of(to_delayed_work(work), struct loonggpu_vm, bind_work);
	struct loonggpu_device *adev = vm->adev;

	for (;;) {
		struct loonggpu_vm_bind_request *req;
		struct loonggpu_vm_bind_async *async;
		struct dma_fence *update = NULL, *done;
		bool access, install_retry = false, withdrawal_step = false;
		bool post_install_failed = false;
		bool post_install_preserved = false;
		bool transaction_retired = false;
		bool classified_failure;
		int ret, locked, waited_error;

		down_read(&vm->lock);
		async = list_first_entry_or_null(&vm->bind_pending,
						struct loonggpu_vm_bind_async, node);
		/* Admission is stopped before drain waits. A retained head owns
		 * its backing but has no remaining worker steps. */
		if (!async || async->req->retained) {
			if (READ_ONCE(vm->banned))
				complete(&vm->bind_drained);
			up_read(&vm->lock);
			return;
		}
		up_read(&vm->lock);
		/* Only this VM's worker removes requests. */
		req = async->req;
		loonggpu_vm_bind_dependency_remove(&async->hardware_wait);
		waited_error = async->hardware ? dma_fence_get_status(async->hardware) : 0;
		if (!req->txn.pt_applied && !async->retiring)
			loonggpu_vm_bind_hardware_disarm(async);
		loonggpu_vm_bind_dependencies_disarm(async);
		/* A close owns the cancellation of work that has not crossed the PTE
		 * publication boundary.  Check DRAINING before polling the external
		 * inputs because closing the DRM file may tear down an imported syncobj
		 * and expose -ESRCH.  That error describes the dependency lifetime, not
		 * the VM_BIND operation's owner-level cancellation contract.  Preserve
		 * an error already observed by this request or by its hardware step. */
		ret = async->retiring ? 0 : async->resume_error ? async->resume_error :
			waited_error < 0 ? waited_error :
			(!req->txn.pt_applied &&
			 loonggpu_vm_state(vm) == LOONGGPU_VM_STATE_DRAINING) ? -ECANCELED :
			(!req->txn.pt_applied && READ_ONCE(vm->banned)) ? -ECANCELED :
			loonggpu_vm_bind_dependencies(req);
		if (ret > 0)
			return;
		/* A reset or a newer shared GART mutation can require a second
		 * maintenance frame. A shrinker may already be waiting on this
		 * operation; use spare UNMAP storage or a non-reclaim allocation. */
		if (!ret && async->needs_fence) {
			struct loonggpu_fence **storage = async->retiring ?
				&async->abort_fence : &req->txn.prepared_fence;

			*storage = loonggpu_vm_bind_fence_take(vm, req->inputs.required,
							      GFP_NOWAIT);
			if (!*storage && time_before(jiffies, async->install_deadline)) {
				mod_delayed_work(adev->vm_bind_wq, &vm->bind_work,
						 msecs_to_jiffies(1));
				return;
			}
			if (!*storage)
				ret = -ENOMEM;
			async->needs_fence = false;
		}
		locked = loonggpu_reset_read_lock(adev);
		/* PM refusal is temporary even after close has banned new users.
		 * Keep cancelled journals until access resumes, within a fixed
		 * budget. A prior failed withdrawal already requires retention;
		 * do not pay another budget for every descendant in that case. */
		if (locked == -EBUSY && !READ_ONCE(vm->rollback_failed)) {
			bool retry = true;

			if (READ_ONCE(vm->banned)) {
				if (!async->access_started) {
					async->access_started = true;
					async->access_deadline = jiffies + msecs_to_jiffies(2000);
				}
				retry = time_before(jiffies, async->access_deadline);
			}
			if (retry) {
				if (ret < 0)
					async->resume_error = ret;
				mod_delayed_work(adev->vm_bind_wq, &vm->bind_work,
						 msecs_to_jiffies(20));
				return;
			}
		}
		access = !locked;
		if (!ret && locked)
			ret = locked;
		down_write(&vm->lock);
		if (!ret && !async->retiring && !req->txn.pt_applied &&
		    READ_ONCE(vm->banned))
			ret = -ECANCELED;
		/* Page-table installation, including additive MAP, requires old
		 * emitted users to retire. Wait on their fences outside the writer. */
		if (!ret && !async->retiring && req->op_count &&
		    !req->txn.pt_applied) {
			ret = loonggpu_vm_bind_pending_hw(vm, &async->hardware);
			if (ret > 0) {
				if (!async->hardware_started) {
					async->hardware_started = true;
					async->hardware_deadline = jiffies + msecs_to_jiffies(2000);
				}
				if (time_before(jiffies, async->hardware_deadline) ||
				    dma_fence_get_status(async->hardware)) {
					up_write(&vm->lock);
					loonggpu_reset_read_unlock(adev);
					/* The callback wakes completion; periodic rescan also
					 * observes errors on other engines and enforces timeout. */
					/* Arm the watchdog first so it cannot overwrite an
					 * immediate completion callback's zero-delay wake. */
					mod_delayed_work(adev->vm_bind_wq, &vm->bind_work,
							 msecs_to_jiffies(20));
					if (loonggpu_vm_bind_dependency(vm, &async->hardware_wait,
								       async->hardware) != 1)
						loonggpu_vm_bind_wake(vm);
					return;
				}
				loonggpu_vm_bind_hardware_disarm(async);
				ret = -ETIMEDOUT;
			}
		}
		if (access && ret < 0 && !async->retiring && !req->txn.ctx.pte_started &&
		    !req->txn.pt_applied && !READ_ONCE(vm->banned)) {
			LIST_HEAD(release);
			struct loonggpu_vm_bind_async *item, *next;

			/* Nothing touched a PTE. Roll back the logical suffix without
			 * waiting for the same hardware fence or quarantining its VM. */
			loonggpu_vm_bind_cancel_uninstalled(vm, ret, &release);
			up_write(&vm->lock);
			loonggpu_reset_read_unlock(adev);
			list_for_each_entry_safe(item, next, &release, node) {
				list_del_init(&item->node);
				loonggpu_vm_bind_release_async(item);
			}
			continue;
		}
		if (!ret && !async->retiring && async->sequence != vm->installed_seq + 1)
			ret = -ESTALE;
		if (!ret && !async->retiring && req->op_count) {
			ret = loonggpu_vm_bind_transaction_apply(req, &update,
							       async->hardware);
			loonggpu_vm_bind_hardware_disarm(async);
		}
		/* Dependency errors retain their errno, even when it happens to
		 * equal a maintenance step's retry code. */
handle_step:
		install_retry = (req->txn.pt_applied || withdrawal_step) &&
			(ret == LOONGGPU_VM_UPDATE_WAIT || ret == LOONGGPU_VM_UPDATE_RETRY ||
			 ret == LOONGGPU_VM_UPDATE_ALLOC);
		if (install_retry) {
			bool cmdport = loonggpu_vm_update_is_cmdport(vm, update);

			if (!async->install_started || (!async->retiring &&
			    async->install_wait_epoch != atomic_read(&adev->vmid_gen)) ||
			    (cmdport && !async->install_cmdport)) {
				async->install_started = true;
				async->install_cmdport = cmdport;
				async->install_wait_epoch = atomic_read(&adev->vmid_gen);
				async->install_deadline = jiffies +
					loonggpu_vm_bind_install_timeout(vm, async->retiring, update);
			}
			if (time_before(jiffies, async->install_deadline)) {
				up_write(&vm->lock);
				loonggpu_reset_read_unlock(adev);
				loonggpu_vm_bind_hardware_disarm(async);
				async->hardware = update;
				async->needs_fence = ret == LOONGGPU_VM_UPDATE_ALLOC;
				mod_delayed_work(adev->vm_bind_wq, &vm->bind_work,
						 msecs_to_jiffies(1));
				if (ret == LOONGGPU_VM_UPDATE_WAIT &&
				    loonggpu_vm_bind_dependency(vm, &async->hardware_wait,
							       async->hardware) != 1)
					loonggpu_vm_bind_wake(vm);
				return;
			}
			ret = -ETIMEDOUT;
		}
		/* A close may ban admission after the PTE-write fence became
		 * terminal.  Do not turn that close into a rollback or skip the
		 * pending maintenance continuation. */
		if (!ret && !async->retiring && !req->txn.pt_applied &&
		    READ_ONCE(vm->banned))
			ret = -ECANCELED;
		if (ret && !async->retiring) {
			/* A published PTE cannot be safely replayed after command-port
			 * failure.  Classified operation failures remain VM-local.  Only
			 * an unclassified failure or a failed rollback is allowed to ban the
			 * VM, and the preserved logical transaction must advance the
			 * installed sequence so later admissions do not see a false gap. */
			classified_failure = req->txn.pt_applied &&
				loonggpu_vm_update_error_is_classified(vm, update ?: async->hardware);
			if (!classified_failure)
				loonggpu_vm_ban(vm);
			async->retiring = true;
			async->retire_error = ret;
			async->install_started = false;
			async->install_cmdport = false;
			if (req->txn.pt_applied) {
				struct dma_fence *unused = NULL;

				if (classified_failure) {
					/* PTE installation is already visible.  Commit the
					 * logical transaction without claiming hardware success.
					 * The dirty generation remains available for a later
					 * maintenance retry, while the current completion carries
					 * the terminal operation error. */
					loonggpu_vm_bind_commit(&req->txn.ctx);
					post_install_preserved = true;
				} else {
					/* An unclassified failure still quarantines the journal
					 * and transitions the VM through the rollback path. */
					loonggpu_vm_bind_discard(&req->txn.ctx,
						&async->abort_fence, false, NULL, &unused);
				}
				dma_fence_put(unused);
				post_install_failed = true;
				ret = async->retire_error;
			} else {
				ret = 0;
			}
		}
		/* Once PTE installation has signalled its completion, close/reset
		 * cannot withdraw the journal.  The range consumer may already have
		 * observed that fence.  Let the in-flight maintenance finish and
		 * commit the mapping.  A maintenance error quarantines the journal
		 * without rewriting those PTEs. */
		if (async->retiring && !req->txn.pt_applied && !withdrawal_step) {
			struct dma_fence *withdraw_update = NULL;

			if (async->cancel_requested) {
				/* Explicit cancellation occurs before PTE publication.  The
				 * request still owns a logical GPUVA journal, so roll that
				 * journal back directly.  The device-wide discard path is only
				 * valid for a banned VM during close/reset withdrawal. */
				loonggpu_vm_bind_transaction_retire(req,
					async->retire_error);
				/* Publication installed this request as the VM's mapping
				 * predecessor. Restore the prior completion before a later
				 * admission can capture the canceled error. */
				if (vm->mapping_fence == async->done) {
					dma_fence_put(vm->mapping_fence);
					vm->mapping_fence = dma_fence_get(async->previous);
					vm->installed_seq = vm->mapping_seq;
				}
				transaction_retired = true;
				post_install_failed = true;
				ret = async->retire_error;
			} else {
				/* Never reverse a published logical tree. The GPUVM step owns
				 * clearing/retirement; old hardware errors cannot be discarded. */
				ret = loonggpu_vm_bind_discard(&req->txn.ctx,
					&async->abort_fence, access && !ret,
					update ?: async->hardware, &withdraw_update);
				loonggpu_vm_bind_hardware_disarm(async);
				dma_fence_put(update);
				update = withdraw_update;
				withdrawal_step = true;
				goto handle_step;
			}
		}
		if (async->retiring && !post_install_failed) {
			if (install_retry) {
				struct dma_fence *unused = NULL;

				/* Deadline expired: keep the journal, tables and DMA pins. */
				loonggpu_vm_bind_discard(&req->txn.ctx,
					&async->abort_fence, false, NULL, &unused);
				dma_fence_put(unused);
			}
			ret = async->retire_error;
		} else if (!post_install_failed) {
			/* The PTE-write fence is the conservative whole-VM range
			 * dependency. Publish it only after maintenance and journal
			 * retirement have succeeded, so a failed queued operation leaves
			 * the previous range owner intact. */
			vm->installed_seq = async->sequence;
			if (req->pte_write)
				loonggpu_vm_publish_range_fence(vm, req->pte_write,
							 req->ops, req->op_count);
			if (req->op_count &&
			    !loonggpu_vm_bind_ops_additive(req->ops, req->op_count))
				vm->last_destructive_seq = async->sequence;
		} else if (post_install_preserved) {
			/* The logical tree and PTEs are already the new mapping.  Keep
			 * sequence admission monotonic even though maintenance failed, so
			 * a later request can retry the dirty generation. */
			vm->installed_seq = async->sequence;
			loonggpu_vm_publish_range_fence(vm, req->pte_write,
						       req->ops, req->op_count);
			if (req->op_count &&
			    !loonggpu_vm_bind_ops_additive(req->ops, req->op_count))
				vm->last_destructive_seq = async->sequence;
			/* Existing EXEC and explicit syncobj users keep the failure.
			 * Later binds can extend this installed logical view. */
			if (vm->mapping_fence == async->done) {
				dma_fence_put(vm->mapping_fence);
				vm->mapping_fence = NULL;
			} else if (!list_is_last(&async->node, &vm->bind_pending)) {
				struct loonggpu_vm_bind_async *successor =
					list_next_entry(async, node);

				dma_fence_put(successor->previous);
				successor->previous = NULL;
			}
		}
		/* discard has committed or quarantined its journal; never roll back. */
		if (ret && req->pte_write)
			loonggpu_vm_bind_done_signal(req->pte_write, ret);
		if (!transaction_retired)
			loonggpu_vm_bind_transaction_retire(req, 0);
		list_del_init(&async->node);
		req->inflight_retired = true;
		atomic_dec(&vm->bind_inflight);
		done = dma_fence_get(async->done);
		up_write(&vm->lock);
		if (access)
			loonggpu_reset_read_unlock(adev);
		loonggpu_vm_bind_hardware_disarm(async);
		dma_fence_put(update);
		/* The journal and inflight ticket have retired under the writer. */
		loonggpu_vm_bind_done_signal(done, ret);
		dma_fence_put(done);
		loonggpu_vm_bind_release_async(async);
		cond_resched();
	}
}

