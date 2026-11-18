// SPDX-License-Identifier: MIT
/* Point-aware admission; all fallible work precedes output publication. */
#include <linux/dma-fence-chain.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <drm/drm_syncobj.h>
#include <drm/loonggpu_drm.h>

#include "loonggpu_sync.h"
#include "loonggpu_sync_native.h"

static int loonggpu_sync_native_copy(struct drm_loonggpu_sync *syncs,
				     u64 pointer, u32 count)
{
	u32 i;

	if (count && copy_from_user(syncs, u64_to_user_ptr(pointer),
				    count * sizeof(*syncs)))
		return -EFAULT;
	for (i = 0; i < count; i++) {
		if (!syncs[i].handle ||
		    syncs[i].flags & ~DRM_LOONGGPU_SYNC_TIMELINE)
			return -EINVAL;
		if (!!(syncs[i].flags & DRM_LOONGGPU_SYNC_TIMELINE) !=
		    !!syncs[i].point)
			return -EINVAL;
	}
	return 0;
}

void loonggpu_sync_native_fini(struct loonggpu_sync_native *native)
{
	u32 i;

	if (!native)
		return;
	for (i = 0; i < native->count; i++)
		dma_fence_chain_free(native->chains[i]);
	loonggpu_sync_outputs_fini(native->outputs, native->count);
	memset(native, 0, sizeof(*native));
}

int loonggpu_sync_native_prepare(struct loonggpu_sync_native *native)
{
	u32 i;

	if (!native || native->count > LOONGGPU_SYNC_MAX_INPUTS)
		return -EINVAL;

	/*
	 * Capture may be used by a pure UNMAP that can still take the
	 * synchronous resource fallback.  Keep this allocation out of capture so
	 * that the caller can classify the request before deciding that fallback.
	 * A failed prepare owns no published chain; discard every unpublished
	 * chain so a later synchronous retry is idempotent.
	 */
	for (i = 0; i < native->count; i++) {
		if (!native->points[i] || native->chains[i])
			continue;
		native->chains[i] = dma_fence_chain_alloc();
		if (!native->chains[i]) {
			u32 j;

			for (j = 0; j < native->count; j++) {
				dma_fence_chain_free(native->chains[j]);
				native->chains[j] = NULL;
			}
			return -ENOMEM;
		}
	}
	return 0;
}

/* Before copying descriptors, try smaller allocations for pure UNMAP if the
 * ordinary overflow array failed. Capture unwinds partially allocated blocks. */
static int loonggpu_sync_inputs_reserve_blocks(
			struct loonggpu_sync_inputs *inputs, u32 count)
{
	u32 i, blocks = (count - LOONGGPU_SYNC_MAX_INPUTS +
		LOONGGPU_SYNC_BLOCK_ROWS - 1) / LOONGGPU_SYNC_BLOCK_ROWS;

	BUILD_BUG_ON(sizeof(*inputs->blocks) > 4096);
	BUILD_BUG_ON(sizeof(*inputs->blocks->block[0]) > 4096);
	inputs->blocks = kzalloc_obj(*inputs->blocks, GFP_KERNEL_ACCOUNT);
	if (!inputs->blocks)
		return -ENOMEM;
	for (i = 0; i < blocks; i++) {
		inputs->blocks->block[i] = kzalloc_obj(*inputs->blocks->block[i],
						   GFP_KERNEL_ACCOUNT);
		if (!inputs->blocks->block[i])
			return -ENOMEM;
	}
	return 0;
}

int loonggpu_sync_native_capture_into(struct drm_file *file, u64 input,
				      u32 input_count, u64 output, u32 output_count,
				      struct loonggpu_sync_inputs *inputs,
				      struct loonggpu_sync_native *native)
{
	struct drm_loonggpu_sync syncs[LOONGGPU_SYNC_MAX_INPUTS];
	u32 i, j;
	u32 copied = 0;
	int ret;

	if (inputs->count || inputs->extra || inputs->blocks || input_count > LOONGGPU_SYNC_MAX_NATIVE_INPUTS ||
	    output_count > LOONGGPU_SYNC_MAX_INPUTS)
		return -EINVAL;

	native->count = output_count;
	ret = loonggpu_sync_inputs_reserve(inputs, input_count);
	if (ret == -ENOMEM && inputs->required)
		ret = loonggpu_sync_inputs_reserve_blocks(inputs, input_count);
	if (ret)
		goto fail;
	for (i = 0; i < input_count; i++) {
		struct dma_fence *fence, *payload;
		u32 slot = i % LOONGGPU_SYNC_MAX_INPUTS;

		/* Copy each descriptor once, using bounded stack storage. The
		 * snapshot retains every selected fence, including same-context
		 * errors that sync-file merge is allowed to discard. */
		if (i == copied) {
			u32 count = input_count - i;
			u64 pointer = input + (u64)i * sizeof(*syncs);

			if (pointer < input) {
				ret = -EFAULT;
				goto fail;
			}
			if (count > LOONGGPU_SYNC_MAX_INPUTS)
				count = LOONGGPU_SYNC_MAX_INPUTS;
			ret = loonggpu_sync_native_copy(syncs, pointer, count);
			if (ret)
				goto fail;
			copied += count;
		}
		/* No WAIT_FOR_SUBMIT: capture an already published point, never wait for UMD. */
		ret = drm_syncobj_find_fence(file, syncs[slot].handle,
					     syncs[slot].point, 0, &fence);
		if (ret)
			goto fail;
		/* On lookup error the core may leave a non-owned pointer: only adopt on success. */
		/* Keep the chain as dependency; its immutable payload supplies error status. */
		payload = loonggpu_sync_input_payload(fence);
		loonggpu_sync_inputs_append(inputs, fence, payload);
		if (inputs->defer_exec_input_errors)
			continue;
		ret = dma_fence_get_status(fence);
		if (ret >= 0)
			ret = dma_fence_get_status(payload);
		if (ret < 0)
			goto fail;
	}
	ret = loonggpu_sync_native_copy(syncs, output, output_count);
	if (ret)
		goto fail;
	for (i = 0; i < output_count; i++) {
		native->outputs[i] = drm_syncobj_find(file, syncs[i].handle);
		if (!native->outputs[i]) {
			ret = -ENOENT;
			goto fail;
		}
		/* Reject aliased outputs too; input/output reuse remains legal. */
		for (j = 0; j < i; j++) {
			if (native->outputs[j] == native->outputs[i]) {
				ret = -EINVAL;
				goto fail;
			}
		}
		native->points[i] = syncs[i].point;
	}
	return 0;
fail:
	loonggpu_sync_inputs_fini(inputs);
	loonggpu_sync_native_fini(native);
	return ret;
}

void loonggpu_sync_native_free(struct loonggpu_sync_native *native)
{
	loonggpu_sync_native_fini(native);
	kfree(native);
}

/* EXEC retains the allocating interface; bind embeds this bounded record. */
int loonggpu_sync_native_capture(struct drm_file *file, u64 input,
				 u32 input_count, u64 output, u32 output_count,
				 struct loonggpu_sync_inputs *inputs,
				 struct loonggpu_sync_native **native_out,
				 struct drm_syncobj ***outputs)
{
	struct loonggpu_sync_native *native;
	int ret;

	*native_out = NULL;
	*outputs = NULL;
	if (inputs->count || inputs->extra || inputs->blocks || input_count > LOONGGPU_SYNC_MAX_NATIVE_INPUTS ||
	    output_count > LOONGGPU_SYNC_MAX_INPUTS)
		return -EINVAL;
	native = kzalloc_obj(*native, GFP_KERNEL);
	if (!native)
		return -ENOMEM;
	ret = loonggpu_sync_native_capture_into(file, input, input_count,
						output, output_count, inputs, native);
	if (ret) {
		loonggpu_sync_native_free(native);
		return ret;
	}
	*native_out = native;
	*outputs = native->outputs;
	return 0;
}

/* The caller has committed to a non-failing submit before exposing any output. */
void loonggpu_sync_publish(struct drm_syncobj **outputs, u32 count,
			   struct loonggpu_sync_native *native,
			   struct dma_fence *fence)
{
	u32 i;

	for (i = 0; i < count; i++) {
		if (native && native->chains[i]) {
			drm_syncobj_add_point(outputs[i], native->chains[i],
					      fence, native->points[i]);
			/* The syncobj now owns the chain beyond request/VM lifetime. */
			native->chains[i] = NULL;
		} else {
			drm_syncobj_replace_fence(outputs[i], fence);
		}
	}
}
