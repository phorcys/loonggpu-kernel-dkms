// SPDX-License-Identifier: MIT
/* KMS must reject timing encodings absent from the DC programming path. */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned int u32;
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "../gpu/loonggpu_dc_reg.h"
#include "dc-limits.inc"
/* Stable DRM UAPI flag values, also checked against the kernel in the review. */
#define DRM_MODE_FLAG_PHSYNC BIT(0)
#define DRM_MODE_FLAG_NHSYNC BIT(1)
#define DRM_MODE_FLAG_PVSYNC BIT(2)
#define DRM_MODE_FLAG_NVSYNC BIT(3)
#define DRM_MODE_FLAG_INTERLACE BIT(4)
#define DRM_MODE_FLAG_DBLSCAN BIT(5)
#define DRM_MODE_FLAG_CSYNC BIT(6)
#define DRM_MODE_FLAG_PCSYNC BIT(7)
#define DRM_MODE_FLAG_NCSYNC BIT(8)
#define DRM_MODE_FLAG_HSKEW BIT(9)
#define DRM_MODE_FLAG_DBLCLK BIT(12)
#define DRM_MODE_FLAG_CLKDIV2 BIT(13)
#define DRM_MODE_FLAG_3D_MASK (0x1fu << 14)
enum drm_mode_status {
	MODE_OK, MODE_NO_INTERLACE, MODE_NO_DBLESCAN, MODE_BAD,
	MODE_CLOCK_LOW, MODE_BAD_HVALUE, MODE_BAD_VVALUE,
	MODE_NOCLOCK,
};

struct drm_crtc { void *dev; };

struct drm_display_mode {
	int clock, htotal, hsync_end, vtotal, vsync_end, vscan;
	u32 flags;
	int hdisplay, vdisplay;
};

struct loonggpu_dc_hw;
struct hw_ops {
	enum drm_mode_status (*mode_valid)(struct loonggpu_dc_hw *hw, u32 link,
					   const struct drm_display_mode *mode);
};

struct loonggpu_dc_hw { struct hw_ops *ops; };

struct loonggpu_device { struct loonggpu_dc_hw *dc_hw; };

struct loonggpu_display_link { u32 link; };

static struct loonggpu_device device;
static struct loonggpu_display_link link = { .link = 2 };
static int backend_calls;

static struct loonggpu_device *to_loonggpu(void *dev) { return &device; }

static struct loonggpu_display_link *loonggpu_crtc_to_link(struct drm_crtc *crtc)
{
	return &link;
}

static enum drm_mode_status backend_check(struct loonggpu_dc_hw *hw, u32 index,
					  const struct drm_display_mode *mode)
{
	assert(hw == device.dc_hw && index == 2 && mode->clock == 65000);
	backend_calls++;
	return MODE_NOCLOCK;
}

#include "mode-valid.inc"

int main(void)
{
	const struct drm_display_mode modes[] = {
		{ 65000, 1344, 1184, 806, 777, 1,
		  DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC, 1024, 768 },
		{ 148500, 2200, 2052, 1125, 1089, 1,
		  DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC, 1920, 1080 },
		{ 157250, 2080, 2000, 1260, 1209, 0,
		  DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, 1920, 1200 },
	};
	const u32 unsupported[] = {
		DRM_MODE_FLAG_CSYNC, DRM_MODE_FLAG_CSYNC | DRM_MODE_FLAG_PCSYNC,
		DRM_MODE_FLAG_CSYNC | DRM_MODE_FLAG_NCSYNC,
		DRM_MODE_FLAG_PCSYNC, DRM_MODE_FLAG_NCSYNC, DRM_MODE_FLAG_HSKEW,
		DRM_MODE_FLAG_DBLCLK, DRM_MODE_FLAG_CLKDIV2,
	};
	struct drm_crtc crtc = {};
	struct drm_display_mode mode;

	for (unsigned int i = 0; i < ARRAY_SIZE(modes); i++) {
		mode = modes[i];
		assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_OK);
		assert(!memcmp(&mode, &modes[i], sizeof(mode)));
		for (unsigned int j = 0; j < ARRAY_SIZE(unsupported); j++) {
			mode = modes[i];
			mode.flags |= unsupported[j];
			assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_BAD);
		}
		/* All eight defined stereo layouts need unimplemented transport state. */
		for (unsigned int layout = 1; layout <= 8; layout++) {
			mode = modes[i];
			mode.flags |= layout << 14;
			assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_BAD);
		}
	}
	mode = modes[0];
	mode.flags = DRM_MODE_FLAG_INTERLACE;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_NO_INTERLACE);
	mode.flags = DRM_MODE_FLAG_DBLSCAN;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_NO_DBLESCAN);
	mode.flags = 0;
	mode.vscan = 2;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_BAD);
	mode.vscan = 1;
	mode.clock = 0;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_CLOCK_LOW);
	mode.clock = -1;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_CLOCK_LOW);
	mode = modes[0];
	mode.htotal = LOONGGPU_CRTC_HTOTAL_MASK;
	mode.hsync_end = LOONGGPU_CRTC_HSYNC_END_MASK;
	mode.vtotal = LOONGGPU_CRTC_VTOTAL_MASK;
	mode.vsync_end = LOONGGPU_CRTC_VSYNC_END_MASK;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_OK);
	mode.htotal++;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_BAD_HVALUE);
	mode.htotal--;
	mode.vtotal++;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_BAD_VVALUE);
	{
		struct hw_ops ops = { .mode_valid = backend_check };
		struct loonggpu_dc_hw hw = { .ops = &ops };

		device.dc_hw = &hw;
		mode = modes[0];
		assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_NOCLOCK);
		assert(backend_calls == 1);
		mode.flags |= DRM_MODE_FLAG_INTERLACE;
		assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_NO_INTERLACE);
		assert(backend_calls == 1);
		device.dc_hw = NULL;
	}
	/* Enlarging the desktop must not enlarge the supported output raster. */
	mode = modes[0];
	mode.hdisplay = 4096;
	mode.htotal = 4400;
	mode.hsync_end = 4200;
	mode.vdisplay = 2160;
	mode.vtotal = 2250;
	mode.vsync_end = 2175;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_OK);
	mode.hdisplay++;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_BAD_HVALUE);
	mode.hdisplay--;
	mode.vdisplay++;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_BAD_VVALUE);
	mode.hdisplay = 1920;
	mode.htotal = 2200;
	mode.hsync_end = 2052;
	mode.vdisplay = 2280;
	mode.vtotal = 2320;
	mode.vsync_end = 2300;
	assert(loonggpu_crtc_mode_valid(&crtc, &mode) == MODE_BAD_VVALUE);
	puts("Mode validation: progressive controls, stereo/sync rejection and field limits PASS");
	return 0;
}
