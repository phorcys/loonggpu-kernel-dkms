// SPDX-License-Identifier: MIT
/* Real shadow implementation; GEM, TTM, cache ownership and locks are shims. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;
#define PAGE_SIZE 16384
#define LOONGGPU_GEM_DOMAIN_VRAM 1
#define TTM_PL_TT 1
#define DMA_FROM_DEVICE 2
#define GFP_KERNEL 0
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define check_add_overflow(a, b, c) __builtin_add_overflow(a, b, c)
#define check_mul_overflow(a, b, c) __builtin_mul_overflow(a, b, c)
#define kzalloc_obj(p) allocate(sizeof(p), true)
#define kmalloc(n, flags) ((void)(flags), allocate(n, false))

struct dma_resv { bool held; };

struct dma_buf { size_t size; };

struct dma_buf_attachment { struct dma_buf *dmabuf; };

struct drm_gem_object {
	struct dma_resv *resv;
	struct dma_buf_attachment *import_attach;
	size_t size;
	int refs, maps;
};

enum ttm_bo_type { ttm_bo_type_device, ttm_bo_type_sg };
struct ttm_resource { unsigned int mem_type; };
struct ttm_buffer_object {
	struct drm_gem_object base;
	unsigned int pins;
	struct ttm_resource *resource;
	enum ttm_bo_type type;
};

struct loonggpu_bo {
	struct ttm_buffer_object tbo;
	size_t size;
	bool no_cpu_map, iomem;
	unsigned char bytes[129];
};

struct drm_format_info { u32 num_planes, cpp[1]; };

struct drm_framebuffer {
	struct drm_gem_object *obj[1];
	u32 width, height, pitches[1], offsets[1];
	struct drm_format_info *format;
};

struct loonggpu_device { int unused; };

struct iosys_map { void *vaddr; bool is_iomem; struct drm_gem_object *obj; };

static struct loonggpu_bo source;
static struct dma_resv src_resv;
static struct ttm_resource src_resource = { .mem_type = TTM_PL_TT };
static struct dma_buf dmabuf = { .size = 84 };
static struct dma_buf_attachment attach = { .dmabuf = &dmabuf };
static unsigned int allocations, buffers, alloc_calls, fail_alloc;
static unsigned int reads, writes, begins, ends, flushes;
static int create_error, validate_error, src_map_error, dst_map_error;
static int begin_error, end_error;
static bool producer_ready, cpu_access, dest_iomem;
static unsigned int dma_syncs;

static void *allocate(size_t size, bool zero)
{
	void *p;

	alloc_calls++;
	if (alloc_calls == fail_alloc)
		return NULL;
	p = malloc(size);
	assert(p);
	memset(p, zero ? 0 : 0xa5, size);
	allocations++;
	return p;
}

static void kfree(void *p)
{
	if (p) {
		assert(allocations);
		allocations--;
		free(p);
	}
}

static struct loonggpu_bo *loonggpu_bo_from_obj(struct drm_gem_object *obj)
{
	return (struct loonggpu_bo *)obj;
}

static void dma_resv_lock(struct dma_resv *resv, void *ctx)
{
	assert(!ctx && !resv->held);
	resv->held = true;
}

static void dma_resv_unlock(struct dma_resv *resv)
{
	assert(resv->held);
	resv->held = false;
}

static struct loonggpu_bo *loonggpu_bo_create(struct loonggpu_device *dev,
					      u64 size, u64 alignment, u32 domains)
{
	struct loonggpu_bo *bo;

	assert(!src_resv.held && size == 84 && alignment == PAGE_SIZE);
	assert(domains == LOONGGPU_GEM_DOMAIN_VRAM);
	if (create_error)
		return ERR_PTR(create_error);
	bo = calloc(1, sizeof(*bo));
	assert(bo);
	bo->tbo.base.resv = calloc(1, sizeof(struct dma_resv));
	assert(bo->tbo.base.resv);
	bo->size = 128;
	bo->tbo.base.size = 128;
	bo->tbo.base.refs = 1;
	bo->iomem = dest_iomem;
	memset(bo->bytes, 0xa5, sizeof(bo->bytes));
	buffers++;
	return bo;
}

static void drm_gem_object_get(struct drm_gem_object *obj)
{
	assert(obj->refs > 0);
	obj->refs++;
}

static void drm_gem_object_put(struct drm_gem_object *obj)
{
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(obj);

	assert(!obj->resv->held && obj->refs > 0);
	if (--obj->refs)
		return;
	assert(bo != &source && !obj->maps && !bo->tbo.pins);
	assert(bo->bytes[128] == 0xa5 && buffers);
	buffers--;
	free(obj->resv);
	free(bo);
}

static int loonggpu_bo_validate_vram(struct loonggpu_bo *bo)
{
	assert(bo != &source && bo->tbo.base.resv->held);
	return validate_error;
}

static void ttm_bo_pin(struct ttm_buffer_object *tbo)
{
	assert(tbo->base.resv->held);
	if (tbo == &source.tbo)
		assert(tbo->resource && tbo->resource->mem_type == TTM_PL_TT);
	tbo->pins++;
}

static void ttm_bo_unpin(struct ttm_buffer_object *tbo)
{
	assert(tbo->base.resv->held && tbo->pins == 1);
	tbo->pins--;
}

static void loonggpu_bo_dma_sync(struct loonggpu_bo *bo, int direction)
{
	assert(bo == &source && direction == DMA_FROM_DEVICE);
	dma_syncs++;
}

static int drm_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(obj);
	int ret = bo == &source ? src_map_error : dst_map_error;

	/* Match the core wrapper, including its non-recursive reservation. */
	dma_resv_lock(obj->resv, NULL);
	assert(obj->resv->held && !map->vaddr);
	if (ret) {
		dma_resv_unlock(obj->resv);
		return ret;
	}
	assert(bo == &source || bo->tbo.pins == 1);
	*map = (struct iosys_map) { bo->bytes, bo->iomem, obj };
	obj->maps++;
	dma_resv_unlock(obj->resv);
	return 0;
}

static bool iosys_map_is_set(const struct iosys_map *map) { return map->vaddr; }

static void drm_gem_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	dma_resv_lock(obj->resv, NULL);
	assert(obj->resv->held && obj->maps > 0 && map->obj == obj);
	obj->maps--;
	*map = (struct iosys_map) { 0 };
	dma_resv_unlock(obj->resv);
}

static void check_map(const struct iosys_map *map, size_t offset, size_t len)
{
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(map->obj);

	assert(map->vaddr == bo->bytes && map->is_iomem == bo->iomem);
	assert(map->obj->maps > 0 && offset <= bo->size && len <= bo->size - offset);
}

static void iosys_map_memset(struct iosys_map *map, size_t offset, int value, size_t len)
{
	assert(map->obj != &source.tbo.base && map->obj->resv->held);
	check_map(map, offset, len);
	memset(map->vaddr + offset, value, len);
}

static void iosys_map_memcpy_from(void *dst, const struct iosys_map *map,
				  size_t offset, size_t len)
{
	assert(map->obj == &source.tbo.base &&
	       (!source.tbo.base.import_attach || cpu_access) && producer_ready);
	assert(offset + len <= source.tbo.base.size);
	check_map(map, offset, len);
	memcpy(dst, map->vaddr + offset, len);
	reads++;
}

static void iosys_map_memcpy_to(struct iosys_map *map, size_t offset,
				const void *src, size_t len)
{
	assert(map->obj != &source.tbo.base && map->obj->resv->held &&
	       (!source.tbo.base.import_attach || cpu_access));
	check_map(map, offset, len);
	memcpy(map->vaddr + offset, src, len);
	writes++;
}

static u8 readback(struct iosys_map *map, size_t offset)
{
	assert(map->obj != &source.tbo.base && map->obj->resv->held);
	check_map(map, offset, 1);
	flushes++;
	return ((u8 *)map->vaddr)[offset];
}

#define iosys_map_rd(map, offset, type) readback(map, offset)
/* Host shims cannot prove hardware memory ordering. */
#define wmb() ((void)0)
/* The readback counter separately checks that the flush path ran. */
#define mb() ((void)0)

static int dma_buf_begin_cpu_access(struct dma_buf *buf, int direction)
{
	assert(buf == &dmabuf && direction == DMA_FROM_DEVICE);
	assert(!src_resv.held && producer_ready && !cpu_access);
	begins++;
	if (begin_error)
		return begin_error;
	cpu_access = true;
	return 0;
}

static int dma_buf_end_cpu_access(struct dma_buf *buf, int direction)
{
	assert(buf == &dmabuf && direction == DMA_FROM_DEVICE);
	assert(!src_resv.held && cpu_access);
	cpu_access = false;
	ends++;
	return end_error;
}

#include "production.inc"

static void check_clean(void)
{
	assert(!allocations && !buffers && !source.tbo.base.maps);
	assert(source.tbo.base.refs == 1 && !source.tbo.pins);
	assert(!src_resv.held && !cpu_access);
}

static void check_pixels(struct loonggpu_dc_shadow *shadow, bool blank)
{
	struct loonggpu_bo *bo = loonggpu_dc_shadow_bo(shadow);

	assert(bo != &source && bo->tbo.pins == 1 && bo->tbo.base.refs == 1);
	for (size_t i = 0; i < bo->size; i++) {
		bool pixel = i >= 8 && i < 84 && (i - 8) % 32 < 12;

		assert(bo->bytes[i] == (pixel && !blank ? source.bytes[i] : 0));
	}
	assert(bo->bytes[128] == 0xa5);
}

int main(void)
{
	struct drm_format_info format = { .num_planes = 1, .cpp = { 4 } };
	struct drm_framebuffer fb = { .obj = { &source.tbo.base },
		.width = 3, .height = 3, .pitches = { 32 }, .offsets = { 8 }, .format = &format };
	struct loonggpu_device dev = { 0 };
	struct loonggpu_dc_shadow *shadow, *second;
	u64 size;
	u8 old_frame[129];

	source.tbo.base = (struct drm_gem_object) {
		.resv = &src_resv, .import_attach = &attach, .size = 128, .refs = 1,
	};
	source.tbo.resource = &src_resource;
	source.tbo.type = ttm_bo_type_device;
	source.size = 128;
	assert(!loonggpu_dc_shadow_layout(&fb, &size) && size == 84);
	/* Exact exporter length, not the rounded GEM size, bounds CPU reads. */
	dmabuf.size = 83;
	assert(loonggpu_dc_shadow_layout(&fb, &size) == -EINVAL);
	dmabuf.size = 84;
	source.tbo.base.size = 83;
	assert(loonggpu_dc_shadow_layout(&fb, &size) == -EINVAL);
	source.tbo.base.size = 128;
	for (int error = 0; error < 7; error++) {
		struct drm_framebuffer invalid = fb;
		struct drm_format_info fmt = format;

		invalid.format = &fmt;
		switch (error) {
		case 0:
			invalid.width = 0;
			break;
		case 1:
			invalid.height = 0;
			break;
		case 2:
			invalid.pitches[0] = 11;
			break;
		case 3:
			invalid.offsets[0] = UINT32_MAX;
			break;
		case 4:
			invalid.height = UINT32_MAX;
			break;
		case 5:
			fmt.num_planes = 2;
			break;
		case 6:
			invalid.obj[0] = NULL;
			break;
		}
		assert(IS_ERR(loonggpu_dc_shadow_create(&dev, &invalid)));
		check_clean();
	}
	source.no_cpu_map = true;
	assert(PTR_ERR(loonggpu_dc_shadow_create(&dev, &fb)) == -EPERM);
	source.no_cpu_map = false;
	/* Every fallible preparation stage must unwind maps, pins and references. */
	for (int error = 1; error <= 6; error++) {
		alloc_calls = 0;
		fail_alloc = error <= 2 ? error : 0;
		create_error = error == 3 ? -ENOSPC : 0;
		validate_error = error == 4 ? -EBUSY : 0;
		dst_map_error = error == 5 ? -ENOMEM : 0;
		src_map_error = error == 6 ? -EIO : 0;
		shadow = loonggpu_dc_shadow_create(&dev, &fb);
		assert(PTR_ERR(shadow) == (error <= 2 ? -ENOMEM : error == 3 ? -ENOSPC :
			error == 4 ? -EBUSY : error == 5 ? -ENOMEM : -EIO));
		assert(!reads && !begins && !ends);
		check_clean();
	}
	fail_alloc = 0;
	create_error = 0;
	validate_error = 0;
	dst_map_error = 0;
	src_map_error = 0;
	for (int src_io = 0; src_io < 2; src_io++) {
		for (int dst_io = 0; dst_io < 2; dst_io++) {
			unsigned int old_begins = begins, old_reads = reads;

			source.iomem = src_io;
			dest_iomem = dst_io;
			producer_ready = false;
			memset(source.bytes, 0x19, sizeof(source.bytes));
			shadow = loonggpu_dc_shadow_create(&dev, &fb);
			assert(!IS_ERR(shadow) && begins == old_begins && reads == old_reads);
			check_pixels(shadow, true);
			/* Simulated producer finishes only after prepare returns. */
			for (size_t i = 0; i < sizeof(source.bytes); i++)
				source.bytes[i] = i + 1;
			producer_ready = true;
			assert(!loonggpu_dc_shadow_copy(shadow));
			assert(reads == old_reads + 3 && writes == reads &&
			       begins == old_begins + 1);
			check_pixels(shadow, false);
			memcpy(old_frame, shadow->bo->bytes, sizeof(old_frame));
			for (size_t i = 0; i < sizeof(source.bytes); i++)
				source.bytes[i] ^= 0x55;
			second = loonggpu_dc_shadow_create(&dev, &fb);
			assert(!IS_ERR(second) && second->bo != shadow->bo);
			begin_error = -EIO;
			old_reads = reads;
			assert(loonggpu_dc_shadow_copy(second) == -EIO);
			assert(reads == old_reads && !cpu_access);
			check_pixels(second, true);
			assert(!memcmp(old_frame, shadow->bo->bytes, sizeof(old_frame)));
			begin_error = 0;
			end_error = -EINTR;
			assert(loonggpu_dc_shadow_copy(second) == -EINTR);
			check_pixels(second, true);
			assert(!memcmp(old_frame, shadow->bo->bytes, sizeof(old_frame)));
			end_error = 0;
			assert(!loonggpu_dc_shadow_copy(second));
			check_pixels(second, false);
			loonggpu_dc_shadow_destroy(shadow);
			assert(source.tbo.base.refs == 2 && source.tbo.base.maps == 1);
			check_pixels(second, false);
			loonggpu_dc_shadow_destroy(second);
			check_clean();
		}
	}
	/* Native GTT sources have no dma-buf exporter, but remain pinned for the
	 * shadow lifetime so TTM cannot migrate the mapped source pages. */
	source.tbo.base.import_attach = NULL;
	producer_ready = true;
	shadow = loonggpu_dc_shadow_create(&dev, &fb);
	assert(!IS_ERR(shadow) && source.tbo.pins == 1);
	assert(!loonggpu_dc_shadow_copy(shadow));
	assert(begins == 16 && ends == 12);
	loonggpu_dc_shadow_destroy(shadow);
	check_clean();
	assert(begins == 16 && ends == 12 && flushes == 17 && dma_syncs == 13);
	assert(!loonggpu_dc_shadow_copy(NULL));
	loonggpu_dc_shadow_destroy(NULL);
	puts("DC shadow: bounds, rollback, deferred copy, IO maps and blank failure PASS");
	return 0;
}
