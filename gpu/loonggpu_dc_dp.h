/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_DC_DP_H_
#define _LOONGGPU_DC_DP_H_

#include <linux/types.h>
#include <drm/display/drm_dp_helper.h>
#include <drm/drm_modes.h>

struct drm_display_mode;
struct drm_device;

struct loonggpu_dc_hw;

struct loonggpu_dc_aux {
	struct drm_dp_aux base;
	struct loonggpu_dc_hw *hw;
	struct drm_device *drm;
	u32 link;
	bool registered;
	char name[48];
};

void loonggpu_dc_dp_aux_init(struct loonggpu_dc_hw *hw, struct drm_device *drm);
void loonggpu_dc_dp_aux_fini(struct loonggpu_dc_hw *hw);
void loonggpu_dc_dp_aux_suspend(struct loonggpu_dc_hw *hw);
int loonggpu_dc_dp_aux_resume(struct loonggpu_dc_hw *hw);

int loonggpu_dc_dpcd_read(struct loonggpu_dc_hw *hw, int link, u32 addr,
			  u8 *buf, u8 len);
int loonggpu_dc_dpcd_write(struct loonggpu_dc_hw *hw, int link, u32 addr,
			   const u8 *buf, u8 len);
int loonggpu_dc_dp_probe_sink(struct loonggpu_dc_hw *hw, int link);
int loonggpu_dc_dp_noaudio_init(struct loonggpu_dc_hw *hw, int link);
enum drm_mode_status loonggpu_dc_dp_mode_valid(const struct drm_display_mode *mode);
enum drm_mode_status
loonggpu_dc_dp_sink_mode_valid(const struct drm_display_mode *mode, const u8 *dpcd);
bool loonggpu_dc_dp_can_reuse_boot(struct loonggpu_dc_hw *hw, int link,
				 const struct drm_display_mode *mode);
int loonggpu_dc_dp_train(struct loonggpu_dc_hw *hw, int link,
			 const struct drm_display_mode *mode);

#endif
