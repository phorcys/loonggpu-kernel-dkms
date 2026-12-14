// SPDX-License-Identifier: MIT
/*
 * LG210 display controller backend.
 *
 * LG210 is the next generation and is not documented yet; this backend exists
 * so the interfaces and the selection point are in place before the hardware
 * arrives (design decision D9).  Every entry reports that it cannot program
 * the hardware.
 */
#include <linux/errno.h>

#include "loonggpu_dc_hw.h"

static int lg210_dc_init(struct loonggpu_dc_hw *hw)
{
	return -EOPNOTSUPP;
}

static void lg210_dc_fini(struct loonggpu_dc_hw *hw)
{
}

static int lg210_dc_crtc_enable(struct loonggpu_dc_hw *hw, u32 link,
				bool enable)
{
	return -EOPNOTSUPP;
}

static int lg210_dc_crtc_mode_set(struct loonggpu_dc_hw *hw, u32 link,
				  const struct drm_display_mode *mode, u32 format)
{
	return -EOPNOTSUPP;
}

static int lg210_dc_plane_update(struct loonggpu_dc_hw *hw, u32 link,
				 u64 fb_addr, u32 pitch, u32 format,
				 const struct loonggpu_dc_flip_notify *notify)
{
	return -EOPNOTSUPP;
}

const struct loonggpu_dc_backend_ops loonggpu_dc_lg210_ops = {
	.name = "lg210",
	.generation = LOONGGPU_DC_LG210,
	.init = lg210_dc_init,
	.fini = lg210_dc_fini,
	.crtc_enable = lg210_dc_crtc_enable,
	.crtc_mode_set = lg210_dc_crtc_mode_set,
	.plane_update = lg210_dc_plane_update,
};
