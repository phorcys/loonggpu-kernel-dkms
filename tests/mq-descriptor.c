// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "loonggpu_cs_limits.h"
#include "loonggpu_mcs.h"
#include "../include/generated/loonggpu_spec.h"

typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define U64_MAX UINT64_MAX
#define jiffies 0
#define msecs_to_jiffies(ms) (ms)
#define LOONGGPU_EXEC_ACCESS_TIMEOUT_MS 1000
#define GFP_KERNEL 0
#define kmalloc(n, flags) malloc(n)
#define kfree free
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#define IS_ALIGNED(x, a) (((x) & ((a) - 1)) == 0)
#define LOONGGPU_SCMD32_OP_WB32 LOONGGPU_SPEC_SCMD32_OP_WB32
#include "types.inc"

static bool loonggpu_cpipe_workgroups_512;

struct loonggpu_bo { uint8_t data[8192]; };
struct loonggpu_job {
	struct loonggpu_mq_mapping *mq_mappings;
	size_t mq_mapping_count;
	struct lg200_kernel_descriptor *mq_kd;
	u32 *mq_stream;
	u32 mq_count, ib_count;
};

static const void *memchr_inv(const void *start, int value, size_t size)
{
	const uint8_t *p = start;

	for (size_t i = 0; i < size; i++)
		if (p[i] != value)
			return p + i;
	return NULL;
}

static int loonggpu_mq_read_bo(struct loonggpu_job *job, struct loonggpu_bo *bo,
			       u64 offset, void *dst, size_t bytes, unsigned long deadline)
{
	assert(job && deadline == LOONGGPU_EXEC_ACCESS_TIMEOUT_MS);
	if (offset > sizeof(bo->data) || bytes > sizeof(bo->data) - offset)
		return -EINVAL;
	memcpy(dst, bo->data + offset, bytes);
	return 0;
}

#include "production.inc"

static void check_dispatch(u16 x, u16 y, u16 z, u32 shared)
{
	const unsigned int split = 40;
	const u64 base = UINT64_C(1) << 32;
	const bool wide = (u32)x * y * z > LOONGGPU_MAX_COMPUTE_WORKGROUP_INVOCATIONS;
	struct loonggpu_bo first = {0}, second = {0};
	struct loonggpu_mq_mapping mappings[] = {
		{base, base + 4096, 4096, DRM_LOONGGPU_VM_BIND_READ, &first},
		{base + 4096, base + 8192, 128, DRM_LOONGGPU_VM_BIND_READ, &second},
		{base + 8192, base + 12288, 0, DRM_LOONGGPU_VM_BIND_EXEC, &first},
	};
	struct loonggpu_mcs_dispatch d = {
		.kd_flags = LOONGGPU_KD_FLAGS, .entry = base + 8192,
		.group_size = {x, y, z}, .grid_size = {3u*x, 5u*y, 7u*z},
		.kernel_object = base + 4096 - split, .kernarg_address = base,
		.group_aperture_hi = LOONGGPU_LDS_APERTURE_HI,
		.private_aperture_hi = LOONGGPU_SCRATCH_APERTURE_HI,
		.float_mode = LOONGGPU_KD_FLOAT_MODE_UNSET, .shared_segment_size = shared,
		.num_sgprs = 19, .num_vgprs = 11,
	};
	struct loonggpu_kd desc = {.entry = d.entry, .num_sgprs = d.num_sgprs,
				   .num_vgprs = d.num_vgprs, .shared_segment_size = shared};
	uint8_t kd[LOONGGPU_KD_SIZE];
	u32 stream[LOONGGPU_MCS_MAX_LEN / sizeof(u32)];
	size_t len;
	struct loonggpu_job job = {.mq_mappings = mappings, .mq_mapping_count = ARRAY_SIZE(mappings),
				   .ib_count = 1, .mq_stream = stream};
	assert(loonggpu_kd_build(kd, sizeof(kd), &desc));
	if (wide) {
		assert(!loonggpu_mcs_patch_kd(kd, sizeof(kd), &d));
		assert(!loonggpu_mcs_build_dispatch((uint8_t *)stream, sizeof(stream), &d, &len));
		d.drm_features = DRM_LOONGGPU_FEATURE_COMPUTE_WORKGROUP_512;
	}
	assert(loonggpu_mcs_patch_kd(kd, sizeof(kd), &d));
	assert(loonggpu_mcs_build_dispatch((uint8_t *)stream, sizeof(stream), &d, &len));
	job.mq_count = len / sizeof(u32);
	uint8_t *left = first.data + sizeof(first.data) - split;
	uint8_t *right = second.data + mappings[1].offset;
	memcpy(left, kd, split);
	memcpy(right, kd + split, sizeof(kd) - split);
	if (wide)
		assert(loonggpu_job_prepare_mcs(&job) == -EINVAL && !job.mq_kd);
	loonggpu_cpipe_workgroups_512 = wide;
	if (wide) {
		/* Change both local size and wave count so the upper bound is
		 * the only MCS validation failure. */
		struct lg200_mcs_launch *cmd = (void *)stream;
		struct lg200_mcs_launch saved = *cmd;
		cmd->local = 512;
		cmd->rsrc1 = (saved.rsrc1 & 0x07ffffff) | (17u << 27);
		assert(!loonggpu_mcs_launch_valid(&job, stream, job.mq_count));
		*cmd = saved;
		struct loonggpu_mcs_dispatch oversized = d;
		oversized.group_size[0] = 513;
		oversized.group_size[1] = 1;
		oversized.group_size[2] = 1;
		oversized.grid_size[0] = 513;
		oversized.grid_size[1] = 1;
		oversized.grid_size[2] = 1;
		assert(!loonggpu_mcs_patch_kd(kd, sizeof(kd), &oversized));
		assert(!loonggpu_mcs_build_dispatch((uint8_t *)stream, sizeof(stream),
		                                   &oversized, &len));
	}
	assert(!loonggpu_job_prepare_mcs(&job));
	memset(left, 0xa5, split);
	memset(right, 0x5a, sizeof(kd) - split);
	assert(!memcmp(kd, job.mq_kd, sizeof(kd)));
	free(job.mq_kd);
	job.mq_kd = NULL;
	memcpy(left, kd, split);
	memcpy(right, kd + split, sizeof(kd) - split);

	/* With a zero LDS declaration any changed byte violates the contract. */
	if (!shared) {
		for (size_t i = 0; i < sizeof(kd); i++) {
			uint8_t *byte = i < split ? left + i : right + (i - split);
			*byte ^= 1;
			assert(loonggpu_job_prepare_mcs(&job) == -EINVAL && !job.mq_kd);
			*byte ^= 1;
		}
	}
	mappings[1].start++;
	assert(loonggpu_job_prepare_mcs(&job) == -EINVAL && !job.mq_kd);
	mappings[1].start--;
	mappings[1].access = DRM_LOONGGPU_VM_BIND_WRITE;
	assert(loonggpu_job_prepare_mcs(&job) == -EINVAL && !job.mq_kd);
	mappings[1].access = DRM_LOONGGPU_VM_BIND_READ;
	mappings[1].offset = sizeof(second.data) - (sizeof(kd) - split) + 1;
	assert(loonggpu_job_prepare_mcs(&job) == -EINVAL && !job.mq_kd);
	assert(loonggpu_mq_range(&job, U64_MAX - 4, 8, DRM_LOONGGPU_VM_BIND_READ, NULL) == -EINVAL);
	loonggpu_cpipe_workgroups_512 = false;
}

int main(void)
{
	check_dispatch(1, 1, 1, 0);
	check_dispatch(3, 5, 3, 1);
	check_dispatch(32, 1, 1, 127);
	check_dispatch(33, 1, 1, 128);
	check_dispatch(4, 4, 4, 129);
	check_dispatch(4, 1, 64, 32768);
	check_dispatch(512, 1, 1, 2048);
	check_dispatch(16, 8, 4, 0);
	puts("PASS: eight Mesa launches, split bindings, retained bytes, field and range checks");
	return 0;
}
