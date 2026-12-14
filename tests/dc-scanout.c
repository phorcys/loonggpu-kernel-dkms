// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef int64_t ktime_t;
struct loonggpu_dc_crtc_regs { u32 display_pos; };
struct loonggpu_dc_regs { struct loonggpu_dc_crtc_regs crtc[2]; };
struct loonggpu_dc_hw;
struct drm_display_mode;
struct test_ops {
	bool (*scanout_position)(struct loonggpu_dc_hw *, u32, int *, int *,
				 ktime_t *, ktime_t *, const struct drm_display_mode *);
};
struct loonggpu_dc_hw {
	const struct test_ops *ops;
	const struct loonggpu_dc_regs *regs;
	u32 link_type[2];
};
struct loonggpu_device { struct loonggpu_dc_hw *dc_hw; };
struct loonggpu_display_link { u32 link; };
struct drm_crtc {
	struct loonggpu_device *dev;
	struct loonggpu_display_link *link;
};
struct drm_display_mode { int crtc_htotal, crtc_vtotal, crtc_vdisplay; };
#define to_loonggpu(dev) (dev)
#define loonggpu_crtc_to_link(crtc) ((crtc)->link)

static u32 raw, expected_reg;
static int reads;
static ktime_t clock_value;
static ktime_t ktime_get(void)
{
	return ++clock_value;
}
static u32 loonggpu_dc_crtc_index(const u32 *types, u32 link)
{
	/* Test compacted/reordered links independently of physical DC numbering. */
	return types[link];
}
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	(void)hw;
	assert(reg == expected_reg);
	reads++;
	return raw;
}

#include "scanout.inc"

int main(void)
{
	const struct loonggpu_dc_regs regs = { .crtc = { {0x70}, {0x470} } };
	const struct test_ops ops = { lg200_scanout_position };
	struct loonggpu_dc_hw hw = { .ops = &ops, .regs = &regs, .link_type = {1, 0} };
	struct loonggpu_device adev = { .dc_hw = &hw };
	struct loonggpu_display_link link = {0};
	struct drm_crtc crtc = { .dev = &adev, .link = &link };
	struct drm_display_mode mode = {2200, 1125, 1080};
	ktime_t start, end;
	int x, y;

	/* Captured HDMI IRQ tuple; low half is horizontal, high half vertical. */
	expected_reg = 0x470;
	raw = (1083u << 16) | 202;
	assert(loonggpu_crtc_get_scanout_position(&crtc, true, &y, &x,
						 &start, &end, &mode));
	assert(x == 404 && y == -42 && end > start && reads == 1);
	/* Valid horizontal position beyond vtotal must not be rejected as Y. */
	raw = (100u << 16) | 1000;
	assert(loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						 NULL, NULL, &mode));
	assert(x == 2000 && y == 100);
	for (int axis = 0; axis < 2; axis++) {
		raw = axis ? (1125u << 16) : 1100;
		assert(!loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						  NULL, NULL, &mode));
	}
	link.link = 1;
	expected_reg = 0x70;
	mode = (struct drm_display_mode){2080, 1260, 1200};
	raw = (1202u << 16) | 220;
	assert(loonggpu_crtc_get_scanout_position(&crtc, true, &y, &x,
						 NULL, NULL, &mode));
	assert(x == 440 && y == -58);
	/* Observed last horizontal count before each native line wraps. */
	raw = 1039;
	assert(loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						 NULL, NULL, &mode));
	assert(x == 2078 && y == 0);
	raw = 1040;
	assert(!loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						  NULL, NULL, &mode));
	link.link = 0;
	expected_reg = 0x470;
	mode = (struct drm_display_mode){2200, 1125, 1080};
	raw = 1099;
	assert(loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						 NULL, NULL, &mode));
	assert(x == 2198 && y == 0);
	mode = (struct drm_display_mode){1344, 806, 768};
	raw = (805u << 16) | 671;
	assert(loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						 NULL, NULL, &mode));
	assert(x == 1342 && y == -1);
	raw = 672;
	assert(!loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						  NULL, NULL, &mode));
	hw.regs = NULL;
	assert(!loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						  NULL, NULL, &mode));
	adev.dc_hw = NULL;
	assert(!loonggpu_crtc_get_scanout_position(&crtc, false, &y, &x,
						  NULL, NULL, &mode));
	puts("Scanout: XY order, pixel-pair scaling, bounds, routing and read timing PASS");
	/* These software assertions do not validate the physical scan origin. */
	return 0;
}
