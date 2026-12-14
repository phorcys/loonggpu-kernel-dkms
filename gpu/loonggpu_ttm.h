/* SPDX-License-Identifier: MIT */
/*
 * LoongGPU TTM/GEM object model.
 *
 * A BO is one TTM buffer object whose embedded GEM object is the handle the
 * UAPI exposes.  Placement is an internal domain mask; the UAPI only exposes
 * intent flags (DEVICE_LOCAL/SCANOUT/...), and the family table decides what
 * those mean for a part.
 */
#ifndef _LOONGGPU_TTM_H_
#define _LOONGGPU_TTM_H_

#include <linux/types.h>
#include <linux/mm_types.h>

#include <drm/drm_gem.h>
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_placement.h>

struct loonggpu_device;

/* Internal placement domains. */
#define LOONGGPU_GEM_DOMAIN_VRAM	(1u << 0)
#define LOONGGPU_GEM_DOMAIN_GTT		(1u << 1)
#define LOONGGPU_GEM_DOMAIN_SYSTEM	(1u << 2)
#define LOONGGPU_GEM_DOMAIN_GART		(1u << 3)

/* TT BOs that require a persistent VMID 0 aperture address. */
#define LOONGGPU_PL_GART		TTM_PL_PRIV

struct loonggpu_ttm {
	struct ttm_device bdev;
	u64 vram_size;
	u64 vram_base;		/* carveout base; discovery lands with DC/fw */
};

struct loonggpu_bo {
	struct ttm_buffer_object tbo;
	/* Keep the external reservation alive through TTM's delayed deletion. */
	struct dma_buf *import_dmabuf;
	struct loonggpu_device *adev;
	struct ttm_placement placement;
	struct ttm_place placements[2];
	u64 size;
	/* Last successful TTM move, protected by the BO reservation. */
	u64 move_seq;
	struct ttm_bo_kmap_obj kmap;
	void *kptr;
	bool is_iomem;
	bool no_cpu_map;
};

#define to_loonggpu_bo(tbo) container_of(tbo, struct loonggpu_bo, tbo)
#define to_ttm_bo(obj) container_of(obj, struct ttm_buffer_object, base)

/* Two-step helper: nesting the two container_of() statement expressions does
 * not compile, and almost every caller has a struct drm_gem_object *. */
static inline struct loonggpu_bo *
loonggpu_bo_from_obj(struct drm_gem_object *obj)
{
	struct ttm_buffer_object *tbo;

	tbo = container_of(obj, struct ttm_buffer_object, base);

	return container_of(tbo, struct loonggpu_bo, tbo);
}

int loonggpu_ttm_init(struct loonggpu_device *adev);
void loonggpu_ttm_fini(struct loonggpu_device *adev);

struct loonggpu_bo *loonggpu_bo_create(struct loonggpu_device *adev, u64 size,
				       u64 alignment, u32 domains);
struct loonggpu_bo *loonggpu_bo_create_topdown(struct loonggpu_device *adev,
					   u64 size, u64 alignment,
					   u32 domains);
struct loonggpu_bo *loonggpu_bo_create_pt(struct loonggpu_device *adev);
void loonggpu_bo_free(struct loonggpu_bo *bo);
int loonggpu_bo_validate_gtt(struct loonggpu_bo *bo, bool no_wait_gpu);
/* Caller holds the reservation; imported or pinned non-VRAM BOs cannot move. */
int loonggpu_bo_validate_vram(struct loonggpu_bo *bo);
int loonggpu_bo_kmap(struct loonggpu_bo *bo);
/* Private BOs only. Takes the TTM reservation but skips the fence wait. */
int loonggpu_bo_kmap_noresv(struct loonggpu_bo *bo);
void loonggpu_bo_kunmap(struct loonggpu_bo *bo);
int loonggpu_bo_pin(struct loonggpu_bo *bo);
/* Drop a driver pin (no-op when the buffer is not pinned). */
int loonggpu_bo_unpin(struct loonggpu_bo *bo);
int loonggpu_bo_bind_gart(struct loonggpu_bo *bo);
void loonggpu_bo_dma_sync(struct loonggpu_bo *bo, enum dma_data_direction dir);
void loonggpu_bo_zero_pt(struct loonggpu_bo *bo, size_t bytes);
u64 loonggpu_bo_read64(struct loonggpu_bo *bo, unsigned int index);
void loonggpu_bo_write64(struct loonggpu_bo *bo, unsigned int index, u64 value);
/* Read the location just written so the posted write reaches the device. */
void loonggpu_bo_flush_writes(struct loonggpu_bo *bo, unsigned int index);
u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo);

/* Caller holds obj->resv across mapping, CPU access and unmapping. */
int loonggpu_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map);
void loonggpu_gem_vunmap(struct drm_gem_object *obj, struct iosys_map *map);

extern const struct drm_gem_object_funcs loonggpu_gem_object_funcs;
/* Map an object-relative fbdev range using the GEM/TTM mmap callbacks. */
int loonggpu_gem_mmap_object(struct drm_gem_object *obj,
			     struct vm_area_struct *vma);
struct sg_table *loonggpu_gem_prime_get_sg_table(struct drm_gem_object *obj);
struct drm_gem_object *
loonggpu_gem_prime_import_sg_table(struct drm_device *dev,
				   struct dma_buf_attachment *attach,
				   struct sg_table *sgt);
struct loonggpu_bo *loonggpu_bo_create_sg(struct loonggpu_device *adev,
					  struct dma_buf_attachment *attach,
					  struct sg_table *sgt);

int loonggpu_gem_create_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file);
int loonggpu_gem_mmap_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *file);
int loonggpu_dumb_create(struct drm_file *file, struct drm_device *dev,
			 struct drm_mode_create_dumb *args);

#endif /* _LOONGGPU_TTM_H_ */
