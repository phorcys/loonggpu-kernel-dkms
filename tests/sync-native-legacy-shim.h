/* SPDX-License-Identifier: MIT */
/* Legacy publication fixture adapter; native capture has its own actual-code test. */
#ifndef DRM_LOONGGPU_SUBMIT_SYNCS
#define DRM_LOONGGPU_SUBMIT_SYNCS 1
#endif
#ifndef DRM_LOONGGPU_EXEC_DEP_ERROR_FENCE
#define DRM_LOONGGPU_EXEC_DEP_ERROR_FENCE 2
#endif
struct loonggpu_sync_native;
struct loonggpu_sync_inputs;
struct drm_file;
static inline int
loonggpu_sync_native_prepare(struct loonggpu_sync_native *native)
{
	assert(!native);
	return 0;
}
static inline void loonggpu_sync_publish(struct drm_syncobj **outputs,
					 unsigned int count,
					 struct loonggpu_sync_native *native,
					 struct dma_fence *fence)
{
	assert(!native);
	for (unsigned int i = 0; i < count; i++)
		drm_syncobj_replace_fence(outputs[i], fence);
}
static inline void
loonggpu_sync_native_free(struct loonggpu_sync_native *native)
{
	assert(!native);
}
static inline int loonggpu_sync_native_capture(
	struct drm_file *file, uint64_t input, unsigned int input_count,
	uint64_t output, unsigned int output_count,
	struct loonggpu_sync_inputs *inputs,
	struct loonggpu_sync_native **native, struct drm_syncobj ***outputs)
{
	(void)file;
	(void)input;
	(void)input_count;
	(void)output;
	(void)output_count;
	(void)inputs;
	(void)native;
	(void)outputs;
	assert(!"native admission belongs to sync-native fixture");
	return -1;
}

static inline void
loonggpu_sync_native_fini(struct loonggpu_sync_native *native)
{
	assert(!native);
}
static inline int loonggpu_sync_native_capture_into(
	struct drm_file *file, uint64_t input, unsigned int input_count,
	uint64_t output, unsigned int output_count,
	struct loonggpu_sync_inputs *inputs, struct loonggpu_sync_native *native)
{
	(void)file;
	(void)input;
	(void)input_count;
	(void)output;
	(void)output_count;
	(void)inputs;
	(void)native;
	assert(!"native admission belongs to sync-native fixture");
	return -1;
}
