// SPDX-License-Identifier: MIT
/* Real mmap functions, with Linux GEM/PRIME/TTM reference and offset shims. */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>

#define PAGE_SHIFT 14
#define PAGE_SIZE 16384UL
#define to_ttm_bo(obj) ((struct ttm_buffer_object *)(obj))
#define to_loonggpu_bo(tbo) ((struct loonggpu_bo *)(tbo))
struct drm_vma_offset_node { unsigned long start; };
struct dma_buf { unsigned long size; unsigned int maps; };
struct dma_buf_attachment { struct dma_buf *dmabuf; };
struct drm_gem_object {
	unsigned long size;
	struct drm_vma_offset_node vma_node;
	struct dma_buf_attachment *import_attach;
	int refs;
};
struct ttm_buffer_object { struct drm_gem_object base; };
struct loonggpu_bo { struct ttm_buffer_object tbo; bool no_cpu_map; };
struct vm_area_struct {
	unsigned long vm_pgoff, vm_start, vm_end, vm_page_prot;
	void *vm_private_data;
	void *vm_file;
	const void *vm_ops;
	bool shared;
};

struct drm_framebuffer { struct drm_gem_object *obj; };
struct drm_fb_helper { struct drm_framebuffer *fb; };
struct fb_info { struct drm_fb_helper *par; };
static struct loonggpu_bo bo;
static struct drm_framebuffer fb;
static struct drm_fb_helper helper;
static struct fb_info info;
static bool loonggpu_client_map_wc;
static unsigned int gets, ref_puts, gem_calls, ttm_calls;
static int ttm_error;
static const int ttm_ops;
static const int stale_ops;
static const int exporter_ops;
static int exporter_private, exporter_file;
static struct dma_buf dmabuf;
static struct dma_buf_attachment attachment;
static int exporter_error;
static bool exporter_sets_handlers;
static unsigned int exporter_calls;

static unsigned long drm_vma_node_start(struct drm_vma_offset_node *node)
{
	return node->start;
}

static unsigned long vma_pages(struct vm_area_struct *vma);

/* DMA-BUF core bounds/file transfer plus a scripted exporter mmap callback. */
static int dma_buf_mmap(struct dma_buf *buf, struct vm_area_struct *vma,
			unsigned long offset)
{
	assert(buf == &dmabuf && bo.tbo.base.import_attach == &attachment);
	exporter_calls++;
	assert(!vma->vm_ops && !vma->vm_private_data);
	assert(vma->vm_page_prot == 8); /* Importer must not impose its WC policy. */
	if (offset + vma_pages(vma) < offset)
		return -EOVERFLOW;
	if (offset + vma_pages(vma) > buf->size / PAGE_SIZE)
		return -EINVAL;
	vma->vm_file = &exporter_file;
	vma->vm_pgoff = offset;
	if (exporter_error)
		return exporter_error;
	if (exporter_sets_handlers) {
		vma->vm_ops = &exporter_ops;
		vma->vm_private_data = &exporter_private;
	}
	vma->vm_page_prot = 16; /* Exporter chooses its mapping attributes. */
	buf->maps++;
	return 0;
}

static unsigned long vma_pages(struct vm_area_struct *vma)
{
	return (vma->vm_end - vma->vm_start) >> PAGE_SHIFT;
}

static unsigned long pgprot_writecombine(unsigned long prot)
{
	return prot | 1;
}

static void drm_gem_object_get(struct drm_gem_object *obj)
{
	assert(obj == &bo.tbo.base && obj->refs > 0);
	obj->refs++;
	gets++;
}

static void drm_gem_object_put(struct drm_gem_object *obj)
{
	assert(obj == &bo.tbo.base && obj->refs > 0);
	obj->refs--;
	ref_puts++;
}

static struct drm_gem_object *drm_gem_fb_get_obj(struct drm_framebuffer *frame,
						 unsigned int plane)
{
	assert(frame == &fb && plane == 0);
	return frame->obj;
}

/* TTM owns one VMA reference on success, and none on COW/error. */
static int ttm_bo_mmap_obj(struct vm_area_struct *vma, struct ttm_buffer_object *tbo)
{
	assert(tbo == &bo.tbo && !tbo->base.import_attach);
	ttm_calls++;
	if (!vma->shared)
		return -EINVAL;
	if (ttm_error)
		return ttm_error;
	drm_gem_object_get(&tbo->base);
	if (!vma->vm_ops)
		vma->vm_ops = &ttm_ops;
	vma->vm_private_data = tbo;
	return 0;
}

static int loonggpu_gem_object_mmap(struct drm_gem_object *obj,
				    struct vm_area_struct *vma);

/* DRM GEM mmap helper: keep callback-installed exporter data on success. */
static int drm_gem_mmap_obj(struct drm_gem_object *obj, unsigned long size,
			    struct vm_area_struct *vma)
{
	int ret;

	gem_calls++;
	if (size < vma->vm_end - vma->vm_start)
		return -EINVAL;
	vma->vm_ops = NULL;
	vma->vm_private_data = obj;
	drm_gem_object_get(obj);
	ret = loonggpu_gem_object_mmap(obj, vma);
	if (ret)
		drm_gem_object_put(obj);
	return ret;
}

#include "production.inc"

static void reset(void)
{
	bo = (struct loonggpu_bo) { .tbo.base = {
		.size = 8 * PAGE_SIZE, .vma_node.start = 0x100000, .refs = 1,
	} };
	fb.obj = &bo.tbo.base;
	helper.fb = &fb;
	info.par = &helper;
	gets = 0;
	ref_puts = 0;
	gem_calls = 0;
	ttm_calls = 0;
	ttm_error = 0;
	loonggpu_client_map_wc = false;
	dmabuf = (struct dma_buf) { .size = 8 * PAGE_SIZE };
	attachment.dmabuf = &dmabuf;
	exporter_error = 0;
	exporter_sets_handlers = true;
	exporter_calls = 0;
}

static struct vm_area_struct area(unsigned long offset, unsigned long count)
{
	return (struct vm_area_struct) {
		.vm_pgoff = offset, .vm_start = 0x10000,
		.vm_end = 0x10000 + count * PAGE_SIZE, .vm_page_prot = 8,
		.vm_ops = &stale_ops, .shared = true,
	};
}

static void check_and_close(struct vm_area_struct *vma, unsigned long offset)
{
	assert(vma->vm_ops == &ttm_ops && vma->vm_private_data == &bo.tbo);
	assert(bo.tbo.base.refs == 2);
	/* Match TTM's relative page calculation at both ends of the VMA. */
	assert(vma->vm_pgoff - bo.tbo.base.vma_node.start == offset);
	assert(vma->vm_pgoff - bo.tbo.base.vma_node.start + vma_pages(vma) <= 8);
	assert(vma->vm_page_prot == (loonggpu_client_map_wc ? 9UL : 8UL));
	/* Fork/open adds a VMA reference; both close paths must balance. */
	drm_gem_object_get(&bo.tbo.base);
	drm_gem_object_put(&bo.tbo.base);
	drm_gem_object_put(&bo.tbo.base);
	assert(bo.tbo.base.refs == 1 && gets == ref_puts);
}

static void check_import(void)
{
	const unsigned long offsets[] = { 0, 1, 7 };
	const int errors[] = { -ENOMEM, -EINVAL, -EOPNOTSUPP, -EINTR };
	struct vm_area_struct vma;

	for (unsigned int wc = 0; wc < 2; wc++) {
		for (unsigned int handlers = 0; handlers < 2; handlers++) {
			for (unsigned int i = 0; i < 3; i++) {
				reset();
				loonggpu_client_map_wc = wc;
				exporter_sets_handlers = handlers;
				bo.tbo.base.import_attach = &attachment;
				vma = area(offsets[i], 1);
				assert(!loonggpu_gem_mmap_object(&bo.tbo.base, &vma));
				assert(vma.vm_pgoff == offsets[i] && vma.vm_page_prot == 16);
				assert(vma.vm_file == &exporter_file);
				assert(vma.vm_ops == (handlers ? &exporter_ops : NULL));
				assert(vma.vm_private_data ==
				       (handlers ? &exporter_private : NULL));
				assert(!ttm_calls && exporter_calls == 1 && dmabuf.maps == 1);
				assert(bo.tbo.base.refs == 1 && gets == ref_puts);
				/* Drop the importer handle; the VMA no longer refers to it. */
				drm_gem_object_put(&bo.tbo.base);
				assert(!bo.tbo.base.refs && dmabuf.maps == 1);
				/* Abstract exporter fork/close; no importer get/put involved. */
				dmabuf.maps++;
				dmabuf.maps -= 2;
				assert(!dmabuf.maps);
			}
		}
	}
	for (unsigned int error = 0; error < 4; error++) {
		reset();
		bo.tbo.base.import_attach = &attachment;
		exporter_error = errors[error];
		vma = area(0, 1);
		assert(loonggpu_gem_mmap_object(&bo.tbo.base, &vma) == errors[error]);
		assert(!ttm_calls && !dmabuf.maps && exporter_calls == 1);
		assert(bo.tbo.base.refs == 1 && gets == ref_puts);
	}

	/* DRM mmap reaches the callback with an already translated fake offset. */
	reset();
	bo.tbo.base.import_attach = &attachment;
	vma = area(bo.tbo.base.vma_node.start, 1);
	vma.shared = false; /* Imported mapping policy belongs to its exporter. */
	assert(!drm_gem_mmap_obj(&bo.tbo.base, bo.tbo.base.size, &vma));
	assert(vma.vm_private_data == &exporter_private && !vma.vm_pgoff);
	assert(!ttm_calls && bo.tbo.base.refs == 1 && gets == ref_puts);

	reset();
	bo.tbo.base.import_attach = &attachment;
	bo.no_cpu_map = true;
	vma = area(0, 1);
	assert(loonggpu_gem_mmap_object(&bo.tbo.base, &vma) == -EACCES);
	assert(!exporter_calls && bo.tbo.base.refs == 1 && gets == ref_puts);

	/* Respect the exporter's size, even if importer allocation was rounded up. */
	reset();
	bo.tbo.base.import_attach = &attachment;
	dmabuf.size = 6 * PAGE_SIZE;
	vma = area(6, 1);
	assert(loonggpu_gem_mmap_object(&bo.tbo.base, &vma) == -EINVAL);
	assert(exporter_calls == 1 && !dmabuf.maps && gets == ref_puts);

	reset();
	bo.tbo.base.import_attach = &attachment;
	vma = area(bo.tbo.base.vma_node.start - 1, 1);
	assert(drm_gem_mmap_obj(&bo.tbo.base, bo.tbo.base.size, &vma) == -EINVAL);
	assert(!exporter_calls && bo.tbo.base.refs == 1 && gets == ref_puts);
	bo.tbo.base.vma_node.start = 0;
	vma = area(ULONG_MAX, 2);
	assert(drm_gem_mmap_obj(&bo.tbo.base, bo.tbo.base.size, &vma) == -EOVERFLOW);
	assert(exporter_calls == 1 && bo.tbo.base.refs == 1 && gets == ref_puts);
}

int main(void)
{
	const unsigned long offsets[] = { 0, 1, 7, 8, ULONG_MAX };
	const unsigned long lengths[] = { 1, 2, 8, 9 };
	const int errors[] = { -ENOMEM, -EIO, -EAGAIN };
	struct vm_area_struct vma;

	for (unsigned int wc = 0; wc < 2; wc++) {
		for (unsigned int i = 0; i < 5; i++) {
			for (unsigned int j = 0; j < 4; j++) {
				unsigned long off = offsets[i], count = lengths[j];
				bool valid = off < 8 && count <= 8 - off;
				int ret;

				reset();
				loonggpu_client_map_wc = wc;
				vma = area(off, count);
				ret = loonggpu_fbdev_fb_mmap(&info, &vma);
				assert(ret == (valid ? 0 : -EINVAL));
				if (valid) {
					assert(gem_calls == 1 && ttm_calls == 1);
					check_and_close(&vma, off);
				} else {
					assert(!gets && !ref_puts && !gem_calls && !ttm_calls);
					assert(vma.vm_pgoff == off && bo.tbo.base.refs == 1);
				}
			}
		}
	}
	for (unsigned int error = 0; error < 5; error++) {
		reset();
		vma = area(1, 1);
		if (error < 3)
			ttm_error = errors[error];
		else if (error == 3)
			bo.no_cpu_map = true;
		else
			vma.shared = false;
		assert(loonggpu_fbdev_fb_mmap(&info, &vma) ==
		       (error < 3 ? errors[error] : error == 3 ? -EACCES : -EINVAL));
		assert(bo.tbo.base.refs == 1 && gets == ref_puts);
		assert(gem_calls == 1 && ttm_calls == (error != 3));
	}

	/* DRM mmap already translated the offset and owns its own temporary ref. */
	reset();
	vma = area(bo.tbo.base.vma_node.start + 1, 1);
	vma.vm_ops = NULL;
	drm_gem_object_get(&bo.tbo.base);
	assert(!loonggpu_gem_object_mmap(&bo.tbo.base, &vma));
	assert(!gem_calls);
	check_and_close(&vma, 1);
	reset();
	vma = area(bo.tbo.base.vma_node.start, 1);
	bo.no_cpu_map = true;
	drm_gem_object_get(&bo.tbo.base);
	assert(loonggpu_gem_object_mmap(&bo.tbo.base, &vma) == -EACCES);
	drm_gem_object_put(&bo.tbo.base);
	assert(bo.tbo.base.refs == 1 && gets == ref_puts);

	for (unsigned int missing = 0; missing < 3; missing++) {
		reset();
		vma = area(0, 1);
		if (missing == 0)
			info.par = NULL;
		else if (missing == 1)
			helper.fb = NULL;
		else
			fb.obj = NULL;
		assert(loonggpu_fbdev_fb_mmap(&info, &vma) == -ENODEV);
		assert(!gets && !ref_puts && !gem_calls && !ttm_calls);
	}
	check_import();
	printf("GEM mmap: local/import offsets, VMA owners, refs and error paths PASS\n");
	return 0;
}
