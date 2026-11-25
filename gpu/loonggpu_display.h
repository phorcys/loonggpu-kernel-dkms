/* SPDX-License-Identifier: MIT */
/*
 * Display controller (DC) objects.
 *
 * The DC is a separate PCI function (00:06.1, 0014:7a46) that shares the
 * DRM device with the GPU function.  This file owns the atomic-only KMS
 * objects: one CRTC, one primary plane, one encoder and one connector.  The
 * register layer that drives the hardware is a separate concern
 * (loonggpu_dc_hw.c) so the atomic model can be reviewed and tested without
 * knowing a single register offset.
 */
#ifndef _LOONGGPU_DISPLAY_H_
#define _LOONGGPU_DISPLAY_H_

#include <linux/types.h>

struct loonggpu_device;
struct drm_device;
struct seq_file;

int loonggpu_display_init(struct loonggpu_device *adev);
void loonggpu_display_fini(struct loonggpu_device *adev);
int loonggpu_display_suspend(struct loonggpu_device *adev);
int loonggpu_display_resume(struct loonggpu_device *adev);

/*
 * Per-CRTC plane/cursor/vblank read-back for the debugfs state file.  It lives
 * here because the KMS objects are private to loonggpu_display.c; the debugfs
 * file only asks for the lines to add.
 */
void loonggpu_display_debugfs_state(struct loonggpu_device *adev,
				    struct seq_file *m);

/*
 * A primary plane's source window for debugfs: geometry, calculated physical
 * address and a byte copy with the original pitch and zeroed row padding.
 * These are KMS state snapshots, not hardware captures.
 */
int loonggpu_display_scanout_geometry(struct loonggpu_device *adev, u32 *width,
				      u32 *height, u32 *pitch, u64 *addr,
				      u32 *format);
int loonggpu_display_scanout_copy(struct loonggpu_device *adev, void *dst,
				  size_t capacity, size_t *used);

#endif /* _LOONGGPU_DISPLAY_H_ */
