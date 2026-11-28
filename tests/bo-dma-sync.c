// SPDX-License-Identifier: MIT
/* DMA API boundary model; production BO, upstream TTM map and SG wrappers. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define PAGE_SIZE 16384
#define TTM_TT_FLAG_EXTERNAL 1
#define dev_dbg(...) ((void)0)
enum dma_data_direction { DMA_BIDIRECTIONAL, DMA_TO_DEVICE, DMA_FROM_DEVICE };
typedef uint64_t dma_addr_t;
struct device { int unused; };
struct page { uintptr_t private; };
struct ttm_pool { struct device *dev; };
struct ttm_pool_dma { dma_addr_t addr; };
static bool ttm_pool_uses_dma_alloc(struct ttm_pool *pool) { return false; }
static bool dma_mapping_error(struct device *dev, dma_addr_t addr) { return false; }
struct scatterlist { int unused; };
struct sg_table { struct scatterlist *sgl; unsigned nents, orig_nents; };
struct ttm_tt {
	void *pages;
	uint64_t *dma_address;
	unsigned num_pages, page_flags;
	struct sg_table *sg;
};
struct ttm_buffer_object { struct ttm_tt *ttm; };
struct loonggpu_device { struct { struct device *dev; } drm; };
struct loonggpu_bo { struct ttm_buffer_object tbo; struct loonggpu_device *adev; };

static struct device dev;
static struct scatterlist sg;
static unsigned singles, sgs, mappings;
static enum dma_data_direction mapped_direction[3];
static bool external, cpu;
static uint64_t addresses[] = { 0x100000000ULL, 0x100004000ULL, 0x200000000ULL };

/* Execute the real upstream TTM mapper; record its mapping contract instead
 * of inferring a direction from whether the driver calls CPU/device sync. */
static dma_addr_t dma_map_page(struct device *d, struct page *p, size_t offset,
                               size_t size, enum dma_data_direction dir)
{
	assert(d == &dev && !offset && size == PAGE_SIZE && mappings < 3);
	mapped_direction[mappings] = dir;
	return addresses[mappings++];
}

static void single(struct device *d, uint64_t addr, size_t size,
		   enum dma_data_direction dir, bool for_cpu)
{
	assert(!external); /* Imported SG mappings must retain their mapping API. */
	assert(d == &dev && for_cpu == cpu && size == PAGE_SIZE);
	assert(singles < 3 && addr == addresses[singles]);
	/* Linux check_sync permits narrower sync on a bidirectional mapping.
	 * The driver still must select the correct CPU/device handoff. */
	assert(mapped_direction[singles] == DMA_BIDIRECTIONAL ||
	       dir == mapped_direction[singles]);
	assert(dir == (cpu ? DMA_FROM_DEVICE : DMA_TO_DEVICE));
	singles++;
}
static void dma_sync_single_for_cpu(struct device *d, uint64_t a, size_t s,
				   enum dma_data_direction dir)
{ single(d, a, s, dir, true); }
static void dma_sync_single_for_device(struct device *d, uint64_t a, size_t s,
				      enum dma_data_direction dir)
{ single(d, a, s, dir, false); }
static void scatter(struct device *d, struct scatterlist *s, unsigned n,
		    enum dma_data_direction dir, bool for_cpu)
{
	assert(external && d == &dev && s == &sg && for_cpu == cpu);
	/* Three original entries coalesced to one DMA segment by the mapper. */
	assert(n == 3 && dir == DMA_BIDIRECTIONAL && !sgs && !singles);
	sgs++;
}
static void dma_sync_sg_for_cpu(struct device *d, struct scatterlist *s,
			      unsigned n, enum dma_data_direction dir)
{ scatter(d, s, n, dir, true); }
static void dma_sync_sg_for_device(struct device *d, struct scatterlist *s,
				 unsigned n, enum dma_data_direction dir)
{ scatter(d, s, n, dir, false); }

#include "production.inc"

int main(void)
{
	struct loonggpu_device adev = { .drm.dev = &dev };
	struct ttm_pool pool = {.dev = &dev};
	struct page page = {0};
	for (unsigned i = 0; i < 3; i++) {
		dma_addr_t addr;
		assert(!ttm_pool_map(&pool, 0, &page, &addr));
		assert(addr == addresses[i] && mapped_direction[i] == DMA_BIDIRECTIONAL);
	}
	struct sg_table table = { .sgl = &sg, .nents = 1, .orig_nents = 3 };
	struct ttm_tt tt = { .dma_address = addresses, .num_pages = 3 };
	struct loonggpu_bo bo = { .tbo.ttm = &tt, .adev = &adev };
	for (unsigned direction = 0; direction < 2; direction++) {
		cpu = direction;
		enum dma_data_direction dir = cpu ? DMA_FROM_DEVICE : DMA_TO_DEVICE;
		for (unsigned pages = 0; pages < 2; pages++) {
			tt.pages = pages ? &tt : NULL;
			tt.sg = &table;
			tt.page_flags = TTM_TT_FLAG_EXTERNAL;
			external = true;
			singles = sgs = 0;
			loonggpu_bo_dma_sync(&bo, dir);
			assert(sgs == 1 && singles == 0);
		}
		/* Native partial-page sync continues to use each published bus address. */
		external = false;
		tt.page_flags = 0;
		tt.sg = NULL;
		singles = sgs = 0;
		loonggpu_bo_dma_sync(&bo, dir);
		assert(singles == 3 && sgs == 0);
		tt.dma_address = NULL;
		singles = sgs = 0;
		loonggpu_bo_dma_sync(&bo, dir);
		assert(!singles && !sgs);
		bo.tbo.ttm = NULL;
		loonggpu_bo_dma_sync(&bo, dir);
		assert(!singles && !sgs);
		bo.tbo.ttm = &tt;
		tt.dma_address = addresses;
	}
	puts("PASS: imported merged SG CPU/device sync, native TTM mapping directions/bus pages and absent storage");
	return 0;
}
