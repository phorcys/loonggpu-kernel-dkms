// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "loonggpu_bpipe.h"

/* REFERENCE_STRUCTS */

static void check_blit(const struct loonggpu_bpipe_blit *c)
{
	struct bpipe_drawcall dc = {0};
	u32 ib[LOONGGPU_BPIPE_COPY_DW + 2];

	assert(sizeof(dc) == 648);
	assert(offsetof(struct bpipe_drawcall, bpipe_tex) == 0x20);
	assert(offsetof(struct bpipe_drawcall, bpipe_buf) == 0x30);
	assert(offsetof(struct bpipe_drawcall, fillpat_color) == 0x88);
	dc.draw_op = 2;
	dc.colormask = 15;
	dc.rgb_src_factor = 7;
	dc.rgb_dst_factor = 17;
	dc.alpha_src_factor = 8;
	dc.alpha_dst_factor = 17;
	dc.bpipe_buf.swizzle = (3 << 9) | (1 << 3) | 2;
	dc.bpipe_buf.base = c->dst.addr;
	dc.bpipe_buf.width = c->dst.width;
	dc.bpipe_buf.height = c->dst.height;
	dc.bpipe_buf.pitch = c->dst.pitch;
	dc.bpipe_buf.depth = 1;
	dc.bpipe_tex.dfmt = 10;
	dc.tex_swizzle = (3 << 9) | (1 << 3) | 2;
	dc.bpipe_tex.baseaddr = c->src.addr;
	dc.bpipe_tex.width = c->src.width;
	dc.bpipe_tex.height = c->src.height;
	dc.bpipe_tex.pitch = c->src.pitch;
	dc.bpipe_tex.filter = 1;
	dc.box_x0 = c->dst_x;
	dc.box_y0 = c->dst_y;
	dc.box_x1 = c->dst_x + c->dst_width - 1;
	dc.box_y1 = c->dst_y + c->dst_height - 1;
	dc.tex_s = c->src_x << 15;
	dc.tex_t = c->src_y << 15;
	dc.tex_ds = ((uint64_t)c->src_width << 24) / c->dst_width;
	dc.tex_dt = ((uint64_t)c->src_height << 24) / c->dst_height;
	memset(ib, 0xa5, sizeof(ib));
	assert(loonggpu_bpipe_encode_blit(ib + 1, LOONGGPU_BPIPE_COPY_DW, c) == 168);
	assert(ib[0] == 0xa5a5a5a5 && ib[169] == 0xa5a5a5a5);
	assert(ib[1] == 10 && ib[2] == 0x0a200001);
	assert(!memcmp(ib + 3, &dc, sizeof(dc)));
	assert(ib[165] == 3 && ib[166] == 0xf05 && !ib[167] && !ib[168]);
}

static void check(const struct loonggpu_bpipe_copy *c)
{
	struct loonggpu_bpipe_blit b = {
		.src = c->src, .dst = c->dst,
		.src_x = c->src_x, .src_y = c->src_y,
		.dst_x = c->dst_x, .dst_y = c->dst_y,
		.src_width = c->width, .src_height = c->height,
		.dst_width = c->width, .dst_height = c->height,
	};
	u32 copy[168], blit[168];

	check_blit(&b);
	assert(loonggpu_bpipe_encode_copy(copy, 168, c) == 168);
	assert(loonggpu_bpipe_encode_blit(blit, 168, &b) == 168);
	assert(!memcmp(copy, blit, sizeof(copy)));
}

static void scaling(void)
{
	struct loonggpu_bpipe_blit b = {
		.src = { 0x100000100ULL, 0x10000, 64, 16, 80 },
		.dst = { 0x200000100ULL, 0x10000, 64, 16, 96 },
		.src_x = 3, .src_y = 2, .dst_x = 7, .dst_y = 3,
		.src_width = 4, .src_height = 4, .dst_width = 8, .dst_height = 8,
	}, bad;
	u32 ib[168], saved[168], sw, dw;

	check_blit(&b);
	for (sw = 1; sw <= 16; sw++)
		for (dw = sw; dw <= 32; dw++) {
			b.src_width = sw;
			b.dst_width = dw;
			check_blit(&b);
		}
	memset(ib, 0xa5, sizeof(ib));
	memcpy(saved, ib, sizeof(ib));
	assert(loonggpu_bpipe_encode_blit(ib, 167, &b) == -ENOSPC);
	assert(!memcmp(saved, ib, sizeof(ib)));
#define REJECT(field, value) do { \
	bad = b; bad.field = (value); \
	assert(loonggpu_bpipe_encode_blit(ib, 168, &bad) == -EINVAL); \
	assert(!memcmp(saved, ib, sizeof(ib))); \
} while (0)
	REJECT(src_width, 0);
	REJECT(dst_height, 0);
	REJECT(src_width, 33);
	REJECT(src_height, 9);
	REJECT(src_x, 60);
	REJECT(dst_y, 9);
	REJECT(dst_width, ~0u);
	REJECT(src.addr, b.dst.addr);
#undef REJECT
	puts("PASS: vendor magnification layout, 393 ratios, rejection and canaries");
}

static void invalid(const struct loonggpu_bpipe_copy *c, unsigned int capacity, int err)
{
	u32 ib[168], saved[168];

	memset(ib, 0x5a, sizeof(ib));
	memcpy(saved, ib, sizeof(ib));
	assert(loonggpu_bpipe_encode_copy(ib, capacity, c) == err);
	assert(!memcmp(saved, ib, sizeof(ib)));
}

static void check_fill(void)
{
	struct loonggpu_bpipe_fill f = {
		.dst = { 0x10000100ULL, 0x10000, 64, 16, 96 },
		.x = 7, .y = 3, .width = 31, .height = 9,
		.pixel = 0xddbb7733,
	};
	struct bpipe_drawcall dc = {0};
	u32 ib[170], saved[170];

	dc.cst_fill = 1;
	dc.box_x0 = f.x;
	dc.box_y0 = f.y;
	dc.box_x1 = f.x + f.width - 1;
	dc.box_y1 = f.y + f.height - 1;
	dc.bpipe_buf.base = f.dst.addr;
	dc.bpipe_buf.width = f.dst.width;
	dc.bpipe_buf.height = f.dst.height;
	dc.bpipe_buf.depth = 1;
	dc.bpipe_buf.pitch = f.dst.pitch;
	dc.bpipe_buf.swizzle = 0x688;
	dc.blend_enable = 1;
	dc.rgb_src_factor = 7;
	dc.rgb_dst_factor = 17;
	dc.alpha_src_factor = 8;
	dc.alpha_dst_factor = 17;
	dc.colormask = 15;
	dc.blend_color = 0xddddbbbb77773333ULL;
	memset(ib, 0xa5, sizeof(ib));
	assert(loonggpu_bpipe_encode_fill(ib + 1, 168, &f) == 168);
	assert(ib[0] == 0xa5a5a5a5 && ib[169] == 0xa5a5a5a5);
	assert(ib[1] == 10 && ib[2] == 0x0a200001);
	assert(!memcmp(ib + 3, &dc, sizeof(dc)));
	assert(ib[165] == 3 && ib[166] == 0xf05 && !ib[167] && !ib[168]);
	memcpy(saved, ib, sizeof(ib));
	assert(loonggpu_bpipe_encode_fill(ib + 1, 167, &f) == -ENOSPC);
	assert(!memcmp(saved, ib, sizeof(ib)));
	f.x = 34;
	assert(loonggpu_bpipe_encode_fill(ib + 1, 168, &f) == -EINVAL);
	assert(!memcmp(saved, ib, sizeof(ib)));
	f.x = 7;
	f.height = 0xffffffff;
	assert(loonggpu_bpipe_encode_fill(ib + 1, 168, &f) == -EINVAL);
	assert(!memcmp(saved, ib, sizeof(ib)));
	f.height = 0;
	assert(loonggpu_bpipe_encode_fill(ib + 1, 168, &f) == -EINVAL);
	assert(!memcmp(saved, ib, sizeof(ib)));
	puts("PASS: vendor fill state, bounds and output canaries");
}

int main(void)
{
	struct loonggpu_bpipe_copy c = {
		.src = { 0x100000100ULL, 0x10000, 64, 16, 80 },
		.dst = { 0x200000100ULL, 0x10000, 64, 16, 96 },
		.src_x = 3, .src_y = 2, .dst_x = 7, .dst_y = 3,
		.width = 31, .height = 9,
	}, bad;
	unsigned int x, y;

	scaling();
	check_fill();
	check(&c);
	invalid(&c, 167, -ENOSPC);
	for (x = 0; x < 64; x++)
		for (y = 0; y < 16; y++) {
			c.src_x = x;
			c.src_y = y;
			c.dst_x = 63 - x;
			c.dst_y = 15 - y;
			c.width = c.height = 1;
			check(&c);
		}
#define BAD(field, value) do { \
	bad = c; \
	bad.field = (value); \
	invalid(&bad, 168, -EINVAL); \
} while (0)
	BAD(width, 0);
	BAD(height, 0);
	BAD(src_x, 64);
	BAD(src_y, 16);
	BAD(dst_x, 64);
	BAD(dst_y, 16);
	BAD(width, 0xffffffff);
	BAD(height, 0xffffffff);
	BAD(src.pitch, 63);
	BAD(dst.pitch, 65536);
	BAD(src.height, 65536);
	BAD(dst.width, 0);
	BAD(src.size, 80 * 4 * 15 + 64 * 4 - 1);
	BAD(dst.size, 1ULL << 40);
	BAD(src.addr, 1ULL << 40);
	BAD(dst.addr, c.src.addr);
	BAD(src.addr, c.src.addr + 1);
	BAD(src.size, ~0ULL);
	c.src = (struct loonggpu_bpipe_surface){ 0, 1ULL << 35, 65535, 65535, 65535 };
	c.dst = (struct loonggpu_bpipe_surface){ 1ULL << 36, 1ULL << 35, 65535, 65535, 65535 };
	c.src_x = c.src_y = c.dst_x = c.dst_y = 65534;
	check(&c);
	puts("PASS: LG200 layout, 1026 copies, rejection bounds, output canaries");
	return 0;
}
