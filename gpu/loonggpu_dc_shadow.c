// SPDX-License-Identifier: MIT
/* CPU fallback for external linear framebuffers on the physical-address DC. */
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/overflow.h>
#include <linux/slab.h>

#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>

#include "loonggpu_dc_shadow.h"
#include "loonggpu_ttm.h"

struct loonggpu_dc_shadow {
	struct loonggpu_bo *bo;
	struct loonggpu_bo *source_bo;
	struct drm_gem_object *source;
	struct iosys_map src_map;
	struct iosys_map dst_map;
	void *line;
	u64 offset;
	u32 pitch, height;
	size_t row_bytes;
	bool pinned;
	bool source_pinned;
};

/* Match GEM FB's last-row rule, but also respect the exporter's exact size. */
static int loonggpu_dc_shadow_layout(struct drm_framebuffer *fb, u64 *size)
{
	struct drm_gem_object *obj = fb->obj[0];
	u64 rows, row_bytes;

	if (!obj || !fb->width || !fb->height ||
	    fb->format->num_planes != 1 || !fb->format->cpp[0])
		return -EINVAL;
	row_bytes = (u64)fb->width * fb->format->cpp[0];
	if (row_bytes > fb->pitches[0] ||
	    check_mul_overflow((u64)(fb->height - 1), (u64)fb->pitches[0], &rows) ||
	    check_add_overflow(rows, row_bytes, size) ||
	    check_add_overflow(*size, (u64)fb->offsets[0], size) ||
	    *size > obj->size ||
	    (obj->import_attach &&
	     *size > obj->import_attach->dmabuf->size))
		return -EINVAL;
	return 0;
}

void loonggpu_dc_shadow_destroy(struct loonggpu_dc_shadow *shadow)
{
	struct loonggpu_bo *bo;

	if (!shadow)
		return;
	if (shadow->source) {
		if (iosys_map_is_set(&shadow->src_map))
			drm_gem_vunmap(shadow->source, &shadow->src_map);
		if (shadow->source_pinned) {
			dma_resv_lock(shadow->source_bo->tbo.base.resv, NULL);
			ttm_bo_unpin(&shadow->source_bo->tbo);
			dma_resv_unlock(shadow->source_bo->tbo.base.resv);
		}
		drm_gem_object_put(shadow->source);
	}
	bo = shadow->bo;
	if (bo) {
		if (iosys_map_is_set(&shadow->dst_map))
			drm_gem_vunmap(&bo->tbo.base, &shadow->dst_map);
		dma_resv_lock(bo->tbo.base.resv, NULL);
		if (shadow->pinned)
			ttm_bo_unpin(&bo->tbo);
		dma_resv_unlock(bo->tbo.base.resv);
		drm_gem_object_put(&bo->tbo.base);
	}
	kfree(shadow->line);
	kfree(shadow);
}

struct loonggpu_dc_shadow *
loonggpu_dc_shadow_create(struct loonggpu_device *adev, struct drm_framebuffer *fb)
{
	struct loonggpu_dc_shadow *shadow;
	struct loonggpu_bo *bo;
	u64 size;
	int ret;

	ret = loonggpu_dc_shadow_layout(fb, &size);
	if (ret)
		return ERR_PTR(ret);
	if (loonggpu_bo_from_obj(fb->obj[0])->no_cpu_map)
		return ERR_PTR(-EPERM);

	shadow = kzalloc_obj(*shadow);
	if (!shadow)
		return ERR_PTR(-ENOMEM);
	shadow->offset = fb->offsets[0];
	shadow->pitch = fb->pitches[0];
	shadow->height = fb->height;
	shadow->row_bytes = (size_t)fb->width * fb->format->cpp[0];
	shadow->line = kmalloc(shadow->row_bytes, GFP_KERNEL);
	if (!shadow->line) {
		ret = -ENOMEM;
		goto fail;
	}

	/* Preserve source offsets/stride, including source windows and cursors. */
	bo = loonggpu_bo_create(adev, size, PAGE_SIZE, LOONGGPU_GEM_DOMAIN_VRAM);
	if (IS_ERR(bo)) {
		ret = PTR_ERR(bo);
		goto fail;
	}
	shadow->bo = bo;
	dma_resv_lock(bo->tbo.base.resv, NULL);
	ret = loonggpu_bo_validate_vram(bo);
	if (!ret) {
		ttm_bo_pin(&bo->tbo);
		shadow->pinned = true;
	}
	dma_resv_unlock(bo->tbo.base.resv);
	if (ret)
		goto fail;
	/* GEM vmap/vunmap take the reservation themselves; the pin holds VRAM. */
	ret = drm_gem_vmap(&bo->tbo.base, &shadow->dst_map);
	if (ret)
		goto fail;
	dma_resv_lock(bo->tbo.base.resv, NULL);
	iosys_map_memset(&shadow->dst_map, 0, 0, bo->size);
	dma_resv_unlock(bo->tbo.base.resv);

	shadow->source = fb->obj[0];
	drm_gem_object_get(shadow->source);
	shadow->source_bo = loonggpu_bo_from_obj(shadow->source);
	if (!shadow->source->import_attach) {
		dma_resv_lock(shadow->source_bo->tbo.base.resv, NULL);
		if (!shadow->source_bo->tbo.resource ||
		    shadow->source_bo->tbo.resource->mem_type != TTM_PL_TT) {
			dma_resv_unlock(shadow->source_bo->tbo.base.resv);
			ret = -EINVAL;
			goto fail;
		}
		ttm_bo_pin(&shadow->source_bo->tbo);
		shadow->source_pinned = true;
		dma_resv_unlock(shadow->source_bo->tbo.base.resv);
	}
	ret = drm_gem_vmap(shadow->source, &shadow->src_map);
	if (ret)
		goto fail;
	return shadow;

fail:
	loonggpu_dc_shadow_destroy(shadow);
	return ERR_PTR(ret);
}

struct loonggpu_bo *loonggpu_dc_shadow_bo(struct loonggpu_dc_shadow *shadow)
{
	return shadow->bo;
}

/*
 * Called by atomic_update, after the core waited for explicit/implicit input
 * fences. Both maps and the scratch row already exist; prepare_fb does not perform
 * CPU access or explicitly wait for the producer. The destination is private to
 * this state; copying cannot overwrite the previous frame's active shadow.
 */
int loonggpu_dc_shadow_copy(struct loonggpu_dc_shadow *shadow)
{
	struct dma_buf *dmabuf = NULL;
	struct loonggpu_bo *bo;
	u32 y;
	int ret;

	if (!shadow)
		return 0;
	bo = shadow->bo;
	/* Imported sources need the exporter CPU-access protocol. Native GTT
	 * sources have already been ordered by the atomic plane fence and only
	 * need the vmap copy below. */
	if (shadow->source->import_attach) {
		dmabuf = shadow->source->import_attach->dmabuf;
		ret = dma_buf_begin_cpu_access(dmabuf, DMA_FROM_DEVICE);
	} else {
		ret = 0;
	}
	if (!ret) {
	/* The source may have been written by the GPU immediately before the
	 * display fence. Keep the CPU vmap handoff explicit even on platforms
	 * where the DMA API currently reports coherence. */
	loonggpu_bo_dma_sync(shadow->source_bo, DMA_FROM_DEVICE);
		dma_resv_lock(bo->tbo.base.resv, NULL);
		for (y = 0; y < shadow->height; y++) {
			size_t offset = shadow->offset + (size_t)y * shadow->pitch;

			/* Either map may be I/O memory; do not cast it to RAM. */
			iosys_map_memcpy_from(shadow->line, &shadow->src_map,
					      offset, shadow->row_bytes);
			iosys_map_memcpy_to(&shadow->dst_map, offset,
					    shadow->line, shadow->row_bytes);
		}
		dma_resv_unlock(bo->tbo.base.resv);
		if (dmabuf)
			ret = dma_buf_end_cpu_access(dmabuf, DMA_FROM_DEVICE);
	}

	dma_resv_lock(bo->tbo.base.resv, NULL);
	/*
	 * State has already been swapped. Still latch this valid, blank target
	 * on copy failure so retiring the old state cannot free active storage.
	 */
	if (ret)
		iosys_map_memset(&shadow->dst_map, 0, 0, bo->size);
	/* Drain the CPU writes before the other PCI function reads this memory. */
	wmb();
	(void)iosys_map_rd(&shadow->dst_map, bo->size - 1, u8);
	/* Order the completed readback before programming the DC registers. */
	mb();
	dma_resv_unlock(bo->tbo.base.resv);
	return ret;
}
