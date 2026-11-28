// SPDX-License-Identifier: MIT
/* Real scanout callbacks and policy; TTM residency/fences are host shims. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>

#define TTM_PL_SYSTEM 0
#define TTM_PL_TT 1
#define TTM_PL_VRAM 2
#define LOONGGPU_GEM_DOMAIN_VRAM 1
#define LOONGGPU_GEM_DOMAIN_GTT 2
#define loonggpu_bo_from_obj(obj) ((struct loonggpu_bo *)(obj))
#define WARN_ON(condition) ((condition) ? (++warnings, true) : false)
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define GFP_KERNEL 0
#define ERR_PTR(e) ((void *)(long)(e))
#define PTR_ERR(p) ((int)(long)(p))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define to_loonggpu(dev) (dev)
#define kzalloc_obj(p) kzalloc(sizeof(p), GFP_KERNEL)
#define drm_dbg_kms(...) ((void)0)
struct dma_resv { bool held; };
struct drm_gem_object { struct dma_resv *resv; unsigned int refs; };
struct ttm_resource { unsigned int mem_type; };
enum ttm_bo_type { ttm_bo_type_device, ttm_bo_type_sg };
struct ttm_buffer_object {
	struct drm_gem_object base;
	struct ttm_resource *resource;
	enum ttm_bo_type type;
	unsigned int pin_count;
};

struct ttm_placement { unsigned int domain; };
struct loonggpu_bo { struct ttm_buffer_object tbo; struct ttm_placement placement; };
struct ttm_operation_ctx { bool interruptible, no_wait_gpu; };
struct drm_plane { void *dev; struct drm_plane_state *state; };
struct drm_framebuffer { struct drm_gem_object *obj[1]; unsigned int refs; };
struct drm_plane_state { struct drm_framebuffer *fb; void *fence; };
static struct loonggpu_bo bo;
static struct ttm_resource resource;
static struct dma_resv resv;
static struct drm_framebuffer fb;
static struct drm_plane plane;
static struct drm_plane_state *expected_state;
static bool alloc_fail;
static unsigned int allocations, frees;
static int reserve_error, validate_error, fence_error;
static unsigned int reserves, unreserves, validates, pins, unpins, fences, warnings;
static unsigned int moves, placements;
static int shadow_error;
static unsigned int shadow_creates, shadow_destroys;
struct loonggpu_dc_shadow { struct loonggpu_bo *bo; };
static struct loonggpu_bo shadow_bo;
static struct loonggpu_dc_shadow shadow = { .bo = &shadow_bo };
static const int explicit_fence;

static void dma_resv_assert_held(struct dma_resv *lock)
{
	assert(lock == &resv && lock->held);
}

static int ttm_bo_reserve(struct ttm_buffer_object *tbo, bool interruptible,
			  bool no_wait, void *ticket)
{
	assert(tbo == &bo.tbo && !resv.held && !no_wait && !ticket);
	reserves++;
	if (reserve_error)
		return reserve_error;
	resv.held = true;
	return 0;
}

static void ttm_bo_unreserve(struct ttm_buffer_object *tbo)
{
	dma_resv_assert_held(tbo->base.resv);
	resv.held = false;
	unreserves++;
}

static void loonggpu_bo_set_placement(struct loonggpu_bo *object,
				      unsigned int domain, unsigned int flags)
{
	assert(object == &bo &&
	       (domain == LOONGGPU_GEM_DOMAIN_GTT ||
		domain == LOONGGPU_GEM_DOMAIN_VRAM) && !flags);
	dma_resv_assert_held(bo.tbo.base.resv);
	object->placement.domain = domain;
	placements++;
}

static int ttm_bo_validate(struct ttm_buffer_object *tbo,
			   struct ttm_placement *placement,
			   struct ttm_operation_ctx *ctx)
{
	assert(tbo == &bo.tbo && placement == &bo.placement);
	assert(placement->domain == LOONGGPU_GEM_DOMAIN_GTT ||
	       placement->domain == LOONGGPU_GEM_DOMAIN_VRAM);
	assert(ctx->interruptible && !ctx->no_wait_gpu);
	dma_resv_assert_held(tbo->base.resv);
	validates++;
	if (validate_error)
		return validate_error;
	if (!tbo->resource ||
	    tbo->resource->mem_type !=
		(placement->domain == LOONGGPU_GEM_DOMAIN_VRAM ?
		 TTM_PL_VRAM : TTM_PL_TT)) {
		assert(!tbo->pin_count && tbo->type != ttm_bo_type_sg);
		moves++;
	}
	resource.mem_type = placement->domain == LOONGGPU_GEM_DOMAIN_VRAM ?
		TTM_PL_VRAM : TTM_PL_TT;
	tbo->resource = &resource;
	return 0;
}

static int loonggpu_bo_validate_vram(struct loonggpu_bo *object)
{
	assert(object == &bo && object->tbo.base.resv->held);
	if (object->tbo.type == ttm_bo_type_sg)
		return -EINVAL;
	if (object->tbo.pin_count &&
	    (!object->tbo.resource || object->tbo.resource->mem_type != TTM_PL_VRAM))
		return -EBUSY;
	loonggpu_bo_set_placement(object, LOONGGPU_GEM_DOMAIN_VRAM, 0);
	return ttm_bo_validate(&object->tbo, &object->placement,
				      &(struct ttm_operation_ctx) {
					 .interruptible = true,
					 .no_wait_gpu = false,
				      });
}

static int drm_gem_plane_helper_prepare_fb(struct drm_plane *p,
					   struct drm_plane_state *new_state)
{
	assert(p == &plane && new_state == expected_state);
	dma_resv_assert_held(&resv);
	if (bo.tbo.type != ttm_bo_type_sg) {
		assert(bo.tbo.resource);
		/* Unpinned BOs were just validated into VRAM; a pinned one is
		 * resident already and keeps the domain it had. */
		if (!bo.tbo.pin_count)
			assert(bo.tbo.resource->mem_type == TTM_PL_VRAM ||
			       bo.tbo.resource->mem_type == TTM_PL_TT);
		assert(validates || bo.tbo.pin_count ||
	       bo.tbo.resource->mem_type == TTM_PL_TT);
	}
	fences++;
	/* Core's explicit/implicit fence selection is outside this policy test. */
	return fence_error;
}

static void ttm_bo_pin(struct ttm_buffer_object *tbo)
{
	dma_resv_assert_held(tbo->base.resv);
	assert(tbo->resource);
	if (!tbo->pin_count)
		assert(tbo->resource->mem_type == TTM_PL_VRAM);
	assert(fences && !fence_error);
	tbo->pin_count++;
	pins++;
}

static void ttm_bo_unpin(struct ttm_buffer_object *tbo)
{
	dma_resv_assert_held(tbo->base.resv);
	assert(tbo->pin_count);
	tbo->pin_count--;
	unpins++;
}

static void drm_gem_object_get(struct drm_gem_object *obj)
{
	assert(obj == &bo.tbo.base && obj->refs);
	dma_resv_assert_held(obj->resv);
	obj->refs++;
}

static void drm_gem_object_put(struct drm_gem_object *obj)
{
	assert(obj == &bo.tbo.base && obj->refs > 1 && !resv.held);
	obj->refs--;
}

static int dma_resv_lock(struct dma_resv *lock, void *ctx)
{
	assert(lock == &resv && !lock->held && !ctx);
	lock->held = true;
	reserves++;
	return 0;
}

static void dma_resv_unlock(struct dma_resv *lock)
{
	dma_resv_assert_held(lock);
	lock->held = false;
	unreserves++;
}

static void *kzalloc(size_t size, int flags)
{
	if (alloc_fail)
		return NULL;
	allocations++;
	return calloc(1, size);
}

static void kfree(void *ptr)
{
	assert(ptr);
	frees++;
	free(ptr);
}

static void __drm_atomic_helper_plane_reset(struct drm_plane *p,
					    struct drm_plane_state *s)
{
	p->state = s;
}

static void __drm_atomic_helper_plane_duplicate_state(struct drm_plane *p,
						      struct drm_plane_state *s)
{
	*s = *p->state;
	s->fence = NULL;
	if (s->fb)
		s->fb->refs++;
}

static void __drm_atomic_helper_plane_destroy_state(struct drm_plane_state *s)
{
	if (s->fb) {
		assert(s->fb->refs);
		s->fb->refs--;
	}
}

/* Glue tests use scripted shadow ownership; dc-shadow.c exercises its internals. */
static struct loonggpu_dc_shadow *
loonggpu_dc_shadow_create(void *dev, struct drm_framebuffer *framebuffer)
{
	assert(!resv.held && fences && !fence_error && framebuffer == &fb);
	shadow_creates++;
	if (shadow_error)
		return ERR_PTR(shadow_error);
	shadow_bo.tbo.pin_count = 1;
	shadow_bo.tbo.base.refs = 1;
	return &shadow;
}

static struct loonggpu_bo *loonggpu_dc_shadow_bo(struct loonggpu_dc_shadow *s)
{
	assert(s == &shadow);
	return s->bo;
}

static void loonggpu_dc_shadow_destroy(struct loonggpu_dc_shadow *s)
{
	assert(s == &shadow && !resv.held);
	assert(s->bo->tbo.pin_count == 1 && s->bo->tbo.base.refs == 1);
	s->bo->tbo.pin_count = 0;
	s->bo->tbo.base.refs = 0;
	shadow_destroys++;
}

#include "production.inc"

static struct loonggpu_plane_state lg_state;

static void reset(int placement, unsigned int initial_pins, bool imported)
{
	resource.mem_type = placement;
	resv.held = false;
	bo = (struct loonggpu_bo) { .tbo = {
		.base = { .resv = &resv, .refs = 1 }, .resource = placement < 0 ? NULL : &resource,
		.type = imported ? ttm_bo_type_sg : ttm_bo_type_device,
		.pin_count = initial_pins,
	} };
	fb.obj[0] = &bo.tbo.base;
	lg_state = (struct loonggpu_plane_state) { .base = {
		.fb = &fb, .fence = (void *)&explicit_fence,
	} };
	fb.refs = 1;
	expected_state = &lg_state.base;
	reserve_error = 0;
	validate_error = 0;
	fence_error = 0;
	reserves = 0;
	unreserves = 0;
	validates = 0;
	pins = 0;
	unpins = 0;
	fences = 0;
	warnings = 0;
	moves = 0;
	placements = 0;
	shadow_error = -EOPNOTSUPP;
	shadow_creates = 0;
	shadow_destroys = 0;
}

int main(void)
{
	const int errors[] = { -ENOMEM, -ENOSPC, -EINTR, -EIO };
	struct drm_plane_state *copy;

	/* Direct scanout is only valid from physically addressable VRAM. */
	for (int placement = TTM_PL_VRAM; placement <= TTM_PL_VRAM; placement++) {
		for (unsigned int initial = 0; initial < 3; initial++) {
			struct loonggpu_plane_state second;
			int ret;

			reset(placement, initial, false);
			ret = loonggpu_plane_prepare_fb(&plane, &lg_state.base);
			assert(!resv.held && reserves == unreserves);
			if (initial && placement < 0) {
				/* A pinned object without a resource is not resident. */
				assert(ret == -EBUSY && bo.tbo.pin_count == initial);
				assert(!validates && !pins && !fences && !placements);
				continue;
			} else if (initial) {
				/* Pinned VRAM scanout remains resident; validation is a
				 * placement check and must not migrate it. */
				assert(!ret && bo.tbo.pin_count == initial + 1 && pins == 1);
				assert(validates == 1 && !moves && placements == 1);
				assert(fences == 1);
			} else {
				assert(!ret && bo.tbo.pin_count == 1 && pins == 1);
				assert(!moves);
				assert(validates == 1 && fences == 1);
			}
			assert(lg_state.base.fence == &explicit_fence);
			assert(lg_state.scanout_bo == &bo && bo.tbo.base.refs == 2);
			/* Distinct plane states sharing one BO own independent pins. */
			second = (struct loonggpu_plane_state) { .base = lg_state.base };

			expected_state = &second.base;
			assert(!loonggpu_plane_prepare_fb(&plane, &second.base));
			assert(bo.tbo.pin_count == initial + 2 && bo.tbo.base.refs == 3);
			/* Cleanup owns scanout, independently of the source FB pointer. */
			lg_state.base.fb = NULL;
			loonggpu_plane_cleanup_fb(&plane, &lg_state.base);
			assert(!lg_state.scanout_bo);
			assert(bo.tbo.pin_count == initial + 1 && bo.tbo.base.refs == 2);
			loonggpu_plane_cleanup_fb(&plane, &lg_state.base);
			assert(unpins == 1);
			loonggpu_plane_cleanup_fb(&plane, &second.base);
			assert(!second.scanout_bo && bo.tbo.base.refs == 1);
			assert(bo.tbo.pin_count == initial && unpins == 2);
			assert(!resv.held && reserves == unreserves && !warnings);
		}
		reset(placement, 0, true);
		assert(loonggpu_plane_prepare_fb(&plane, &lg_state.base) == -EOPNOTSUPP);
		assert(!pins && !validates && fences == 1 && !placements && !resv.held);
		assert(shadow_creates == 1 && !lg_state.shadow && !lg_state.scanout_bo);
		for (unsigned int error = 0; error < 4; error++) {
			reset(placement, 0, false);
			validate_error = errors[error];
			assert(loonggpu_plane_prepare_fb(&plane, &lg_state.base) == errors[error]);
			assert(validates == 1 && !pins && !fences && !resv.held);
			assert(reserves == unreserves);
		}
	}
	reset(TTM_PL_VRAM, 0, false);
	reserve_error = -EDEADLK;
	assert(loonggpu_plane_prepare_fb(&plane, &lg_state.base) == -EDEADLK);
	assert(!validates && !pins && !fences && !unreserves);
	reset(TTM_PL_VRAM, 0, false);
	fence_error = -ENOMEM;
	assert(loonggpu_plane_prepare_fb(&plane, &lg_state.base) == -ENOMEM);
	assert(!moves && fences == 1 && !pins && !resv.held);
	assert(reserves == unreserves);
	assert(!lg_state.scanout_bo && bo.tbo.base.refs == 1);
	loonggpu_plane_cleanup_fb(&plane, &lg_state.base);
	assert(!unpins);
	/* A rejected commit may retain the new placement, but owns no scanout pin. */
	assert(resource.mem_type == TTM_PL_VRAM && !bo.tbo.pin_count);
	reset(TTM_PL_VRAM, 0, false);
	lg_state.base.fb = NULL;
	assert(!loonggpu_plane_prepare_fb(&plane, &lg_state.base));
	loonggpu_plane_cleanup_fb(&plane, &lg_state.base);
	assert(!reserves && !validates && !pins && !unpins);
	reset(TTM_PL_TT, 0, true);
	shadow_error = 0;
	assert(!loonggpu_plane_prepare_fb(&plane, &lg_state.base));
	assert(lg_state.scanout_bo == &shadow_bo && lg_state.shadow == &shadow);
	assert(bo.tbo.base.refs == 1 && !bo.tbo.pin_count && !validates);
	assert(shadow_creates == 1 && !shadow_destroys);
	plane.state = &lg_state.base;
	copy = loonggpu_plane_duplicate_state(&plane);
	assert(copy && !to_loonggpu_plane_state(copy)->shadow &&
	       !to_loonggpu_plane_state(copy)->scanout_bo);
	loonggpu_plane_destroy_state(&plane, copy);
	assert(!shadow_destroys && fb.refs == 1);
	plane.state = NULL;
	loonggpu_plane_cleanup_fb(&plane, &lg_state.base);
	assert(!lg_state.shadow && !lg_state.scanout_bo && shadow_destroys == 1);
	loonggpu_plane_cleanup_fb(&plane, &lg_state.base);
	assert(shadow_destroys == 1);
	/* Native GTT scanout follows the same VRAM-shadow path as imported SG. */
	reset(TTM_PL_TT, 0, false);
	shadow_error = 0;
	assert(!loonggpu_plane_prepare_fb(&plane, &lg_state.base));
	assert(lg_state.scanout_bo == &shadow_bo && lg_state.shadow == &shadow);
	loonggpu_plane_cleanup_fb(&plane, &lg_state.base);
	assert(!lg_state.scanout_bo && shadow_destroys == 1);
	reset(TTM_PL_TT, 0, true);
	fence_error = -ENOMEM;
	assert(loonggpu_plane_prepare_fb(&plane, &lg_state.base) == -ENOMEM);
	assert(!shadow_creates && !lg_state.scanout_bo && !resv.held);
	/* Test-only/aborted duplicates must never inherit the active scanout pin. */
	reset(TTM_PL_VRAM, 0, false);
	loonggpu_plane_reset(&plane);
	assert(plane.state && !to_loonggpu_plane_state(plane.state)->scanout_bo);
	plane.state->fb = &fb;
	expected_state = plane.state;
	assert(!loonggpu_plane_prepare_fb(&plane, plane.state));
	copy = loonggpu_plane_duplicate_state(&plane);

	assert(copy && copy->fb == &fb && fb.refs == 2);
	assert(!to_loonggpu_plane_state(copy)->scanout_bo);
	assert(bo.tbo.base.refs == 2 && bo.tbo.pin_count == 1);
	loonggpu_plane_destroy_state(&plane, copy);
	assert(fb.refs == 1 && bo.tbo.base.refs == 2 && bo.tbo.pin_count == 1);
	alloc_fail = true;
	assert(!loonggpu_plane_duplicate_state(&plane));
	assert(fb.refs == 1 && bo.tbo.base.refs == 2 && bo.tbo.pin_count == 1);
	alloc_fail = false;

	/* Prepared duplicate: rollback must leave the currently scanning state held. */
	copy = loonggpu_plane_duplicate_state(&plane);
	expected_state = copy;
	assert(!loonggpu_plane_prepare_fb(&plane, copy));
	assert(bo.tbo.base.refs == 3 && bo.tbo.pin_count == 2);
	assert(loonggpu_plane_prepare_fb(&plane, copy) == -EINVAL);
	assert(warnings == 1 && bo.tbo.base.refs == 3 && bo.tbo.pin_count == 2);
	loonggpu_plane_cleanup_fb(&plane, copy);
	loonggpu_plane_destroy_state(&plane, copy);
	assert(fb.refs == 1 && bo.tbo.base.refs == 2 && bo.tbo.pin_count == 1);

	/* Final reset also releases an active state's ownership, after HW shutdown. */
	loonggpu_plane_reset(&plane);
	assert(!fb.refs && bo.tbo.base.refs == 1 && !bo.tbo.pin_count);
	assert(plane.state && !to_loonggpu_plane_state(plane.state)->scanout_bo);
	alloc_fail = true;
	loonggpu_plane_reset(&plane);
	assert(!plane.state && allocations == frees);
	alloc_fail = false;
	assert(!resv.held && reserves == unreserves);
	puts("Scanout state: residency, independent refs/pins, duplicate, rollback and reset PASS");
	return 0;
}
