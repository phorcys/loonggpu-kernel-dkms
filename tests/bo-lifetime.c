// SPDX-License-Identifier: MIT
/* Production BO lifetime against scripted GEM/TTM/PRIME ownership boundaries. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned long long u64;
typedef unsigned int u32;
#ifndef PAGE_SHIFT
#define PAGE_SHIFT 14
#endif
#define PAGE_SIZE (1ULL << PAGE_SHIFT)
#define LOONGGPU_PAGE_SIZE 16384ULL
#define ALIGN(x, a) align_u64(x, a)
#define max_t(type, a, b) ((type)max_u64(a, b))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define GFP_KERNEL 0
#define LOONGGPU_GEM_DOMAIN_GTT 2
#define to_loonggpu_bo(p) ((struct loonggpu_bo *)(p))
#define to_ttm_bo(p) ((struct ttm_buffer_object *)(p))

static u64 align_u64(u64 x, u64 a)
{
	return (x + a - 1) & ~(a - 1);
}

static u64 max_u64(u64 a, u64 b)
{
	return a > b ? a : b;
}

struct dma_resv { bool held; };

struct dma_buf { u64 size; struct dma_resv *resv; unsigned int refs; };

struct dma_buf_attachment { struct dma_buf *dmabuf; bool mapped, attached; };

struct sg_table { int unused; };

struct drm_device { int unused; };

struct ttm_device { int unused; };

struct ttm_placement { u32 domains, flags; };

struct drm_gem_object {
	const void *funcs;
	struct dma_buf_attachment *import_attach;
	struct dma_resv *resv;
	u64 size;
};

struct ttm_buffer_object {
	struct drm_gem_object base;
	struct ttm_device *bdev;
	struct sg_table *sg;
	struct { struct sg_table *sg; } *ttm;
	void (*destroy)(struct ttm_buffer_object *tbo);
};

struct loonggpu_device {
	struct drm_device drm;
	struct { struct ttm_device bdev; } ttm;
};

struct loonggpu_bo {
	struct ttm_buffer_object tbo;
	struct dma_buf *import_dmabuf;
	struct loonggpu_device *adev;
	u64 size;
	struct ttm_placement placement;
};

enum ttm_bo_type { ttm_bo_type_device, ttm_bo_type_sg };
static const int loonggpu_gem_object_funcs;
static struct loonggpu_device device;
static struct loonggpu_bo object;
static struct dma_resv external_resv;
static struct dma_buf dmabuf;
static struct dma_buf_attachment attachment;
static struct sg_table sg;
static bool allocation_failure, deferred, allocated, initialized, ttm_owned;
static bool queued, memory_released, freed, sg_object;
static int gem_error, ttm_error;
static unsigned int allocations, gem_releases, frees, unmaps, detaches, ttm_calls;
static unsigned int locks, unlocks;
static u64 expected_alignment;

static void *kzalloc(size_t size, int flags)
{
	assert(size == sizeof(object) && !allocated);
	allocations++;
	if (allocation_failure)
		return NULL;
	allocated = true;
	return &object;
}

static void kfree(void *ptr)
{
	assert(ptr == &object && allocated && !freed && !ttm_owned);
	assert(!initialized);
	freed = true;
	frees++;
}

static int drm_gem_object_init(struct drm_device *dev,
			       struct drm_gem_object *obj, u64 size)
{
	assert(dev == &device.drm && obj == &object.tbo.base && !freed);
	if (gem_error)
		return gem_error;
	obj->size = size;
	initialized = true;
	return 0;
}

static void drm_gem_object_release(struct drm_gem_object *obj)
{
	assert(obj == &object.tbo.base && initialized && !freed);
	assert(!ttm_owned);
	initialized = false;
	gem_releases++;
}

static void get_dma_buf(struct dma_buf *buf)
{
	assert(buf == &dmabuf && buf->refs);
	buf->refs++;
}

static void dma_buf_put(struct dma_buf *buf)
{
	assert(buf == &dmabuf && buf->refs && !external_resv.held);
	buf->refs--;
}

static void dma_resv_lock(struct dma_resv *resv, void *ctx)
{
	assert(resv == &external_resv && dmabuf.refs && !resv->held && !ctx);
	resv->held = true;
	locks++;
}

static void dma_resv_unlock(struct dma_resv *resv)
{
	assert(resv == &external_resv && dmabuf.refs && resv->held);
	resv->held = false;
	unlocks++;
}

static void release_attachment(void)
{
	assert(attachment.attached && attachment.mapped && !external_resv.held);
	attachment.mapped = false;
	attachment.attached = false;
	unmaps++;
	detaches++;
	dma_buf_put(&dmabuf);
}

static void drm_prime_gem_destroy(struct drm_gem_object *obj, struct sg_table *sgt)
{
	assert(obj == &object.tbo.base && obj->import_attach == &attachment);
	assert(memory_released && !ttm_owned && sgt == &sg);
	release_attachment();
}

static void loonggpu_bo_set_placement(struct loonggpu_bo *bo, u32 domains, u32 flags)
{
	assert(bo == &object && initialized && !freed);
	bo->placement.domains = domains;
	bo->placement.flags = flags;
}

/* TTM destroys backing storage before calling the driver's destructor. */
static void destroy_now(void)
{
	assert(allocated && initialized && ttm_owned && !freed);
	if (sg_object) {
		/* A failed import may already have lost its PRIME attachment. */
		assert(dmabuf.refs && object.tbo.base.resv == &external_resv);
		assert(!external_resv.held);
		if (!ttm_error)
			assert(attachment.attached && attachment.mapped);
	}
	memory_released = true;
	ttm_owned = false;
	object.tbo.destroy(&object.tbo);
}

static void ttm_bo_fini(struct ttm_buffer_object *tbo)
{
	assert(tbo == &object.tbo && ttm_owned && !freed && !queued);
	if (deferred || sg_object)
		queued = true;
	else
		destroy_now();
}

static int ttm_bo_init_validate(struct ttm_device *bdev,
				struct ttm_buffer_object *tbo, enum ttm_bo_type type,
				struct ttm_placement *placement, u64 alignment,
				bool interruptible, struct sg_table *sgt,
				struct dma_resv *resv,
				void (*destroy)(struct ttm_buffer_object *))
{
	assert(bdev == &device.ttm.bdev && tbo == &object.tbo);
	assert(initialized && !freed && !ttm_owned && !interruptible);
	assert(placement == &object.placement && alignment == expected_alignment);
	assert(tbo->base.funcs == &loonggpu_gem_object_funcs);
	sg_object = type == ttm_bo_type_sg;
	if (sg_object) {
		assert(resv == &external_resv && resv->held && sgt == &sg);
		assert(placement->domains == LOONGGPU_GEM_DOMAIN_GTT);
		/* PRIME transfers attachment ownership only after callback success. */
		assert(!tbo->base.import_attach);
	} else {
		assert(!resv && !sgt);
	}
	tbo->base.resv = resv;
	tbo->sg = sgt;
	tbo->destroy = destroy;
	ttm_owned = true;
	ttm_calls++;
	if (ttm_error)
		ttm_bo_fini(tbo);
	return ttm_error;
}

#include "production.inc"

static void reset(void)
{
	memset(&object, 0, sizeof(object));
	external_resv = (struct dma_resv) { 0 };
	dmabuf = (struct dma_buf) { .size = 16385, .resv = &external_resv, .refs = 2 };
	attachment = (struct dma_buf_attachment) {
		.dmabuf = &dmabuf, .mapped = true, .attached = true,
	};
	allocation_failure = false;
	deferred = false;
	allocated = false;
	initialized = false;
	ttm_owned = false;
	queued = false;
	memory_released = false;
	freed = false;
	sg_object = false;
	gem_error = 0;
	ttm_error = 0;
	allocations = 0;
	gem_releases = 0;
	frees = 0;
	unmaps = 0;
	detaches = 0;
	ttm_calls = 0;
	locks = 0;
	unlocks = 0;
	expected_alignment = LOONGGPU_PAGE_SIZE >> PAGE_SHIFT;
}

static void run_case(bool imported, unsigned int failure, bool delay)
{
	struct loonggpu_bo *bo;
	const int errors[] = { 0, -ENOMEM, -ENOMEM, -ENOSPC, -ENOMEM, -EINVAL };

	reset();
	allocation_failure = failure == 1;
	gem_error = failure == 2 ? errors[failure] : 0;
	ttm_error = failure >= 3 ? errors[failure] : 0;
	deferred = delay;
	if (imported)
		expected_alignment = 1;
	bo = imported ? loonggpu_bo_create_sg(&device, &attachment, &sg) :
		__loonggpu_bo_create(&device, 16385, 0, 1, 7);
	assert(allocations == 1 && locks == unlocks);
	if (failure) {
		assert(bo == ERR_PTR(errors[failure]));
		assert(ttm_calls == (failure >= 3));
		if (imported) {
			/* PRIME core unwinds, then userspace closes the exporter FD. */
			assert(!unmaps && !detaches);
			release_attachment();
			dma_buf_put(&dmabuf);
		}
	} else {
		assert(bo == &object && !freed && !gem_releases);
		assert(bo->size == (imported && PAGE_SHIFT == 12 ? 20480 : 32768));
		assert(bo->tbo.base.size == bo->size);
		if (imported) {
			/* Success-only ownership transfer by DRM PRIME core. */
			bo->tbo.base.import_attach = &attachment;
			dma_buf_put(&dmabuf);
		}
		loonggpu_gem_free_object(&bo->tbo.base);
	}
	if (queued) {
		assert(!freed && !gem_releases);
		if (imported && !failure)
			assert(!unmaps && attachment.mapped);
		destroy_now();
		queued = false;
	}
	assert(!ttm_owned && !initialized);
	assert(frees == (failure != 1));
	assert(gem_releases == (failure != 1 && failure != 2));
	if (imported)
		assert(!dmabuf.refs && unmaps == 1 && detaches == 1);
}

int main(void)
{
	for (unsigned int imported = 0; imported < 2; imported++)
		for (unsigned int failure = 0; failure < 6; failure++)
			for (unsigned int delay = 0; delay < 2; delay++)
				run_case(imported, failure, delay);

	/* Preserve ordinary BO alignment and placement contracts. */
	reset();
	expected_alignment = 65536 >> PAGE_SHIFT;
	assert(__loonggpu_bo_create(&device, 1, 65536, 3, 9) == &object);
	assert(object.size == 16384 && object.placement.domains == 3);
	assert(object.placement.flags == 9 && !locks);
	loonggpu_gem_free_object(&object.tbo.base);
	assert(frees == 1 && gem_releases == 1);
	/* Reject empty/wrapped imports before taking ownership or allocating. */
	for (unsigned int i = 0; i < 2; i++) {
		reset();
		dmabuf.size = i ? UINT64_MAX : 0;
		assert(loonggpu_bo_create_sg(&device, &attachment, &sg) == ERR_PTR(-EINVAL));
		assert(!allocations && !locks && dmabuf.refs == 2);
	}
	/* A one-CPU-page exporter must not acquire nonexistent GPU padding. */
	reset();
	dmabuf.size = PAGE_SIZE;
	expected_alignment = 1;
	assert(loonggpu_bo_create_sg(&device, &attachment, &sg) == &object);
	assert(object.size == PAGE_SIZE && object.tbo.base.size == PAGE_SIZE);
	object.tbo.base.import_attach = &attachment;
	dma_buf_put(&dmabuf);
	loonggpu_gem_free_object(&object.tbo.base);
	assert(queued);
	destroy_now();
	assert(!dmabuf.refs && frees == 1 && unmaps == 1 && detaches == 1);
	puts("BO lifetime: construction failures, delayed TTM teardown and PRIME ownership PASS");
	return 0;
}
