// SPDX-License-Identifier: MIT
/* Real fbdev framebuffer destructor and BO unpin with scripted reservation. */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#define ERESTARTSYS 512
struct drm_gem_object { int refs; };
struct ttm_buffer_object { struct drm_gem_object base; unsigned int pin_count; };
struct loonggpu_bo { struct ttm_buffer_object tbo; bool mapped; };
struct drm_framebuffer { struct drm_gem_object *obj[1]; };
static struct loonggpu_bo object;
static bool reserved, contended, signal_pending;
static unsigned int reserves, unpins, unmaps, destroys, warnings;
#define WARN_ON_ONCE(condition) ((condition) ? ++warnings : 0)

static int ttm_bo_reserve(struct ttm_buffer_object *tbo, bool interruptible,
			  bool no_wait, void *ticket)
{
	assert(tbo == &object.tbo && !reserved && !no_wait && !ticket);
	reserves++;
	if (contended && signal_pending && interruptible)
		return -ERESTARTSYS;
	reserved = true;
	return 0;
}

static void ttm_bo_unreserve(struct ttm_buffer_object *tbo)
{
	assert(tbo == &object.tbo && reserved);
	reserved = false;
}

static void ttm_bo_unpin(struct ttm_buffer_object *tbo)
{
	assert(tbo == &object.tbo && reserved && tbo->pin_count);
	tbo->pin_count--;
	unpins++;
}

static struct loonggpu_bo *loonggpu_bo_from_obj(struct drm_gem_object *obj)
{
	assert(obj == &object.tbo.base);
	return &object;
}

static void loonggpu_bo_kunmap(struct loonggpu_bo *bo)
{
	assert(bo == &object && bo->mapped && bo->tbo.pin_count);
	bo->mapped = false;
	unmaps++;
}

static void drm_gem_fb_destroy(struct drm_framebuffer *fb)
{
	assert(!reserved);
	if (fb->obj[0]) {
		assert(!object.mapped && !object.tbo.pin_count);
		assert(object.tbo.base.refs == 1);
		object.tbo.base.refs--;
	}
	destroys++;
}

#include "fbdev-lifetime.inc"

int main(void)
{
	struct drm_framebuffer fb = { .obj = { &object.tbo.base } };

	for (int busy = 0; busy < 2; busy++) {
		for (int signal = 0; signal < 2; signal++) {
			object = (struct loonggpu_bo) {
				.tbo = { .base.refs = 1, .pin_count = 1 }, .mapped = true,
			};
			contended = busy;
			signal_pending = signal;
			loonggpu_fbdev_fb_destroy(&fb);
			assert(!object.tbo.base.refs && !object.tbo.pin_count);
			assert(!object.mapped && !reserved && !warnings);
		}
	}
	assert(reserves == 4 && unpins == 4 && unmaps == 4 && destroys == 4);
	/* Conditional kernel pins may be absent; a shared BO loses only one pin. */
	assert(!loonggpu_bo_unpin(NULL));
	assert(reserves == 4);
	assert(!loonggpu_bo_unpin(&object));
	assert(reserves == 5 && unpins == 4 && !reserved);
	object.tbo.pin_count = 2;
	assert(!loonggpu_bo_unpin(&object));
	assert(object.tbo.pin_count == 1 && unpins == 5 && !reserved);
	fb.obj[0] = NULL;
	loonggpu_fbdev_fb_destroy(&fb);
	assert(destroys == 5 && unmaps == 4);
	puts("Fbdev: unmap/unpin/final release, pending signal and conditional pins PASS");
	return 0;
}
