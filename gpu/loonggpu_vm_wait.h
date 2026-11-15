/* SPDX-License-Identifier: MIT */
#ifndef LOONGGPU_VM_WAIT_H
#define LOONGGPU_VM_WAIT_H

#include <linux/completion.h>
#include <linux/list.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

/* Completion bookkeeping only: no VM, device, page table or DMA ownership.
 * Allocated once with the VM; accepted completion relays retain it until their
 * final notification. External signaled fences retain no reference to it. */
struct loonggpu_vm_wait_state {
	refcount_t refs;
	spinlock_t lock;
	struct list_head waiters;
	unsigned long active;
};

/* One stack entry per synchronous caller, independent of dependency count. */
struct loonggpu_vm_waiter {
	struct list_head node;
	struct completion wake;
	int error;
};

static inline struct loonggpu_vm_wait_state *loonggpu_vm_wait_alloc(void)
{
	struct loonggpu_vm_wait_state *state = kzalloc(sizeof(*state), GFP_KERNEL);

	if (state) {
		refcount_set(&state->refs, 1);
		spin_lock_init(&state->lock);
		INIT_LIST_HEAD(&state->waiters);
	}
	return state;
}

static inline void loonggpu_vm_wait_put(struct loonggpu_vm_wait_state *state)
{
	if (state && refcount_dec_and_test(&state->refs)) {
		WARN_ON_ONCE(state->active || !list_empty(&state->waiters));
		kfree(state);
	}
}

/* Before publication, with the VM reader and reservation locks still held. */
static inline void loonggpu_vm_wait_source_begin(struct loonggpu_vm_wait_state *state)
{
	unsigned long flags;

	refcount_inc(&state->refs);
	spin_lock_irqsave(&state->lock, flags);
	state->active++;
	spin_unlock_irqrestore(&state->lock, flags);
}

/* After the exact completion fence has signaled. Keep active until this
 * notification: a waiter registering during signaling must also see the error.
 * No fence is signaled or inspected while holding this bookkeeping lock. */
static inline void loonggpu_vm_wait_source_end(struct loonggpu_vm_wait_state *state,
					      int error)
{
	struct loonggpu_vm_waiter *wait;
	unsigned long flags;

	spin_lock_irqsave(&state->lock, flags);
	WARN_ON_ONCE(!state->active);
	state->active--;
	list_for_each_entry(wait, &state->waiters, node) {
		if (error < 0 && !wait->error)
			WRITE_ONCE(wait->error, error);
		complete_all(&wait->wake);
	}
	spin_unlock_irqrestore(&state->lock, flags);
	loonggpu_vm_wait_put(state);
}

static inline void loonggpu_vm_waiter_init(struct loonggpu_vm_waiter *wait)
{
	INIT_LIST_HEAD(&wait->node);
	init_completion(&wait->wake);
	wait->error = 0;
}

/* Register/reset BEFORE inspecting reservations. Existing waiters keep the
 * first observed error even if a new publisher replaces its reservation slot. */
static inline int loonggpu_vm_wait_prepare(struct loonggpu_vm_wait_state *state,
					  struct loonggpu_vm_waiter *wait)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&state->lock, flags);
	if (list_empty(&wait->node))
		list_add_tail(&wait->node, &state->waiters);
	reinit_completion(&wait->wake);
	ret = wait->error ?: !!state->active;
	spin_unlock_irqrestore(&state->lock, flags);
	return ret;
}

static inline int loonggpu_vm_wait_sleep(struct loonggpu_vm_waiter *wait)
{
	int ret = wait_for_completion_interruptible(&wait->wake);

	return ret ?: READ_ONCE(wait->error);
}

static inline void loonggpu_vm_wait_finish(struct loonggpu_vm_wait_state *state,
					  struct loonggpu_vm_waiter *wait)
{
	unsigned long flags;

	spin_lock_irqsave(&state->lock, flags);
	list_del_init(&wait->node);
	spin_unlock_irqrestore(&state->lock, flags);
}

#endif
