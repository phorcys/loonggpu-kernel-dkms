// SPDX-License-Identifier: MIT
/* Real explicit bind helper; fake physical and DMA addresses deliberately differ. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef unsigned long long u64;
#define PAGE_SIZE 16384ULL
#define PFN_UP(size) (((size) + PAGE_SIZE - 1) / PAGE_SIZE)
#define rcu_access_pointer(p) (p)
#define TTM_PL_SYSTEM 0
#define TTM_PL_TT 1
#define TTM_PL_VRAM 2
#define LOONGGPU_PL_GART 3

struct ttm_tt {
	unsigned long num_pages;
	u64 *dma_address, *pages;
	void *sg;
	bool populated;
};

struct ttm_resource { int mem_type; u64 start; };

struct ttm_buffer_object {
	struct { u64 size; } base;
	struct ttm_tt *ttm;
	struct ttm_resource *resource;
};

struct loonggpu_device { struct { bool ready; void *bo, *active_bo; } gart; };

struct loonggpu_bo {
	struct ttm_buffer_object tbo;
	struct loonggpu_device *adev;
};

static struct loonggpu_device device;
static struct loonggpu_bo object;
static u64 dma[] = { 0x10000000, 0x20000000 };
static u64 physical[] = { 0x80000000, 0x90000000 };
static bool reserved;
static unsigned int locks, unlocks, binds;
static int reserve_error, bind_error;

static bool ttm_tt_is_populated(struct ttm_tt *tt) { return tt->populated; }

static int ttm_bo_reserve(struct ttm_buffer_object *bo, bool intr, bool nowait, void *ctx)
{
	assert(bo == &object.tbo && !intr && !nowait && !ctx && !reserved);
	locks++;
	if (reserve_error)
		return reserve_error;
	reserved = true;
	return 0;
}

static void ttm_bo_unreserve(struct ttm_buffer_object *bo)
{
	assert(bo == &object.tbo && reserved);
	unlocks++;
	reserved = false;
}

static u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo)
{
	assert(bo == &object && reserved && bo->tbo.resource->mem_type == LOONGGPU_PL_GART);
	return bo->tbo.resource->start * PAGE_SIZE;
}

static int loonggpu_gart_bind(struct loonggpu_device *dev, u64 offset,
			      unsigned int pages, u64 *addresses)
{
	assert(dev == &device && reserved && offset == 0x1000000);
	assert(pages == 2 && addresses == dma);
	assert(addresses[0] == 0x10000000 && addresses[1] == 0x20000000);
	binds++;
	return bind_error;
}

#include "production.inc"

int main(void)
{
	for (unsigned int storage = 0; storage < 2; storage++) {
		for (unsigned int test = 0; test < 14; test++) {
			struct ttm_resource mem = { .mem_type = LOONGGPU_PL_GART, .start = 0x400 };
			/* An opaque SG identity: binding must not dereference or remap it. */
			unsigned int sg_cookie = 0x12345678;
			struct ttm_tt tt = { .num_pages = 2, .dma_address = dma,
				.pages = storage ? NULL : physical,
				.sg = storage ? &sg_cookie : NULL, .populated = true };
			int ret, expected;

			device.gart.ready = true;
			device.gart.bo = &device;
			device.gart.active_bo = &device;
			object = (struct loonggpu_bo) {
				.adev = &device,
				.tbo = { .base.size = 2 * PAGE_SIZE, .ttm = &tt, .resource = &mem },
			};
			locks = 0;
			unlocks = 0;
			binds = 0;
			reserve_error = 0;
			bind_error = 0;
			switch (test) {
			case 1:
				device.gart.ready = false;
				device.gart.active_bo = NULL;
				break;
			case 2:
				device.gart.bo = NULL;
				device.gart.active_bo = NULL;
				break;
			case 3:
				reserve_error = -EDEADLK;
				break;
			case 4:
				object.tbo.resource = NULL;
				break;
			case 5:
				mem.mem_type = TTM_PL_SYSTEM;
				break;
			case 6:
				mem.mem_type = TTM_PL_VRAM;
				break;
			case 7:
				object.tbo.ttm = NULL;
				break;
			case 8:
				tt.populated = false;
				break;
			case 9:
				tt.dma_address = NULL;
				break;
			case 10:
				tt.num_pages = 0;
				break;
			case 11:
				tt.num_pages = 1;
				break;
			case 12:
				bind_error = -EIO;
				break;
			case 13:
				mem.mem_type = TTM_PL_TT;
				break;
			}
			expected = test ? -EINVAL : 0;
			if (test == 1 || test == 2)
				expected = -ENODEV;
			if (test == 3)
				expected = reserve_error;
			if (test == 12)
				expected = bind_error;
			ret = loonggpu_bo_bind_gart(&object);
			assert(ret == expected && !reserved);
			assert(binds == (!test || test == 12));
			assert(locks == (test != 1 && test != 2));
			assert(unlocks == (locks && !reserve_error));
			assert(sg_cookie == 0x12345678);
		}
	}
	puts("GART explicit bind: DMA address ownership, residency, locking and errors PASS");
	return 0;
}
