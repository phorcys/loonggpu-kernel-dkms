/* SPDX-License-Identifier: MIT */
/* Deterministic scheduler boundary for capture/transaction fixtures.
 * Real pthread wakeup races are exercised separately by sync-wait-v2.c. */
#include <stddef.h>
#ifndef container_of
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#endif
#ifndef ERESTARTSYS
#define ERESTARTSYS 512
#endif
#define TASK_RUNNING 0
#define TASK_INTERRUPTIBLE 1
struct task_struct { int state; bool interrupted; };
static struct task_struct sync_wait_task;
#define current (&sync_wait_task)
#define set_current_state(s) (current->state = (s))
#define __set_current_state(s) set_current_state(s)
#define signal_pending(t) ((t)->interrupted)
static inline int wake_up_process(struct task_struct *task)
{
	task->state = TASK_RUNNING;
	return 1;
}
static void sync_wait_schedule(void);
#define schedule() sync_wait_schedule()

#ifndef SYNC_WAIT_EXISTING_CALLBACKS
struct dma_fence_cb {
	struct dma_fence *fence;
	void (*func)(struct dma_fence *, struct dma_fence_cb *);
};
static struct dma_fence_cb *sync_wait_callbacks[32];
static inline int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
			void (*func)(struct dma_fence *, struct dma_fence_cb *))
{
	if (dma_fence_get_status(f))
		return -ENOENT;
	for (unsigned i = 0; i < 32; i++)
		if (!sync_wait_callbacks[i]) {
			cb->fence = f;
			cb->func = func;
			sync_wait_callbacks[i] = cb;
			return 0;
		}
	assert(!"callback capacity");
	return -ENOMEM;
}
static inline bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{
	assert(cb->fence == f);
	for (unsigned i = 0; i < 32; i++)
		if (sync_wait_callbacks[i] == cb) {
			sync_wait_callbacks[i] = NULL;
			return true;
		}
	return false;
}
static inline struct dma_fence *sync_wait_first_pending(void)
{
	for (unsigned i = 0; i < 32; i++)
		if (sync_wait_callbacks[i] &&
		    !dma_fence_get_status(sync_wait_callbacks[i]->fence))
			return sync_wait_callbacks[i]->fence;
	assert(!"scheduler without pending dependency");
	return NULL;
}
#endif
