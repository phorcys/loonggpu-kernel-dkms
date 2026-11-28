// SPDX-License-Identifier: MIT
/* Production move callback with a TTM multihop model and GART reuse oracle. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned long long u64;
#define PAGE_SHIFT 14
#define PAGE_SIZE 16384
#define TTM_PL_SYSTEM 0
#define TTM_PL_TT 1
#define TTM_PL_VRAM 2
#define LOONGGPU_PL_GART 3
#define TTM_PL_FLAG_TEMPORARY 8
#ifndef EMULTIHOP
#define EMULTIHOP 72
#endif
#define drm_dbg(dev, ...) ((void)(dev))
typedef unsigned long long atomic64_t;
static inline u64 atomic64_inc_return(atomic64_t *p) { return ++*p; }
struct loonggpu_device { int unused; atomic64_t bo_move_seq; };

struct ttm_resource {
	unsigned int mem_type;
	unsigned long start, size;
	unsigned int content;
	bool freed;
};

struct ttm_place { unsigned long fpfn, lpfn; unsigned int mem_type, flags; };

struct ttm_operation_ctx { int unused; };

struct ttm_tt { unsigned int num_pages; u64 *dma_address; unsigned int content; };

struct drm_gem_object {
	struct loonggpu_device *dev;
	struct { bool lock; } gpuva;
};

struct ttm_buffer_object {
	struct drm_gem_object base;
	struct ttm_resource *resource;
	struct ttm_tt *ttm;
	unsigned int pin_count;
};

static struct { u64 move_seq; } object;
#define loonggpu_bo_from_obj(gem) ((void)(gem), &object)

static void mutex_lock(bool *lock)
{
	assert(!*lock);
	*lock = true;
}

static void mutex_unlock(bool *lock)
{
	assert(*lock);
	*lock = false;
}

static void drm_gpuvm_bo_gem_evict(struct drm_gem_object *obj, bool evict)
{
	assert(obj->gpuva.lock && evict);
}

static struct loonggpu_device device;
static bool mapped[64];
static int wait_error, bind_error, copy_error;
static unsigned int waits, binds, unbinds, copies, frees, delays;
static unsigned int loonggpu_bo_destroy_wait_ms;
static bool atomic_context, irq_off;

static struct loonggpu_device *to_loonggpu(struct loonggpu_device *dev) { return dev; }

static bool in_atomic(void) { return atomic_context; }

static bool irqs_disabled(void) { return irq_off; }

static void msleep(unsigned int ms) { assert(ms == loonggpu_bo_destroy_wait_ms); delays++; }

static int ttm_bo_wait_ctx(struct ttm_buffer_object *bo, struct ttm_operation_ctx *ctx)
{
	assert(bo && ctx);
	waits++;
	return wait_error;
}

static int loonggpu_gart_bind(struct loonggpu_device *dev, u64 offset,
			      unsigned int pages, u64 *addresses)
{
	unsigned int start = offset >> PAGE_SHIFT;

	assert(dev == &device && addresses && pages == 2 && start + pages <= 64);
	binds++;
	if (bind_error)
		return bind_error;
	for (unsigned int i = 0; i < pages; i++) {
		assert(!mapped[start + i]);
		mapped[start + i] = true;
	}
	return 0;
}

static void loonggpu_gart_unbind(struct loonggpu_device *dev, u64 offset,
				 unsigned int pages)
{
	unsigned int start = offset >> PAGE_SHIFT;

	assert(dev == &device && pages == 2 && start + pages <= 64);
	unbinds++;
	for (unsigned int i = 0; i < pages; i++)
		mapped[start + i] = false;
}

static void ttm_resource_free(struct ttm_buffer_object *bo, struct ttm_resource **res)
{
	struct ttm_resource *mem = *res;

	assert(bo);
	if (!mem)
		return;
	assert(!mem->freed);
	if (mem->mem_type == LOONGGPU_PL_GART)
		for (unsigned int i = 0; i < 2; i++)
			assert(!mapped[mem->start + i]);
	mem->freed = true;
	*res = NULL;
	frees++;
}

static void ttm_bo_assign_mem(struct ttm_buffer_object *bo, struct ttm_resource *mem)
{
	assert(!bo->resource && !mem->freed);
	if (mem->mem_type == LOONGGPU_PL_GART)
		assert(mapped[mem->start] && mapped[mem->start + 1]);
	if (mem->mem_type != TTM_PL_VRAM)
		mem->content = bo->ttm->content;
	bo->resource = mem;
}

static void ttm_bo_move_null(struct ttm_buffer_object *bo, struct ttm_resource *mem)
{
	/* TT and SYSTEM share the same pages; model their payload alias. */
	if (bo->resource)
		mem->content = bo->resource->content;
	ttm_resource_free(bo, &bo->resource);
	ttm_bo_assign_mem(bo, mem);
}

static int ttm_bo_move_memcpy(struct ttm_buffer_object *bo,
			      struct ttm_operation_ctx *ctx, struct ttm_resource *mem)
{
	assert(ctx && bo->resource && !bo->resource->freed);
	copies++;
	if (copy_error)
		return copy_error;
	mem->content = bo->resource->content;
	if (mem->mem_type != TTM_PL_VRAM)
		bo->ttm->content = mem->content;
	/* Like the core helper, this releases the old resource before returning. */
	ttm_resource_free(bo, &bo->resource);
	ttm_bo_assign_mem(bo, mem);
	return 0;
}

#include "production.inc"

static void run_case(int old_type, unsigned int new_type, unsigned int failure)
{
	struct ttm_resource old = { .mem_type = old_type, .start = 4, .size = 2 * PAGE_SIZE,
		.content = 0xfeedcafe };
	struct ttm_resource dst = { .mem_type = new_type, .start = 20, .size = 2 * PAGE_SIZE };
	struct ttm_resource temp = { .mem_type = TTM_PL_SYSTEM, .size = 2 * PAGE_SIZE };
	u64 addresses[] = { 0x100000, 0x200000 };
	struct ttm_tt tt = { .num_pages = 2, .dma_address = addresses,
		.content = old_type == TTM_PL_VRAM ? 0 : 0xfeedcafe };
	struct ttm_buffer_object bo = { .base.dev = &device, .ttm = &tt,
		.resource = old_type < 0 ? NULL : &old };
	struct ttm_operation_ctx ctx = { 0 };
	struct ttm_place hop = { .fpfn = 99, .lpfn = 99, .flags = 99 };
	int ret;

	memset(mapped, 0, sizeof(mapped));
	if (old_type == LOONGGPU_PL_GART) {
		mapped[4] = true;
		mapped[5] = true;
	}
	waits = 0;
	binds = 0;
	unbinds = 0;
	copies = 0;
	frees = 0;
	delays = 0;
	wait_error = failure == 1 ? -EBUSY : 0;
	bind_error = failure == 2 ? -EIO : 0;
	copy_error = failure == 3 ? -ENOMEM : 0;
	bo.pin_count = failure == 4;
	ret = loonggpu_bo_move(&bo, false, &ctx, &dst, &hop);
	if (ret == -EMULTIHOP) {
		assert(!hop.fpfn && !hop.lpfn && hop.mem_type == TTM_PL_SYSTEM);
		assert(hop.flags == TTM_PL_FLAG_TEMPORARY);
		assert(bo.resource == &old && !old.freed && !binds && !unbinds && !copies);
		ret = loonggpu_bo_move(&bo, false, &ctx, &temp, NULL);
		if (!ret)
			ret = loonggpu_bo_move(&bo, false, &ctx, &dst, &hop);
	}
	if (failure == 4) {
		assert(ret == -EINVAL && !waits && !frees && !binds && !copies);
	} else if (failure == 1) {
		assert(ret == -EBUSY && !frees && !binds && !copies);
	} else if (ret) {
		assert(ret == (failure == 2 ? -EIO : -ENOMEM));
		assert(bo.resource != &dst && !dst.freed);
		assert(!bo.resource || !bo.resource->freed);
	} else {
		assert(bo.resource == &dst);
		if (old_type >= 0)
			assert(dst.content == 0xfeedcafe);
	}
	/* Final cleanup also must revoke TT mappings before resource reuse. */
	bo.pin_count = 0;
	loonggpu_bo_delete_mem_notify(&bo);
	ttm_resource_free(&bo, &bo.resource);
	if (old_type != LOONGGPU_PL_GART && new_type != LOONGGPU_PL_GART)
		assert(!binds && !unbinds);
	for (unsigned int i = 0; i < 64; i++)
		assert(!mapped[i]);
}

int main(void)
{
	for (int old = -1; old <= LOONGGPU_PL_GART; old++)
		for (unsigned int dst = 0; dst <= LOONGGPU_PL_GART; dst++)
			for (unsigned int fail = 0; fail < 5; fail++)
				run_case(old, dst, fail);

	/* Preserve diagnostic grace, without sleeping in atomic/IRQ context. */
	loonggpu_bo_destroy_wait_ms = 5;
	for (unsigned int atomic = 0; atomic < 2; atomic++) {
		for (unsigned int irq = 0; irq < 2; irq++) {
			atomic_context = atomic;
			irq_off = irq;
			run_case(LOONGGPU_PL_GART, TTM_PL_SYSTEM, 0);
			assert(delays == (!atomic && !irq));
		}
	}
	puts("TTM moves: GART ownership, SYSTEM staging, failures and final release PASS");
	return 0;
}
