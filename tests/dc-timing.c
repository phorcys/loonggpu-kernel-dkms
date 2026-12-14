// SPDX-License-Identifier: MIT
/* Execute the production modeset with register I/O and transport mocked. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#include "flip-notify.inc"
#define BIT(n) (1u << (n))
#define ALIGN(v, a) (((v) + (a) - 1) & ~((a) - 1))
#define upper_32_bits(v) ((u32)((v) >> 32))
#define lower_32_bits(v) ((u32)(v))
#include "../gpu/loonggpu_dc_reg.h"
#define LOONGGPU_DC_LINK_HDMI 1
#define LOONGGPU_DC_LINK_DP 2
#define LOONGGPU_DC_LINK_EDP 3
#define DRM_MODE_FLAG_NHSYNC BIT(1)
#define DRM_MODE_FLAG_NVSYNC BIT(3)
#define DRM_FORMAT_RGB565 1
#define DRM_FORMAT_XRGB8888 2
#define DRM_FORMAT_ARGB8888 3
#define dev_info(...) ((void)0)
#define dev_err(...) ((void)0)
struct drm_display_mode {
	u32 hdisplay, hsync_start, hsync_end, htotal;
	u32 vdisplay, vsync_start, vsync_end, vtotal, clock, flags;
};
struct loonggpu_dc_hw {
	const struct loonggpu_dc_regs *regs;
	u8 link_type[4];
	int irq_lock;
	struct { bool valid; u32 hdisplay, hsync, vdisplay, vsync; } boot_timing[4];
};
static const struct loonggpu_dc_regs layout = {
	.global = { .pixelclk_sel = 13 },
	.crtc = {{ .cfg = 0, .hdisplay = 1, .hsync = 2, .vdisplay = 3,
		   .vsync = 4, .panelcfg = 5, .ditcfg = 6, .syncdev = 7,
		   .fbaddr0_lo = 8, .fbaddr0_hi = 9, .fbaddr1_lo = 10, .fbaddr1_hi = 11,
		   .stride = 12 }},
};
static u32 mmio[14];
static int clock_locked, clock_writes;
#define spin_lock_irqsave(lock, flags) do { \
	(void)(lock); (flags) = 0x55; \
	assert(!clock_locked); clock_locked = 1; \
} while (0)
#define spin_unlock_irqrestore(lock, flags) do { \
	(void)(lock); assert((flags) == 0x55 && clock_locked); clock_locked = 0; \
} while (0)
static bool latch_works;
#define read_poll_timeout(op, val, cond, delay, timeout, sleep, ...) ({ \
	int poll_ret = -ETIMEDOUT; \
	(void)(delay); (void)(timeout); (void)(sleep); \
	for (int poll_i = 0; poll_i < 5; poll_i++) { \
		if (latch_works && poll_i == 2) \
			mmio[0] ^= LOONGGPU_CRTC_CFG_FB_NUMBER; \
		(val) = op(__VA_ARGS__); \
		if (cond) { \
			poll_ret = 0; \
			break; \
		} \
	} \
	poll_ret; \
})
static int arm_calls;
static void flip_arm(void *data, u32 bank)
{
	assert(data == &arm_calls);
	assert(!(mmio[0] & LOONGGPU_CRTC_CFG_FB_SWITCH));
	assert(bank != !!(mmio[0] & LOONGGPU_CRTC_CFG_FB_NUMBER));
	assert(mmio[bank ? 10 : 8] == 0x8cc000);
	arm_calls++;
}

static int trained, pll, pulse_fixed;
static bool clock_matches, transport_matches, lg200_boot_timing_shortcut = true;
static bool lg200_clear_dither, lg200_clear_syncdev;
static u32 lg200_link(u32 link)
{
	return link;
}
static u32 lg200_crtc_index(struct loonggpu_dc_hw *hw, u32 link)
{
	return 0;
}
static u32 lg200_crtc_cfg_from_mode(const struct drm_display_mode *m)
{
	return BIT(20) | 4;
}
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	if (reg == 13) {
		assert(clock_locked);
		assert(!(mmio[0] & LOONGGPU_CRTC_CFG_ENABLE));
	}
	return mmio[reg];
}
static void loonggpu_dc_write32(struct loonggpu_dc_hw *hw, u32 reg, u32 v)
{
	if (reg == 13) {
		assert(clock_locked);
		assert(!(mmio[0] & LOONGGPU_CRTC_CFG_ENABLE));
		clock_writes++;
	}
	if (reg >= 8 && reg <= 11 && (mmio[0] & LOONGGPU_CRTC_CFG_ENABLE)) {
		unsigned int bank = !!(mmio[0] & LOONGGPU_CRTC_CFG_FB_NUMBER);

		assert(reg / 2 - 4 != bank); /* never overwrite the active bank */
	}
	if (!reg) /* FB_NUMBER is read-only. */
		v = (v & ~LOONGGPU_CRTC_CFG_FB_NUMBER) |
			(mmio[0] & LOONGGPU_CRTC_CFG_FB_NUMBER);
	mmio[reg] = v;
}
static u32 lg200_panel_cfg(struct loonggpu_dc_hw *hw,
			 const struct loonggpu_dc_crtc_regs *regs, u32 link)
{
	return 0x301;
}
static bool lg200_phy_matches_mode(struct loonggpu_dc_hw *hw, u32 link,
				  const struct drm_display_mode *m)
{
	return clock_matches;
}
static bool loonggpu_dc_dp_can_reuse_boot(struct loonggpu_dc_hw *hw, u32 link,
					const struct drm_display_mode *m)
{
	return transport_matches;
}
static int loonggpu_dc_dp_train(struct loonggpu_dc_hw *hw, u32 link,
			       const struct drm_display_mode *m)
{
	trained++;
	return 0;
}
static int lg200_hdmi_pll_program(struct loonggpu_dc_hw *hw, u32 link,
				 u32 clock)
{
	pll++;
	return 0;
}
static u32 lg200_vsync_fixed_pulse(struct loonggpu_dc_hw *hw, u32 link,
				 const struct drm_display_mode *m, u32 vsync)
{
	pulse_fixed++;
	return vsync;
}
#include "timing.inc"

static void reset(struct loonggpu_dc_hw *hw)
{
	trained = pll = pulse_fixed = 0;
	mmio[0] = BIT(20) | LOONGGPU_CRTC_CFG_ENABLE | 4;
	clock_matches = transport_matches = true;
	hw->link_type[0] = LOONGGPU_DC_LINK_EDP;
	hw->boot_timing[0].valid = true;
	hw->boot_timing[0].hdisplay = mmio[1] = 0x08200780;
	hw->boot_timing[0].hsync = mmio[2] = 0x47d007b0;
	hw->boot_timing[0].vdisplay = mmio[3] = 0x04ec04b0;
	hw->boot_timing[0].vsync = mmio[4] = 0x44b904b3;
}

int main(void)
{
	struct loonggpu_dc_hw hw = { .regs = &layout };
	const struct drm_display_mode native = {
		1920, 1968, 2000, 2080, 1200, 1203, 1209, 1260, 157250, DRM_MODE_FLAG_NVSYNC,
	};
	struct drm_display_mode mode;

	/* Actual shared RMW: every documented source field and firmware order. */
	for (int type = 1; type <= 3; type++) {
		for (int link = 0; link < 4; link++) {
			for (int fields = 0; fields < 4; fields++) {
				u32 initial = 0xa5a50000U | fields;
				u32 bit = type == LOONGGPU_DC_LINK_EDP ? 1 : 2;
				u32 expected = type == LOONGGPU_DC_LINK_HDMI ?
					initial | bit : initial & ~bit;

				hw.link_type[link] = type;
				mmio[0] = 0;
				mmio[13] = initial;
				clock_writes = 0;
				lg200_pixelclk_select(&hw, link);
				assert(mmio[13] == expected && !clock_locked);
				assert(clock_writes == (expected != initial));
			}
		}
	}
	puts("Pixel clock: shared lock, physical mapping, field preservation PASS");
	reset(&hw);
	assert(!lg200_dc_crtc_mode_set(&hw, 0, &native, DRM_FORMAT_XRGB8888));
	assert(!trained && mmio[4] == 0x44b904b3); /* eDP internal VSync */
	for (int field = 0; field < 7; field++) {
		reset(&hw);
		mode = native;
		switch (field) {
		case 0:
			mode.htotal++;
			break;
		case 1:
			mode.hsync_start++;
			break;
		case 2:
			mode.hsync_end++;
			break;
		case 3:
			mode.vtotal++;
			break;
		case 4:
			mode.vsync_start++;
			break;
		case 5:
			mode.vsync_end++;
			break;
		case 6:
			mode.flags |= DRM_MODE_FLAG_NHSYNC;
			break;
		}
		assert(!lg200_dc_crtc_mode_set(&hw, 0, &mode, DRM_FORMAT_XRGB8888));
		assert(trained == 1 && pulse_fixed == 1);
	}
	for (int reg = 1; reg <= 4; reg++) {
		reset(&hw);
		mmio[reg] ^= 1; /* request matches snapshot, but live timing is stale */
		assert(!lg200_dc_crtc_mode_set(&hw, 0, &native, DRM_FORMAT_XRGB8888));
		assert(trained == 1);
	}
	reset(&hw);
	transport_matches = false;
	assert(!lg200_dc_crtc_mode_set(&hw, 0, &native, DRM_FORMAT_XRGB8888) && trained == 1);
	reset(&hw);
	clock_matches = false;
	assert(!lg200_dc_crtc_mode_set(&hw, 0, &native, DRM_FORMAT_XRGB8888) && trained == 1);
	reset(&hw);
	hw.boot_timing[0].valid = false;
	assert(!lg200_dc_crtc_mode_set(&hw, 0, &native, DRM_FORMAT_XRGB8888) && trained == 1);
	reset(&hw);
	hw.link_type[0] = LOONGGPU_DC_LINK_HDMI;
	assert(!lg200_dc_crtc_mode_set(&hw, 0, &native, DRM_FORMAT_XRGB8888) && pll == 1);
	assert(mmio[4] == 0x44b904b3); /* HDMI internal VSync */
	/* HDMI fallback mode: preserve timing/HSync and the caller's mode. */
	for (int polarity = 0; polarity < 4; polarity++) {
		struct drm_display_mode saved;

		reset(&hw);
		hw.link_type[0] = LOONGGPU_DC_LINK_HDMI;
		mode = (struct drm_display_mode) {
			1024, 1048, 1184, 1344, 768, 771, 777, 806, 65000,
			(polarity & 1 ? DRM_MODE_FLAG_NHSYNC : 0) |
			(polarity & 2 ? DRM_MODE_FLAG_NVSYNC : 0),
		};
		saved = mode;
		assert(!lg200_dc_crtc_mode_set(&hw, 0, &mode, DRM_FORMAT_XRGB8888));
		assert(pll == 1 && !trained);
		assert(mmio[1] == 0x05400400 && mmio[3] == 0x03260300);
		assert(mmio[2] == (0x44a00418 | (polarity & 1 ? BIT(31) : 0)));
		assert(mmio[4] == 0x43090303);
		assert(!memcmp(&mode, &saved, sizeof(mode)));
	}
	reset(&hw);
	hw.link_type[0] = LOONGGPU_DC_LINK_DP;
	assert(!lg200_dc_crtc_mode_set(&hw, 0, &native, DRM_FORMAT_XRGB8888) && trained == 1);
	assert(mmio[4] == 0xc4b904b3);
	reset(&hw);
	hw.link_type[0] = LOONGGPU_DC_LINK_DP;
	mode = native;
	mode.flags = 0; /* even a perfect timing match must not reuse external DP */
	assert(!lg200_dc_crtc_mode_set(&hw, 0, &mode, DRM_FORMAT_XRGB8888) && trained == 1);
	/* A latched old format must not overwrite the new atomic framebuffer. */
	for (int old = 3; old <= 4; old++) {
		for (int format = 1; format <= 3; format++) {
			reset(&hw);
			hw.link_type[0] = LOONGGPU_DC_LINK_HDMI;
			mmio[0] = BIT(20) | old;
			assert(!lg200_dc_crtc_mode_set(&hw, 0, &native, format));
			assert((mmio[0] & LOONGGPU_CRTC_CFG_FORMAT_MASK) ==
			       (format == DRM_FORMAT_RGB565 ? 3 : 4));
		}
	}
	puts("Timing: exact boot/live match, totals/pulses/polarity, stale clock, eDP VSync PASS");
	for (int bank = 0; bank < 2; bank++) {
		for (int latch = 0; latch < 2; latch++) {
			u32 cfg = BIT(20) | LOONGGPU_CRTC_CFG_ENABLE | 4;
			u32 active = bank ? LOONGGPU_CRTC_CFG_FB_NUMBER : 0;
			int ret;
			struct loonggpu_dc_flip_notify notify = { flip_arm, &arm_calls };

			arm_calls = 0;
			memset(mmio, 0, sizeof(mmio));
			mmio[0] = cfg | active;
			mmio[8] = mmio[10] = 0x123400;
			mmio[9] = mmio[11] = 0x40;
			latch_works = latch;
			ret = lg200_dc_flip_bank(&hw, &layout.crtc[0],
						0x40008cc000ull, cfg, active, &notify);
			assert(arm_calls == 1);
			assert(lg200_dc_plane_bank_active(&hw, 0, bank ^ 1) == !!latch);
			if (!latch) {
				/* The short poll may miss the frame boundary. The pending
				 * bank is retained and the vblank path completes it. */
				mmio[0] ^= LOONGGPU_CRTC_CFG_FB_NUMBER;
				assert(lg200_dc_plane_bank_active(&hw, 0, bank ^ 1));
			}
			assert(ret == 0);
			assert(mmio[bank ? 10 : 8] == 0x123400);
			assert(mmio[bank ? 8 : 10] == 0x8cc000);
			if (latch) {
				assert(!(mmio[0] & LOONGGPU_CRTC_CFG_FB_SWITCH));
				assert(!!(mmio[0] & LOONGGPU_CRTC_CFG_ENABLE));
			}
			assert(!!(mmio[0] & LOONGGPU_CRTC_CFG_FB_NUMBER) == (bank ^ 1));
		}
	}
	puts("Banks: inactive writes, fast latch, deferred vblank latch PASS");
	for (int shared_change = 0; shared_change < 3; shared_change++) {
		u32 pitch = shared_change == 2 ? 3840 : shared_change ? 7936 : 7680;
		struct loonggpu_dc_flip_notify notify = { flip_arm, &arm_calls };

		arm_calls = 0;

		memset(mmio, 0, sizeof(mmio));
		mmio[0] = BIT(20) | LOONGGPU_CRTC_CFG_ENABLE | 4;
		mmio[8] = 0x123400;
		mmio[12] = 7680;
		latch_works = true;
		assert(!lg200_dc_plane_update(&hw, 0, 0x40008cc000ull,
					      pitch,
					      shared_change == 2 ? DRM_FORMAT_RGB565 :
					      DRM_FORMAT_XRGB8888, &notify));
		assert(arm_calls == !shared_change);
		assert(!!(mmio[0] & LOONGGPU_CRTC_CFG_ENABLE) == !shared_change);
		assert(mmio[8] == (shared_change ? 0x8cc000 : 0x123400));
		assert(mmio[10] == 0x8cc000);
		assert((mmio[0] & LOONGGPU_CRTC_CFG_FORMAT_MASK) ==
		       (shared_change == 2 ? 3 : 4));
		assert(mmio[12] == pitch);
	}
	{
		struct loonggpu_dc_flip_notify notify = { flip_arm, &arm_calls };

		memset(mmio, 0, sizeof(mmio));
		arm_calls = 0;
		assert(lg200_dc_plane_update(&hw, 0, 0x40008cc000ull, 7680,
					     DRM_FORMAT_XRGB8888, &notify) == -EAGAIN);
		assert(!arm_calls && !mmio[8] && !mmio[10]);
		assert(!lg200_dc_plane_update(&hw, 0, 0x40008cc000ull, 7680,
					      DRM_FORMAT_XRGB8888, NULL));
		assert(mmio[8] == 0x8cc000 && mmio[10] == 0x8cc000);
	}
	puts("Plane: live updates use inactive bank; shared-field changes stop scanout PASS");
	return 0;
}
