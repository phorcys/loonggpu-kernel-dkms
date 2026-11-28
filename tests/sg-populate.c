// SPDX-License-Identifier: MIT
/* Production SG population with a scripted DMA table and TTM/core stand-ins. */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>

#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define TTM_TT_FLAG_EXTERNAL 1
#define IS_ALIGNED(value, align) (!((value) & ((align) - 1)))
#define sg_dma_len(sg) ((sg)->length)
#define sg_dma_address(sg) ((sg)->address)
#define for_each_sgtable_dma_sg(table, sg, i) \
	for ((i) = 0, (sg) = (table)->sgl; (i) < (table)->nents; (i)++, (sg) = (sg)->next)

typedef uint64_t dma_addr_t;
struct scatterlist {
	dma_addr_t address;
	unsigned int length;
	struct scatterlist *next;
};

struct sg_table { struct scatterlist *sgl; unsigned int nents, orig_nents; };

struct ttm_tt {
	unsigned int page_flags;
	unsigned long num_pages;
	struct sg_table *sg;
	dma_addr_t *dma_address;
};

struct ttm_device { int pool; };

struct ttm_operation_ctx { int unused; };
static unsigned int conversions, allocations;
static int conversion_error, pool_error;

static int drm_prime_sg_to_dma_addr_array(struct sg_table *table,
					  dma_addr_t *array, int max_pages)
{
	struct scatterlist *sg;
	unsigned int i, offset, index = 0;

	conversions++;
	if (conversion_error)
		return conversion_error;
	for_each_sgtable_dma_sg(table, sg, i) {
		for (offset = 0; offset < sg->length; offset += PAGE_SIZE) {
			assert(index < (unsigned int)max_pages);
			array[index++] = sg->address + offset;
		}
	}
	return 0;
}

static int ttm_pool_alloc(int *pool, struct ttm_tt *tt,
			  struct ttm_operation_ctx *ctx)
{
	assert(pool && tt && ctx);
	allocations++;
	return pool_error;
}

#include "production.inc"

int main(void)
{
	struct ttm_device device = { 0 };
	struct ttm_operation_ctx ctx = { 0 };
	struct scatterlist segments[2];
	struct sg_table table;
	struct ttm_tt tt;
	dma_addr_t guarded[6];

	for (unsigned int test = 0; test < 14; test++) {
		int expected;

		segments[0] = (struct scatterlist) { 16 * PAGE_SIZE, 3 * PAGE_SIZE, &segments[1] };
		segments[1] = (struct scatterlist) { 64 * PAGE_SIZE, PAGE_SIZE, NULL };
		table = (struct sg_table) { segments, 2, 4 };
		tt = (struct ttm_tt) { TTM_TT_FLAG_EXTERNAL, 4, &table, &guarded[1] };
		for (unsigned int j = 0; j < 6; j++)
			guarded[j] = UINT64_MAX;
		conversions = 0;
		allocations = 0;
		conversion_error = 0;
		pool_error = 0;
		switch (test) {
		case 1:
			tt.sg = NULL;
			break;
		case 2:
			table.sgl = NULL;
			break;
		case 3:
			tt.dma_address = NULL;
			break;
		case 4:
			tt.num_pages = 0;
			break;
		case 5:
			table.nents = 0;
			break;
		case 6:
			segments[1].length = 0;
			break;
		case 7:
			segments[1].address++;
			break;
		case 8:
			segments[1].length++;
			break;
		case 9:
			tt.num_pages = 5;
			break;
		case 10:
			tt.num_pages = 3;
			break;
		case 11:
			segments[0].length = UINT32_MAX & ~(PAGE_SIZE - 1);
			break;
		case 12:
			conversion_error = -EIO;
			break;
		case 13:
			conversion_error = -ENOMEM;
			break;
		}
		expected = test ? (conversion_error ? conversion_error : -EINVAL) : 0;

		assert(loonggpu_ttm_tt_populate(&device, &tt, &ctx) == expected);
		assert(!allocations && guarded[0] == UINT64_MAX && guarded[5] == UINT64_MAX);
		assert(conversions == (!test || test >= 12));
		if (!test) {
			assert(guarded[1] == 16 * PAGE_SIZE && guarded[2] == 17 * PAGE_SIZE);
			assert(guarded[3] == 18 * PAGE_SIZE && guarded[4] == 64 * PAGE_SIZE);
		} else {
			for (unsigned int j = 1; j <= 4; j++)
				assert(guarded[j] == UINT64_MAX);
		}
	}
	/* Local storage must continue to use the pool, including its errors. */
	tt.page_flags = 0;
	tt.sg = NULL;
	allocations = 0;
	conversions = 0;
	assert(!loonggpu_ttm_tt_populate(&device, &tt, &ctx));
	pool_error = -ENOMEM;
	assert(loonggpu_ttm_tt_populate(&device, &tt, &ctx) == -ENOMEM);
	assert(allocations == 2 && !conversions);
	puts("SG populate: coverage, invalid tables, helper errors and pool control PASS");
	return 0;
}
