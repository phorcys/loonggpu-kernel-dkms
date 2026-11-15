// SPDX-License-Identifier: MIT
#include <linux/dma-fence.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <drm/drm_print.h>

#include "loonggpu_drv.h"
#include "loonggpu_cmd.h"
#include "loonggpu_fence.h"
#include "loonggpu_mmu.h"
#include "loonggpu_reset.h"
#include "loonggpu_vm.h"
#include "loonggpu_vm_update.h"

struct loonggpu_vm_op_fence {
	struct dma_fence base;
	spinlock_t lock;
#ifdef __KERNEL__
	enum loonggpu_vm_update_error_source error_source;
#endif
};

struct loonggpu_vm_update_ticket {
	struct list_head node;
	struct dma_fence_cb cb;
	u64 seq;
};

/* A submission admitted before this update but not dispatched yet has no
 * last_use[] entry.  Keep an owned fence snapshot so UDIR/FTLB cannot run
 * ahead of that submission.  Tickets admitted after publication deliberately
 * are not captured because they depend on this operation's completion. */
struct loonggpu_vm_op_ticket_wait {
	struct list_head node;
	struct dma_fence *fence;
};

struct loonggpu_vm_op {
	struct loonggpu_vm_update_ticket ticket;
	refcount_t refs;
	struct loonggpu_vm *vm;
#ifdef __KERNEL__
	struct drm_gpuvm *gpuvm_ref;
#endif
	u64 op_id;
	u64 predecessor_seq;
	u64 owner_epoch;
	u32 hardware_epoch;
	u32 vmid;
	u64 pd_addr;
	u64 target_gen;
	u64 covered_gen;
	/* Admission boundary of the logical bind publication. Zero means that
	 * synchronous callers may snapshot the current ledger at step time. */
	u64 ticket_limit;
	u32 retry_count;
	u64 command_duration_ns;
	/* Bring-up-only timestamps.  They are diagnostic observations and do not
	 * participate in completion, cancellation, or lock ordering. */
	u64 pte_signal_ns;
	u64 worker_start_ns;
	u64 dependency_wait_start_ns;
	u64 dependency_wait_end_ns;
	u64 canonical_signal_ns;
	enum loonggpu_cmd_timeout_phase timeout_phase;
	enum loonggpu_cmd_health_result health_result;
#ifdef __KERNEL__
	enum loonggpu_vm_update_error_source error_source;
#endif
	struct dma_fence *last_use[LOONGGPU_RING_COUNT];
	struct list_head ticket_waits;
	struct dma_fence *predecessor;
	struct work_struct work;
#ifdef __KERNEL__
	/* Final release may run in a fence callback (IRQ/atomic context) where
	 * drm_gpuvm_put() is not allowed to sleep. */
	struct work_struct release_work;
#endif
	bool published;
	bool pending_completion;
	struct dma_fence *pte_write_completion;
	struct dma_fence *completion;
	struct dma_fence *update_fence;
	struct dma_fence_cb update_cb;
};

static atomic64_t loonggpu_vm_op_ids = ATOMIC64_INIT(0);

u64 loonggpu_vm_op_alloc_id(void)
{
	return atomic64_inc_return(&loonggpu_vm_op_ids);
}

static void loonggpu_vm_cmdport_work(struct work_struct *work);

static const char *loonggpu_vm_op_fence_driver(struct dma_fence *fence)
{
	return "loonggpu";
}

static const char *loonggpu_vm_op_fence_timeline(struct dma_fence *fence)
{
	return "vm-update";
}

static const struct dma_fence_ops loonggpu_vm_op_fence_ops = {
	.get_driver_name = loonggpu_vm_op_fence_driver,
	.get_timeline_name = loonggpu_vm_op_fence_timeline,
};

#ifdef __KERNEL__
static void loonggpu_vm_op_set_error_source(struct dma_fence *fence,
					 enum loonggpu_vm_update_error_source source)
{
	struct loonggpu_vm_op_fence *op_fence;

	if (!fence || fence->ops != &loonggpu_vm_op_fence_ops)
		return;
	op_fence = container_of(fence, struct loonggpu_vm_op_fence, base);
	WRITE_ONCE(op_fence->error_source, source);
}

static enum loonggpu_vm_update_error_source
loonggpu_vm_op_error_source(const struct loonggpu_vm *vm, struct dma_fence *fence)
{
	const struct dma_fence_ops *ops;
	struct loonggpu_vm_op_fence *op_fence;

	if (!fence)
		return LOONGGPU_VM_UPDATE_ERROR_NONE;
	ops = rcu_access_pointer(fence->ops);
	if (ops != &loonggpu_vm_op_fence_ops &&
	    (ops || !loonggpu_vm_update_is_cmdport(vm, fence)))
		return LOONGGPU_VM_UPDATE_ERROR_NONE;
	op_fence = container_of(fence, struct loonggpu_vm_op_fence, base);
	return READ_ONCE(op_fence->error_source);
}

bool loonggpu_vm_update_is_cmdport(const struct loonggpu_vm *vm,
				  const struct dma_fence *fence)
{
	/* The fence core can detach ops at signal. This context belongs only
	 * to published command-port completions for this VM. */
	return fence && vm->update_context && fence->context == vm->update_context;
}

bool loonggpu_vm_update_error_is_classified(struct loonggpu_vm *vm,
					    struct dma_fence *fence)
{
	enum loonggpu_vm_update_error_source source = LOONGGPU_VM_UPDATE_ERROR_NONE;

	if (!fence || dma_fence_get_status(fence) >= 0)
		return false;
	if (loonggpu_vm_update_is_cmdport(vm, fence))
		source = loonggpu_vm_op_error_source(vm, fence);
	switch (source) {
	case LOONGGPU_VM_UPDATE_ERROR_COMMAND_TIMEOUT:
	case LOONGGPU_VM_UPDATE_ERROR_DEPENDENCY_TIMEOUT:
	case LOONGGPU_VM_UPDATE_ERROR_DEPENDENCY_FAILED:
	case LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET:
	case LOONGGPU_VM_UPDATE_ERROR_STALE_OWNER:
	case LOONGGPU_VM_UPDATE_ERROR_RETRY:
		return true;
	default:
		return loonggpu_fence_error_source(vm->adev, fence) ==
			LOONGGPU_FENCE_ERROR_DEVICE_RESET;
	}
}
#endif

static struct dma_fence *loonggpu_vm_op_fence_create(gfp_t gfp)
{
	struct loonggpu_vm_op_fence *op_fence;

	op_fence = kzalloc(sizeof(*op_fence), gfp);
	if (!op_fence)
		return NULL;
	spin_lock_init(&op_fence->lock);
	dma_fence_init(&op_fence->base, &loonggpu_vm_op_fence_ops,
		       &op_fence->lock, dma_fence_context_alloc(1), 0);
	set_bit(DMA_FENCE_FLAG_SEQNO64_BIT, &op_fence->base.flags);
	return &op_fence->base;
}

static void loonggpu_vm_op_signal(struct dma_fence *fence, int error,
				 enum loonggpu_vm_update_error_source source)
{
	unsigned long flags;

	dma_fence_lock_irqsave(fence, flags);
	if (!dma_fence_is_signaled_locked(fence)) {
		if (error) {
			loonggpu_vm_op_set_error_source(fence, source);
			dma_fence_set_error(fence, error);
		}
		dma_fence_signal_locked(fence);
	}
	dma_fence_unlock_irqrestore(fence, flags);
}

static void loonggpu_vm_op_update_cb(struct dma_fence *fence,
					struct dma_fence_cb *cb)
{
	struct loonggpu_vm_op *op =
		container_of(cb, struct loonggpu_vm_op, update_cb);
	/* The signalling core holds the parent fence lock here. */

	loonggpu_vm_op_complete(op, READ_ONCE(fence->error));
	dma_fence_put(op->update_fence);
	op->update_fence = NULL;
	loonggpu_vm_op_put(op);
}

static struct loonggpu_vm_op *loonggpu_vm_op_alloc(struct loonggpu_vm *vm,
						 bool pending, gfp_t gfp)
{
	struct loonggpu_vm_op *op;

	op = kzalloc(sizeof(*op), gfp);
	if (!op)
		return NULL;
	refcount_set(&op->refs, 1);
	op->op_id = loonggpu_vm_op_alloc_id();
	op->vm = vm;
#ifdef __KERNEL__
	op->gpuvm_ref = vm ? drm_gpuvm_get(&vm->gpuvm) : NULL;
#endif
	op->owner_epoch = vm ? vm->owner_epoch : 0;
	op->hardware_epoch = vm ? atomic_read(&vm->adev->vmid_gen) : 0;
	op->pending_completion = pending;
	INIT_WORK(&op->work, loonggpu_vm_cmdport_work);
	INIT_LIST_HEAD(&op->ticket_waits);
	op->pte_write_completion = loonggpu_vm_op_fence_create(gfp);
	op->completion = loonggpu_vm_op_fence_create(gfp);
	if (!op->pte_write_completion || !op->completion) {
		dma_fence_put(op->pte_write_completion);
		dma_fence_put(op->completion);
#ifdef __KERNEL__
		if (op->gpuvm_ref)
			drm_gpuvm_put(op->gpuvm_ref);
#endif
		kfree(op);
		return NULL;
	}

	/* A pending bind operation signals PTE visibility at its install boundary.
	 * Command-port operations call the same helper after their caller has
	 * completed the CPU PTE edits.  Only a no-op is already visible here. */
	if (!pending) {
		loonggpu_vm_op_signal_pte_write(op, 0);
		loonggpu_vm_op_signal(op->completion, 0, LOONGGPU_VM_UPDATE_ERROR_NONE);
	}
	return op;
}

struct loonggpu_vm_op *loonggpu_vm_op_create_noop(struct loonggpu_vm *vm)
{
	return loonggpu_vm_op_alloc(vm, false, GFP_KERNEL);
}

struct loonggpu_vm_op *loonggpu_vm_op_create_pending(struct loonggpu_vm *vm)
{
	return loonggpu_vm_op_alloc(vm, true, GFP_KERNEL);
}

void loonggpu_vm_op_set_id(struct loonggpu_vm_op *op, u64 op_id)
{
	if (op && op_id)
		op->op_id = op_id;
}

void loonggpu_vm_op_get(struct loonggpu_vm_op *op)
{
	if (op)
		refcount_inc(&op->refs);
}

static void loonggpu_vm_op_release(struct loonggpu_vm_op *op)
{
	struct loonggpu_vm_op_ticket_wait *wait, *next;
#ifdef __KERNEL__
	struct drm_gpuvm *gpuvm_ref = op->gpuvm_ref;
#endif

	for (unsigned int i = 0; i < LOONGGPU_RING_COUNT; i++)
		dma_fence_put(op->last_use[i]);
	dma_fence_put(op->predecessor);
	dma_fence_put(op->pte_write_completion);
	dma_fence_put(op->completion);
	list_for_each_entry_safe(wait, next, &op->ticket_waits, node) {
		list_del(&wait->node);
		dma_fence_put(wait->fence);
		kfree(wait);
	}
	/* An attached update fence is normally released by update_cb.  The
	 * operation reference held for that callback prevents this destructor from
	 * running first. */
	dma_fence_put(op->update_fence);
	kfree(op);
#ifdef __KERNEL__
	if (gpuvm_ref)
		drm_gpuvm_put(gpuvm_ref);
#endif
}

#ifdef __KERNEL__
static void loonggpu_vm_op_release_work(struct work_struct *work)
{
	loonggpu_vm_op_release(container_of(work, struct loonggpu_vm_op,
					    release_work));
}
#endif

void loonggpu_vm_op_put(struct loonggpu_vm_op *op)
{
	if (!op || !refcount_dec_and_test(&op->refs))
		return;
#ifdef __KERNEL__
	/*
	 * The last owner is often a fence callback: the ring fence that retired
	 * the maintenance frame signals from the interrupt handler, and
	 * loonggpu_vm_op_update_cb() drops its reference there.  drm_gpuvm_put()
	 * can sleep (gem object release, TTM), so hand the teardown to a
	 * workqueue instead of freeing in atomic context.
	 */
	/* The VM destructor also destroys the queue that runs op->work.  Do not
	 * use cpu_sync_wq here: reset recovery flushes that queue while holding
	 * the reset writer, and vm_free() may synchronously destroy update_wq.
	 * Running this release on cpu_sync_wq would therefore create
	 * cpu-sync -> update-wq -> reset access -> cpu-sync.  The bind release
	 * queue is drained after VM tickets and before device teardown, and is
	 * deliberately independent from reset's completion queue. */
	if (in_atomic() || irqs_disabled() || current_work() == &op->work) {
		INIT_WORK(&op->release_work, loonggpu_vm_op_release_work);
		queue_work(op->vm->adev->vm_bind_release_wq, &op->release_work);
		return;
	}
#endif
	loonggpu_vm_op_release(op);
}

void loonggpu_vm_op_complete(struct loonggpu_vm_op *op, int error)
{
	if (op) {
#ifdef __KERNEL__
		/* Preserve reset provenance from the dependency that made the
		 * operation fail.  A command timeout is kept VM-local and must not
		 * enter the rollback/ban path merely because it carries -ETIMEDOUT. */
		enum loonggpu_vm_update_error_source source = op->error_source;
		unsigned int i;

		if (!source && error == -ETIMEDOUT &&
		    op->timeout_phase != LOONGGPU_CMD_TIMEOUT_NONE)
			source = LOONGGPU_VM_UPDATE_ERROR_COMMAND_TIMEOUT;
		else if (!source && op->predecessor) {
			enum loonggpu_vm_update_error_source predecessor_source;

			predecessor_source = loonggpu_vm_op_error_source(op->vm,
								      op->predecessor);
			if (predecessor_source != LOONGGPU_VM_UPDATE_ERROR_NONE)
				source = predecessor_source;
		}
		if (!source && error && op->vm->owner_epoch != op->owner_epoch)
			source = LOONGGPU_VM_UPDATE_ERROR_STALE_OWNER;
		else if (!source && error &&
			 atomic_read(&op->vm->adev->vmid_gen) != op->hardware_epoch)
			source = LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET;
		else if (!source && op->update_fence &&
			 loonggpu_fence_error_source(op->vm->adev, op->update_fence) ==
			 LOONGGPU_FENCE_ERROR_DEVICE_RESET)
			source = LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET;
		else if (!source)
			for (i = 0; i < LOONGGPU_RING_COUNT; i++)
				if (op->last_use[i] &&
				    loonggpu_fence_error_source(op->vm->adev, op->last_use[i]) ==
				    LOONGGPU_FENCE_ERROR_DEVICE_RESET) {
					source = LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET;
					break;
				}
		/*
		 * -EAGAIN and -ESTALE are internal retry signals.  A published
		 * operation must never expose them on its completion fence: record
		 * why it failed and report one stable terminal status instead, so a
		 * caller cannot re-apply an operation that already published PTEs.
		 */
		if (error == -EAGAIN || error == -ESTALE) {
			if (!source)
				source = error == -ESTALE ?
					LOONGGPU_VM_UPDATE_ERROR_STALE_OWNER :
					LOONGGPU_VM_UPDATE_ERROR_RETRY;
			error = -ECANCELED;
		}
		/* One-way door: nothing below may reintroduce an internal retry
		 * code on a published completeness object. */
		WARN_ON_ONCE(error == -EAGAIN || error == -ESTALE);
		/* The terminal failure identity is what DRM_LOONGGPU_VM_QUERY
		 * reports back as last_op_id, so it is recorded here, at the one
		 * place every published operation becomes terminal.  A later
		 * successful operation must not erase it, and an unclassified
		 * failure records it before any ban path can retire the VM. */
		if (error && op->vm)
			WRITE_ONCE(op->vm->last_error_op, op->op_id);
		/* A failure before the install boundary must not leave the range
		 * reservation waiting on an operation that can never publish PTEs.
		 * Once the install fence has signalled this is a no-op, preserving the
		 * one-way cancellation boundary. */
		if (error)
			loonggpu_vm_op_signal(op->pte_write_completion, error, source);
		loonggpu_vm_op_signal(op->completion, error, source);
		if (loonggpu_bringup_debug)
			WRITE_ONCE(op->canonical_signal_ns, ktime_get_ns());
#endif
	}
}

/* The same errno can come from our wait budget or from a producer that
 * already completed. Attribute a timeout to the fence we actually waited on. */
static int loonggpu_vm_wait_dependency(struct loonggpu_vm_op *op,
				      struct dma_fence *fence,
				      unsigned long deadline)
{
	unsigned long now;
	long waited;
	int status;

	if (!fence)
		return 0;
	status = dma_fence_get_status(fence);
	if (!status) {
		now = jiffies;
		waited = time_before(now, deadline) ?
			dma_fence_wait_timeout(fence, false, deadline - now) : 0;
		if (waited < 0)
			return waited;
		status = dma_fence_get_status(fence);
		if (!status && !waited) {
			op->error_source = LOONGGPU_VM_UPDATE_ERROR_DEPENDENCY_TIMEOUT;
			return -ETIMEDOUT;
		}
	}
	if (status == -ETIMEDOUT) {
		op->error_source = loonggpu_vm_op_error_source(op->vm, fence);
		if (!op->error_source) {
			if (loonggpu_fence_error_source(op->vm->adev, fence) ==
			    LOONGGPU_FENCE_ERROR_DEVICE_RESET)
				op->error_source = LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET;
			else
				op->error_source = LOONGGPU_VM_UPDATE_ERROR_DEPENDENCY_FAILED;
		}
	}
	return status < 0 ? status : 0;
}

static int loonggpu_vm_op_capture_ticket_waits(struct loonggpu_vm *vm,
						struct loonggpu_vm_op *op,
						u64 ticket_limit)
{
	struct loonggpu_vm_ticket *ticket;
	unsigned long flags;

	if (ticket_limit == LOONGGPU_VM_TICKET_LIMIT_SKIP)
		return 0;
	if (ticket_limit == LOONGGPU_VM_TICKET_LIMIT_CURRENT)
		ticket_limit = atomic64_read(&vm->ticket_seq);

	/* The caller holds pt_lock.  Ticket callbacks only take tickets_lock,
	 * so taking this lock here cannot invert the callback path. */
	spin_lock_irqsave(&vm->tickets_lock, flags);
	list_for_each_entry(ticket, &vm->tickets, node) {
		struct loonggpu_vm_op_ticket_wait *wait;

		if (ticket->seq > ticket_limit)
			continue;

		wait = kzalloc(sizeof(*wait), GFP_ATOMIC);
		if (!wait) {
			spin_unlock_irqrestore(&vm->tickets_lock, flags);
			return -ENOMEM;
		}
		wait->fence = dma_fence_get(ticket->fence);
		list_add_tail(&wait->node, &op->ticket_waits);
	}
	spin_unlock_irqrestore(&vm->tickets_lock, flags);
	return 0;
}

static int loonggpu_vm_cmdport_program(struct loonggpu_vm_op *op)
{
	struct loonggpu_vm *vm = op->vm;
	unsigned int attempt;
	int ret = 0;

	for (attempt = 0; attempt <= LOONGGPU_VM_CMDPORT_RETRIES; attempt++) {
		u64 command_gen;
		u64 observed_gen;
		u64 command_start_ns;
		enum loonggpu_cmd_timeout_phase attempt_phase;

		op->retry_count = attempt;

		/* Capture the generation that this command can cover without holding
		 * pt_lock across the command port. PTE writers can proceed while the
		 * device executes UDIR/FTLB, so settle must validate afterwards. */
		mutex_lock(&vm->pt_lock);
		if (vm->owner_epoch != op->owner_epoch ||
		    atomic_read(&vm->adev->vmid_gen) != op->hardware_epoch) {
			mutex_unlock(&vm->pt_lock);
			return -ESTALE;
		}
		command_gen = vm->pt_gen;
		mutex_unlock(&vm->pt_lock);

		attempt_phase = LOONGGPU_CMD_TIMEOUT_NONE;
		command_start_ns = ktime_get_ns();
		ret = loonggpu_mmu_program_vmid_ex(vm->adev, op->vmid, op->pd_addr,
						   &attempt_phase);
		op->command_duration_ns += ktime_get_ns() - command_start_ns;
		if (attempt_phase != LOONGGPU_CMD_TIMEOUT_NONE)
			op->timeout_phase = attempt_phase;
		if (ret) {
			if (ret == -ETIMEDOUT) {
				op->health_result = loonggpu_cmd_probe_health(vm->adev,
								LOONGGPU_VM_CMDPORT_HEALTH_PROBE_MS);
				/* A timeout does not by itself prove that the device is
				 * wedged.  The command-port operation is idempotent, so a
				 * probe which observes the port idle gives us a bounded
				 * retry point for both the idle and ACK phases.  This is
				 * deliberately outside the command-port wait itself.  It
				 * avoids turning a transient fault-path owner or a lost ACK
				 * into a VM error while keeping the total owner budget
				 * finite.
				 *
				 * An ACK timeout followed by an unresponsive probe is a
				 * device-level recovery event.  An idle timeout with an
				 * unresponsive probe remains an operation error because the
				 * idle phase does not establish that a command was accepted.
				 * Neither case bans the VM. */
				if (attempt_phase == LOONGGPU_CMD_TIMEOUT_ACK &&
				    op->health_result == LOONGGPU_CMD_HEALTH_UNRESPONSIVE) {
					op->error_source =
						LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET;
					loonggpu_reset_schedule(vm->adev);
					return ret;
				}
				if (op->health_result == LOONGGPU_CMD_HEALTH_RESPONSIVE &&
				    attempt < LOONGGPU_VM_CMDPORT_RETRIES)
					continue;
			}
			return ret;
		}

		mutex_lock(&vm->pt_lock);
		if (vm->owner_epoch != op->owner_epoch ||
		    atomic_read(&vm->adev->vmid_gen) != op->hardware_epoch) {
			mutex_unlock(&vm->pt_lock);
			return -ESTALE;
		}
		observed_gen = vm->pt_gen;
		op->covered_gen = command_gen;
		if (command_gen >= op->target_gen) {
			if (vm->invalidated_gen < command_gen)
				vm->invalidated_gen = command_gen;
			if (observed_gen <= command_gen ||
			    attempt == LOONGGPU_VM_CMDPORT_RETRIES) {
				mutex_unlock(&vm->pt_lock);
				return 0;
			}
		}
		mutex_unlock(&vm->pt_lock);
	}

	return -EAGAIN;
}

static void loonggpu_vm_cmdport_work(struct work_struct *work)
{
	struct loonggpu_vm_op *op = container_of(work, struct loonggpu_vm_op, work);
	struct loonggpu_vm *vm = op->vm;
	struct loonggpu_device *adev = vm->adev;
	unsigned long deadline = jiffies +
		msecs_to_jiffies(LOONGGPU_VM_CMDPORT_DEP_WAIT_MS);
	int ret = 0;
	unsigned int i;
	u64 invalidated_gen = 0;

	if (loonggpu_bringup_debug)
		WRITE_ONCE(op->worker_start_ns, ktime_get_ns());
	if (loonggpu_bringup_debug)
		WRITE_ONCE(op->dependency_wait_start_ns, ktime_get_ns());

	/* Dependency waits happen before the per-VM execute/settle mutex.  This
	 * keeps a blocked operation from holding the serialization primitive while
	 * an earlier operation is still retiring. */
	ret = loonggpu_vm_wait_dependency(op, op->predecessor, deadline);
	if (!ret) {
		struct loonggpu_vm_op_ticket_wait *wait;

		list_for_each_entry(wait, &op->ticket_waits, node) {
			ret = loonggpu_vm_wait_dependency(op, wait->fence, deadline);
			if (ret)
				break;
		}
	}
	for (i = 0; i < LOONGGPU_RING_COUNT; i++) {
		if (ret)
			break;
		ret = loonggpu_vm_wait_dependency(op, op->last_use[i], deadline);
	}
	if (loonggpu_bringup_debug)
		WRITE_ONCE(op->dependency_wait_end_ns, ktime_get_ns());
	if (ret)
		goto complete;
	ret = loonggpu_reset_read_lock(adev);
	if (ret) {
#ifdef __KERNEL__
		/* Reset/PM refusal is a device-access failure.  It is reported on
		 * this operation and retried by the caller, never converted to DEAD. */
		op->error_source = LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET;
#endif
		goto complete;
	}
	mutex_lock(&vm->update_mutex);
	if (vm->owner_epoch != op->owner_epoch ||
	    atomic_read(&vm->adev->vmid_gen) != op->hardware_epoch)
		ret = -ESTALE;
#ifdef __KERNEL__
	if (ret == -ESTALE)
		op->error_source = vm->owner_epoch != op->owner_epoch ?
			LOONGGPU_VM_UPDATE_ERROR_STALE_OWNER :
			LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET;
#endif
	if (!ret) {
		ret = loonggpu_vm_cmdport_program(op);
		/* Resend budget exhausted by concurrent PTE writes: this is an
		 * operation error, not a rollback failure and not a dead device. */
		if (ret == -EAGAIN)
			op->error_source = LOONGGPU_VM_UPDATE_ERROR_RETRY;
	}
	if (!ret) {
		mutex_lock(&vm->pt_lock);
		if (vm->owner_epoch != op->owner_epoch ||
		    atomic_read(&vm->adev->vmid_gen) != op->hardware_epoch) {
			ret = -ESTALE;
#ifdef __KERNEL__
			op->error_source = vm->owner_epoch != op->owner_epoch ?
				LOONGGPU_VM_UPDATE_ERROR_STALE_OWNER :
				LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET;
#endif
		} else {
			vm->vmid_programmed = op->vmid;
			WRITE_ONCE(vm->pgd_ready, true);
			vm->programmed_gen = op->hardware_epoch;
			vm->update_pt_gen = op->covered_gen;
			if (vm->pt_gen <= op->covered_gen)
				vm->needs_flush = false;
		}
		mutex_unlock(&vm->pt_lock);
	}
	mutex_unlock(&vm->update_mutex);
	loonggpu_reset_read_unlock(adev);

complete:
	loonggpu_vm_op_complete(op, ret);
	if (loonggpu_bringup_debug) {
		mutex_lock(&vm->pt_lock);
		invalidated_gen = vm->invalidated_gen;
		mutex_unlock(&vm->pt_lock);
		dev_info(adev->drm.dev,
			 "vm update op %llu vmid %u ticket %llu predecessor %llu ret %d "
			 "target_gen %llu covered_gen %llu invalidated_gen %llu "
			 "retries %u duration_ns %llu timeout_phase %u health %u "
			 "pte_signal_ns %llu worker_start_ns %llu wait_start_ns %llu "
			 "wait_end_ns %llu canonical_signal_ns %llu error_source %u\n",
			 (unsigned long long)op->op_id, op->vmid,
			 (unsigned long long)op->ticket.seq,
			 (unsigned long long)op->predecessor_seq,
			 ret,
			 (unsigned long long)op->target_gen,
			 (unsigned long long)op->covered_gen,
			 (unsigned long long)invalidated_gen,
			op->retry_count,
			(unsigned long long)op->command_duration_ns,
			op->timeout_phase, op->health_result,
			(unsigned long long)READ_ONCE(op->pte_signal_ns),
			(unsigned long long)READ_ONCE(op->worker_start_ns),
			(unsigned long long)READ_ONCE(op->dependency_wait_start_ns),
			(unsigned long long)READ_ONCE(op->dependency_wait_end_ns),
			(unsigned long long)READ_ONCE(op->canonical_signal_ns),
			loonggpu_vm_op_error_source(vm, op->completion));
	}
	loonggpu_vm_op_put(op);
}

int loonggpu_vm_cmdport_step(struct loonggpu_vm *vm,
			     struct loonggpu_vm_op **spare,
			     struct dma_fence *dependency,
			     struct dma_fence **out_fence,
				     bool retirement,
				     u64 ticket_limit)
{
	struct loonggpu_vm_op *op;
	struct dma_fence *fence;
	u32 reset_gen;
	int status, ret;
	unsigned int i;

	if (!vm || vm->gart_identity)
		return -EINVAL;
	if (READ_ONCE(vm->banned) && !retirement)
		return -ENOENT;
	if (out_fence)
		*out_fence = NULL;
	if (dependency) {
		status = dma_fence_get_status(dependency);
		if (status <= 0) {
			if (out_fence)
				*out_fence = dma_fence_get(dependency);
			return status ?: LOONGGPU_VM_UPDATE_WAIT;
		}
		if (status < 0)
			return status;
	}

	mutex_lock(&vm->pt_lock);
	if (vm->update_pending) {
		status = dma_fence_get_status(vm->update_fence);
		if (status == 0) {
			fence = dma_fence_get(vm->update_fence);
			mutex_unlock(&vm->pt_lock);
			if (out_fence)
				*out_fence = fence;
			else
				dma_fence_put(fence);
			return LOONGGPU_VM_UPDATE_WAIT;
		}
		vm->update_pending = false;
		if (status < 0) {
			vm->update_program = false;
			vm->needs_flush = true;
#ifdef __KERNEL__
			/* A waiter on the failed operation checks its own fence
			 * above. A new caller can publish maintenance for dirty PTEs. */
			if (!loonggpu_vm_update_error_is_classified(vm, vm->update_fence))
#endif
			{
				fence = dma_fence_get(vm->update_fence);
				mutex_unlock(&vm->pt_lock);
				if (out_fence)
					*out_fence = fence;
				else
					dma_fence_put(fence);
				return status;
			}
		} else if (vm->update_reset_gen == atomic_read(&vm->adev->vmid_gen) &&
			   vm->pt_gen == vm->update_pt_gen) {
			vm->needs_flush = false;
		}
	}

	if (!vm->needs_flush && vm->pgd_ready) {
		/* The caller still owns the VM writer. This invalidate covers
		 * every detached leaf currently on the retirement list. */
		loonggpu_vm_pt_free_pending_locked(vm);
		if (out_fence)
			*out_fence = dma_fence_get(vm->update_fence);
		mutex_unlock(&vm->pt_lock);
		return 0;
	}
	reset_gen = atomic_read(&vm->adev->vmid_gen);
	/* A reset or concurrent fault may require a later issue after the
	 * prepaid operation was consumed. Never enter reclaim from here. */
	op = spare && *spare ? *spare : loonggpu_vm_op_alloc(vm, true, GFP_NOWAIT);
	if (!op) {
		mutex_unlock(&vm->pt_lock);
		return LOONGGPU_VM_UPDATE_NO_CMD_STORAGE;
	}
	if (spare)
		*spare = NULL;
	op->vmid = vm->vmid;
	op->pd_addr = vm->pd_addr;
	op->target_gen = vm->pt_gen;
	op->ticket_limit = ticket_limit;
	for (i = 0; i < LOONGGPU_RING_COUNT; i++)
		op->last_use[i] = dma_fence_get(vm->last_use[i]);
	ret = loonggpu_vm_op_capture_ticket_waits(vm, op, ticket_limit);
	if (ret) {
		mutex_unlock(&vm->pt_lock);
		loonggpu_vm_op_put(op);
		return ret;
	}
	op->hardware_epoch = reset_gen;
	/* The command-port operation is created after the caller has already
	 * installed the CPU PTE edits.  Mark that boundary before publication. */
	loonggpu_vm_op_signal_pte_write(op, 0);
	ret = loonggpu_vm_op_publish(vm, op);
	if (ret) {
		mutex_unlock(&vm->pt_lock);
		loonggpu_vm_op_put(op);
		return ret;
	}
	dma_fence_put(vm->update_fence);
	vm->update_fence = loonggpu_vm_op_completion(op);
	vm->update_pt_gen = vm->pt_gen;
	vm->update_reset_gen = reset_gen;
	vm->update_program = true;
	vm->update_pending = true;
	loonggpu_vm_op_get(op);
#ifdef __KERNEL__
	queue_work(vm->update_wq, &op->work);
#else
	queue_work(vm->adev->vm_bind_wq, &op->work);
#endif
	fence = dma_fence_get(vm->update_fence);
	mutex_unlock(&vm->pt_lock);
	loonggpu_vm_op_put(op);
	if (out_fence)
		*out_fence = fence;
	else
		dma_fence_put(fence);
	return LOONGGPU_VM_UPDATE_WAIT;
}

struct dma_fence *loonggpu_vm_op_pte_write(struct loonggpu_vm_op *op)
{
	return op ? dma_fence_get(op->pte_write_completion) : NULL;
}

struct dma_fence *loonggpu_vm_op_completion(struct loonggpu_vm_op *op)
{
	return op ? dma_fence_get(op->completion) : NULL;
}

void loonggpu_vm_op_signal_pte_write(struct loonggpu_vm_op *op, int error)
{
	if (op) {
		if (loonggpu_bringup_debug)
			WRITE_ONCE(op->pte_signal_ns, ktime_get_ns());
		loonggpu_vm_op_signal(op->pte_write_completion, error,
				      LOONGGPU_VM_UPDATE_ERROR_NONE);
	}
}

bool loonggpu_vm_op_pte_write_published(struct loonggpu_vm_op *op)
{
	return op && dma_fence_get_status(op->pte_write_completion) > 0;
}

void loonggpu_vm_op_set_target(struct loonggpu_vm_op *op,
			       struct loonggpu_vm *vm)
{
	if (!op || !vm)
		return;
	op->vmid = vm->vmid;
	op->pd_addr = vm->pd_addr;
	op->target_gen = vm->pt_gen;
	op->owner_epoch = vm->owner_epoch;
	op->hardware_epoch = atomic_read(&vm->adev->vmid_gen);
}

int loonggpu_vm_op_attach_update(struct loonggpu_vm_op *op,
				 struct dma_fence *update_fence)
{
	int ret;

	if (!op || !update_fence || update_fence == op->completion ||
	    update_fence == op->pte_write_completion)
		return -EINVAL;
	if (op->update_fence)
		return 0;

	op->update_fence = dma_fence_get(update_fence);
	loonggpu_vm_op_get(op);
	ret = dma_fence_add_callback(update_fence, &op->update_cb,
				     loonggpu_vm_op_update_cb);
	if (ret) {
		/* -ENOENT means the update completed before the callback was armed.
		 * Treat every other return as a programming error and complete the
		 * operation with the observed fence status. */
		int status = dma_fence_get_status(update_fence);

		loonggpu_vm_op_complete(op, status < 0 ? status : 0);
		dma_fence_put(op->update_fence);
		op->update_fence = NULL;
		loonggpu_vm_op_put(op);
		return ret == -ENOENT ? 0 : ret;
	}
	return 0;
}

static void loonggpu_vm_update_ticket_cb(struct dma_fence *fence,
					 struct dma_fence_cb *cb)
{
	struct loonggpu_vm_update_ticket *ticket =
		container_of(cb, struct loonggpu_vm_update_ticket, cb);
	struct loonggpu_vm_op *op = container_of(ticket, struct loonggpu_vm_op, ticket);
	struct loonggpu_vm *vm = op->vm;
	unsigned long flags;

	spin_lock_irqsave(&vm->update_tickets_lock, flags);
	list_del(&ticket->node);
	atomic_dec(&vm->update_ticket_count);
	spin_unlock_irqrestore(&vm->update_tickets_lock, flags);
	wake_up_all(&vm->update_tickets_wait);
	loonggpu_vm_op_put(op);
}

int loonggpu_vm_op_publish(struct loonggpu_vm *vm,
			   struct loonggpu_vm_op *op)
{
	struct loonggpu_vm_update_ticket *ticket;
	unsigned long flags;
	int ret;

	if (!vm || !op || op->published)
		return -EINVAL;
	/* The callback owns the operation, its completion and the VM until
	 * removal from the ledger. Publication itself needs no allocation. */
	loonggpu_vm_op_get(op);
	ticket = &op->ticket;
	spin_lock_irqsave(&vm->update_tickets_lock, flags);
	ticket->seq = atomic64_inc_return(&vm->update_ticket_seq);
#ifdef __KERNEL__
	/* No consumer holds the completion until the slot is published. */
	op->completion->context = vm->update_context;
	op->completion->seqno = ticket->seq;
#endif
	if (!list_empty(&vm->update_tickets)) {
		struct loonggpu_vm_op *previous;

		previous = list_last_entry(&vm->update_tickets,
					   struct loonggpu_vm_op, ticket.node);
		op->predecessor_seq = previous->ticket.seq;
		op->predecessor = dma_fence_get(previous->completion);
	}
	list_add_tail(&ticket->node, &vm->update_tickets);
	atomic_inc(&vm->update_ticket_count);
	op->published = true;
	spin_unlock_irqrestore(&vm->update_tickets_lock, flags);

	if (loonggpu_bringup_debug)
		dev_info(vm->adev->drm.dev,
			 "vm update publish op %llu vmid %u ticket %llu predecessor %llu\n",
			 (unsigned long long)op->op_id, op->vmid,
			 (unsigned long long)op->ticket.seq,
			 (unsigned long long)op->predecessor_seq);
	ret = dma_fence_add_callback(op->completion, &ticket->cb,
					loonggpu_vm_update_ticket_cb);
	if (ret)
		loonggpu_vm_update_ticket_cb(op->completion, &ticket->cb);
	return 0;
}

int loonggpu_vm_update_ticket_count(struct loonggpu_vm *vm)
{
	return vm ? atomic_read(&vm->update_ticket_count) : 0;
}

#ifdef __KERNEL__
/*
 * Admission-order snapshot for the drain diagnostics.
 *
 * A drain timeout is reported as "N tickets outstanding", which says nothing
 * about which admission the VM is stuck behind.  The ledger is the only place
 * that knows the admission order, so name the oldest outstanding ticket and the
 * highest seq ever assigned: the head is the admission that never retired, and
 * head-versus-tail shows how much later work piled up behind it.
 *
 * The ticket keeps only its own seq.  Publication assigns it under
 * update_tickets_lock, so the ledger tail at admission is exactly seq - 1 and a
 * separately stored "predecessor seq" would be a derived duplicate of the same
 * number; the admission-order snapshot the design asks for is the predecessor
 * fence chain, which is what the worker actually waits on.
 */
static void loonggpu_vm_update_ticket_oldest(struct loonggpu_vm *vm,
					     u64 *seq, u64 *tail_seq)
{
	struct loonggpu_vm_update_ticket *ticket;
	unsigned long flags;

	*seq = 0;
	*tail_seq = 0;
	spin_lock_irqsave(&vm->update_tickets_lock, flags);
	if (!list_empty(&vm->update_tickets)) {
		ticket = list_first_entry(&vm->update_tickets,
					  struct loonggpu_vm_update_ticket,
					  node);
		*seq = ticket->seq;
		*tail_seq = atomic64_read(&vm->update_ticket_seq);
	}
	spin_unlock_irqrestore(&vm->update_tickets_lock, flags);
}
#endif

int loonggpu_vm_update_wait_tickets(struct loonggpu_vm *vm,
				    unsigned long timeout)
{
	if (!vm)
		return 0;
	if (!wait_event_timeout(vm->update_tickets_wait,
				atomic_read(&vm->update_ticket_count) == 0,
				timeout)) {
#ifdef __KERNEL__
		u64 seq, tail_seq;

		loonggpu_vm_update_ticket_oldest(vm, &seq, &tail_seq);
		drm_dbg(&vm->adev->drm,
			"update ticket drain timeout: %d outstanding, oldest seq %llu ledger tail %llu\n",
			atomic_read(&vm->update_ticket_count),
			(unsigned long long)seq,
			(unsigned long long)tail_seq);
#endif
		return atomic_read(&vm->update_ticket_count);
	}
	return 0;
}
