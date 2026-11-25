// SPDX-License-Identifier: MIT
/*
 * Standard VESA eDP backlight over AUX. Brightness encoding and restoration
 * belong to the DRM helper; board PWM/GPIO backlights need a board driver.
 */
#include <linux/backlight.h>
#include <linux/device.h>
#include <linux/slab.h>

#include <drm/display/drm_dp_helper.h>

#include "loonggpu_dc_backlight.h"
#include "loonggpu_dc_hw.h"

struct loonggpu_edp_backlight {
	struct drm_dp_aux *aux;
	struct drm_edp_backlight_info info;
	/* Core update_lock nests outside this lock; modeset never reverses it. */
	struct mutex lock;
	bool panel_enabled;
	bool configured;
};

static int loonggpu_edp_backlight_update(struct backlight_device *bd)
{
	struct loonggpu_edp_backlight *bl = bl_get_data(bd);
	int brightness, ret;

	mutex_lock(&bl->lock);
	brightness = backlight_get_brightness(bd);
	if (!bl->panel_enabled || !brightness) {
		/* Even a failed disable invalidates the cached programming state. */
		bl->configured = false;
		ret = drm_edp_backlight_disable(bl->aux, &bl->info);
	} else if (!bl->configured) {
		ret = drm_edp_backlight_enable(bl->aux, &bl->info, brightness);
		if (!ret)
			bl->configured = true;
	} else {
		ret = drm_edp_backlight_set_level(bl->aux, &bl->info, brightness);
		if (ret)
			bl->configured = false;
	}
	mutex_unlock(&bl->lock);
	return ret;
}

static const struct backlight_ops loonggpu_edp_backlight_ops = {
	.update_status = loonggpu_edp_backlight_update,
};

int loonggpu_dc_backlight_enable(struct loonggpu_dc_hw *hw, u32 link, bool enable)
{
	struct loonggpu_edp_backlight *bl;
	struct backlight_device *bd;

	if (!hw || link >= LOONGGPU_DC_MAX_LINKS)
		return -EINVAL;
	bd = hw->backlight[link];
	if (!bd)
		return 0;

	bl = bl_get_data(bd);
	mutex_lock(&bl->lock);
	bl->panel_enabled = enable;
	if (!enable)
		bl->configured = false;
	mutex_unlock(&bl->lock);
	/* Preserve the user's brightness and blanking request across modesets. */
	return backlight_update_status(bd);
}

int loonggpu_dc_backlight_init(struct loonggpu_dc_hw *hw, u32 link)
{
	struct backlight_properties props = { 0 };
	struct loonggpu_edp_backlight *bl;
	struct backlight_device *bd;
	u8 edp_dpcd[EDP_DISPLAY_CTL_CAP_SIZE], current_mode;
	u32 current_level;
	char name[64];
	int ret;

	if (!hw || !hw->pdev || link >= hw->links ||
	    link >= LOONGGPU_DC_MAX_LINKS || hw->link_type[link] != LOONGGPU_DC_LINK_EDP)
		return -EINVAL;
	if (hw->backlight[link])
		return -EEXIST;

	ret = drm_dp_dpcd_read_data(&hw->aux[link].base, DP_EDP_DPCD_REV,
				    edp_dpcd, sizeof(edp_dpcd));
	if (ret < 0)
		return ret;
	/* No board GPIO/PWM control has been established for hybrid panels. */
	if (!drm_edp_backlight_supported(edp_dpcd) ||
	    !(edp_dpcd[1] & DP_EDP_BACKLIGHT_AUX_ENABLE_CAP) ||
	    !(edp_dpcd[2] & DP_EDP_BACKLIGHT_BRIGHTNESS_AUX_SET_CAP))
		return -EOPNOTSUPP;

	bl = kzalloc_obj(*bl);
	if (!bl)
		return -ENOMEM;
	bl->aux = &hw->aux[link].base;
	mutex_init(&bl->lock);
	ret = drm_edp_backlight_init(bl->aux, &bl->info, 0, 0, edp_dpcd,
				     &current_level, &current_mode, false);
	if (ret < 0)
		goto free_bl;
	if (!bl->info.max) {
		ret = -EINVAL;
		goto free_bl;
	}

	props.type = BACKLIGHT_RAW;
	props.max_brightness = bl->info.max;
	props.brightness = min_t(u32, current_level, bl->info.max);
	props.power = BACKLIGHT_POWER_ON;
	snprintf(name, sizeof(name), "loonggpu-%s-edp%u", pci_name(hw->pdev), link);
	bd = backlight_device_register(name, &hw->pdev->dev, bl,
				       &loonggpu_edp_backlight_ops, &props);
	if (IS_ERR(bd)) {
		ret = PTR_ERR(bd);
		goto free_bl;
	}
	hw->backlight[link] = bd;
	return 0;

free_bl:
	kfree(bl);
	return ret;
}

void loonggpu_dc_backlight_fini(struct loonggpu_dc_hw *hw)
{
	u32 i;

	if (!hw)
		return;

	/* Drain sysfs callbacks before releasing their AUX owner or private data. */
	for (i = 0; i < LOONGGPU_DC_MAX_LINKS; i++) {
		struct backlight_device *bd = hw->backlight[i];
		struct loonggpu_edp_backlight *bl;

		if (!bd)
			continue;
		bl = bl_get_data(bd);
		backlight_device_unregister(bd);
		hw->backlight[i] = NULL;
		kfree(bl);
	}
}
