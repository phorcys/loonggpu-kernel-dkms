// SPDX-License-Identifier: MIT
/* Check HDMI TX gating, workaround scope and preservation of other fields. */
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#include "../gpu/loonggpu_dc_reg.h"
#define LOONGGPU_DC_LINK_HDMI 1
#define LOONGGPU_DC_LINK_EDP 3
#define LG200_HDMI_IFACE 0
#define dev_info(...) ((void)0)
#define dev_warn(...) ((void)0)
struct loonggpu_dc_hw {
	const struct loonggpu_dc_regs *regs;
	u8 link_type[2];
	void *backlight[2];
	int pll_lock;
};
static const struct loonggpu_dc_regs layout = {
	.crtc = {{ .cfg = 0, .panelcfg = 1 }},
	.global = { .gpio_cfg_off = 2 },
	.hdmi = {{ .ctrl = 3, .phy_cfg0 = 4 }},
};
static u32 mmio[5];
static int locked, guarded_accesses;
static unsigned int reset_edges, clear_after, slept_ms;
static bool hdmi = true;
static void msleep(unsigned int ms)
{
	assert(!locked);
	slept_ms += ms;
	if (ms == 10) {
		assert(!(mmio[0] & (LOONGGPU_CRTC_CFG_ENABLE |
				    LOONGGPU_CRTC_CFG_RESET)));
		return;
	}
	assert(ms == 30);
	assert(mmio[0] & LOONGGPU_CRTC_CFG_ENABLE);
	if (hdmi) {
		assert(mmio[3] & 1);
		assert(mmio[4] & BIT(29));
	}
	/* Fault appears only after active scanout, never during mode setup. */
	if (reset_edges < clear_after)
		mmio[0] |= LOONGGPU_CRTC_CFG_OVERFLOW;
	else
		mmio[0] &= ~LOONGGPU_CRTC_CFG_OVERFLOW;
}
static void mutex_lock(int *lock)
{
	assert(!locked);
	locked = 1;
}
static void mutex_unlock(int *lock)
{
	assert(locked);
	locked = 0;
}
static u32 lg200_link(u32 link) { return link; }
static u32 lg200_crtc_index(struct loonggpu_dc_hw *hw, u32 link) { return 0; }
static int loonggpu_dc_backlight_enable(struct loonggpu_dc_hw *hw,
				       u32 link, bool enable)
{
	return 0;
}
static void check_access(u32 reg)
{
	if (reg < 2)
		return;
	assert(locked);
	if (reg >= 3) {
		assert(mmio[2] == 0xffff);
		guarded_accesses++;
	}
}
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	check_access(reg);
	return mmio[reg];
}
static void loonggpu_dc_write32(struct loonggpu_dc_hw *hw, u32 reg, u32 val)
{
	check_access(reg);
	if (!reg) {
		if ((mmio[0] & LOONGGPU_CRTC_CFG_RESET) &&
		    !(val & LOONGGPU_CRTC_CFG_RESET))
			reset_edges++;
		/* Status is read-only; a cfg write cannot clear the fault. */
		assert(!(val & (LOONGGPU_CRTC_CFG_OVERFLOW |
			       LOONGGPU_CRTC_CFG_FB_NUMBER)));
		val |= mmio[0] & (LOONGGPU_CRTC_CFG_OVERFLOW |
				 LOONGGPU_CRTC_CFG_FB_NUMBER);
	}
	mmio[reg] = val;
}
#include "hdmi-enable.inc"

static int bridge_cycle(struct loonggpu_dc_hw *hw, u32 link, bool on)
{
	unsigned int before = slept_ms;
	u32 ctrl = mmio[3], phy = mmio[4];

	assert(!lg200_dc_crtc_enable(hw, link, on));
	/* Raster must not touch TX or run startup checking. */
	assert(slept_ms == before && mmio[3] == ctrl && mmio[4] == phy);
	return lg200_dc_link_enable(hw, link, on);
}

int main(void)
{
	struct loonggpu_dc_hw hw = { .regs = &layout,
		.link_type = { LOONGGPU_DC_LINK_HDMI } };
	u32 ctrl = 0xa5000382, phy = 0xc0000116;

	for (u32 saved = 0; saved <= 15; saved++) {
		mmio[2] = saved;
		mmio[3] = ctrl;
		mmio[4] = phy;
		assert(!bridge_cycle(&hw, 0, true));
		assert(mmio[3] == (ctrl | 1));
		assert(mmio[4] == (phy | BIT(29)));
		assert(mmio[2] == saved && !locked);
		assert(!bridge_cycle(&hw, 0, false));
		assert(mmio[3] == ctrl && mmio[4] == phy);
		assert(mmio[2] == saved && !locked);
	}
	assert(guarded_accesses == 16 * 2 * 4);
	hw.link_type[0] = LOONGGPU_DC_LINK_EDP;
	hdmi = false;
	guarded_accesses = 0;
	assert(!bridge_cycle(&hw, 0, true));
	assert(!bridge_cycle(&hw, 0, false));
	assert(!guarded_accesses && !locked);
	/* Delayed startup faults, both transports; exhausted recovery must stop. */
	for (unsigned int type = 0; type < 2; type++) {
		hdmi = !type;
		hw.link_type[0] = hdmi ? LOONGGPU_DC_LINK_HDMI : LOONGGPU_DC_LINK_EDP;
		for (unsigned int rounds = 0; rounds <= LG200_CRTC_RESET_RETRIES + 1;
		     rounds++) {
			unsigned int expected = rounds > LG200_CRTC_RESET_RETRIES ?
				LG200_CRTC_RESET_RETRIES : rounds;
			unsigned int before_disable;
			int ret;

			memset(mmio, 0, sizeof(mmio));
			mmio[0] = LOONGGPU_CRTC_CFG_RESET | LOONGGPU_CRTC_CFG_FORMAT16 |
				LOONGGPU_CRTC_CFG_FB_NUMBER;
			mmio[1] = 0x80000001;
			mmio[2] = 0xa;
			mmio[3] = ctrl;
			mmio[4] = phy;
			reset_edges = slept_ms = 0;
			clear_after = rounds;
			ret = bridge_cycle(&hw, 0, true);
			assert(ret == (rounds > LG200_CRTC_RESET_RETRIES ? -EIO : 0));
			assert(reset_edges == expected);
			if (rounds)
				assert(slept_ms == 30 + expected * 40);
			assert(!!(mmio[0] & LOONGGPU_CRTC_CFG_ENABLE) == !ret);
			assert((mmio[0] & LOONGGPU_CRTC_CFG_FORMAT_MASK) ==
			       LOONGGPU_CRTC_CFG_FORMAT16);
			assert(mmio[0] & LOONGGPU_CRTC_CFG_FB_NUMBER);
			assert(mmio[0] & LOONGGPU_CRTC_CFG_RESET);
			assert(mmio[2] == 0xa && !locked);
			if (ret) {
				assert(!(mmio[1] & (LOONGGPU_CRTC_PANCFG_DE |
						    LOONGGPU_CRTC_PANCFG_CLKEN)));
				assert(mmio[3] == ctrl && mmio[4] == phy);
			}
			before_disable = slept_ms;

			assert(!bridge_cycle(&hw, 0, false));
			assert(slept_ms == before_disable);
			assert(reset_edges == expected);
		}
	}
	puts("DC startup: delayed fault recovery, bounded failure/stop, disable no wait passed");
	puts("DC HDMI enable: guarded TX transitions, GPIO restore and eDP isolation passed");
	return 0;
}
