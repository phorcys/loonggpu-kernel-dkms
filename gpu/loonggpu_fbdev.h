// SPDX-License-Identifier: MIT
/*
 * Framebuffer console support for the display half.
 */
#ifndef LOONGGPU_FBDEV_H
#define LOONGGPU_FBDEV_H

struct drm_device;
struct drm_fb_helper;
struct drm_fb_helper_surface_size;

/* The console surface: allocates a pinned dumb buffer, wraps it in a
 * framebuffer and fills the fb_info.  Registered through drm_driver.fbdev_probe. */
int loonggpu_fbdev_probe(struct drm_fb_helper *helper,
			 struct drm_fb_helper_surface_size *sizes);

/* Register the fbdev client, after the DRM device is up. */
void loonggpu_fbdev_setup(struct drm_device *dev);

#endif
