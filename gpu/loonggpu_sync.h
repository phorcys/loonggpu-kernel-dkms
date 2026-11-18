/* SPDX-License-Identifier: MIT */
#ifndef LOONGGPU_SYNC_H
#define LOONGGPU_SYNC_H

#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>
#include <linux/errno.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <drm/drm_syncobj.h>

#define LOONGGPU_SYNC_MAX_INPUTS 16
#define LOONGGPU_SYNC_MAX_NATIVE_INPUTS 4096

/* Legacy arrays and all output arrays retain the original bounded ABI. */
static inline bool loonggpu_sync_counts_valid(bool native, u32 inputs, u32 outputs)
{
	return inputs <= (native ? LOONGGPU_SYNC_MAX_NATIVE_INPUTS :
				   LOONGGPU_SYNC_MAX_INPUTS) &&
		outputs <= LOONGGPU_SYNC_MAX_INPUTS;
}

/* Lookup may stop part way through a zero-initialized output array. */
static inline void loonggpu_sync_outputs_fini(struct drm_syncobj **outputs, u32 count)
{
	u32 i;

	if (!outputs)
		return;
	for (i = 0; i < count; i++) {
		if (outputs[i])
			drm_syncobj_put(outputs[i]);
		outputs[i] = NULL;
	}
}

/* The retained ordering fence owns this immutable selected payload. This does
 * not walk older timeline points or recover errors discarded by DRM. */
static inline struct dma_fence *loonggpu_sync_input_payload(struct dma_fence *fence)
{
	struct dma_fence *contained;

	while ((contained = dma_fence_chain_contained(fence)) != fence)
		fence = contained;
	return fence;
}

struct loonggpu_sync_wait_cb {
	struct dma_fence_cb cb;
	/* Synchronous waits borrow current; async users supply an immutable owner
	 * until every callback is removed under its fence lock. */
	union {
		struct task_struct *task;
		void *data;
	};
	struct dma_fence *fence;
};

/* Overflow rows own both snapshot and wait storage before admission. Small
 * requests retain their allocation-free inline snapshot and stack wait. */
struct loonggpu_sync_input_extra {
	struct dma_fence *fence, *error;
	struct loonggpu_sync_wait_cb waits[2];
};

/* Required UNMAP capture may replace a failed large allocation with fixed
 * small blocks. Both allocations remain bounded below the minimum page size. */
enum {
	LOONGGPU_SYNC_BLOCK_ROWS = 16,
	LOONGGPU_SYNC_BLOCKS = (LOONGGPU_SYNC_MAX_NATIVE_INPUTS -
		LOONGGPU_SYNC_MAX_INPUTS + LOONGGPU_SYNC_BLOCK_ROWS - 1) /
		LOONGGPU_SYNC_BLOCK_ROWS,
};
struct loonggpu_sync_input_block {
	struct loonggpu_sync_input_extra rows[LOONGGPU_SYNC_BLOCK_ROWS];
};
struct loonggpu_sync_input_blocks {
	struct loonggpu_sync_input_block *block[LOONGGPU_SYNC_BLOCKS];
};

/* Immutable binary-fence snapshot; never re-read mutable syncobjs at dispatch. */
struct loonggpu_sync_inputs {
	struct dma_fence *fences[LOONGGPU_SYNC_MAX_INPUTS];
	/* Borrowed from captured chains: core chain completion does not copy payload errors. */
	struct dma_fence *errors[LOONGGPU_SYNC_MAX_INPUTS];
	struct loonggpu_sync_input_extra *extra;
	struct loonggpu_sync_input_blocks *blocks;
	/* Set only for a validated nonempty pure UNMAP, before capture. */
	bool required;
	bool defer_exec_input_errors;
	u32 count;
};

static inline struct loonggpu_sync_input_extra *loonggpu_sync_input_extra(
				struct loonggpu_sync_inputs *inputs, u32 i)
{
	i -= LOONGGPU_SYNC_MAX_INPUTS;
	return inputs->extra ? &inputs->extra[i] :
		&inputs->blocks->block[i / LOONGGPU_SYNC_BLOCK_ROWS]->rows[
			i % LOONGGPU_SYNC_BLOCK_ROWS];
}

static inline struct dma_fence *loonggpu_sync_input_fence(
				struct loonggpu_sync_inputs *inputs, u32 i)
{
	return i < LOONGGPU_SYNC_MAX_INPUTS ? inputs->fences[i] :
		loonggpu_sync_input_extra(inputs, i)->fence;
}

static inline struct dma_fence *loonggpu_sync_input_error(
				struct loonggpu_sync_inputs *inputs, u32 i)
{
	return i < LOONGGPU_SYNC_MAX_INPUTS ? inputs->errors[i] :
		loonggpu_sync_input_extra(inputs, i)->error;
}

static inline int loonggpu_sync_inputs_reserve(struct loonggpu_sync_inputs *inputs,
					      u32 count)
{
	if (inputs->count || inputs->extra || inputs->blocks || count > LOONGGPU_SYNC_MAX_NATIVE_INPUTS)
		return -EINVAL;
	if (count <= LOONGGPU_SYNC_MAX_INPUTS)
		return 0;
	inputs->extra = kvcalloc(count - LOONGGPU_SYNC_MAX_INPUTS,
				 sizeof(*inputs->extra), GFP_KERNEL_ACCOUNT);
	return inputs->extra ? 0 : -ENOMEM;
}

static inline void loonggpu_sync_inputs_append(struct loonggpu_sync_inputs *inputs,
				struct dma_fence *fence, struct dma_fence *error)
{
	u32 i = inputs->count++;

	if (i < LOONGGPU_SYNC_MAX_INPUTS) {
		inputs->fences[i] = fence;
		inputs->errors[i] = error;
	} else {
		loonggpu_sync_input_extra(inputs, i)->fence = fence;
		loonggpu_sync_input_extra(inputs, i)->error = error;
	}
}

static inline void loonggpu_sync_inputs_fini(struct loonggpu_sync_inputs *inputs)
{
	u32 i;

	for (i = 0; i < inputs->count; i++) {
		dma_fence_put(loonggpu_sync_input_fence(inputs, i));
		if (i < LOONGGPU_SYNC_MAX_INPUTS) {
			inputs->fences[i] = NULL;
			inputs->errors[i] = NULL;
		}
	}
	kvfree(inputs->extra);
	inputs->extra = NULL;
	if (inputs->blocks) {
		for (i = 0; i < LOONGGPU_SYNC_BLOCKS; i++)
			kfree(inputs->blocks->block[i]);
		kfree(inputs->blocks);
		inputs->blocks = NULL;
	}
	inputs->required = false;
	inputs->defer_exec_input_errors = false;
	inputs->count = 0;
}

/* Call on a zero-initialized snapshot, before publishing any output. */
static inline int loonggpu_sync_inputs_capture(struct loonggpu_sync_inputs *inputs,
					      struct drm_file *file,
					      const u32 *handles, u32 count)
{
	u32 i;
	int ret;

	if (inputs->count || inputs->extra || inputs->blocks || count > LOONGGPU_SYNC_MAX_INPUTS)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		struct dma_fence *fence, *payload;

		/* No WAIT_FOR_SUBMIT: an empty binary syncobj is not completion. */
		ret = drm_syncobj_find_fence(file, handles[i], 0, 0, &fence);
		if (ret)
			goto err;
		/* Adopt only successful lookups. Point zero may return a chain. */
		payload = loonggpu_sync_input_payload(fence);
		loonggpu_sync_inputs_append(inputs, fence, payload);
		ret = dma_fence_get_status(fence);
		if (ret >= 0)
			ret = dma_fence_get_status(payload);
		if (ret < 0)
			goto err;
	}
	return 0;
err:
	loonggpu_sync_inputs_fini(inputs);
	return ret;
}

/* Keep chain ordering, but also preserve the selected point's payload error. */
static inline int loonggpu_sync_input_status(struct loonggpu_sync_inputs *inputs, u32 i)
{
	struct dma_fence *error = loonggpu_sync_input_error(inputs, i);
	int ret = dma_fence_get_status(loonggpu_sync_input_fence(inputs, i));

	if (ret >= 0 && error) {
		int payload = dma_fence_get_status(error);

		/*
		 * A failed selected payload is terminal even if an older point
		 * keeps its chain pending. Success must still await the chain.
		 */
		if (payload <= 0)
			return payload;
	}
	return ret;
}

/*
 * dma-fence status convention: zero pending, positive success, negative error.
 * Inspect every input: a pending peer must not hide an already-known error.
 */
static inline int loonggpu_sync_inputs_poll(struct loonggpu_sync_inputs *inputs)
{
	u32 i;
	int ret, status = 1;

	for (i = 0; i < inputs->count; i++) {
		ret = loonggpu_sync_input_status(inputs, i);
		if (ret < 0)
			return ret;
		if (!ret)
			status = 0;
	}
	return status;
}

static inline void loonggpu_sync_wait_wake(struct dma_fence *fence,
					 struct dma_fence_cb *cb)
{
	struct loonggpu_sync_wait_cb *wait =
		container_of(cb, struct loonggpu_sync_wait_cb, cb);

	(void)fence;
	wake_up_process(wait->task);
}

/*
 * Wait for all ordering fences, or any selected-payload/input error. Waiting
 * on one chain first can hide a failed payload behind an older pending point;
 * waiting one input at a time can similarly hide a later input's failure.
 *
 * The captured references keep every callback fence alive. Bounded stack
 * storage plus overflow storage reserved during capture avoids allocating
 * while waiting in the pure-UNMAP resource fallback. No submission, VM or reservation lock may be held by the caller. Callback
 * removal synchronizes with signaling before this stack/current can go away.
 */
static inline int loonggpu_sync_inputs_wait(struct loonggpu_sync_inputs *inputs)
{
	struct loonggpu_sync_wait_cb waits[2 * LOONGGPU_SYNC_MAX_INPUTS];
	u32 i;
	int ret = loonggpu_sync_inputs_poll(inputs);

	if (ret)
		return ret > 0 ? 0 : ret;
	for (i = 0; i < inputs->count; i++) {
		struct dma_fence *fences[] = { loonggpu_sync_input_fence(inputs, i),
					     loonggpu_sync_input_error(inputs, i) };
		struct loonggpu_sync_wait_cb *pair = i < LOONGGPU_SYNC_MAX_INPUTS ?
			&waits[2 * i] : loonggpu_sync_input_extra(inputs, i)->waits;
		u32 j;

		for (j = 0; j < 2; j++) {
			struct loonggpu_sync_wait_cb *wait = &pair[j];

			wait->fence = NULL;

			if (!fences[j] || (j && fences[j] == fences[0]))
				continue;
			wait->task = current;
			if (!dma_fence_add_callback(fences[j], &wait->cb,
						   loonggpu_sync_wait_wake))
				wait->fence = fences[j];
		}
	}
	for (;;) {
		/* Set state before polling: a signal between poll and schedule
		 * must make this task runnable, not be lost before sleeping. */
		set_current_state(TASK_INTERRUPTIBLE);
		ret = loonggpu_sync_inputs_poll(inputs);
		if (ret)
			break;
		if (signal_pending(current)) {
			ret = -ERESTARTSYS;
			break;
		}
		schedule();
	}
	__set_current_state(TASK_RUNNING);
	for (i = 0; i < inputs->count; i++) {
		struct loonggpu_sync_wait_cb *pair = i < LOONGGPU_SYNC_MAX_INPUTS ?
			&waits[2 * i] : loonggpu_sync_input_extra(inputs, i)->waits;
		u32 j;

		for (j = 0; j < 2; j++)
			if (pair[j].fence)
				dma_fence_remove_callback(pair[j].fence, &pair[j].cb);
	}
	return ret > 0 ? 0 : ret;
}

/*
 * Scheduler readiness is not proof that an explicit dependency succeeded.
 * Dispatch requires all inputs successful; admission allowing pending inputs
 * must use poll(), since -EAGAIN can also be a terminal fence error.
 */
static inline int loonggpu_sync_inputs_status(struct loonggpu_sync_inputs *inputs)
{
	int ret = loonggpu_sync_inputs_poll(inputs);

	return ret > 0 ? 0 : ret ?: -EAGAIN;
}

#endif
