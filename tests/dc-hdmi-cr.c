// SPDX-License-Identifier: MIT
/* Inject each CR failure into the production HDMI PLL configuration path. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef unsigned long long u64;
enum drm_mode_status { MODE_OK, MODE_CLOCK_LOW, MODE_CLOCK_HIGH, MODE_NOCLOCK };
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1u << (n))
#define DIV_ROUND_CLOSEST(n, d) (((n) + (d) / 2) / (d))
#define DRM_ERROR(...) ((void)0)
#define DRM_INFO(...) ((void)0)
#define DRM_DEBUG_KMS(...) ((void)0)
#define LG200_HDMI_IFACE 0
#include "../gpu/loonggpu_dc_reg.h"
struct lg200_mpll { u32 multiplier, tx_clkdiv, tx_rate; };
struct loonggpu_dc_hw {
	const struct loonggpu_dc_regs *regs;
	void *io_base;
};
static const struct loonggpu_dc_regs layout = {
	.global = { .gpio_cfg_off = 0 },
	.hdmi = {{ .phy_cfg0 = 1, .phy_cfg1 = 2, .phy_cfg2 = 3,
		   .phy_monitor = 4 }},
};
static u32 mmio[5];
static unsigned int accesses, waits, powered_up, tx_valid;
static int fail_at, fail_wait, error;
static bool lg200_calc_phy_clk(u32 clock, struct lg200_mpll *cfg)
{
	*cfg = (struct lg200_mpll){ 110, 1, 8 };
	return clock != 0;
}
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	return mmio[reg];
}
static void loonggpu_dc_write32(struct loonggpu_dc_hw *hw, u32 reg, u32 data)
{
	if (reg) {
		assert(mmio[0] == 0xffff);
		if (reg == 2 && data == 0)
			powered_up++;
		if (reg == 1 && (data & BIT(29)))
			tx_valid++;
	}
	mmio[reg] = data;
}
static int lg200_wait_mask(struct loonggpu_dc_hw *hw, u32 reg, u32 mask,
			   bool set)
{
	waits++;
	return (int)waits == fail_wait ? -ETIMEDOUT : 0;
}
static void msleep(unsigned int ms) {}
static int lg200_hdmi_cr_access(struct loonggpu_dc_hw *hw, u32 write,
			       u32 data, u32 addr, u32 *out)
{
	assert(mmio[0] == 0xffff && write == 1 && out == NULL);
	assert(!powered_up && !tx_valid);
	accesses++;
	return (int)accesses == fail_at ? error : 0;
}
#include "hdmi-cr.inc"

static void reset(void)
{
	memset(mmio, 0, sizeof(mmio));
	mmio[0] = 5;
	accesses = waits = powered_up = tx_valid = 0;
	fail_at = fail_wait = 0;
}
int main(void)
{
	struct loonggpu_dc_hw hw = { .regs = &layout, .io_base = mmio };
	const int errors[] = { -ETIMEDOUT, -ENODEV };

	for (unsigned int e = 0; e < ARRAY_SIZE(errors); e++) {
		for (int i = 1; i <= 21; i++) {
			reset();
			fail_at = i;
			error = errors[e];
			assert(lg200_hdmi_pll_program_locked(&hw, 1, 148500) == error);
			assert(accesses == (unsigned int)i);
			assert(!powered_up && !tx_valid && mmio[0] == 5);
		}
	}
	for (int i = 1; i <= 2; i++) {
		reset();
		fail_wait = i;
		assert(lg200_hdmi_pll_program_locked(&hw, 1, 148500) == -ETIMEDOUT);
		assert(!accesses && !powered_up && !tx_valid && mmio[0] == 5);
	}
	reset();
	assert(!lg200_hdmi_pll_program_locked(&hw, 1, 148500));
	assert(accesses == 21 && powered_up == 2 && tx_valid == 1);
	assert(mmio[0] == 5);
	reset();
	assert(lg200_hdmi_pll_program_locked(&hw, 1, 0) == -EINVAL);
	assert(!accesses && !waits && mmio[0] == 5);
	assert(lg200_hdmi_pll_program_locked(&hw, 1, 1) == -EINVAL);
	assert(lg200_hdmi_pll_program_locked(&hw, 1, 594000) == -EINVAL);
	assert(!accesses && !waits && mmio[0] == 5);
	hw.io_base = NULL;
	assert(lg200_hdmi_pll_program_locked(&hw, 1, 148500) == -ENODEV);
	assert(!accesses && !waits && mmio[0] == 5);
	puts("HDMI CR: 21 fail points, errno, GPIO restore, SRAM failures and success passed");
	return 0;
}
