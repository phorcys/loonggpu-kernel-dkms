/* SPDX-License-Identifier: MIT */
#ifndef LOONGGPU_EXEC_FENCE_H
#define LOONGGPU_EXEC_FENCE_H

#include <linux/dma-fence.h>

struct loonggpu_vm_wait_state;
struct workqueue_struct;
struct loonggpu_vm_exec_scope;
struct drm_loonggpu_vm_bind_op;

struct dma_fence *loonggpu_exec_fence_alloc(u64 context);
struct dma_fence *loonggpu_exec_fence_alloc_scoped(u64 context,
				const struct loonggpu_vm_exec_scope *scope);
bool loonggpu_exec_fence_affected(struct dma_fence *fence,
				  const struct drm_loonggpu_vm_bind_op *ops,
				  u32 count);
/* Once, before publication; parent is the armed scheduler finished fence. */
void loonggpu_exec_fence_arm(struct dma_fence *fence, struct dma_fence *parent,
			     struct loonggpu_vm_wait_state *state,
			     struct workqueue_struct *wq);

#endif
