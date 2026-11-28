// SPDX-License-Identifier: MIT
/* Actual export hooks/table; reservation, migration, SG allocation are shims. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TTM_PL_SYSTEM 0
#define TTM_PL_TT 1
#define TTM_PL_VRAM 2
#define PFN_UP(size) (((size) + 16383) >> 14)
#define ERR_PTR(error) ((void *)(intptr_t)(error))
#define to_ttm_bo(obj) ((struct ttm_buffer_object *)(obj))
#define loonggpu_bo_from_obj(obj) ((struct loonggpu_bo *)(obj))
struct page { int unused; };
struct dma_resv { bool held; };
struct drm_gem_object { struct dma_resv *resv; unsigned long size; void *dev; };
struct ttm_resource { unsigned int mem_type; };
struct ttm_tt { struct page **pages; unsigned int num_pages; bool populated; };
struct ttm_buffer_object {
	struct drm_gem_object base;
	struct ttm_resource *resource;
	struct ttm_tt *ttm;
	unsigned int pin_count;
};

struct loonggpu_bo { struct ttm_buffer_object tbo; };
struct sg_table { struct page **pages; unsigned int count; };
struct drm_gem_object_funcs {
	int (*pin)(struct drm_gem_object *obj);
	void (*unpin)(struct drm_gem_object *obj);
	struct sg_table *(*get_sg_table)(struct drm_gem_object *obj);
	void *free, *vmap, *vunmap, *mmap;
};

/* Unrelated entries retained so the real callback table is compiled too. */
#define loonggpu_gem_free_object NULL
#define loonggpu_gem_vmap NULL
#define loonggpu_gem_vunmap NULL
#define loonggpu_gem_object_mmap NULL
static struct loonggpu_bo bo;
static struct ttm_resource resource;
static struct ttm_tt tt;
static struct dma_resv resv;
static struct page pages[2];
static struct page *page_array[2] = { &pages[0], &pages[1] };
static struct sg_table sg;
static unsigned int validations, pins, unpins, sg_calls;
static int validation_error, sg_error;
static bool repair_backing;

static void dma_resv_assert_held(struct dma_resv *lock)
{
	assert(lock == &resv && lock->held);
}

static bool ttm_tt_is_populated(struct ttm_tt *backing)
{
	return backing->populated;
}

static int loonggpu_bo_validate_gtt(struct loonggpu_bo *object)
{
	assert(object == &bo && !bo.tbo.pin_count);
	dma_resv_assert_held(bo.tbo.base.resv);
	validations++;
	if (validation_error)
		return validation_error;
	if (repair_backing) {
		resource.mem_type = TTM_PL_TT;
		bo.tbo.resource = &resource;
		bo.tbo.ttm = &tt;
		tt.pages = page_array;
		tt.num_pages = 2;
		tt.populated = true;
	}
	return 0;
}

static void ttm_bo_pin(struct ttm_buffer_object *tbo)
{
	dma_resv_assert_held(tbo->base.resv);
	assert(tbo == &bo.tbo && resource.mem_type == TTM_PL_TT);
	tbo->pin_count++;
	pins++;
}

static void ttm_bo_unpin(struct ttm_buffer_object *tbo)
{
	dma_resv_assert_held(tbo->base.resv);
	assert(tbo == &bo.tbo && tbo->pin_count);
	tbo->pin_count--;
	unpins++;
}

static struct sg_table *drm_prime_pages_to_sg(void *dev, struct page **array,
					      unsigned int count)
{
	dma_resv_assert_held(&resv);
	assert(bo.tbo.pin_count && resource.mem_type == TTM_PL_TT);
	assert(array == page_array && count == 2 && tt.populated);
	sg_calls++;
	if (sg_error)
		return ERR_PTR(sg_error);
	sg = (struct sg_table) { .pages = array, .count = count };
	return &sg;
}

#include "production.inc"

/* Standard PRIME core's lock-and-callback protocol, no real dma-buf. */
static int attach(void)
{
	int ret;

	assert(!resv.held);
	assert(loonggpu_gem_object_funcs.pin);
	resv.held = true;
	ret = loonggpu_gem_object_funcs.pin(&bo.tbo.base);
	resv.held = false;
	return ret;
}

static void detach(void)
{
	assert(!resv.held);
	assert(loonggpu_gem_object_funcs.unpin);
	resv.held = true;
	loonggpu_gem_object_funcs.unpin(&bo.tbo.base);
	resv.held = false;
}

static struct sg_table *map(void)
{
	struct sg_table *result;

	assert(!resv.held);
	resv.held = true;
	result = loonggpu_gem_object_funcs.get_sg_table(&bo.tbo.base);
	resv.held = false;
	return result;
}

static bool try_evict(void)
{
	assert(!resv.held);
	if (bo.tbo.pin_count)
		return false;
	resource.mem_type = TTM_PL_SYSTEM;
	tt.populated = false;
	return true;
}

static void reset(unsigned int placement, unsigned int initial_pins)
{
	resource = (struct ttm_resource) { .mem_type = placement };
	tt = (struct ttm_tt) { .pages = page_array, .num_pages = 2, .populated = true };
	bo = (struct loonggpu_bo) { .tbo = {
		.base = { .size = 32768, .resv = &resv },
		.resource = &resource, .ttm = &tt, .pin_count = initial_pins,
	} };
	resv.held = false;
	validations = 0;
	pins = 0;
	unpins = 0;
	sg_calls = 0;
	validation_error = 0;
	sg_error = 0;
	repair_backing = true;
}

int main(void)
{
	const int errors[] = { -ENOMEM, -ENOSPC, -EINTR, -EIO };

	/* Each attachment owns a pin; a pre-existing VM pin remains owned by VM. */
	for (unsigned int initial = 0; initial < 3; initial++) {
		reset(TTM_PL_TT, initial);
		assert(!attach() && !attach());
		assert(bo.tbo.pin_count == initial + 2 && pins == 2);
		assert(validations == (initial == 0));
		assert(map() == &sg && !try_evict());
		detach();
		assert(bo.tbo.pin_count == initial + 1 && !try_evict());
		assert(map()->pages == page_array);
		detach();
		assert(bo.tbo.pin_count == initial && unpins == 2);
		assert(try_evict() == (initial == 0));
	}

	for (unsigned int placement = 0; placement < 3; placement++) {
		reset(placement, 0);
		assert(!attach() && validations == 1 && bo.tbo.pin_count == 1);
		assert(map() == &sg);
		detach();
		assert(try_evict());
		for (unsigned int error = 0; error < 4; error++) {
			reset(placement, 0);
			validation_error = errors[error];
			assert(attach() == errors[error]);
			assert(!pins && !bo.tbo.pin_count && !sg_calls);
		}
	}

	for (unsigned int placement = 0; placement < 3; placement++) {
		if (placement == TTM_PL_TT)
			continue;
		reset(placement, 1);
		assert(attach() == -EBUSY && bo.tbo.pin_count == 1);
		assert(!validations && !pins && !unpins);
		/* Leftover TT pages in VRAM must never become a stale export. */
		assert(map() == ERR_PTR(-EOPNOTSUPP) && !sg_calls);
	}

	/* Reject incomplete/mismatched backing even if validation reports success. */
	for (unsigned int defect = 0; defect < 6; defect++) {
		reset(TTM_PL_TT, 0);
		repair_backing = false;
		switch (defect) {
		case 0:
			bo.tbo.resource = NULL;
			break;
		case 1:
			bo.tbo.ttm = NULL;
			break;
		case 2:
			tt.pages = NULL;
			break;
		case 3:
			tt.num_pages = 1;
			break;
		case 4:
			tt.num_pages = 3;
			break;
		case 5:
			tt.populated = false;
			break;
		}
		assert(attach() == -EOPNOTSUPP && !pins);
		assert(map() == ERR_PTR(-EOPNOTSUPP) && !sg_calls);
	}

	reset(TTM_PL_TT, 0);
	assert(map() == ERR_PTR(-EOPNOTSUPP) && !sg_calls);
	assert(!attach());
	sg_error = -ENOMEM;
	assert(map() == ERR_PTR(-ENOMEM));
	detach();
	assert(!bo.tbo.pin_count && pins == 1 && unpins == 1);
	puts("PRIME export: placement, attachment pins, stale pages and failure cleanup PASS");
	return 0;
}
