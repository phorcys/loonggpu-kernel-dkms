// SPDX-License-Identifier: MIT
/* Actual diagnostic copy over a cropped, tightly bounded synthetic BO. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned int u32;
typedef unsigned long long u64;
#define DMA_RESV_USAGE_WRITE 1
#define ttm_bo_type_sg 1
#define msecs_to_jiffies(n) (n)
struct drm_format_info { u32 cpp[4], format; };
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))

struct drm_framebuffer {
	u32 offsets[4], pitches[4];
	struct drm_format_info *format;
	void *obj[4];
	int refs;
};

struct drm_plane_state { struct drm_framebuffer *fb; u32 src_x, src_y, src_w, src_h; };
#include "plane-state.inc"
struct drm_plane { struct drm_plane_state *state; };

struct loonggpu_bo {
	struct { struct { void *resv; int refs; } base; int type; } tbo;
	size_t size;
	void *kptr;
	bool is_iomem;
};

struct loonggpu_scanout {
	struct drm_framebuffer *fb;
	struct loonggpu_bo *bo;
	u64 offset;
	u32 width, height;
};

struct loonggpu_display {
	unsigned int count;
	struct { struct drm_plane primary; } link[2];
};

struct loonggpu_device { struct loonggpu_display *display; int drm; };

struct iosys_map { void *vaddr; bool is_iomem; };
static bool reserved, mapped, backing_iomem, modeset_locked;
static void *backing;
static unsigned int maps, unmaps;
static int map_error, reserve_error, copies;
static long wait_result = 1;

static void drm_modeset_lock_all(void *drm)
{
	assert(!modeset_locked);
	modeset_locked = true;
}

static void drm_modeset_unlock_all(void *drm)
{
	assert(modeset_locked);
	modeset_locked = false;
}

static void drm_gem_object_get(void *obj)
{
	struct loonggpu_bo *bo = obj;

	assert(modeset_locked && bo->tbo.base.refs == 1);
	bo->tbo.base.refs++;
}

static void drm_framebuffer_get(struct drm_framebuffer *fb)
{
	assert(modeset_locked && fb->refs == 1);
	fb->refs++;
}

static u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo)
{
	assert(reserved && bo->tbo.base.refs == 2 && bo->size == 556);
	return 0x123000;
}

static void drm_gem_object_put(void *obj)
{
	struct loonggpu_bo *bo = obj;

	assert(bo->tbo.base.refs-- == 2 && !reserved && !mapped);
}

static void drm_framebuffer_put(struct drm_framebuffer *fb) { assert(fb->refs-- == 2); }

static int ttm_bo_reserve(void *bo, bool interruptible, bool no_wait, void *ctx)
{
	assert(!modeset_locked && !reserved && interruptible && !no_wait && !ctx);
	reserved = !reserve_error;
	return reserve_error;
}

static void ttm_bo_unreserve(void *bo)
{
	assert(reserved && !mapped);
	reserved = false;
}

static long dma_resv_wait_timeout(void *resv, int usage, bool intr, long timeout)
{
	assert(reserved && usage == DMA_RESV_USAGE_WRITE && intr && timeout == 1000);
	return wait_result;
}

static int drm_gem_ttm_vmap(void *obj, struct iosys_map *map)
{
	assert(reserved && obj && !mapped && !map->vaddr);
	if (map_error)
		return map_error;
	map->vaddr = backing;
	map->is_iomem = backing_iomem;
	mapped = true;
	maps++;
	return 0;
}

static void drm_gem_ttm_vunmap(void *obj, struct iosys_map *map)
{
	assert(reserved && obj && mapped && map->vaddr == backing);
	map->vaddr = NULL;
	mapped = false;
	unmaps++;
}

/* Core wrappers acquire the reservation; using them while reserved is a bug. */
static __attribute__((unused)) int
drm_gem_vmap(void *obj, struct iosys_map *map)
{
	int ret;

	assert(!reserved);
	reserved = true;
	ret = drm_gem_ttm_vmap(obj, map);
	reserved = false;
	return ret;
}

static __attribute__((unused)) void
drm_gem_vunmap(void *obj, struct iosys_map *map)
{
	assert(!reserved);
	reserved = true;
	drm_gem_ttm_vunmap(obj, map);
	reserved = false;
}

static void iosys_map_memcpy_from(void *dst, const struct iosys_map *map,
				  size_t offset, size_t size)
{
	assert(reserved && mapped && map->vaddr == backing);
	if (map->is_iomem)
		copies++;
	memcpy(dst, map->vaddr + offset, size);
}

#include "window-copy.inc"

int main(void)
{
	unsigned char source[800], stale[800], dest[513];
	struct loonggpu_bo bo = { .tbo.base.refs = 1, .kptr = stale, .size = 556 };
	struct loonggpu_bo unrelated = { .size = 0 };
	struct drm_format_info format = { .cpp = { 4 }, .format = 123 };
	struct drm_framebuffer fb = { .refs = 1, .format = &format,
		.offsets = { 16 }, .pitches = { 256 }, .obj = { &unrelated } };
	struct loonggpu_plane_state lg_state = { .base = {
		.fb = &fb, .src_x = 3 << 16, .src_y = 1 << 16,
		.src_w = 4 << 16, .src_h = 2 << 16 }, .scanout_bo = &bo };
	struct loonggpu_display display = { .count = 2 };
	struct loonggpu_device device = { .display = &display };
	u32 width, height, pitch, fourcc;
	u64 addr;
	size_t used;

	backing = source;
	memset(stale, 0xee, sizeof(stale));
	display.link[1].primary.state = &lg_state.base;
	assert(loonggpu_plane_fb_offset(&lg_state.base) == 284);
	assert(!loonggpu_display_scanout_geometry(&device, &width, &height,
						  &pitch, &addr, &fourcc));
	assert(width == 4 && height == 2 && pitch == 256 && fourcc == 123);
	assert(addr == 0x123000 + 284 && bo.tbo.base.refs == 1 && fb.refs == 1);
	memset(source, 0xcc, sizeof(source));
	memset(source + 284, 0x11, 16);
	memset(source + 540, 0x22, 16);
	for (int iomem = 0; iomem < 2; iomem++) {
		backing_iomem = iomem;
		bo.is_iomem = iomem;
		memset(dest, 0xaa, sizeof(dest));
		used = 0;
		assert(!loonggpu_display_scanout_copy(&device, dest, 512, &used));
		assert(used == 512 && dest[512] == 0xaa);
		for (unsigned int i = 0; i < 512; i++)
			assert(dest[i] == (i < 16 ? 0x11 : i >= 256 && i < 272 ? 0x22 : 0));
		assert(!reserved && !mapped && fb.refs == 1 && bo.tbo.base.refs == 1);
		assert(bo.kptr == stale && maps == unmaps);
	}
	assert(copies == 2 && maps == 2 && unmaps == 2);
	/* Failure never publishes a dump or touches the output buffer. */
	for (int failure = 0; failure < 8; failure++) {
		int expected[] = { -ENOSPC, -EINVAL, -EINTR, -ETIMEDOUT,
			-EINTR, -ENOMEM, -EINVAL, -EOPNOTSUPP };
		size_t capacity = failure == 0 ? 511 : 512;

		bo.tbo.type = failure == 7 ? ttm_bo_type_sg : 0;
		bo.size = failure == 1 ? 555 : 556;
		lg_state.base.src_y = (failure == 6 ? 3 : 1) << 16;
		reserve_error = failure == 2 ? -EINTR : 0;
		wait_result = failure == 3 ? 0 : failure == 4 ? -EINTR : 1;
		map_error = failure == 5 ? -ENOMEM : 0;
		memset(dest, 0xaa, sizeof(dest));
		used = 0;
		assert(loonggpu_display_scanout_copy(&device, dest, capacity, &used) ==
		       expected[failure]);
		assert(!used && !reserved && !mapped && fb.refs == 1 && bo.tbo.base.refs == 1);
		assert(bo.kptr == stale && maps == 2 && unmaps == 2);
		for (unsigned int i = 0; i < sizeof(dest); i++)
			assert(dest[i] == 0xaa);
	}
	/* No prepared target must not fall back to the unrelated source FB BO. */
	lg_state.scanout_bo = NULL;
	assert(loonggpu_display_scanout_copy(&device, dest, 512, &used) == -ENODATA);
	assert(!modeset_locked && bo.tbo.base.refs == 1 && fb.refs == 1);
	device.display = NULL;
	assert(loonggpu_display_scanout_geometry(&device, &width, &height,
						 &pitch, &addr, &fourcc) == -ENODATA);
	puts("Scanout snapshot: prepared BO refs, owned mapping, windows and errors PASS");
	return 0;
}
