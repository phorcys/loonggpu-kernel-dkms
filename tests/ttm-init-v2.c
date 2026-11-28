// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef long long loff_t;
#include "../gpu/loonggpu_dc_vbios.h"
#define PAGE_SHIFT 14
#define TTM_PL_VRAM 1
#define TTM_PL_TT 2
#define LOONGGPU_PL_GART 3
#define LOONGGPU_GTT_START (16ULL << 20)
#define LOONGGPU_GEM_DOMAIN_VRAM 1
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define dev_warn(...) ((void)0)
#define dev_info(...) ((void)0)
typedef uint64_t u64;

struct ttm_device { bool live, managers[4]; };
struct inode { void *i_mapping; };
struct drm_device {
	void *dev, *vma_offset_manager;
	struct inode *anon_inode;
};
struct dma_resv { bool locked; };
struct ttm_buffer_object {
	struct { struct dma_resv *resv; } base;
	bool pinned;
};
struct loonggpu_bo {
	struct ttm_buffer_object tbo;
	bool live, referenced, resource;
};
struct loonggpu_device {
	struct drm_device drm;
	struct {
		struct ttm_device bdev;
		u64 vram_base, vram_size;
	} ttm;
	u64 vram_base, vram_size, gtt_size, gart_bo_end, boot_fb_reserve;
	struct loonggpu_bo *boot_fb_guard;
};

enum { OK, DEVICE, VRAM, TT, GART, ACTION, GUARD_ALLOC, GUARD_PIN };
static int fail_at;
static const int loonggpu_ttm_funcs;
static void (*cleanup)(struct drm_device *, void *);
static void *cleanup_data;
static struct loonggpu_bo guard;
static struct dma_resv guard_resv;
static bool deferred;
static struct loonggpu_device *current;
static char events[32];
static size_t event_count;

static void event(char value)
{
	assert(event_count + 1 < sizeof(events));
	events[event_count++] = value;
}

static int ttm_device_init(struct ttm_device *dev, const int *funcs,
			   void *device, void *mapping, void *vma, unsigned int flags)
{
	assert(!dev->live);
	assert(funcs == &loonggpu_ttm_funcs);
	assert(flags == 0);
	event('D');
	if (fail_at == DEVICE)
		return -EIO;
	dev->live = true;
	return 0;
}

static int ttm_range_man_init(struct ttm_device *dev, int type, bool use_tt,
			      u64 pages)
{
	assert(dev->live && !dev->managers[type]);
	assert(use_tt == (type != TTM_PL_VRAM));
	assert(pages == (type == TTM_PL_TT ? current->gtt_size >> PAGE_SHIFT :
			 type == LOONGGPU_PL_GART ? current->gart_bo_end >> PAGE_SHIFT : 64));
	event(type == TTM_PL_TT ? 'T' : type == LOONGGPU_PL_GART ? 'B' : 'V');
	if (fail_at == (type == TTM_PL_TT ? TT : type == LOONGGPU_PL_GART ? GART : VRAM))
		return -ENOMEM;
	dev->managers[type] = true;
	return 0;
}

static int ttm_range_man_fini(struct ttm_device *dev, int type)
{
	assert(dev->live && dev->managers[type]);
	assert(!guard.referenced && !guard.tbo.pinned && !guard_resv.locked);
	if (type == TTM_PL_VRAM) {
		/* Model eviction of a BO already queued for delayed deletion. */
		guard.resource = false;
	}
	if (type == TTM_PL_VRAM)
		assert(!dev->managers[TTM_PL_TT]);
	dev->managers[type] = false;
	event(type == TTM_PL_TT ? 't' : type == LOONGGPU_PL_GART ? 'b' : 'v');
	return 0;
}

static void ttm_device_fini(struct ttm_device *dev)
{
	assert(dev->live && !dev->managers[TTM_PL_VRAM]);
	assert(!dev->managers[TTM_PL_TT]);
	assert(!dev->managers[LOONGGPU_PL_GART]);
	assert(!guard.referenced && !guard.tbo.pinned && !guard.resource);
	/* Core drains its delayed-delete queue before releasing the TTM device. */
	if (guard.live) {
		assert(deferred);
		guard.live = false;
		event('w');
	}
	dev->live = false;
	event('d');
}

static int drmm_add_action_or_reset(struct drm_device *drm,
				   void (*action)(struct drm_device *, void *),
				   void *data)
{
	assert(!cleanup);
	event('A');
	if (fail_at == ACTION) {
		action(drm, data);
		return -ENOMEM;
	}
	cleanup = action;
	cleanup_data = data;
	return 0;
}

static struct loonggpu_bo *loonggpu_bo_create(struct loonggpu_device *adev,
					     u64 size, u64 align, unsigned int domains)
{
	assert(cleanup && adev->ttm.bdev.managers[TTM_PL_VRAM]);
	assert(size == adev->boot_fb_reserve && !align);
	assert(domains == LOONGGPU_GEM_DOMAIN_VRAM);
	event('G');
	if (fail_at == GUARD_ALLOC)
		return ERR_PTR(-ENOMEM);
	assert(!guard.live);
	guard.live = guard.referenced = guard.resource = true;
	guard.tbo.base.resv = &guard_resv;
	return &guard;
}

static int loonggpu_bo_pin(struct loonggpu_bo *bo)
{
	assert(bo->live && !bo->tbo.pinned);
	event('P');
	if (fail_at == GUARD_PIN)
		return -ERESTART;
	bo->tbo.pinned = true;
	return 0;
}

static void loonggpu_bo_free(struct loonggpu_bo *bo)
{
	assert(bo->live && bo->referenced && !bo->tbo.pinned);
	assert(!bo->tbo.base.resv->locked && !current->boot_fb_guard);
	bo->referenced = false;
	if (!deferred)
		bo->live = bo->resource = false;
	event('F');
}

static int dma_resv_lock(struct dma_resv *resv, void *ctx)
{
	assert(!ctx && !resv->locked && guard.live && guard.referenced);
	resv->locked = true;
	event('L');
	return 0;
}

static void dma_resv_unlock(struct dma_resv *resv)
{
	assert(resv->locked);
	resv->locked = false;
	event('l');
}

static void ttm_bo_unpin(struct ttm_buffer_object *bo)
{
	assert(bo == &guard.tbo && bo->pinned && bo->base.resv->locked);
	bo->pinned = false;
	event('U');
}

#include "production.inc"

static void run(int failure, bool reserve, const char *expected)
{
	struct inode inode = {0};
	struct loonggpu_device adev = {
		.drm.anon_inode = &inode,
		.vram_base = 0x10000000,
		.vram_size = LOONGGPU_VBIOS_OFFSET + (64 << PAGE_SHIFT),
		.gtt_size = 3ULL << 30,
		.gart_bo_end = 256ULL << 20,
		.boot_fb_reserve = reserve ? 1 << PAGE_SHIFT : 0,
	};
	int ret;

	current = &adev;
	fail_at = failure;
	event_count = 0;
	memset(events, 0, sizeof(events));
	ret = loonggpu_ttm_init(&adev);
	assert(ret == (failure == DEVICE ? -EIO :
		       failure >= VRAM && failure <= ACTION ? -ENOMEM : 0));
	if (ret) {
		assert(!cleanup && !adev.boot_fb_guard);
	} else {
		assert(cleanup && cleanup_data == &adev);
		assert(adev.ttm.vram_base == adev.vram_base);
		assert(adev.ttm.vram_size == adev.vram_size - LOONGGPU_VBIOS_OFFSET);
		assert(!!adev.boot_fb_guard == (reserve && failure == OK));
		if (adev.boot_fb_guard)
			assert(guard.tbo.pinned && guard.referenced);
		cleanup(&adev.drm, cleanup_data);
		cleanup = NULL;
		cleanup_data = NULL;
	}
	assert(!guard.live && !guard.tbo.pinned && !adev.ttm.bdev.live);
	assert(!adev.boot_fb_guard && !guard.referenced && !guard_resv.locked);
	/* The guard helper itself is idempotent once ownership has been dropped. */
	loonggpu_ttm_release_boot_fb(&adev);
	assert(!strcmp(events, expected));
}

int main(void)
{
	run(DEVICE, false, "D");
	run(VRAM, false, "DVd");
	run(TT, false, "DVTvd");
	run(GART, false, "DVTBtvd");
	run(ACTION, true, "DVTBAbtvd");
	run(OK, false, "DVTBAbtvd");
	run(GUARD_ALLOC, true, "DVTBAGbtvd");
	run(GUARD_PIN, true, "DVTBAGPFbtvd");
	run(OK, true, "DVTBAGPLUlFbtvd");
	deferred = true;
	run(GUARD_PIN, true, "DVTBAGPFbtvwd");
	run(OK, true, "DVTBAGPLUlFbtvwd");
	puts("TTM: 11 acquisition/guard cleanup paths, including deferred deletion, passed");
	return 0;
}
