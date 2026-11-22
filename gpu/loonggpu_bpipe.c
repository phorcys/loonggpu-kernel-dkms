// SPDX-License-Identifier: MIT
/*
 * LG2xx 2D linear 32-bit blit and solid-fill encoders.
 * Packet source: frozen loonggpu/loonggpu_bpipe.c, bpipe_drawcall and
 * bpipe_draw_cs_copy()/bpipe_draw_cs_test_solid(). Keep this wire format
 * independent of C bitfields.
 * General blending, tiling and overlapping copies are not admitted here.
 */
#include <linux/errno.h>
#include <linux/math64.h>
#include <linux/string.h>

#include "loonggpu_bpipe.h"
#include <generated/loonggpu_spec.h>

#define LOONGGPU_BPIPE_VA_LIMIT (1ULL << 40)

static bool loonggpu_bpipe_surface_valid(const struct loonggpu_bpipe_surface *s)
{
	u64 bytes;

	if (!s->width || !s->height || s->width > 65535 ||
	    s->height > 65535 || s->pitch < s->width || s->pitch > 65535 ||
	    (s->addr & 3) || s->addr >= LOONGGPU_BPIPE_VA_LIMIT)
		return false;

	bytes = ((u64)(s->height - 1) * s->pitch + s->width) * 4;
	return bytes <= s->size && s->size <= LOONGGPU_BPIPE_VA_LIMIT - s->addr;
}

int loonggpu_bpipe_encode_blit(u32 *ib, u32 capacity,
			      const struct loonggpu_bpipe_blit *c)
{
	u32 *state;

	if (!ib || !c || !loonggpu_bpipe_surface_valid(&c->src) ||
	    !loonggpu_bpipe_surface_valid(&c->dst) ||
	    !c->src_width || !c->src_height || !c->dst_width || !c->dst_height ||
	    c->src_width > c->src.width || c->src_height > c->src.height ||
	    c->dst_width > c->dst.width || c->dst_height > c->dst.height ||
	    c->src_x > c->src.width - c->src_width ||
	    c->src_y > c->src.height - c->src_height ||
	    c->dst_x > c->dst.width - c->dst_width ||
	    c->dst_y > c->dst.height - c->dst_height ||
	    c->src_width > c->dst_width || c->src_height > c->dst_height)
		return -EINVAL;
	if (c->src.addr < c->dst.addr + c->dst.size &&
	    c->dst.addr < c->src.addr + c->src.size)
		return -EINVAL;
	if (capacity < LOONGGPU_BPIPE_COPY_DW)
		return -ENOSPC;

	memset(ib, 0, LOONGGPU_BPIPE_COPY_DW * sizeof(*ib));
	ib[0] = 0x0a; /* CTXR */
	ib[1] = 0x01 | (162u << 20); /* CFGW: index 0, 162 words */
	state = ib + 2;
	state[0x00 / 4] = 2 | (0x60au << 8); /* BLIT; Z,Y,X,W */
	state[0x08 / 4] = c->dst_x | (c->dst_y << 16);
	state[0x0c / 4] = (c->dst_x + c->dst_width - 1) |
			 ((c->dst_y + c->dst_height - 1) << 16);
	state[0x10 / 4] = c->src_x << 15;
	state[0x14 / 4] = c->src_y << 15;
	/* Exact positive Q8.24 ratio, truncated; magnification or 1:1 only. */
	state[0x18 / 4] = div_u64((u64)c->src_width << 24, c->dst_width);
	state[0x1c / 4] = div_u64((u64)c->src_height << 24, c->dst_height);
	state[0x20 / 4] = (u32)c->src.addr;
	state[0x24 / 4] = c->src.addr >> 32;
	state[0x28 / 4] = c->src.width | (c->src.height << 16);
	/* Linear filter, clamp-to-edge, FMT_8_8_8_8, linear layout. */
	state[0x2c / 4] = 2 | (0x0au << 8) | (c->src.pitch << 16);
	state[0x30 / 4] = (u32)c->dst.addr;
	state[0x34 / 4] = c->dst.addr >> 32;
	state[0x38 / 4] = 0x60au << 16; /* COLOR_8_8_8_8; Z,Y,X,W */
	state[0x3c / 4] = c->dst.width | (c->dst.height << 16);
	state[0x40 / 4] = 1 | (c->dst.pitch << 16);
	/* Legacy copy factors, blend disabled, all four channels writable. */
	state[0x50 / 4] = (7u << 4) | (17u << 9) | (8u << 17) |
			 (17u << 22) | (15u << 27);
	ib[164] = 0x03; /* DRAW */
	ib[165] = 0x0f05; /* SYNC: reference cache flush mask */
	/* Last two dwords are NOP, matching the reference's 8-DW alignment. */
	return LOONGGPU_BPIPE_COPY_DW;
}

int loonggpu_bpipe_encode_copy(u32 *ib, u32 capacity,
			      const struct loonggpu_bpipe_copy *c)
{
	struct loonggpu_bpipe_blit blit;

	if (!c)
		return -EINVAL;
	blit = (struct loonggpu_bpipe_blit) {
		.src = c->src, .dst = c->dst,
		.src_x = c->src_x, .src_y = c->src_y,
		.dst_x = c->dst_x, .dst_y = c->dst_y,
		.src_width = c->width, .src_height = c->height,
		.dst_width = c->width, .dst_height = c->height,
	};
	return loonggpu_bpipe_encode_blit(ib, capacity, &blit);
}

/* bpipe_draw_cs_test_solid() in the vendor LG200/LG210 implementation. */
int loonggpu_bpipe_encode_fill(u32 *ib, u32 capacity,
			      const struct loonggpu_bpipe_fill *f)
{
	u32 *state;
	u64 color = 0;
	unsigned int i;

	if (!ib || !f || !loonggpu_bpipe_surface_valid(&f->dst) ||
	    !f->width || !f->height || f->width > f->dst.width ||
	    f->height > f->dst.height || f->x > f->dst.width - f->width ||
	    f->y > f->dst.height - f->height)
		return -EINVAL;
	if (capacity < LOONGGPU_BPIPE_COPY_DW)
		return -ENOSPC;

	memset(ib, 0, LOONGGPU_BPIPE_COPY_DW * sizeof(*ib));
	ib[0] = 0x0a;
	ib[1] = 0x01 | (162u << 20);
	state = ib + 2;
	state[0x00 / 4] = 1u << 5; /* BE_FILL, constant fill (no texture reads). */
	state[0x08 / 4] = f->x | (f->y << 16);
	state[0x0c / 4] = (f->x + f->width - 1) | ((f->y + f->height - 1) << 16);
	state[0x30 / 4] = (u32)f->dst.addr;
	state[0x34 / 4] = f->dst.addr >> 32;
	state[0x38 / 4] = 0x688u << 16; /* Vendor fill uses X,Y,Z,W. */
	state[0x3c / 4] = f->dst.width | (f->dst.height << 16);
	state[0x40 / 4] = 1 | (f->dst.pitch << 16);
	state[0x50 / 4] = 1 | (7u << 4) | (17u << 9) | (8u << 17) |
			 (17u << 22) | (15u << 27);
	/* Replicated 8-bit components: LG200 fill readback contract. */
	for (i = 0; i < 4; i++)
		color |= (u64)(((f->pixel >> (8 * i)) & 0xff) * 0x101) << (16 * i);
	state[0x58 / 4] = (u32)color;
	state[0x5c / 4] = color >> 32;
	ib[164] = 0x03;
	ib[165] = 0x0f05;
	return LOONGGPU_BPIPE_COPY_DW;
}

_Static_assert(LOONGGPU_BPIPE_VA_LIMIT == (1ULL << LOONGGPU_SPEC_VM_VA_BITS),
	       "BPIPE virtual address width agreement");
