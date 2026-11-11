// SPDX-License-Identifier: MIT
/*
 * LoongGPU GEM entry points: GEM_CREATE, GEM_MMAP, dumb buffers.
 *
 * GEM_CREATE never establishes a mapping (I1): the handle is storage, and a
 * GPU address exists only after VM_BIND.  The placement choice here is intent
 * (DEVICE_LOCAL/SCANOUT), not an address.
 */
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/pci.h>

#include <drm/drm_drv.h>
#include <drm/drm_dumb_buffers.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_prime.h>
#include <drm/ttm/ttm_tt.h>
#include <drm/drm_gem_ttm_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/ttm/ttm_bo.h>

#include <drm/loonggpu_drm.h>

#include "loonggpu_dc_reg.h"
#include "loonggpu_drv.h"
#include "loonggpu_pte.h"
#include "loonggpu_ttm.h"

/*
 * Force write-combined client mappings.  On this platform the driver's own
 * kernel mappings of a BO are cached while this one is uncached, and mixing the
 * two attributes over the same physical pages loses writes: a dirty cached line
 * from the kernel side can be written back after the client's uncached store and
 * put the old contents back.  Hardware shows it as an uploaded texture that
 * samples as zero intermittently.
 *
 * Kept as a parameter so both attributes can be measured on the device: 1 keeps
 * the historical behaviour (uncached client mapping, which is what made the
 * "engine wrote, client read zeros" readback work), 0 passes the vma protection
 * through, which is what the vendor driver does on this coherent platform.
 */
/*
 * Off by default.  Measured on the device, 4 runs per configuration, two
 * alternating rounds: write-combined client mappings sampled own texels in 0/8
 * runs, pass-through protection in 8/8.  The uncached client mapping was added
 * to make "engine wrote, client reads zeros" go away; with it gone the readback
 * still works (the texture test reads the colour attachment through the client
 * mapping and sees the pipe's own values in all 8 runs), because this platform
 * reports dma-coherent and the vendor driver never forced the attribute either.
 */
static bool loonggpu_client_map_wc;
module_param_named(client_map_wc, loonggpu_client_map_wc, bool, 0644);
MODULE_PARM_DESC(client_map_wc,
		 "map client BOs write-combined (1) or pass the vma protection through (0)");

#define LOONGGPU_GEM_CREATE_KNOWN_FLAGS \
	(DRM_LOONGGPU_GEM_CREATE_DEVICE_LOCAL | \
	 DRM_LOONGGPU_GEM_CREATE_SCANOUT | \
	 DRM_LOONGGPU_GEM_CREATE_NO_CPU_MAP | \
	 DRM_LOONGGPU_GEM_CREATE_CPU_CACHED)

static void loonggpu_gem_free_object(struct drm_gem_object *obj)
{
	struct ttm_buffer_object *tbo = to_ttm_bo(obj);

	/* PRIME cleanup belongs to the final TTM destroy, after fence waits. */
	ttm_bo_fini(tbo);
}

static int loonggpu_gem_object_mmap(struct drm_gem_object *obj,
				    struct vm_area_struct *vma)
{
	struct ttm_buffer_object *tbo = to_ttm_bo(obj);
	struct loonggpu_bo *bo = to_loonggpu_bo(tbo);
	int ret;

	if (bo->no_cpu_map)
		return -EACCES;

	if (obj->import_attach) {
		unsigned long start = drm_vma_node_start(&obj->vma_node);

		if (vma->vm_pgoff < start)
			return -EINVAL;
		/* The exporter owns the VMA file, fault handlers and cache policy. */
		vma->vm_ops = NULL;
		vma->vm_private_data = NULL;
		ret = dma_buf_mmap(obj->import_attach->dmabuf, vma,
				   vma->vm_pgoff - start);
		if (!ret)
			drm_gem_object_put(obj);
		return ret;
	}

	/*
	 * Map the buffer write-combined.  The pipe writes client buffers through
	 * the GART while the CPU holds a normal cached mapping: a cached read
	 * then returns the stale line (the driver's own zeroing left dirty lines)
	 * instead of what the GPU wrote, which is exactly how a finished draw
	 * read back as all zeros on hardware.  A write-combined mapping bypasses
	 * the data cache, so CPU reads observe device writes.
	 *
	 * It has to be in place *before* ttm_bo_mmap_obj(): that installs the fault
	 * handler, and pages a fault has already inserted keep the attribute they
	 * were mapped with.  Setting it afterwards only reaches mappings that fault
	 * later - and userspace touches its buffers immediately, so in practice it
	 * reached none of them, which is the state the hardware readback showed: the
	 * engine's write was in memory and the client's read returned its own stale
	 * line.  Set it on both sides of the call; the second assignment is the one
	 * that covers a fault handler that snapshots the protection.
	 */
	if (loonggpu_client_map_wc)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);

	ret = ttm_bo_mmap_obj(vma, tbo);
	if (ret)
		return ret;

	if (loonggpu_client_map_wc)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	/* ttm_bo_mmap_obj takes the reference the vma keeps. */
	drm_gem_object_put(obj);

	return 0;
}

int loonggpu_gem_mmap_object(struct drm_gem_object *obj,
			     struct vm_area_struct *vma)
{
	unsigned long pages = obj->size >> PAGE_SHIFT;

	/* fbdev supplies an object-relative offset, without dma-buf bounds checks. */
	if (vma->vm_pgoff >= pages || vma_pages(vma) > pages - vma->vm_pgoff)
		return -EINVAL;

	/* Preserve the exporter VMA data if the callback redirects an import. */
	vma->vm_pgoff += drm_vma_node_start(&obj->vma_node);
	return drm_gem_mmap_obj(obj, obj->size, vma);
}

static bool loonggpu_gem_prime_has_pages(struct ttm_buffer_object *tbo)
{
	return tbo->resource && tbo->resource->mem_type == TTM_PL_TT &&
		tbo->ttm && ttm_tt_is_populated(tbo->ttm) &&
		tbo->ttm->pages && tbo->ttm->num_pages == PFN_UP(tbo->base.size);
}

static int loonggpu_gem_prime_pin(struct drm_gem_object *obj)
{
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(obj);
	struct ttm_buffer_object *tbo = &bo->tbo;
	int ret;

	/* The PRIME attach helper already holds the reservation. */
	dma_resv_assert_held(obj->resv);
	if (tbo->pin_count) {
		/* Do not relocate an active scanout or VM mapping. */
		if (!tbo->resource || tbo->resource->mem_type != TTM_PL_TT)
			return -EBUSY;
	} else {
		/* The carveout has no struct pages; export system-backed storage. */
		ret = loonggpu_bo_validate_gtt(bo, false);
		if (ret)
			return ret;
	}
	if (!loonggpu_gem_prime_has_pages(tbo))
		return -EOPNOTSUPP;

	ttm_bo_pin(tbo);
	return 0;
}

static void loonggpu_gem_prime_unpin(struct drm_gem_object *obj)
{
	dma_resv_assert_held(obj->resv);
	ttm_bo_unpin(to_ttm_bo(obj));
}

/* PRIME keeps the pages pinned from attachment until detach. */
struct sg_table *loonggpu_gem_prime_get_sg_table(struct drm_gem_object *obj)
{
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(obj);
	struct ttm_buffer_object *tbo = &bo->tbo;

	dma_resv_assert_held(obj->resv);
	if (!tbo->pin_count || !loonggpu_gem_prime_has_pages(tbo))
		return ERR_PTR(-EOPNOTSUPP);

	return drm_prime_pages_to_sg(obj->dev, tbo->ttm->pages,
				     tbo->ttm->num_pages);
}

struct drm_gem_object *
loonggpu_gem_prime_import_sg_table(struct drm_device *dev,
				   struct dma_buf_attachment *attach,
				   struct sg_table *sgt)
{
	struct loonggpu_bo *bo;

	bo = loonggpu_bo_create_sg(to_loonggpu(dev), attach, sgt);
	if (IS_ERR(bo))
		return ERR_CAST(bo);

	return &bo->tbo.base;
}

int loonggpu_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	dma_resv_assert_held(obj->resv);
	/* Imported SG objects have DMA addresses, not TTM-owned CPU pages. */
	if (obj->import_attach)
		return dma_buf_vmap(obj->import_attach->dmabuf, map);

	return drm_gem_ttm_vmap(obj, map);
}

void loonggpu_gem_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	dma_resv_assert_held(obj->resv);
	if (iosys_map_is_null(map))
		return;

	if (obj->import_attach) {
		dma_buf_vunmap(obj->import_attach->dmabuf, map);
		iosys_map_clear(map);
	} else {
		drm_gem_ttm_vunmap(obj, map);
	}
}

const struct drm_gem_object_funcs loonggpu_gem_object_funcs = {
	.free = loonggpu_gem_free_object,
	.pin = loonggpu_gem_prime_pin,
	.unpin = loonggpu_gem_prime_unpin,
	.get_sg_table = loonggpu_gem_prime_get_sg_table,
	.vmap = loonggpu_gem_vmap,
	.vunmap = loonggpu_gem_vunmap,
	.mmap = loonggpu_gem_object_mmap,
};

int loonggpu_gem_create_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	struct loonggpu_device *adev = to_loonggpu(dev);
	struct drm_loonggpu_gem_create *args = data;
	struct loonggpu_bo *bo;
	u32 domains;
	u64 size, alignment;
	u32 handle;
	int ret;

	if (args->pad || args->extensions)
		return -EINVAL;
	if (args->flags & ~LOONGGPU_GEM_CREATE_KNOWN_FLAGS)
		return -EINVAL;
	if (!args->size)
		return -EINVAL;

	/*
	 * The GPU page is 16 KiB, not the CPU page: a 4 KiB object could never be
	 * mapped, because VM_BIND requires 16 KiB aligned ranges and a range must
	 * fit inside the object.  Align at creation time so every GEM object is
	 * bindable by construction.
	 */
	size = ALIGN(args->size, LOONGGPU_PAGE_SIZE);
	if (size < args->size)
		return -EINVAL;
	if (size > adev->vram_size + adev->gtt_size)
		return -ENOSPC;

	alignment = args->alignment;
	if (alignment && !is_power_of_2(alignment))
		return -EINVAL;

	/* This family exposes exactly two regions: DEVICE_LOCAL and SYSTEM. */
	if (args->region_mask & ~0x3)
		return -EINVAL;
	if (args->preferred_region > 1)
		return -EINVAL;

	if (args->flags & DRM_LOONGGPU_GEM_CREATE_SCANOUT)
		/* The DC has no GART translation and consumes one physical linear
		 * address. Keep native scanout physically contiguous in VRAM. External
		 * SG framebuffers use the KMS VRAM shadow path instead. */
		domains = LOONGGPU_GEM_DOMAIN_VRAM;
	else if (args->flags & DRM_LOONGGPU_GEM_CREATE_DEVICE_LOCAL)
		domains = LOONGGPU_GEM_DOMAIN_VRAM | LOONGGPU_GEM_DOMAIN_GTT;
	else
		domains = LOONGGPU_GEM_DOMAIN_GTT;

	bo = loonggpu_bo_create(adev, size, alignment, domains);
	if (IS_ERR(bo))
		return PTR_ERR(bo);

	bo->no_cpu_map = !!(args->flags & DRM_LOONGGPU_GEM_CREATE_NO_CPU_MAP);

	ret = drm_gem_handle_create(file, &bo->tbo.base, &handle);
	loonggpu_bo_free(bo);
	if (ret)
		return ret;

	args->handle = handle;

	return 0;
}

int loonggpu_gem_mmap_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *file)
{
	struct drm_loonggpu_gem_mmap *args = data;
	struct drm_gem_object *obj;
	int ret;

	if (args->pad || args->extensions)
		return -EINVAL;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;

	ret = drm_gem_create_mmap_offset(obj);
	if (!ret)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);

	drm_gem_object_put(obj);

	return ret;
}

int loonggpu_dumb_create(struct drm_file *file, struct drm_device *dev,
			 struct drm_mode_create_dumb *args)
{
	struct loonggpu_device *adev = to_loonggpu(dev);
	struct loonggpu_bo *bo;
	u32 handle;
	int ret;

	/*
	 * Manual 27.4.10: the DC row stride must be a multiple of 256 bytes and it
	 * scans exactly the programmed stride.  Aligning the dumb pitch here is
	 * what makes every dumb buffer (and therefore every test pattern and
	 * modetest buffer) legal for scanout, including widths that are not a
	 * multiple of 64 such as 1366.
	 */
	ret = drm_mode_size_dumb(dev, args, LOONGGPU_CRTC_STRIDE_ALIGN, 0);
	if (ret)
		return ret;

	bo = loonggpu_bo_create(adev, args->size, 0, LOONGGPU_GEM_DOMAIN_VRAM);
	if (IS_ERR(bo))
		return PTR_ERR(bo);

	ret = drm_gem_handle_create(file, &bo->tbo.base, &handle);
	loonggpu_bo_free(bo);
	if (ret)
		return ret;

	args->handle = handle;

	return 0;
}
