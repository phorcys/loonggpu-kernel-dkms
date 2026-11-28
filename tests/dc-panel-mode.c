// SPDX-License-Identifier: MIT
/* Firmware fallback must remain coherent after the live PHY changes. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define BIT(n) (1u << (n))
#define DRM_INFO(...) ((void)0)
#define DRM_MODE_TYPE_DRIVER BIT(0)
#define DRM_MODE_TYPE_PREFERRED BIT(1)
#define DRM_MODE_FLAG_NHSYNC BIT(0)
#define DRM_MODE_FLAG_PHSYNC BIT(1)
#define DRM_MODE_FLAG_NVSYNC BIT(2)
#define DRM_MODE_FLAG_PVSYNC BIT(3)
#include "../gpu/loonggpu_dc_reg.h"

struct drm_display_mode {
	int hdisplay, htotal, hsync_start, hsync_end;
	int vdisplay, vtotal, vsync_start, vsync_end;
	int clock;
	u32 type, flags;
};
struct drm_connector { void *dev; };
struct loonggpu_dc_hw {
	const struct loonggpu_dc_regs *regs;
	u8 link_type[LOONGGPU_DC_MAX_LINKS];
	struct {
		bool valid;
		u32 hdisplay, hsync, vdisplay, vsync;
	} boot_timing[LOONGGPU_DC_MAX_LINKS];
	struct { bool valid; u32 phy_cfg12; } boot_link[LOONGGPU_DC_MAX_LINKS];
};

static u32 live_divider;
static unsigned int reads, allocations, names;
static bool alloc_fail;
static struct drm_display_mode *probed;

/* Retained for the previous-production negative control. */
static u32 __attribute__((unused))
loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	reads++;
	return live_divider;
}

static u32 __attribute__((unused))
loonggpu_dc_dp_index(struct loonggpu_dc_hw *hw, u32 link)
{
	return 0;
}

static struct drm_display_mode *drm_mode_create(void *dev)
{
	allocations++;
	return alloc_fail ? NULL : calloc(1, sizeof(struct drm_display_mode));
}

static void drm_mode_set_name(struct drm_display_mode *mode)
{
	names++;
}

static void drm_mode_probed_add(struct drm_connector *connector,
				struct drm_display_mode *mode)
{
	assert(!probed);
	probed = mode;
}

#include "panel-mode.inc"

int main(void)
{
	const struct loonggpu_dc_regs regs = {};
	struct loonggpu_dc_hw hw = { .regs = &regs };
	struct drm_connector connector = {};
	const u32 later_dividers[] = { BIT(31) | 41, 0, 0xffffffff };

	for (unsigned int link = 0; link < LOONGGPU_DC_MAX_LINKS; link++) {
		hw.link_type[link] = LOONGGPU_DC_LINK_TYPE_EDP;
		hw.boot_timing[link].valid = true;
		hw.boot_timing[link].hdisplay = (2080 << 16) | 1920;
		hw.boot_timing[link].hsync = (2000 << 16) | 1968;
		hw.boot_timing[link].vdisplay = (1260 << 16) | 1200;
		hw.boot_timing[link].vsync = BIT(31) | (1209 << 16) | 1203;
		hw.boot_link[link].valid = true;
		/* Exact integer and fractional division controls: 150000/160000 kHz. */
		for (unsigned int fractional = 0; fractional < 2; fractional++) {
			hw.boot_link[link].phy_cfg12 = fractional ?
				BIT(31) | (57344 << 8) | 16 : BIT(31) | 18;
			for (unsigned int i = 0; i < sizeof(later_dividers) / sizeof(u32); i++) {
				live_divider = later_dividers[i];
				assert(loonggpu_internal_panel_mode(&hw, link, &connector));
				assert(probed && probed->clock == (fractional ? 160000 : 150000));
				assert(probed->hdisplay == 1920 && probed->htotal == 2080);
				assert(probed->hsync_start == 1968 && probed->hsync_end == 2000);
				assert(probed->vdisplay == 1200 && probed->vtotal == 1260);
				assert(probed->vsync_start == 1203 && probed->vsync_end == 1209);
				assert(probed->flags ==
				       (DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC));
				assert(probed->type ==
				       (DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED));
				assert(!reads && names == allocations);
				free(probed);
				probed = NULL;
			}
		}
		/* Missing snapshots and unusable clocks must not publish a mode. */
		for (unsigned int missing = 0; missing < 5; missing++) {
			struct loonggpu_dc_hw invalid = hw;
			unsigned int before = allocations;

			if (missing == 0)
				invalid.boot_timing[link].valid = false;
			else if (missing == 1)
				invalid.boot_link[link].valid = false;
			else if (missing == 2)
				invalid.boot_link[link].phy_cfg12 = BIT(31) | (57344 << 8);
			else if (missing == 3)
				invalid.boot_timing[link].hdisplay = 2080 << 16;
			else
				invalid.boot_timing[link].vdisplay = 1260 << 16;
			assert(!loonggpu_internal_panel_mode(&invalid, link, &connector));
			assert(!probed && allocations == before && !reads);
		}
	}
	alloc_fail = true;
	assert(!loonggpu_internal_panel_mode(&hw, 0, &connector));
	assert(!probed && !reads && names + 1 == allocations);
	puts("Panel fallback: saved raster/clock, later PHY changes, "
	     "missing snapshots and allocation PASS");
	return 0;
}
