/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_DC_BACKLIGHT_H_
#define _LOONGGPU_DC_BACKLIGHT_H_

#include <linux/types.h>

struct loonggpu_dc_hw;

int loonggpu_dc_backlight_init(struct loonggpu_dc_hw *hw, u32 link);
int loonggpu_dc_backlight_enable(struct loonggpu_dc_hw *hw, u32 link,
				 bool enable);
void loonggpu_dc_backlight_fini(struct loonggpu_dc_hw *hw);

#endif
