/* SPDX-License-Identifier: MIT */
#ifndef LOONGGPU_SYNC_NATIVE_H
#define LOONGGPU_SYNC_NATIVE_H

#include "loonggpu_sync.h"

struct drm_file;
struct drm_syncobj;
struct dma_fence;
struct loonggpu_sync_inputs;
struct dma_fence_chain;

struct loonggpu_sync_native {
	struct drm_syncobj *outputs[LOONGGPU_SYNC_MAX_INPUTS];
	struct dma_fence_chain *chains[LOONGGPU_SYNC_MAX_INPUTS];
	u64 points[LOONGGPU_SYNC_MAX_INPUTS];
	u32 count;
};

/*
 * Caller supplies zeroed/finalized storage. Failure unwinds captured refs.
 * Published chains belong to the syncobj and may outlive this record.
 */
int loonggpu_sync_native_capture_into(struct drm_file *file, u64 input,
				      u32 input_count, u64 output, u32 output_count,
				      struct loonggpu_sync_inputs *inputs,
				      struct loonggpu_sync_native *native);
/* Allocate unpublished timeline output chains at the admission boundary. */
int loonggpu_sync_native_prepare(struct loonggpu_sync_native *native);
void loonggpu_sync_native_fini(struct loonggpu_sync_native *native);

int loonggpu_sync_native_capture(struct drm_file *file, u64 input,
				 u32 input_count, u64 output, u32 output_count,
				 struct loonggpu_sync_inputs *inputs,
				 struct loonggpu_sync_native **native,
				 struct drm_syncobj ***outputs);
void loonggpu_sync_native_free(struct loonggpu_sync_native *native);
void loonggpu_sync_publish(struct drm_syncobj **outputs, u32 count,
			   struct loonggpu_sync_native *native,
			   struct dma_fence *fence);

#endif
