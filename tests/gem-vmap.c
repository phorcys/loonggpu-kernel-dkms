// SPDX-License-Identifier: MIT
/* Production vmap dispatch: preserve the exporter and iosys_map identity. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>

struct dma_resv { bool held; };
struct dma_buf { struct dma_resv *resv; };
struct dma_buf_attachment { struct dma_buf *dmabuf; };
struct drm_gem_object {
	struct dma_resv *resv;
	struct dma_buf_attachment *import_attach;
};

struct iosys_map { void *vaddr; bool is_iomem; };
struct drm_gem_object_funcs {
	int (*vmap)(struct drm_gem_object *obj, struct iosys_map *map);
	void (*vunmap)(struct drm_gem_object *obj, struct iosys_map *map);
	void *free, *pin, *unpin, *get_sg_table, *mmap;
};

#define loonggpu_gem_free_object NULL
#define loonggpu_gem_prime_pin NULL
#define loonggpu_gem_prime_unpin NULL
#define loonggpu_gem_prime_get_sg_table NULL
#define loonggpu_gem_object_mmap NULL
static struct dma_resv resv;
static struct dma_buf dmabuf;
static struct dma_buf_attachment attachment;
static struct drm_gem_object object;
static struct iosys_map owner_map;
static int native_storage, exporter_storage;
static unsigned int native_maps, native_unmaps, export_maps, export_unmaps, refs;
static int map_error;

static void dma_resv_assert_held(struct dma_resv *lock)
{
	assert(lock == &resv && lock->held);
}

static bool iosys_map_is_null(const struct iosys_map *map)
{
	return !map->vaddr;
}

static void iosys_map_clear(struct iosys_map *map)
{
	*map = (struct iosys_map) { 0 };
}

static int dma_buf_vmap(struct dma_buf *buf, struct iosys_map *map)
{
	assert(buf == &dmabuf && object.import_attach == &attachment);
	dma_resv_assert_held(buf->resv);
	export_maps++;
	iosys_map_clear(map);
	if (map_error)
		return map_error;
	*map = owner_map;
	refs++;
	return 0;
}

static void dma_buf_vunmap(struct dma_buf *buf, struct iosys_map *map)
{
	assert(buf == &dmabuf && object.import_attach == &attachment);
	dma_resv_assert_held(buf->resv);
	assert(refs && map->vaddr == owner_map.vaddr);
	assert(map->is_iomem == owner_map.is_iomem);
	export_unmaps++;
	refs--;
	/* dma_buf_vunmap itself leaves the caller's descriptor intact. */
}

static int drm_gem_ttm_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	assert(obj == &object && !obj->import_attach);
	dma_resv_assert_held(obj->resv);
	native_maps++;
	if (map_error)
		return map_error;
	*map = owner_map;
	refs++;
	return 0;
}

static void drm_gem_ttm_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	assert(obj == &object && !obj->import_attach);
	dma_resv_assert_held(obj->resv);
	assert(refs && map->vaddr == owner_map.vaddr);
	assert(map->is_iomem == owner_map.is_iomem);
	native_unmaps++;
	refs--;
	iosys_map_clear(map);
}

#include "production.inc"

static void reset(bool imported, bool iomem)
{
	resv.held = true;
	dmabuf.resv = &resv;
	attachment.dmabuf = &dmabuf;
	object = (struct drm_gem_object) {
		.resv = &resv, .import_attach = imported ? &attachment : NULL,
	};
	owner_map = (struct iosys_map) {
		.vaddr = imported ? &exporter_storage : &native_storage, .is_iomem = iomem,
	};
	refs = 0;
	native_maps = 0;
	native_unmaps = 0;
	export_maps = 0;
	export_unmaps = 0;
	map_error = 0;
}

int main(void)
{
	const int errors[] = { -ENOMEM, -EINVAL, -EOPNOTSUPP, -EINTR };

	for (unsigned int imported = 0; imported < 2; imported++) {
		for (unsigned int iomem = 0; iomem < 2; iomem++) {
			struct iosys_map first = { 0 }, second = { 0 };

			reset(imported, iomem);
			assert(!loonggpu_gem_object_funcs.vmap(&object, &first));
			assert(!loonggpu_gem_object_funcs.vmap(&object, &second));
			assert(first.vaddr == owner_map.vaddr && first.is_iomem == iomem);
			assert(second.vaddr == owner_map.vaddr && second.is_iomem == iomem);
			assert(refs == 2 && native_maps == (imported ? 0U : 2U));
			assert(export_maps == (imported ? 2U : 0U));
			loonggpu_gem_object_funcs.vunmap(&object, &first);
			assert(refs == 1 && iosys_map_is_null(&first));
			assert(second.vaddr == owner_map.vaddr && second.is_iomem == iomem);
			loonggpu_gem_object_funcs.vunmap(&object, &second);
			assert(!refs && iosys_map_is_null(&second));
			/* Generic unwind may encounter an empty map; never call its owner. */
			loonggpu_gem_object_funcs.vunmap(&object, &second);
			assert(native_unmaps == (imported ? 0U : 2U));
			assert(export_unmaps == (imported ? 2U : 0U));

			for (unsigned int error = 0; error < 4; error++) {
				reset(imported, iomem);
				first = (struct iosys_map) { 0 };
				map_error = errors[error];
				assert(loonggpu_gem_object_funcs.vmap(&object, &first) ==
				       errors[error]);
				assert(!refs && iosys_map_is_null(&first));
				loonggpu_gem_object_funcs.vunmap(&object, &first);
				assert(!native_unmaps && !export_unmaps);
			}
		}
	}
	puts("GEM vmap: native/import dispatch, RAM/IOMEM identity, pairs and errors PASS");
	return 0;
}
