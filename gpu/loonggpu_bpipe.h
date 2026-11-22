/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_BPIPE_H_
#define _LOONGGPU_BPIPE_H_

#include <linux/types.h>

struct loonggpu_device;

/* LG200 draw state is 0x288 bytes, followed by DRAW/SYNC and 8-DW padding. */
#define LOONGGPU_BPIPE_COPY_DW 168

struct loonggpu_bpipe_surface {
	u64 addr;
	u64 size;
	u32 width, height, pitch; /* pixels; linear RGBA8 storage */
};

struct loonggpu_bpipe_copy {
	struct loonggpu_bpipe_surface src, dst;
	u32 src_x, src_y, dst_x, dst_y;
	u32 width, height;
};

/*
 * Native integer-origin sampling; filtering clamps to the entire source surface.
 * Sampling precision/rounding outside validated cases remains UNRESOLVED.
 * Internal bring-up only: no Vulkan blit or generic resampler contract.
 */
struct loonggpu_bpipe_blit {
	struct loonggpu_bpipe_surface src, dst;
	u32 src_x, src_y, dst_x, dst_y;
	u32 src_width, src_height, dst_width, dst_height;
};

struct loonggpu_bpipe_fill {
	struct loonggpu_bpipe_surface dst;
	u32 x, y, width, height;
	/* Exact packed 32-bit pixel to write, without format conversion. */
	u32 pixel;
};

int loonggpu_bpipe_encode_blit(u32 *ib, u32 capacity,
			      const struct loonggpu_bpipe_blit *blit);
int loonggpu_bpipe_encode_fill(u32 *ib, u32 capacity,
			      const struct loonggpu_bpipe_fill *fill);
int loonggpu_bpipe_encode_copy(u32 *ib, u32 capacity,
			      const struct loonggpu_bpipe_copy *copy);
void loonggpu_bpipe_selftest(struct loonggpu_device *adev);

#endif
