// SPDX-License-Identifier: MIT
/*
 * Framebuffer console support.
 *
 * fbcon needs a framebuffer device to draw the console on, and after the boot
 * framebuffer has been evicted this is the only
 * one left.  The surface is an ordinary dumb buffer: pinned in VRAM so the DC
 * can scan it out, kmapped so the console can write it through the CPU, and
 * wrapped in a drm_framebuffer the plane can be pointed at.
 *
 * This kernel registers fbdev through drm_client_setup() and a driver-provided
 * fbdev_probe; it has no drm_fbdev_ttm helper (only the shmem one, and this
 * driver is TTM based), so the surface is built here.
 */
#include <linux/fb.h>
#include <linux/module.h>

#include <drm/drm_fb_helper.h>
#include <drm/drm_client.h>
#include <drm/drm_print.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_gem_ttm_helper.h>
#include <drm/ttm/ttm_bo.h>

#include <drm/clients/drm_client_setup.h>

#include "loonggpu_dc_reg.h"
#include "loonggpu_drv.h"
#include "loonggpu_fbdev.h"
#include "loonggpu_ttm.h"

#ifdef CONFIG_DRM_FBDEV_EMULATION
static int loonggpu_fbdev_fb_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	struct drm_fb_helper *helper = info->par;
	struct drm_gem_object *obj;

	if (!helper || !helper->fb)
		return -ENODEV;
	obj = drm_gem_fb_get_obj(helper->fb, 0);
	if (!obj)
		return -ENODEV;

	return loonggpu_gem_mmap_object(obj, vma);
}

static void loonggpu_fbdev_info_destroy(struct fb_info *info)
{
	struct drm_fb_helper *helper = info->par;
	struct drm_framebuffer *fb = helper->fb;

	drm_fb_helper_fini(helper);
	helper->fb = NULL;
	drm_framebuffer_put(fb);
	drm_client_release(&helper->client);
}

/* The core dereferences funcs even when all optional callbacks are absent. */
static const struct drm_fb_helper_funcs loonggpu_fbdev_helper_funcs = { };

/* Select drawing helpers from the TTM mapping's memory type. */
static const struct fb_ops loonggpu_fbdev_sys_ops = {
	.owner = THIS_MODULE,
	DRM_FB_HELPER_DEFAULT_OPS,
	__FB_DEFAULT_SYSMEM_OPS_RDWR,
	__FB_DEFAULT_SYSMEM_OPS_DRAW,
	.fb_mmap = loonggpu_fbdev_fb_mmap,
	.fb_destroy = loonggpu_fbdev_info_destroy,
};

static const struct fb_ops loonggpu_fbdev_io_ops = {
	.owner = THIS_MODULE,
	DRM_FB_HELPER_DEFAULT_OPS,
	__FB_DEFAULT_IOMEM_OPS_RDWR,
	__FB_DEFAULT_IOMEM_OPS_DRAW,
	.fb_mmap = loonggpu_fbdev_fb_mmap,
	.fb_destroy = loonggpu_fbdev_info_destroy,
};

/*
 * The console surface is pinned and mapped for as long as the framebuffer that
 * wraps it exists, so releasing them belongs here: the framebuffer can be torn
 * down (client unregister) long before the DRM device's drmm actions run, and a
 * BO released while still pinned trips TTM's pin_count warning.
 */
static void loonggpu_fbdev_fb_destroy(struct drm_framebuffer *fb)
{
	struct loonggpu_bo *bo;

	if (fb->obj[0]) {
		bo = loonggpu_bo_from_obj(fb->obj[0]);
		loonggpu_bo_kunmap(bo);
		loonggpu_bo_unpin(bo);
	}

	drm_gem_fb_destroy(fb);
}

static const struct drm_framebuffer_funcs loonggpu_fbdev_fb_funcs = {
	.destroy = loonggpu_fbdev_fb_destroy,
	.create_handle = drm_gem_fb_create_handle,
};

/*
 * Wrap a BO in a framebuffer without going through a handle: fbdev has no
 * drm_file. On success the framebuffer takes ownership of the caller's GEM
 * reference; drm_framebuffer_init() itself does not acquire GEM references.
 */
static struct drm_framebuffer *
loonggpu_fbdev_fb_create(struct drm_device *dev, struct loonggpu_bo *bo,
			 const struct drm_mode_fb_cmd2 *cmd)
{
	const struct drm_format_info *format;
	struct drm_framebuffer *fb;
	int ret;

	format = drm_get_format_info(dev, cmd->pixel_format, cmd->modifier[0]);
	if (!format)
		return ERR_PTR(-EINVAL);

	fb = kzalloc(sizeof(*fb), GFP_KERNEL);
	if (!fb)
		return ERR_PTR(-ENOMEM);

	fb->dev = dev;
	fb->obj[0] = &bo->tbo.base;
	fb->width = cmd->width;
	fb->height = cmd->height;
	fb->format = format;
	fb->pitches[0] = cmd->pitches[0];
	fb->offsets[0] = cmd->offsets[0];

	ret = drm_framebuffer_init(dev, fb, &loonggpu_fbdev_fb_funcs);
	if (ret) {
		kfree(fb);
		return ERR_PTR(ret);
	}

	return fb;
}

int loonggpu_fbdev_probe(struct drm_fb_helper *helper,
			 struct drm_fb_helper_surface_size *sizes)
{
	struct drm_device *dev = helper->dev;
	struct loonggpu_device *adev = to_loonggpu(dev);
	struct drm_mode_fb_cmd2 cmd = { 0 };
	struct drm_framebuffer *fb;
	struct loonggpu_bo *bo;
	struct fb_info *info;
	u32 pitch, size;
	int ret;

	if (sizes->surface_bpp == 24)
		sizes->surface_bpp = 32;

	cmd.width = sizes->surface_width;
	cmd.height = sizes->surface_height;
	/* One format for the console: XRGB8888 is what the legacy bpp/depth pair
	 * resolves to for 32bpp, and naming it directly keeps the lookup from
	 * depending on the depth the fbdev core happens to report. */
	sizes->surface_bpp = 32;
	sizes->surface_depth = 24;
	cmd.pixel_format = DRM_FORMAT_XRGB8888;

	/* The DC scans exactly the programmed stride, and it must be a multiple of
	 * LOONGGPU_CRTC_STRIDE_ALIGN - the same rule loonggpu_dumb_create follows. */
	pitch = ALIGN(cmd.width * DIV_ROUND_UP(sizes->surface_bpp, 8),
		      LOONGGPU_CRTC_STRIDE_ALIGN);
	cmd.pitches[0] = pitch;
	cmd.offsets[0] = 0;
	size = ALIGN(pitch * cmd.height, PAGE_SIZE);

	/* VRAM: the plane refuses to scan a buffer that is not resident there
	 * (loonggpu_plane_atomic_update checks TTM_PL_VRAM), and a VRAM resource's
	 * offset is a physical address the DC can fetch. */
	bo = loonggpu_bo_create(adev, size, 0, LOONGGPU_GEM_DOMAIN_VRAM);
	if (IS_ERR(bo)) {
		DRM_ERROR("fbdev: cannot allocate the console surface (%ld)\n",
			  PTR_ERR(bo));
		return PTR_ERR(bo);
	}

	/* Pinned so the scanout address cannot move, kmapped so the console can
	 * write it through the CPU (the cf b ops below do exactly that). */
	ret = loonggpu_bo_pin(bo);
	if (ret) {
		DRM_ERROR("fbdev: cannot pin the console surface (%d)\n", ret);
		goto err_put;
	}

	ret = loonggpu_bo_kmap(bo);
	if (ret) {
		DRM_ERROR("fbdev: cannot map the console surface (%d)\n", ret);
		goto err_unpin;
	}

	fb = loonggpu_fbdev_fb_create(dev, bo, &cmd);
	if (IS_ERR(fb)) {
		ret = PTR_ERR(fb);
		DRM_ERROR("fbdev: cannot create the framebuffer (%d)\n", ret);
		goto err_kunmap;
	}

	helper->funcs = &loonggpu_fbdev_helper_funcs;
	helper->fb = fb;

	/* This kernel's fbdev core allocates the fb_info before calling the
	 * driver's probe (helper->info), so there is nothing to allocate here. */
	info = helper->info;
	if (!info) {
		ret = -ENOMEM;
		helper->fb = NULL;
		goto err_fb;
	}

	info->fbops = bo->is_iomem ? &loonggpu_fbdev_io_ops :
				  &loonggpu_fbdev_sys_ops;
	/* fbcon draws into memory the DC also reads, and the pipe keeps scanning it
	 * across a VT switch, so the VT layer must not ask for a save/restore: the
	 * flag has to be true for exactly that reason (it was inverted). */
	info->skip_vt_switch = true;

	drm_fb_helper_fill_info(info, helper, sizes);

	if (bo->is_iomem) {
		info->flags &= ~FBINFO_VIRTFB;
		info->screen_base = (char __iomem *)bo->kptr;
	} else {
		info->flags |= FBINFO_VIRTFB;
		info->screen_buffer = bo->kptr;
	}
	info->screen_size = size;
	info->fix.smem_start = loonggpu_bo_gpu_offset(bo);
	info->fix.smem_len = size;

	DRM_INFO("fbdev: %ux%u, pitch %u, %u bytes at 0x%llx (cpu %s)\n",
		 cmd.width, cmd.height, pitch, size,
		 (unsigned long long)info->fix.smem_start,
		 bo->is_iomem ? "iomem" : "memory");

	/* The framebuffer now owns the initial GEM reference, pin and mapping. */
	return 0;

err_fb:
	drm_framebuffer_cleanup(fb);
	kfree(fb);
err_kunmap:
	loonggpu_bo_kunmap(bo);
err_unpin:
	loonggpu_bo_unpin(bo);
err_put:
	drm_gem_object_put(&bo->tbo.base);
	return ret;
}

#endif /* CONFIG_DRM_FBDEV_EMULATION */

/*
 * Register the configured DRM client (fbdev/log, or the core no-op stub).
 * Called after drm_dev_register(), so the console
 * has a device to attach to as soon as the boot framebuffer is gone.
 */
void loonggpu_fbdev_setup(struct drm_device *dev)
{
	drm_client_setup_with_fourcc(dev, DRM_FORMAT_XRGB8888);
}
