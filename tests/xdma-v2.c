// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "loonggpu_xdma.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define CHIP_LG100 1
#define CHIP_LG200 2
#define CHIP_LG210 3
#define LOONGGPU_IP_VERSION_LG100_XDMA 1
#define LOONGGPU_IP_VERSION_LG200_XDMA 2
#define XDMA_IP_VERSION(d) ((d)->family_type)
#define LOONGGPU_XDMA_FLAG_UMAP 0x20000
#define LG2XX_SCMD32_OP_STSCFG 1
#define LG2XX_SCMD32_OP_SBMT 3
#define LG2XX_SCMD32(op, cfg) ((op) | ((cfg) << 8))
#define GSPKT_XDMA_COPY 0xc0
#define GSPKT(op, count) ((op) | ((count) << 16))
#define lower_32_bits(x) ((u32)(x))
#define upper_32_bits(x) ((u32)((u64)(x) >> 32))
#define DRM_ERROR(...) abort()
#define loonggpu_ttm_adev(p) (p)
struct loonggpu_device { int family_type; struct { u64 vram_start, vram_end; } gmc; };
struct loonggpu_bo { struct { struct loonggpu_device *bdev; } tbo; };
struct manager { struct loonggpu_bo *bo; };
struct sa_bo { struct manager *manager; };
struct loonggpu_ib { struct sa_bo *sa_bo; u32 *ptr, length_dw; };
/* REFERENCE */

static void check_packets(const u32 *ib, int used, u64 src, u64 dst, u32 bytes, bool fill)
{
	u64 consumed = 0;
	u32 element = fill ? 4 : 8;

	assert(used > 0 && !(used % 16));
	for (int i = 0; i < used; i += 16) {
		const u32 *p = ib + i;
		u32 width = p[2] & 0xffff;
		u64 count = (u64)width * element;

		assert(p[0] == 0x800001 && p[1] == (fill ? 0x700 : 0x101));
		assert((p[2] >> 16) == 1 && width && consumed + count <= bytes);
		assert(p[3] == (fill ? 0xaabbccdd : (u32)(src + consumed)));
		assert(p[4] == (fill ? 0 : (src + consumed) >> 32));
		assert(((u64)p[6] << 32 | p[5]) == dst + consumed);
		assert(p[7] == (fill ? 0 : count) && p[8] == count && p[9] == 3);
		for (int j = 10; j < 16; j++)
			assert(!p[j]);
		consumed += count;
	}
	assert(consumed == bytes);
}

int main(void)
{
	const u64 src = 0x1200000100ULL, dst = 0x3400000200ULL;
	const u32 elements[] = {1, 2, 511, 2048, 65534, 65535, 65536, 65537,
		131069, 131070, 131071, 0x1fffffff};
	u32 old[16], small[16], *output = malloc(262160 * sizeof(u32));
	struct loonggpu_device dev = { .gmc = {1ULL << 48, (1ULL << 48) + 0x10000} };
	struct loonggpu_bo bo = { .tbo.bdev = &dev };
	struct manager manager = { .bo = &bo };
	struct sa_bo sa = { .manager = &manager };
	struct loonggpu_ib ib = { .sa_bo = &sa, .ptr = old };
	unsigned int comparisons = 0;

	assert(output);
	for (int fill = 0; fill < 2; fill++) {
		u32 element = fill ? 4 : 8;

		for (unsigned int n = 0; n < ARRAY_SIZE(elements); n++) {
			u32 count = elements[n];
			u32 bytes;
			int used;

			if (fill && n == ARRAY_SIZE(elements) - 1)
				count = 0x3fffffff;
			bytes = count * element;
			used = fill ? loonggpu_xdma_encode_fill(output, 262160, dst, bytes,
								  0xaabbccdd) :
				loonggpu_xdma_encode_copy(output, 262160, src, dst, bytes);

			check_packets(output, used, src, dst, bytes, fill);
			if (elements[n] > 65535)
				continue;
			for (int family = CHIP_LG200; family <= CHIP_LG210; family++) {
				dev.family_type = family;
				memset(old, 0, sizeof(old));
				ib.length_dw = 0;
				if (fill)
					xdma_emit_fill_buffer(&ib, 0xaabbccdd, dst, bytes);
				else
					xdma_emit_copy_buffer(&ib, src, dst, bytes);
				assert(ib.length_dw == 10 && used == 16);
				assert(!memcmp(output, old, sizeof(old)));
				comparisons++;
			}
		}
	}
	for (unsigned int bad = 0; bad < 9; bad++) {
		u64 from = src, to = dst;
		u32 size = 8, capacity = 16;

		if (!bad)
			size = 0;
		if (bad == 1)
			from++;
		if (bad == 2)
			to++;
		if (bad == 3)
			size = 7;
		if (bad == 4)
			to = from;
		if (bad == 5)
			from = (1ULL << 40);
		if (bad == 6) {
			to = (1ULL << 40) - 8;
			size = 16;
		}
		if (bad == 7)
			capacity = 15;
		if (bad == 8) {
			from = UINT64_MAX - 7;
			size = 16;
		}
		memset(small, 0xa5, sizeof(small));
		assert(loonggpu_xdma_encode_copy(small, capacity, from, to, size) < 0);
		for (unsigned int i = 0; i < 16; i++)
			assert(small[i] == 0xa5a5a5a5);
	}
	for (unsigned int bad = 0; bad < 5; bad++) {
		u64 to = bad == 3 ? (1ULL << 40) - 4 : dst;
		u32 size = bad == 0 ? 0 : bad == 1 ? 3 : bad == 3 ? 8 : 4;

		if (bad == 2)
			to++;
		memset(small, 0xa5, sizeof(small));
		assert(loonggpu_xdma_encode_fill(small, bad == 4 ? 15 : 16,
						to, size, 0) < 0);
		for (unsigned int i = 0; i < 16; i++)
			assert(small[i] == 0xa5a5a5a5);
	}
	assert(loonggpu_xdma_encode_copy(NULL, 16, src, dst, 8) == -EINVAL);
	assert(loonggpu_xdma_encode_fill(NULL, 16, dst, 4, 0) == -EINVAL);
	/* Validate aligned subranges at the top of the virtual address space. */
	assert(loonggpu_xdma_encode_copy(small, 16, src, (1ULL << 40) - 8, 8) == 16);
	assert(loonggpu_xdma_encode_fill(small, 16, (1ULL << 40) - 4, 4, 0) == 16);
	free(output);
	printf("PASS: %u vendor LG200/LG210 comparisons, 24 chunk layouts, boundary rejection\n",
	       comparisons);
	return 0;
}
