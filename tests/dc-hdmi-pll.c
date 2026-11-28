// SPDX-License-Identifier: MIT
/* PLL selection arithmetic, independent of PHY register or lock behavior. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define LOONGGPU_DC_MAX_LINKS 4
#define LOONGGPU_DC_LINK_HDMI 1
#define LOONGGPU_DC_LINK_DP 2
#define LOONGGPU_DC_LINK_EDP 3
enum drm_mode_status { MODE_OK, MODE_CLOCK_LOW, MODE_CLOCK_HIGH, MODE_NOCLOCK, MODE_BAD };

struct drm_display_mode { int clock; };

struct loonggpu_dc_hw { u32 link_type[4]; };

static unsigned int dp_checks;
static enum drm_mode_status loonggpu_dc_dp_mode_valid(const struct drm_display_mode *mode)
{
	assert(mode->clock == 594000);
	dp_checks++;
	return MODE_NOCLOCK;
}

struct lg200_mpll { u32 multiplier, tx_clkdiv, tx_rate; };
#include "hdmi-pll.inc"

int main(void)
{
	/* Exact expected clocks from the reference divider formula, in kHz. */
	static const struct { u32 requested, expected; } cases[] = {
		{25175, 25200}, {25200, 25200}, {27000, 27000},
		{40000, 40050}, {65000, 64800}, {74250, 74250},
		{108000, 108000}, {148500, 148500}, {297000, 297000},
		/* Multiplier 120 was omitted by the old center-out loop. */
		{1296000, 1296000}, {UINT32_MAX, 1296000}, {1, 11205},
	};
	struct lg200_mpll cfg = { 7, 7, 7 };

	assert(!lg200_calc_phy_clk(0, &cfg));
	assert(cfg.multiplier == 7 && cfg.tx_clkdiv == 7 && cfg.tx_rate == 7);
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		u64 numerator, denominator;

		assert(lg200_calc_phy_clk(cases[i].requested, &cfg));
		assert(cfg.multiplier >= 83 && cfg.multiplier <= 120);
		numerator = 54000ull * cfg.multiplier;
		denominator = 5 * cfg.tx_clkdiv * cfg.tx_rate;
		assert(numerator == (u64)cases[i].expected * denominator);
	}
	assert(lg200_calc_phy_clk(148500, &cfg));
	assert(cfg.multiplier == 110 && cfg.tx_clkdiv == 1 && cfg.tx_rate == 8);
	for (unsigned int i = 0; i < 9; i++)
		assert(lg200_hdmi_clock_valid(cases[i].requested, &cfg) == MODE_OK);
	assert(lg200_hdmi_clock_valid(0, &cfg) == MODE_CLOCK_LOW);
	assert(lg200_hdmi_clock_valid(1, &cfg) == MODE_NOCLOCK);
	assert(lg200_hdmi_clock_valid(340001, &cfg) == MODE_CLOCK_HIGH);
	assert(lg200_hdmi_clock_valid(594000, &cfg) == MODE_CLOCK_HIGH);
	assert(lg200_hdmi_clock_valid(UINT32_MAX, &cfg) == MODE_CLOCK_HIGH);
	/* Adjacent integer-kHz requests straddle each side of the 0.5% limit. */
	assert(lg200_hdmi_clock_valid(11149, &cfg) == MODE_NOCLOCK);
	assert(lg200_hdmi_clock_valid(11150, &cfg) == MODE_OK);
	assert(lg200_hdmi_clock_valid(11261, &cfg) == MODE_OK);
	assert(lg200_hdmi_clock_valid(11262, &cfg) == MODE_NOCLOCK);
	{
		struct loonggpu_dc_hw hw = {
			.link_type = { LOONGGPU_DC_LINK_EDP, LOONGGPU_DC_LINK_DP,
				       LOONGGPU_DC_LINK_HDMI },
		};
		struct drm_display_mode mode = { .clock = 594000 };

		assert(lg200_dc_mode_valid(&hw, 2, &mode) == MODE_CLOCK_HIGH);
		assert(lg200_dc_mode_valid(&hw, 0, &mode) == MODE_NOCLOCK);
		assert(lg200_dc_mode_valid(&hw, 1, &mode) == MODE_NOCLOCK);
		assert(dp_checks == 2);
		assert(lg200_dc_mode_valid(&hw, 3, &mode) == MODE_BAD);
		assert(lg200_dc_mode_valid(&hw, 4, &mode) == MODE_BAD);
	}
	puts("HDMI PLL: fractional-MHz targets, exact native tuple, range and overflow PASS");
	return 0;
}
