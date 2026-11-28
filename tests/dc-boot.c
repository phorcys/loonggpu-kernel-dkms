// SPDX-License-Identifier: MIT
/* Execute the production eDP reuse gate with scripted source and sink state. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "../gpu/loonggpu_dc_reg.h"
#define LOONGGPU_DC_LINK_EDP 3
#define DP_LINK_STATUS_SIZE 6
#define DP_DPCD_REV 0
#define DP_MAX_LANE_COUNT_MASK 0x1f
#define DP_LINK_BW_SET 0x100
#define DP_LANE_COUNT_MASK 0x0f
#define DP_TRAINING_PATTERN_MASK 3
#define DP_LINK_SCRAMBLING_DISABLE BIT(5)
#define DP_SET_POWER 0x600
#define DP_SET_POWER_MASK 3
#define DP_SET_POWER_D0 1
#define DP_LANE0_1_STATUS 0x202
struct drm_display_mode { int clock; };
struct loonggpu_dc_hw {
	const struct loonggpu_dc_regs *regs;
	u8 link_type[LOONGGPU_DC_MAX_LINKS];
	int aux_lock[2];
	bool aux_suspended[2];
	struct {
		bool valid;
		u32 link_cfg0, link_cfg1, link_cfg4, phy_cfg0, phy_cfg12;
	} boot_link[LOONGGPU_DC_MAX_LINKS];
};
static const struct loonggpu_dc_regs layout = {
	.dp = {{ .link_cfg0 = 0, .link_cfg1 = 1, .link_cfg4 = 2,
		 .phy_cfg0 = 3, .phy_cfg12 = 4, .phy_monitor0 = 5 }},
};
static int loonggpu_dp_force_lanes, loonggpu_dp_force_rate, loonggpu_dp_tu_size;
static int loonggpu_dp_phy_cfg0_force, loonggpu_dp_phy_cfg2_force;
static int loonggpu_dp_phy_cfg7_force;
static bool loonggpu_dp_reset_sink;
static u32 mmio[6];
static u8 dpcd[0x601];
static int lock_depth, fail_addr, reads;
static void mutex_lock(int *lock) { assert(!lock_depth++); }
static void mutex_unlock(int *lock) { assert(!--lock_depth); }
static int loonggpu_dc_dp_index(struct loonggpu_dc_hw *hw, int link) { return 0; }
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	assert(lock_depth == 1);
	return mmio[reg];
}
static int lg200_aux_xfer_once_locked(struct loonggpu_dc_hw *hw, int link, bool read,
				      u32 addr, u8 len, u8 *buf)
{
	assert(lock_depth == 1 && read && len == 1);
	assert(addr < sizeof(dpcd));
	reads++;
	if ((int)addr == fail_addr)
		return -1;
	*buf = dpcd[addr];
	return 0;
}
/* DRM helper's DP 1.x lane-lock contract; the gate must supply valid lanes. */
static bool drm_dp_channel_eq_ok(const u8 *status, int lanes)
{
	assert(lanes == 1 || lanes == 2 || lanes == 4);
	if (!(status[2] & 1))
		return false;
	for (int i = 0; i < lanes; i++) {
		if (((status[i / 2] >> (4 * (i % 2))) & 7) != 7)
			return false;
	}
	return true;
}
#include "boot.inc"

static void reset(struct loonggpu_dc_hw *hw)
{
	memset(hw, 0, sizeof(*hw));
	memset(dpcd, 0, sizeof(dpcd));
	hw->regs = &layout;
	hw->link_type[0] = LOONGGPU_DC_LINK_EDP;
	hw->boot_link[0].valid = true;
	hw->boot_link[0].link_cfg0 = mmio[0] = 0x3830038b;
	hw->boot_link[0].link_cfg1 = mmio[1] = 0x20a;
	hw->boot_link[0].link_cfg4 = mmio[2] = 52;
	hw->boot_link[0].phy_cfg0 = mmio[3] = 0x1302;
	hw->boot_link[0].phy_cfg12 = mmio[4] = 0x80000011;
	mmio[5] = 3;
	dpcd[0] = 0x12; dpcd[1] = 0x0a; dpcd[2] = 0x84;
	dpcd[0x100] = 0x0a; dpcd[0x101] = 0x82;
	dpcd[0x202] = 0x77; dpcd[0x204] = 1;
	dpcd[0x600] = 1;
	loonggpu_dp_force_lanes = loonggpu_dp_force_rate = loonggpu_dp_tu_size = 0;
	loonggpu_dp_phy_cfg0_force = loonggpu_dp_phy_cfg2_force = -1;
	loonggpu_dp_phy_cfg7_force = -1;
	loonggpu_dp_reset_sink = false;
	fail_addr = -1;
	reads = 0;
	assert(!lock_depth);
}

int main(void)
{
	struct loonggpu_dc_hw hw;
	struct drm_display_mode mode = { .clock = 157250 };
	int *overrides[] = { &loonggpu_dp_force_lanes, &loonggpu_dp_force_rate,
		&loonggpu_dp_tu_size, &loonggpu_dp_phy_cfg0_force,
		&loonggpu_dp_phy_cfg2_force, &loonggpu_dp_phy_cfg7_force };
	const int addresses[] = { 0, 1, 2, 0x100, 0x101, 0x102, 0x600,
		0x202, 0x203, 0x204, 0x205, 0x206, 0x207 };
	const struct { int addr; u8 value; } bad_sink[] = {
		{0, 0}, {1, 6}, {2, 1}, {0x100, 6}, {0x101, 0x81},
		{0x102, 1}, {0x102, 0x20}, {0x600, 2}, {0x202, 0x71}, {0x204, 0},
	};

	reset(&hw);
	assert(loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
	assert(reads == 13 && !lock_depth);
	hw.aux_suspended[0] = true;
	assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
	assert(reads == 13 && !lock_depth);
	for (int lanes = 1; lanes <= 4; lanes *= 2) {
		reset(&hw);
		mode.clock = lanes * 90000;
		hw.boot_link[0].link_cfg1 = mmio[1] = (lanes << 8) | 0x0a;
		hw.boot_link[0].phy_cfg0 = mmio[3] = 0x1300 |
			(lanes == 4 ? 4 : lanes == 2 ? 2 : 0);
		dpcd[0x101] = 0x80 | lanes;
		dpcd[0x202] = dpcd[0x203] = 0x77;
		assert(loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
		dpcd[0x202 + (lanes - 1) / 2] &= ~(1 << (4 * ((lanes - 1) % 2)));
		assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
	}
	mode.clock = 157250;
	for (int i = 0; i < 6; i++) {
		reset(&hw);
		mmio[i] ^= 1;
		assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
		assert(!reads && !lock_depth);
	}
	for (int i = 0; i < ARRAY_SIZE(overrides); i++) {
		reset(&hw);
		*overrides[i] = 1;
		assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode) && !reads);
	}
	for (int i = 0; i < ARRAY_SIZE(addresses); i++) {
		reset(&hw);
		fail_addr = addresses[i];
		assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
		assert(reads <= 13 && !lock_depth);
	}
	for (int i = 0; i < ARRAY_SIZE(bad_sink); i++) {
		reset(&hw);
		dpcd[bad_sink[i].addr] = bad_sink[i].value;
		assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode) && !lock_depth);
	}
	reset(&hw);
	mode.clock = 180000;
	assert(loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
	mode.clock++;
	assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
	mode.clock = 157250;
	reset(&hw);
	hw.boot_link[0].phy_cfg0 = mmio[3] = 0x1304; /* source/PHY lane mismatch */
	assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
	reset(&hw);
	hw.boot_link[0].link_cfg1 = mmio[1] = 0x30a; /* illegal lane count */
	assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode));
	reset(&hw);
	loonggpu_dp_reset_sink = true;
	assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode) && !reads);
	reset(&hw);
	hw.link_type[0] = 2; /* external DP has no sink identity tracking yet */
	assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode) && !reads);
	reset(&hw);
	hw.boot_link[0].valid = false;
	assert(!loonggpu_dc_dp_can_reuse_boot(&hw, 0, &mode) && !reads);
	puts("Boot link: source/PHY, capacity, sink state, overrides, AUX errors PASS");
	return 0;
}
