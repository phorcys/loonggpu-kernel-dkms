/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_VM_UPDATE_H_
#define _LOONGGPU_VM_UPDATE_H_

#include <linux/dma-fence.h>

#include "loonggpu_cmd.h"

struct loonggpu_vm_op;
struct loonggpu_vm;
struct loonggpu_fence;

/*
 * A B' update is two command-port transactions, UDIR followed by FTLB.
 * Each transaction has an idle and an ACK wait.  The worker may resend the
 * pair twice when a newer PTE generation appears while the device is running.
 * The asynchronous bind owner must outlive that worker, otherwise its 200 ms
 * ring-frame deadline can retire the journal while the command-port operation
 * still owns the VMID and completion.
 */
#define LOONGGPU_VM_CMDPORT_COMMANDS	2u
#define LOONGGPU_VM_CMDPORT_RETRIES	2u
#define LOONGGPU_VM_CMDPORT_HEALTH_PROBE_MS	50u
#define LOONGGPU_VM_CMDPORT_SCHED_MARGIN_MS	100u
#define LOONGGPU_VM_CMDPORT_DEP_WAIT_MS	2000u
#define LOONGGPU_VM_CMDPORT_BUDGET_MS \
	(LOONGGPU_VM_CMDPORT_DEP_WAIT_MS + \
	 (LOONGGPU_VM_CMDPORT_RETRIES + 1u) * \
	 LOONGGPU_VM_CMDPORT_COMMANDS * \
	 (2u * LOONGGPU_CMD_PORT_TIMEOUT_MS + \
	  LOONGGPU_VM_CMDPORT_HEALTH_PROBE_MS) + \
	 LOONGGPU_VM_CMDPORT_SCHED_MARGIN_MS)

/* A synchronous caller asks the step to snapshot the current ledger.  Keep
 * this separate from a valid async publication boundary of sequence zero,
 * which must not capture tickets admitted after that publication. */
#define LOONGGPU_VM_TICKET_LIMIT_CURRENT (~0ULL - 1)
/* Retirement has already stopped dispatch and removes unissued tickets from
 * the VM ledger. It must not wait on those canceled admissions. */
#define LOONGGPU_VM_TICKET_LIMIT_SKIP (~0ULL)

#ifdef __KERNEL__
/* errno alone cannot distinguish a command-port timeout from a failed
 * rollback. Only the latter is allowed to ban a VM. */
enum loonggpu_vm_update_error_source {
	LOONGGPU_VM_UPDATE_ERROR_NONE = 0,
	LOONGGPU_VM_UPDATE_ERROR_COMMAND_TIMEOUT,
	/* A predecessor/last-use wait exceeded its bounded safety budget. */
	LOONGGPU_VM_UPDATE_ERROR_DEPENDENCY_TIMEOUT,
	LOONGGPU_VM_UPDATE_ERROR_DEVICE_RESET,
	LOONGGPU_VM_UPDATE_ERROR_STALE_OWNER,
	/* Bounded command-port resend was exhausted by concurrent PTE writes. */
	LOONGGPU_VM_UPDATE_ERROR_RETRY,
	/* The dependency itself signaled a timeout with no finer provenance. */
	LOONGGPU_VM_UPDATE_ERROR_DEPENDENCY_FAILED,
};

#endif

/* A published operation owns exactly one PTE-write fence and one canonical
 * completion.  The two references are independent so range users can start
 * from the PTE visibility boundary while EXEC and userspace observe the
 * later invalidation/completion boundary. */
struct loonggpu_vm_op *loonggpu_vm_op_create_noop(struct loonggpu_vm *vm);
struct loonggpu_vm_op *loonggpu_vm_op_create_pending(struct loonggpu_vm *vm);
u64 loonggpu_vm_op_alloc_id(void);
void loonggpu_vm_op_set_id(struct loonggpu_vm_op *op, u64 op_id);
void loonggpu_vm_op_get(struct loonggpu_vm_op *op);
void loonggpu_vm_op_put(struct loonggpu_vm_op *op);
void loonggpu_vm_op_complete(struct loonggpu_vm_op *op, int error);
struct dma_fence *loonggpu_vm_op_pte_write(struct loonggpu_vm_op *op);
struct dma_fence *loonggpu_vm_op_completion(struct loonggpu_vm_op *op);
void loonggpu_vm_op_signal_pte_write(struct loonggpu_vm_op *op, int error);
bool loonggpu_vm_op_pte_write_published(struct loonggpu_vm_op *op);
#ifdef __KERNEL__
/* Classified update failures terminate one operation.  They must not turn a
 * published PTE transaction into a VM ban unless rollback itself fails. */
bool loonggpu_vm_update_error_is_classified(struct loonggpu_vm *vm,
					    struct dma_fence *fence);
bool loonggpu_vm_update_is_cmdport(const struct loonggpu_vm *vm,
				  const struct dma_fence *fence);
#endif
int loonggpu_vm_op_attach_update(struct loonggpu_vm_op *op,
				 struct dma_fence *update_fence);
void loonggpu_vm_op_set_target(struct loonggpu_vm_op *op,
			       struct loonggpu_vm *vm);

/* Publication tickets cover an operation from admission until its canonical
 * completion retires. They are separate from ring submission tickets. */
int loonggpu_vm_op_publish(struct loonggpu_vm *vm,
			   struct loonggpu_vm_op *op);
int loonggpu_vm_update_ticket_count(struct loonggpu_vm *vm);
int loonggpu_vm_update_wait_tickets(struct loonggpu_vm *vm,
				    unsigned long timeout);

/* Feature-gated B' command-port step.  Caller holds VM writer admission but
 * no page-table lock.  The step never waits for hardware and returns WAIT
 * with an owned canonical dependency when it queues work. */
int loonggpu_vm_cmdport_step(struct loonggpu_vm *vm,
			     struct loonggpu_vm_op **spare,
			     struct dma_fence *dependency,
			     struct dma_fence **out_fence,
			     bool retirement,
			     u64 ticket_limit);

#endif /* _LOONGGPU_VM_UPDATE_H */
