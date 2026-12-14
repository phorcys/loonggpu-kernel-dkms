// SPDX-License-Identifier: MIT
/*
 * LG200 display controller backend.
 *
 * The register offsets below are the LG200 (2K3000 display block) layout from
 * the vendor firmware tables.  This file programs the timing generator and the
 * primary-plane scanout; encoders (HDMI/DP PHY, EDID) and the display
 * interrupt are separate bring-up steps, so the connector stays disconnected
 * until they exist and an atomic commit cannot reach a half-programmed pipe.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pci.h>

#ifdef CONFIG_LOONGARCH
#include <asm/loongson.h>
#define LG200_HAS_PCH_WINDOW 1
#else
#define LG200_HAS_PCH_WINDOW 0
#endif

#include <drm/drm_print.h>

#include <drm/drm_fourcc.h>
#include <drm/drm_modes.h>

#include "loonggpu_diag.h"
#include "loonggpu_dc_hw.h"
#include "loonggpu_dc_backlight.h"
#include "loonggpu_dc_dp.h"
#include "loonggpu_dc_vbios.h"
#include "loonggpu_dc_i2c.h"
#include "loonggpu_dc_reg.h"

const struct loonggpu_dc_regs loonggpu_dc_regs_lg200 = {
	.global = {
		.intr = 0x7C,
		.hdmi_hp_stat = 0xD0,
		.vga_hp_cfg = 0xD4,
		.i2c_addr = 0x10B8,
		.gpio_cfg_off = 0x98,
		.gpio_in_off = 0x94,
		.gpio_out_off = 0x94,
		.intr_1 = 0xDC,
		.intr_en = 0xE0,
		.general_ctrl = 0x90,
		.pixelclk_sel = 0xE4,
	},
	.dp = {
		[0] = {
			.link_cfg0 = 0x2000,
			.link_cfg1 = 0x2004,
			.link_cfg2 = 0x2008,
			.link_cfg3 = 0x200c,
			.link_cfg4 = 0x2010,
			.link_cfg5 = 0x2014,
			.link_cfg6 = 0x2018,
			.aux_channel = {
				0x2080, 0x2084, 0x2088, 0x208c, 0x2090,
				0x2094, 0x2098, 0x209c, 0x20a0, 0x20a4,
			},
			.aux_monitor = {
				0x20c0, 0x20c4, 0x20c8, 0x20cc,
				0x20d0, 0x20d4, 0x20d8, 0x20dc,
			},
			.sdp_cfg5 = 0x2114,
			.sdp_cfg7 = 0x211c,
			.sdp_cfg0 = 0x2100,
			.sdp_cfg61 = 0x21f4,
			.sdp_cfg62 = 0x21f8,
			.sdp_cfg63 = 0x21fc,
			.sdp_cfg64 = 0x2200,
			.sdp_cfg65 = 0x2204,
			.phy_cfg0 = 0x4000,
			.phy_cfg1 = 0x4004,
			.phy_cfg2 = 0x4008,
			.phy_cfg3 = 0x400c,
			.phy_cfg4 = 0x4010,
			.phy_cfg5 = 0x4014,
			.phy_cfg6 = 0x4018,
			.phy_cfg7 = 0x401c,
			.phy_cfg8 = 0x4020,
			.phy_cfg12 = 0x4030,
			.phy_monitor0 = 0x4080,
			.phy_monitor1 = 0x4084,
			.phy_monitor2 = 0x4088,
		},
		[1] = {
			.link_cfg0 = 0x2400,
			.link_cfg1 = 0x2404,
			.link_cfg2 = 0x2408,
			.link_cfg3 = 0x240c,
			.link_cfg4 = 0x2410,
			.link_cfg5 = 0x2414,
			.link_cfg6 = 0x2418,
			.aux_channel = {
				0x2480, 0x2484, 0x2488, 0x248c, 0x2490,
				0x2494, 0x2498, 0x249c, 0x24a0, 0x24a4,
			},
			.aux_monitor = {
				0x24c0, 0x24c4, 0x24c8, 0x24cc,
				0x24d0, 0x24d4, 0x24d8, 0x24dc,
			},
			.sdp_cfg5 = 0x2514,
			.sdp_cfg7 = 0x251c,
			.sdp_cfg0 = 0x2500,
			.sdp_cfg61 = 0x25f4,
			.sdp_cfg62 = 0x25f8,
			.sdp_cfg63 = 0x25fc,
			.sdp_cfg64 = 0x2600,
			.sdp_cfg65 = 0x2604,
			.phy_cfg0 = 0x4400,
			.phy_cfg1 = 0x4404,
			.phy_cfg2 = 0x4408,
			.phy_cfg3 = 0x440c,
			.phy_cfg4 = 0x4410,
			.phy_cfg5 = 0x4414,
			.phy_cfg6 = 0x4418,
			.phy_cfg7 = 0x441c,
			.phy_cfg8 = 0x4420,
			.phy_cfg12 = 0x4430,
			.phy_monitor0 = 0x4480,
			.phy_monitor1 = 0x4484,
			.phy_monitor2 = 0x4488,
		},
	},
	.cursor = {
		[0] = {
			.cfg = 0xA0, .laddr = 0xA4, .haddr = 0xA8,
			.position = 0xAC, .back = 0xB0, .fore = 0xB4,
		},
		[1] = {
			.cfg = 0xB8, .laddr = 0xBC, .haddr = 0xC0,
			.position = 0xC4, .back = 0xC8, .fore = 0xCC,
		},
	},
	.hdmi = {
		[0] = {
			.zoneidle = 0x1000, .ctrl = 0x1004,
			.phy_cfg0 = 0x3000, .phy_cfg1 = 0x3004,
			.phy_cfg2 = 0x3008, .phy_monitor = 0x3080,
		},
	},
	.crtc = {
		[1] = {
			.cfg = 0x400, .fbaddr0_lo = 0x404, .fbaddr1_lo = 0x408,
			.fbaddr0_hi = 0x40C, .fbaddr1_hi = 0x410,
			.stride = 0x424, .fborigin = 0x428,
			.ditcfg = 0x440, .dittab_lo = 0x444, .dittab_hi = 0x448,
			.panelcfg = 0x44C, .paneltim = 0x450,
			.hdisplay = 0x454, .hsync = 0x458,
			.vdisplay = 0x468, .vsync = 0x46C,
			.gamindex = 0x474, .gamdata = 0x478,
			.syncdev = 0x45C, .display_pos = 0x470,
			.meta0_l = 0x414, .meta0_h = 0x41C,
			.meta1_l = 0x418, .meta1_h = 0x420,
			.vsync_counter = 0x4D8,
		},
		[0] = {
			.cfg = 0x0, .fbaddr0_lo = 0x4, .fbaddr1_lo = 0x8,
			.fbaddr0_hi = 0xC, .fbaddr1_hi = 0x10,
			.stride = 0x24, .fborigin = 0x28,
			.ditcfg = 0x40, .dittab_lo = 0x44, .dittab_hi = 0x48,
			.panelcfg = 0x4C, .paneltim = 0x50,
			.hdisplay = 0x54, .hsync = 0x58,
			.vdisplay = 0x68, .vsync = 0x6C,
			.gamindex = 0x74, .gamdata = 0x78,
			.syncdev = 0x5C, .display_pos = 0x70,
			.meta0_l = 0x14, .meta0_h = 0x1C,
			.meta1_l = 0x18, .meta1_h = 0x20,
			.vsync_counter = 0xD8, .hpsr = 0xD0,
		},
	},
};

/*
 * Bounded retry budget for the CRTC soft-reset handshake.  The vendor driver
 * gives up after 1000 rounds, but each round sleeps 40 ms and this runs inside
 * an atomic commit: 1000 rounds would stall the commit worker for 40 s.  Eight
 * rounds (320 ms) covers a hardware that deasserts the overflow bit at all.
 */
#define LG200_CRTC_RESET_RETRIES	8
#define LG200_CRTC_RESET_MS		10
#define LG200_CRTC_RESET_SETTLE_MS	30

static u32 lg200_link(u32 link)
{
	return link < LOONGGPU_DC_MAX_LINKS ? link : 0;
}

static const char *lg200_link_name(u32 type)
{
	switch (type) {
	case LOONGGPU_DC_LINK_HDMI:
		return "hdmi";
	case LOONGGPU_DC_LINK_DP:
		return "dp";
	case LOONGGPU_DC_LINK_EDP:
		return "edp";
	default:
		return "none";
	}
}

/*
 * The VBIOS link index is not the DC index: loonggpu_dc_crtc_index() (in
 * loonggpu_dc_reg.h, so the KMS and debugfs users share it) maps by connector
 * type per manual 27.3.  The vendor driver indexes crtc_reg[] by the VBIOS
 * link, which is correct only while the firmware enumerates eDP first (it does
 * on this board: link 0 = eDP, link 1 = HDMI).
 *
 * Everything per-transport (DP/AUX block, cursor block, DDC adapter, backlight)
 * stays keyed by the link index; only the CRTC/DC register block is remapped.
 */
static inline u32 lg200_crtc_index(struct loonggpu_dc_hw *hw, u32 link)
{
	return loonggpu_dc_crtc_index(hw->link_type, link);
}

/* The helper mirrors enum loonggpu_dc_link_type: keep the two in sync. */
static_assert(LOONGGPU_DC_LINK_TYPE_HDMI == LOONGGPU_DC_LINK_HDMI,
	      "loonggpu_dc_reg.h link-type HDMI value drifted");
static_assert(LOONGGPU_DC_LINK_TYPE_DP == LOONGGPU_DC_LINK_DP);
static_assert(LOONGGPU_DC_LINK_TYPE_EDP == LOONGGPU_DC_LINK_EDP);

/*
 * An internal eDP panel is described by the VBIOS record itself: its EDID is
 * inside the connector record (edid_method "vbios") and its hotplug mode is
 * force-on, so there is nothing on the AUX/DPCD side that can answer a link
 * training request.  The vendor driver skips AUX detection for a force-on link
 * and drives such a panel from the CRTC timing alone
 * (refactor loonggpu_dc_dp.c:1156-1186, 1238-1297).
 */
static bool lg200_is_internal_panel(struct loonggpu_dc_hw *hw, u32 link)
{
	if (link >= LOONGGPU_DC_MAX_LINKS)
		return false;

	return hw->link_type[link] == LOONGGPU_DC_LINK_EDP &&
	       hw->edid_valid[link] && !hw->dp_sink[link];
}

/*
 * The LG200 display block (the 2K3000 one) has a single HDMI interface: the
 * prototype's register table fills only hdmi_reg_v2[0] at 0x1000 with its PHY at
 * 0x3000 (loonggpu-dkms-refactor/loonggpu/loonggpu_dc_drv.c:263-292) and its
 * topology binds link 1 to HDMI interface 0 (same file:2752-2771).  The
 * hdmi[1] entries at 0x14000/0x15000 describe another generation and are past
 * this function's BAR ("loonggpu dc register mmio size: 65536" in the vendor
 * dmesg), so every HDMI access uses interface 0.
 */
#define LG200_HDMI_IFACE	0

/*
 * Which DC i2c controller carries HDMI DDC.  The prototype's 2K3000 path
 * creates one adapter for link 1 on controller 0 - i2c_index is hard-coded 0
 * and link 0 gets no adapter at all
 * (loonggpu-dkms-refactor/loonggpu/loonggpu_dc_i2c.c:479-498) - and the vendor
 * dmesg on this machine shows exactly one adapter ("init i2c 1 addr 0x50").
 * Programming controller @link instead, as an earlier version did, points link
 * 1 at a block the HDMI DDC lines are not routed to.
 *
 * The connector record's i2c_id is logged by the VBIOS parser as evidence, but
 * the vendor driver never used it; this parameter allows A/B-ing controllers on
 * hardware without a rebuild.
 */
static int lg200_ddc_index = -1;
loonggpu_diag_param(dc_ddc_index, lg200_ddc_index, int,
		 "DC I2C controller used for HDMI DDC (default: -1 = controller 0, the vendor's choice)");

/*
 * panelConfig ClockPol (manual 27.4.16, bit 9: "write 1 inverts").  The vendor
 * driver, which drives this panel, inverts it by default: its own parameter
 * defaults to -1 and the -1 branch ORs CRTC_PANCFG_CLKPOL (vendor
 * loonggpu_drv.c:58, loonggpu_dc_crtc.c:304-308), i.e. it programs 0x80001211
 * where v2 once wrote 0x80001111.
 *
 * That is board data, not a hardware property: which edge the panel samples on
 * comes from the panel's bus flags (see loonggpu_panel_cfg()) and the VBIOS.  -1
 * keeps the vendor's inversion as the fallback for a panel whose flags are
 * unknown; it is UNRESOLVED for other panels and the knob is the A/B override.
 */
/*
 * Diagnostic switches for the two registers whose clearing blacked the panel
 * (see the comment in lg200_dc_crtc_mode_set).  Both default to off: the driver
 * must leave the firmware's values alone to display on this panel, and the A/B
 * that showed it is repeatable at load time.
 */
static bool lg200_clear_dither;
loonggpu_diag_param(clear_dither, lg200_clear_dither, bool,
		 "Clear ditherConfig on every mode set (blacked the panel; diagnostic only)");

static bool lg200_clear_syncdev;
loonggpu_diag_param(clear_syncdev, lg200_clear_syncdev, bool,
		 "Clear SyncDeviation on every mode set (blacked the panel; diagnostic only)");

static int lg200_panel_cfg_clk_pol = -1;
loonggpu_diag_param(panel_cfg_clk_pol, lg200_panel_cfg_clk_pol, int,
		 "PanelConfig ClockPol bit 9 (default: -1 = inverted like the vendor driver, 0 = not inverted, 1 = inverted)");

static int lg200_hdmi_ddc_index(struct loonggpu_dc_hw *hw)
{
	u32 index;

	index = lg200_ddc_index >= 0 ? (u32)lg200_ddc_index : 0;

	/* A controller block is 16 bytes; refuse one that is not in the BAR. */
	if (hw->mmio_len &&
	    (u64)hw->regs->global.i2c_addr + (u64)index * 0x10 + 0x10 >
		    hw->mmio_len) {
		dev_warn(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: i2c controller %u is outside the %llu byte BAR, using 0\n",
			 index, (unsigned long long)hw->mmio_len);
		index = 0;
	}

	return (int)index;
}

static int lg200_hdmi_pll_program_locked(struct loonggpu_dc_hw *hw, u32 link,
					  u32 clock_khz);
static int lg200_hdmi_pll_program(struct loonggpu_dc_hw *hw, u32 link,
				  u32 clock_khz);
static void lg200_hdmi_global_lock(struct loonggpu_dc_hw *hw, u32 *saved);
static void lg200_hdmi_global_unlock(struct loonggpu_dc_hw *hw, u32 saved);

/*
 * frameBufferConfig (manual 27.4.1, 0x00) is built from the documented fields,
 * not from the register: bit 20 (Reset) held at 1, bits 17:16 DMA fetch size,
 * bit 12 Gamma off (no LUT is ever programmed), bit 9 Switch Panel off (no
 * second output), bit 8 Output Enable set later by crtc_enable, bit 7 FB switch
 * off (single buffer), bit 4 TileModeEn off (linear), bits 2:0 the pixel depth.
 *
 * Bit 11 is "the buffer currently in use" and read-only in the manual, so its
 * read-back value is carried through instead of being written as zero.  Bit 5
 * has no definition in chapter 27; the firmware leaves it clear and so does
 * this driver, but it is cleared explicitly rather than silently inherited.
 */
static u32 lg200_crtc_cfg_from_mode(const struct drm_display_mode *mode)
{
	u32 cfg = LOONGGPU_CRTC_CFG_RESET;

	/* Manual 27.4.1 bit 11 is read-only (current FB number): never program it. */
	cfg &= ~LOONGGPU_CRTC_CFG_TILE4x4;	/* bit 4 == 0: linear scanout */
	cfg &= ~LOONGGPU_CRTC_CFG_UNDOC_BIT5;	/* no manual definition */
	cfg &= ~LOONGGPU_CRTC_CFG_FB_SWITCH;	/* bit 7 */
	cfg &= ~LOONGGPU_CRTC_CFG_SWITCH_PANEL;	/* bit 9 */
	cfg &= ~LOONGGPU_CRTC_CFG_GAMMA;	/* bit 12 */

	cfg |= LOONGGPU_CRTC_CFG_FORMAT32;

	/*
	 * Manual 27.4.1 only defines the encoding of DC_DMA (0=256B, 1=128B,
	 * 2=64B, 3=32B fetch granularity); it gives no rule for choosing one.  The
	 * width-based heuristic below is the vendor's: on this board the firmware's
	 * value for the panel mode is the 256-byte setting.  UNRESOLVED.
	 */
	cfg &= ~LOONGGPU_CRTC_CFG_DMA_MASK;
	if (!(mode->hdisplay % 64))
		cfg |= LOONGGPU_CRTC_CFG_DMA_256;
	else if (!(mode->hdisplay % 32))
		cfg |= LOONGGPU_CRTC_CFG_DMA_128;
	else if (!(mode->hdisplay % 16))
		cfg |= LOONGGPU_CRTC_CFG_DMA_64;
	else
		cfg |= LOONGGPU_CRTC_CFG_DMA_32;

	return cfg;
}

/*
 * The vendor driver's panelConfig value (vendor loonggpu_dc_crtc.c:304-308):
 * base | DE | ClockEn, plus ClockPol unless the module parameter forces it off.
 * With the default parameter (-1) the clock is inverted, like the vendor.
 */
/*
 * Build the panel output value from what the register already holds.
 *
 * The manual only defines bits 9/8/1/0 (ClockPol, ClockEn, DEPol, DE) with reset
 * value 101h, and the firmware's live value here is 0x80000301 - which carries
 * bits the manual does not describe (bit 31).  Writing a hard-coded base value
 * (it used to be 0x80001010) sets bits 4 and 12 that the firmware never sets,
 * and a mode change that did so blacked the panel while the same buffer was
 * displayed correctly at the mode whose registers were left alone.
 *
 * So: read, modify, write.  Only the documented output-enable bits and the clock
 * polarity are touched; the value is only built from scratch when the register
 * reads back as zero (nothing programmed yet).
 */
static u32 lg200_panel_cfg(struct loonggpu_dc_hw *hw,
			   const struct loonggpu_dc_crtc_regs *regs, u32 link)
{
	u32 panel = loonggpu_dc_read32(hw, regs->panelcfg);

	/*
	 * Manual 27.4.16: panelConfig defines bit 9 (ClockPol), bit 8 (ClockEn),
	 * bit 1 (DEPol) and bit 0 (DE), with reset value 0x101.  The live value is
	 * read first so the bits this driver does not own (bit 1 in particular: the
	 * firmware runs with DEPol set) survive the update; 0x101 is the manual's
	 * reset value for the case where the register reads back as zero.  Bit 31
	 * is set by the firmware but has no definition in chapter 27, so it is only
	 * ever preserved, never introduced.
	 */
	if (!panel)
		panel = 0x101u;

	panel |= LOONGGPU_CRTC_PANCFG_DE | LOONGGPU_CRTC_PANCFG_CLKEN;

	/*
	 * The clock polarity is a board property (manual 27.4.16: bit 9 "write 1 to
	 * invert"), so the panel bus flags from the EDID path win; the vendor's
	 * inversion is only the fallback when nothing is known.  DEPol (bit 1) is
	 * driven the same way and left alone when there are no flags at all.
	 */
	{
		u32 flags = hw->bus_flags[link];
		bool clkpol;

		if (lg200_panel_cfg_clk_pol >= 0)
			clkpol = !!(lg200_panel_cfg_clk_pol & 1);
		else if (flags)
			clkpol = !!(flags & DRM_BUS_FLAG_PIXDATA_DRIVE_NEGEDGE);
		else
			clkpol = true;	/* nothing known: keep the vendor inversion */

		if (clkpol)
			panel |= LOONGGPU_CRTC_PANCFG_CLKPOL;
		else
			panel &= ~LOONGGPU_CRTC_PANCFG_CLKPOL;

		if (flags & DRM_BUS_FLAG_DE_LOW)
			panel |= LOONGGPU_CRTC_PANCFG_DEPOL;
		else if (flags)
			panel &= ~LOONGGPU_CRTC_PANCFG_DEPOL;
	}

	return panel;
}

/*
 * Vendor CRTC soft-reset handshake, identical in the vendor driver and the
 * frozen prototype (vendor loonggpu_dc_crtc.c:61-89, refactor
 * loonggpu_dc_crtc.c:62-91):
 *
 *	clear RESET|ENABLE -> 10 ms -> set RESET|ENABLE -> 30 ms -> poll
 *
 * Bit 20 is the manual's soft reset, triggered by its 1 -> 0 transition
 * (manual:173-174), so clearing it resets the pipe and setting it again arms
 * it.  Bit 24 is the vendor's sticky buffer-overflow indication; it is not in
 * the manual chapter, so this follows the vendor behaviour with the retry
 * budget below. Hardware that never clears it cannot stall the
 * commit worker indefinitely.
 */
static int lg200_crtc_reset(struct loonggpu_dc_hw *hw, u32 link)
{
	const struct loonggpu_dc_crtc_regs *regs =
		&hw->regs->crtc[lg200_crtc_index(hw, link)];
	u32 value;
	int retry;

	for (retry = 1; retry <= LG200_CRTC_RESET_RETRIES; retry++) {
		/*
		 * Only the fields this driver owns are written back; a whole-register
		 * RMW would also rewrite bit 7/9/11/12 (manual 27.4.1: FB switch, the
		 * read-only FB number and the gamma enable).
		 */
		value = loonggpu_dc_read32(hw, regs->cfg) &
			LOONGGPU_CRTC_CFG_MASK;
		value &= ~(LOONGGPU_CRTC_CFG_RESET | LOONGGPU_CRTC_CFG_ENABLE);
		loonggpu_dc_write32(hw, regs->cfg, value);
		msleep(LG200_CRTC_RESET_MS);

		value |= LOONGGPU_CRTC_CFG_RESET | LOONGGPU_CRTC_CFG_ENABLE;
		loonggpu_dc_write32(hw, regs->cfg, value);
		msleep(LG200_CRTC_RESET_SETTLE_MS);

		value = loonggpu_dc_read32(hw, regs->cfg);
		if (!(value & LOONGGPU_CRTC_CFG_OVERFLOW)) {
			dev_info(hw->pdev ? &hw->pdev->dev : NULL,
				 "LG200 DC: link %u CRTC overflow cleared after %d reset round(s), cfg=0x%08x\n",
				 link, retry, value);
			return 0;
		}
	}

	dev_warn(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u CRTC still overflows after %d resets, cfg=0x%08x\n",
		 link, LG200_CRTC_RESET_RETRIES,
		 loonggpu_dc_read32(hw, regs->cfg));
	return -EIO;
}

static int lg200_hdmi_ddc_route(struct loonggpu_dc_hw *hw)
{
	/* Vendor HDMI setup: bit 8 routes DDC to the DC I2C controller. */
	loonggpu_dc_write32(hw, hw->regs->hdmi[LG200_HDMI_IFACE].ctrl, 0x382);
	loonggpu_dc_write32(hw, hw->regs->hdmi[LG200_HDMI_IFACE].zoneidle,
			    0x00400040);
	return loonggpu_dc_read32(hw, hw->regs->hdmi[LG200_HDMI_IFACE].ctrl) &
		BIT(8) ? 0 : -EIO;
}

static int lg200_dc_ddc_resume(struct loonggpu_dc_hw *hw, u32 link)
{
	int ret;

	if (link >= hw->links || hw->link_type[link] != LOONGGPU_DC_LINK_HDMI)
		return -EINVAL;

	ret = lg200_hdmi_ddc_route(hw);
	if (ret)
		return ret;
	return loonggpu_dc_i2c_resume(hw->ddc[link]);
}

static int lg200_dc_init(struct loonggpu_dc_hw *hw)
{
	u32 link;

	hw->regs = &loonggpu_dc_regs_lg200;
	hw->links = 1;
	mutex_init(&hw->pll_lock);
	spin_lock_init(&hw->irq_lock);
	for (link = 0; link < LOONGGPU_DC_MAX_LINKS; link++)
		mutex_init(&hw->aux_lock[link]);

	/*
	 * The HDMI PHY is configured through the PCH chip-config window, not
	 * through the DC BAR: the prototype maps LS7A_CHIPCFG_REG_BASE and
	 * touches +0x790..+0x79c.  Map a page so the CR access is in range.
	 */
#if LG200_HAS_PCH_WINDOW
	hw->io_base = ioremap(LS7A_CHIPCFG_REG_BASE, PAGE_SIZE);
#endif
	if (!hw->io_base)
		dev_warn(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: no chip-config window, HDMI PHY stays unprogrammed\n");

	/*
	 * The DDC block sits at the global i2c offset in the same BAR.  Polled
	 * until the display interrupt exists; EDID reads do not need IRQs.
	 */
	/*
	 * The firmware describes the links: which one is HDMI, which one is the
	 * internal eDP panel (with its EDID inside the record).  Without it the
	 * driver falls back to a single HDMI link 0, the pre-VBIOS behaviour.
	 */
	if (loonggpu_dc_vbios_load(hw)) {
		memset(hw->link_type, 0, sizeof(hw->link_type));
		memset(hw->edid_valid, 0, sizeof(hw->edid_valid));
		hw->link_type[0] = LOONGGPU_DC_LINK_HDMI;
		hw->active_link = 0;
		dev_warn(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: no VBIOS, assuming HDMI on link 0\n");
	}
	/*
	 * Manual 27.3 has exactly two CRTC blocks (DC0 for eDP, DC1 for HDMI/DP);
	 * the register tables only fill those two entries, so a higher VBIOS link
	 * count would index past them.  Clamp it and say so.
	 */
	hw->links = hw->vbios_links ? hw->vbios_links : 1;
	if (hw->links > 2) {
		dev_warn(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: VBIOS reports %u links but the DC has 2 CRTC blocks, using 2\n",
			 hw->links);
		hw->links = 2;
	}
	hw->links = min_t(u32, hw->links, LOONGGPU_DC_MAX_LINKS);
	hw->active_link = 0;

	/*
	 * Snapshot the source before transport initialization. This is a reference
	 * for link selection and reuse, not proof that the receiver is still locked.
	 */
	{
		u32 i;

		for (i = 0; i < hw->links; i++) {
			const struct loonggpu_dc_dp_regs *dp;

			if (hw->link_type[i] != LOONGGPU_DC_LINK_EDP &&
			    hw->link_type[i] != LOONGGPU_DC_LINK_DP)
				continue;
			dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, i)];
			hw->boot_link[i].link_cfg0 =
				loonggpu_dc_read32(hw, dp->link_cfg0);
			hw->boot_link[i].link_cfg1 =
				loonggpu_dc_read32(hw, dp->link_cfg1);
			hw->boot_link[i].link_cfg4 =
				loonggpu_dc_read32(hw, dp->link_cfg4);
			hw->boot_link[i].phy_cfg0 =
				loonggpu_dc_read32(hw, dp->phy_cfg0);
			hw->boot_link[i].phy_cfg12 =
				loonggpu_dc_read32(hw, dp->phy_cfg12);
			hw->boot_link[i].valid = true;
			dev_info(hw->pdev ? &hw->pdev->dev : NULL,
				 "LG200 DC: link %u boot link saved: link_cfg1=0x%08x link_cfg4=0x%08x phy_cfg0=0x%08x phy_cfg12=0x%08x\n",
				 i, hw->boot_link[i].link_cfg1,
				 hw->boot_link[i].link_cfg4,
				 hw->boot_link[i].phy_cfg0,
				 hw->boot_link[i].phy_cfg12);
		}
	}

	/*
	 * The CRTC/DC register block is selected by connector type (manual 27.3:
	 * DC0 = eDP, DC1 = HDMI/DP), not by the VBIOS enumeration order; warn
	 * when the firmware's link index disagrees, because in that case the
	 * vendor's "crtc_reg[link]" indexing - which an earlier version of this
	 * file mirrored - would drive the wrong pipe.
	 */
	{
		u32 i;

		for (i = 0; i < hw->links; i++) {
			u32 dc = lg200_crtc_index(hw, i);

			if (dc != i)
				dev_warn(hw->pdev ? &hw->pdev->dev : NULL,
					 "LG200 DC: link %u (%s) maps to DC%u by connector type, VBIOS link index says DC%u\n",
					 i, lg200_link_name(hw->link_type[i]), dc,
					 i);
			else
				dev_info(hw->pdev ? &hw->pdev->dev : NULL,
					 "LG200 DC: link %u (%s) drives DC%u\n",
					 i, lg200_link_name(hw->link_type[i]),
					 dc);
		}
	}

	/* Bring each link's transport up independently: DDC for HDMI, AUX for
	 * DP/eDP (plus the panel backlight when the sink offers it). */
	{
		u32 i;

		for (i = 0; i < hw->links; i++) {
			switch (hw->link_type[i]) {
			case LOONGGPU_DC_LINK_HDMI: {
				int ddc = lg200_hdmi_ddc_index(hw);

				if (lg200_hdmi_ddc_route(hw)) {
					dev_warn(&hw->pdev->dev, "HDMI DDC routing failed\n");
					break;
				}
				hw->ddc[i] = loonggpu_dc_i2c_create(hw,
						hw->mmio +
						hw->regs->global.i2c_addr +
						ddc * 0x10);
				if (!hw->ddc[i]) {
					dev_warn(hw->pdev ? &hw->pdev->dev :
						 NULL,
						 "LG200: HDMI link %u has no DDC adapter\n",
						 i);
					break;
				}
				dev_info(hw->pdev ? &hw->pdev->dev : NULL,
					 "LG200 DC: link %u HDMI DDC on i2c controller %d\n",
					 i, ddc);
				break;
			}
			case LOONGGPU_DC_LINK_EDP:
			case LOONGGPU_DC_LINK_DP: {
				int bl;

				/* Main-stream audio off, as the vendor DP init does. */
				loonggpu_dc_dp_noaudio_init(hw, i);

				if (loonggpu_dc_dp_probe_sink(hw, i)) {
					/*
					 * A VBIOS EDID can describe a fixed panel even when
					 * this AUX probe fails. It does not establish a link:
					 * modesetting must still complete AUX training.
					 */
					if (lg200_is_internal_panel(hw, i))
						dev_info(hw->pdev ?
							 &hw->pdev->dev :
							 NULL,
							 "LG200 DC: link %u internal eDP panel (VBIOS EDID, force-on), no DPCD sink\n",
							 i);
					else
						dev_info(hw->pdev ?
							 &hw->pdev->dev :
							 NULL,
							 "DP link %u: no DPCD answer\n",
							 i);
					break;
				}
				dev_info(hw->pdev ? &hw->pdev->dev : NULL,
					 "DP link %u: DPCD %*ph\n", i, 16,
					 hw->dpcd[i]);
				if (hw->link_type[i] != LOONGGPU_DC_LINK_EDP)
					break;
				bl = loonggpu_dc_backlight_init(hw, i);
				if (bl == -EOPNOTSUPP)
					dev_info(hw->pdev ?
						 &hw->pdev->dev : NULL,
						 "LG200: link %u has no AUX backlight\n",
						 i);
				else if (bl)
					dev_warn(hw->pdev ?
						 &hw->pdev->dev : NULL,
						 "LG200: link %u backlight init failed: %d\n",
						 i, bl);
				break;
			}
			default:
				break;
			}
		}
	}
	/*
	 * Read-only diagnostics for two global registers.  0x90 gates the DC0/DC1
	 * clocks (bit 0/1, write 1 to disable) and 0xE4 selects the pixel-clock
	 * source (bit 0/1: 0 = eDP/DP
	 * PHY, 1 = HDMI PHY). Modesetting programs the latter; the gate register
	 * is left untouched.
	 */
	{
		u32 ctrl = loonggpu_dc_read32(hw, hw->regs->global.general_ctrl);
		u32 pclk = loonggpu_dc_read32(hw, hw->regs->global.pixelclk_sel);

		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: generalCtrl 0x90=0x%08x (DC0 clock %s, DC1 clock %s), dc_pixelclk_sel 0xE4=0x%08x (dc0 %s, dc1 %s)\n",
			 ctrl, (ctrl & BIT(0)) ? "GATED" : "on",
			 (ctrl & BIT(1)) ? "GATED" : "on", pclk,
			 (pclk & BIT(0)) ? "HDMI_phy" : "edp_phy",
			 (pclk & BIT(1)) ? "HDMI_phy" : "dp_phy1");
	}

	/*
	 * The panelConfig value a modeset will write, including the ClockPol bit
	 * (board data from the panel bus flags, falling back to the vendor's
	 * inversion when they are unknown).
	 */
	{
		u32 panel = lg200_panel_cfg(
			hw, &hw->regs->crtc[loonggpu_dc_crtc_index(hw->link_type, 0)],
			0);

		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: panelConfig 0x%08x ClockPol %u (panel_cfg_clk_pol=%d, -1 = vendor default inverted)\n",
			 panel,
			 !!(panel & LOONGGPU_CRTC_PANCFG_CLKPOL),
			 lg200_panel_cfg_clk_pol);
	}

	/*
	 * Manual 27.4.1 defines bit 20 only by its 1->0 edge (soft reset) and gives
	 * the register a reset value of 0, so a static 0 is that reset value rather
	 * than a documented "held in reset" state - what the level means is
	 * UNRESOLVED.  The firmware leaves it 1 and so does this driver; the
	 * recovery write below is a guess for an observed black state (dmesg), not a
	 * documented reset-release sequence.  Old wording: bit 20 is "1 = running,
	 * 1->0 = soft reset" (manual 27.4.1), so
	 * the block cannot produce a pixel clock and every later mode_set fails
	 * with -EIO from the PHY-ready poll.  That state survives a module unload,
	 * so recover it here instead of depending on the firmware having left the
	 * pipe running.
	 */
	{
		u32 i;

		for (i = 0; i < hw->links; i++) {
			const struct loonggpu_dc_crtc_regs *crtc =
				&hw->regs->crtc[lg200_crtc_index(hw, i)];
			u32 cfg = loonggpu_dc_read32(hw, crtc->cfg);

			if (cfg & LOONGGPU_CRTC_CFG_RESET)
				continue;

			dev_warn(hw->pdev ? &hw->pdev->dev : NULL,
				 "LG200 DC: CRTC%u left in soft reset (cfg=0x%08x), releasing it\n",
				 i, cfg);
			loonggpu_dc_write32(hw, crtc->cfg,
					    cfg | LOONGGPU_CRTC_CFG_RESET);
			usleep_range(10000, 11000);
		}
	}

	/*
	 * Leave the pipe disabled until an encoder can actually be programmed;
	 * this only records the state the firmware left behind.
	 */
	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC register layout loaded, CRTC0 cfg=0x%08x, CRTC1 cfg=0x%08x\n",
		 loonggpu_dc_read32(hw, hw->regs->crtc[0].cfg),
		 loonggpu_dc_read32(hw, hw->regs->crtc[1].cfg));

	return 0;
}

static void lg200_dc_fini(struct loonggpu_dc_hw *hw)
{
	loonggpu_dc_backlight_fini(hw);
	loonggpu_dc_dp_aux_fini(hw);
	mutex_destroy(&hw->pll_lock);

	{
		u32 i;

		for (i = 0; i < LOONGGPU_DC_MAX_LINKS; i++) {
			loonggpu_dc_i2c_destroy(hw->ddc[i]);
			hw->ddc[i] = NULL;
		}
	}

	if (hw->io_base) {
		iounmap(hw->io_base);
		hw->io_base = NULL;
	}
}

static int lg200_dc_crtc_enable(struct loonggpu_dc_hw *hw, u32 link,
				bool enable)
{
	const struct loonggpu_dc_crtc_regs *regs =
		&hw->regs->crtc[lg200_crtc_index(hw, link)];
	u32 cfg = loonggpu_dc_read32(hw, regs->cfg);
	u32 pan = loonggpu_dc_read32(hw, regs->panelcfg);

	cfg &= LOONGGPU_CRTC_CFG_MASK;
	/*
	 * Manual 27.4.1 bit 12 enables gamma correction, and this driver never
	 * programs the LUT (0x74/0x78), so the bit is cleared rather than carried
	 * over from the firmware: inheriting it would apply a table nobody wrote.
	 */
	cfg &= ~LOONGGPU_CRTC_CFG_GAMMA;

	/*
	 * PANELCFG is read first and only the DE/clock-enable bits are driven, so
	 * whatever the firmware put in the documented fields (the panel boots with
	 * DEPol set) survives an enable/disable cycle.
	 */
	if (enable) {
		cfg |= LOONGGPU_CRTC_CFG_ENABLE;
		pan |= LOONGGPU_CRTC_PANCFG_DE | LOONGGPU_CRTC_PANCFG_CLKEN;
	} else {
		cfg &= ~LOONGGPU_CRTC_CFG_ENABLE;
		pan &= ~(LOONGGPU_CRTC_PANCFG_DE | LOONGGPU_CRTC_PANCFG_CLKEN);
	}

	loonggpu_dc_write32(hw, regs->panelcfg, pan);
	loonggpu_dc_write32(hw, regs->cfg, cfg);

	return 0;
}

/* Called by the native bridge after raster enable / after raster disable. */
static int lg200_dc_link_enable(struct loonggpu_dc_hw *hw, u32 link,
				bool enable)
{
	const struct loonggpu_dc_crtc_regs *regs =
		&hw->regs->crtc[lg200_crtc_index(hw, link)];
	int ret = 0;

set_enable:
	/*
	 * HDMI toggles the two bits the prototype's hdmi_enable owns: PHY TX
	 * valid (phy_cfg0 bit29) and the HDMI controller enable (ctrl bit0).
	 * A DP/eDP link has no such register - its link state is owned by the
	 * training path; only its optional backlight is gated here.
	 */
	if (hw->link_type[lg200_link(link)] == LOONGGPU_DC_LINK_EDP &&
	    hw->backlight[lg200_link(link)]) {
		/*
		 * The panel is dark until its backlight is enabled; drive the
		 * current level on enable and gate it off on disable.  The
		 * backlight props stay untouched so the level survives a
		 * modeset.
		 */
		if (loonggpu_dc_backlight_enable(hw, lg200_link(link), enable))
			dev_warn(hw->pdev ? &hw->pdev->dev : NULL,
				 "LG200: eDP link %u backlight %s failed\n",
				 link, enable ? "enable" : "disable");
	}

	if (hw->link_type[lg200_link(link)] == LOONGGPU_DC_LINK_HDMI) {
		const struct loonggpu_dc_hdmi_regs *hdmi =
			&hw->regs->hdmi[LG200_HDMI_IFACE];
		u32 phy, ctrl, saved;

		/* The LG200 reference also guards the TX enable transition. */
		mutex_lock(&hw->pll_lock);
		lg200_hdmi_global_lock(hw, &saved);
		ctrl = loonggpu_dc_read32(hw, hdmi->ctrl);
		phy = loonggpu_dc_read32(hw, hdmi->phy_cfg0);

		if (enable) {
			phy |= 1 << 29;
			ctrl |= 1;
		} else {
			phy &= ~(1 << 29);
			ctrl &= ~1;
		}
		loonggpu_dc_write32(hw, hdmi->ctrl, ctrl);
		loonggpu_dc_write32(hw, hdmi->phy_cfg0, phy);
		lg200_hdmi_global_unlock(hw, saved);
		mutex_unlock(&hw->pll_lock);
	}

	/*
	 * Vendor timing_set checks bit 24 after writing an ENABLEd cfg. Our
	 * timing_set deliberately leaves the pipe off, so checking there misses
	 * startup faults. Allow the vendor's 30 ms settle interval after both
	 * scanout and transport are enabled, then use its bounded reset sequence.
	 * Bit 24 remains a vendor convention, not a documented error syndrome.
	 * This samples startup only; it is not a runtime overflow monitor.
	 */
	if (enable) {
		msleep(LG200_CRTC_RESET_SETTLE_MS);
		if (loonggpu_dc_read32(hw, regs->cfg) &
		    LOONGGPU_CRTC_CFG_OVERFLOW) {
			dev_info(hw->pdev ? &hw->pdev->dev : NULL,
				 "LG200 DC: link %u startup overflow, resetting pipe\n",
				 link);
			ret = lg200_crtc_reset(hw, link);
			if (ret) {
				/* Stop fetch and transport before reporting failure. */
				lg200_dc_crtc_enable(hw, link, false);
				enable = false;
				goto set_enable;
			}
		}
	}

	/*
	 * One line per transition: together with the mode-set line it is the
	 * dmesg proof that the pipe really changed state.
	 */
	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u (DC%u) %s: cfg=0x%08x panelcfg=0x%08x\n",
		 link, lg200_crtc_index(hw, link),
		 enable ? "pipe enabled" : "pipe disabled",
		 loonggpu_dc_read32(hw, regs->cfg),
		 loonggpu_dc_read32(hw, regs->panelcfg));

	return ret;
}

/*
 * Does the PHY's pixel-clock divider already produce this mode's clock?
 *
 * The "keep the boot timing" path below is only safe if the clock does not have
 * to change: the registers may still hold a timing from an earlier mode set (a
 * previous module instance), and trusting the register alone meant a 1920x1200
 * request was answered with "keeps the boot timing" while the PHY was still
 * dividing for 1024x768 - a black panel with the driver reporting success.
 */
static bool lg200_phy_matches_mode(struct loonggpu_dc_hw *hw, u32 link,
				   const struct drm_display_mode *mode)
{
	const struct loonggpu_dc_dp_regs *dp;
	u32 n, f, value;

	if (!mode->clock)
		return true;
	if (hw->link_type[lg200_link(link)] != LOONGGPU_DC_LINK_EDP &&
	    hw->link_type[lg200_link(link)] != LOONGGPU_DC_LINK_DP)
		return true;

	dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	{
		u64 clk_hs = 2700ull * 1000;

		n = (u32)(clk_hs / mode->clock);
		f = (u32)(clk_hs * 65536 / mode->clock - (u64)n * 65536);
	}

	value = loonggpu_dc_read32(hw, dp->phy_cfg12);

	/*
	 * phy_cfg12 = BIT(31) | F << 8 | N: N is bits 7:0 and F is bits 23:8.  The
	 * reverse map above runs on a clock rounded to whole kHz, so N has to match
	 * exactly while F is allowed 64/65536 (0.1 %) of slack - the boot divider
	 * 0x808a2f2a and the divider derived from the 63470 kHz it decodes to differ
	 * by 30.  Comparing the low 16 bits with N (what this used to do) compared
	 * F<<8|N against N and could never match.
	 */
	return (value & 0xff) == n &&
	       (u32)((value >> 8) & 0xffff) + 64 >= f &&
	       (u32)((value >> 8) & 0xffff) <= f + 64;
}

/*
 * Whether a mode that matches the registers may skip the PHY work.  Off is only
 * useful for experiments: it forces the full path even for the firmware's own
 * timing, which is how the mode-set path itself gets exercised without changing
 * the resolution.
 */
/*
 * Rewrite the panel link's vsync pulse from the DP transfer-unit budget.
 *
 * The reference driver does not give link 0 the EDID pulse.  It computes the
 * minimum pulse the DP main stream can carry from the pixel clock, the trained
 * link rate and HTotal (reference loonggpu_dc_dp.c:380-397:
 * width = 2 * 65536 * pixclk / link_speed / htotal) and then moves the vsync
 * start/end fields onto it - at the end of the frame when the pulse would not
 * fit in the back porch - and writes that for link 0 only
 * (reference loonggpu_dc_crtc.c:358-364).  The vendor comment names the symptom
 * "flicker"; on this panel the same defect appears as a pipe whose raster and
 * vsync counter advance normally while the sink shows nothing.
 *
 * link_speed is read back from link_cfg1 after training (0x06 = 1.62 Gb/s,
 * 0x0a = 2.7 Gb/s), so the width follows the link actually brought up.  The
 * automatic rewrite stays behind vsync_fix because it changes a timing the sink
 * already accepted in its EDID.
 */
static bool lg200_vsync_fix = true;
loonggpu_diag_param(vsync_fix, lg200_vsync_fix, bool,
		 "Rewrite the panel link's vsync pulse from the DP transfer-unit budget");

static u32 lg200_vsync_fixed_pulse(struct loonggpu_dc_hw *hw, u32 link,
				   const struct drm_display_mode *mode,
				   u32 vsync)
{
	const struct loonggpu_dc_dp_regs *dp;
	u32 rate, link_speed, vback, width, start, end;

	if (!lg200_vsync_fix || link || !mode->htotal || !mode->clock)
		return vsync;
	if (hw->link_type[lg200_link(link)] != LOONGGPU_DC_LINK_EDP &&
	    hw->link_type[lg200_link(link)] != LOONGGPU_DC_LINK_DP)
		return vsync;

	dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	rate = loonggpu_dc_read32(hw, dp->link_cfg1) & 0xff;
	link_speed = (rate == 0x0a) ? 270000 : 162000;

	vback = mode->vtotal - mode->vsync_start;
	width = (u32)(((u64)65536 * 2 * mode->clock) / link_speed /
		      mode->htotal);

	if (width >= vback) {
		end = mode->vtotal - 1;
		start = end > width ? end - width : 0;
	} else {
		start = mode->vsync_start;
		end = start + width;
	}

	/* Keep the polarity the mode set produced; only the pulse changes. */
	vsync = (vsync & LOONGGPU_CRTC_VSYNC_POL) |
		LOONGGPU_CRTC_VSYNC_PULSE |
		((start & LOONGGPU_CRTC_VSYNC_START_MASK) <<
		 LOONGGPU_CRTC_VSYNC_START_SHIFT) |
		((end & LOONGGPU_CRTC_VSYNC_END_MASK) <<
		 LOONGGPU_CRTC_VSYNC_END_SHIFT);

	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u vsync pulse %u lines (rate 0x%02x, %u kHz, htotal %u, back porch %u), EDID pulse %u..%u -> %u..%u\n",
		 link, width, rate, mode->clock, mode->htotal, vback,
		 mode->vsync_start, mode->vsync_end, start, end);

	return vsync;
}

static bool lg200_boot_timing_shortcut = true;
loonggpu_diag_param(boot_timing_shortcut, lg200_boot_timing_shortcut, bool,
		 "Skip PHY programming when the mode matches the saved boot timing");

/*
 * Select where this DC's pixel clock comes from (manual 27.4.33, 0xE4).
 *
 * bit0/bit1 pick, for DC0/DC1 respectively, between the DP/eDP PHY (0) and the
 * HDMI PHY (1).  The firmware leaves this at 0, which is right for the panel but
 * wrong for an HDMI output on DC1 - the audit flagged it as the one P1 never
 * programmed.  A ring that scans with the wrong source has a perfectly valid
 * configuration and no picture, so it is programmed with the mode.
 */
static void lg200_pixelclk_select(struct loonggpu_dc_hw *hw, u32 link)
{
	u32 dc = loonggpu_dc_crtc_index(hw->link_type, lg200_link(link));
	u32 bit = BIT(dc);
	u32 type = hw->link_type[lg200_link(link)];
	unsigned long flags;
	u32 pclk, want;

	/* Different CRTCs can commit concurrently; both fields share one word. */
	spin_lock_irqsave(&hw->irq_lock, flags);
	pclk = loonggpu_dc_read32(hw, hw->regs->global.pixelclk_sel);
	want = type == LOONGGPU_DC_LINK_HDMI ? pclk | bit : pclk & ~bit;
	if (want != pclk)
		loonggpu_dc_write32(hw, hw->regs->global.pixelclk_sel, want);
	spin_unlock_irqrestore(&hw->irq_lock, flags);
	if (want != pclk)
		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: link %u pixel clock source -> %s (0xE4 0x%08x -> 0x%08x)\n",
			 link, (want & bit) ? "HDMI PHY" : "DP/eDP PHY", pclk, want);
}

static u32 lg200_format_from_fourcc(u32 format)
{
	switch (format) {
	case DRM_FORMAT_RGB565:
		return LOONGGPU_CRTC_CFG_FORMAT16;
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
	default:
		return LOONGGPU_CRTC_CFG_FORMAT32;
	}
}

static int lg200_dc_crtc_mode_set(struct loonggpu_dc_hw *hw, u32 link,
				  const struct drm_display_mode *mode, u32 format)
{
	const struct loonggpu_dc_crtc_regs *regs;
	u32 dc = lg200_crtc_index(hw, link);
	u32 ltype = hw->link_type[lg200_link(link)];
	u32 cfg, cur_cfg, hdisplay, hsync, vdisplay, vsync, panel;
	bool reuse_boot;
	int ret;

	regs = &hw->regs->crtc[dc];

	/* Use the committed primary format, not a possibly stale register latch. */
	cfg = (lg200_crtc_cfg_from_mode(mode) & ~LOONGGPU_CRTC_CFG_FORMAT_MASK) |
		lg200_format_from_fourcc(format);

	hdisplay = ((mode->hdisplay & LOONGGPU_CRTC_HPIXEL_MASK) <<
		    LOONGGPU_CRTC_HPIXEL_SHIFT) |
		   ((mode->htotal & LOONGGPU_CRTC_HTOTAL_MASK) <<
		    LOONGGPU_CRTC_HTOTAL_SHIFT);
	/*
	 * Hsync/Vsync: the pulse is enabled by bit 30 and bit 31 inverts it, per
	 * manual 27.4.18/27.4.20. Transport-specific vertical input constraints
	 * are handled below, without changing the requested mode.
	 */
	hsync = LOONGGPU_CRTC_HSYNC_PULSE |
		((mode->hsync_start & LOONGGPU_CRTC_HSYNC_START_MASK) <<
		 LOONGGPU_CRTC_HSYNC_START_SHIFT) |
		((mode->hsync_end & LOONGGPU_CRTC_HSYNC_END_MASK) <<
		 LOONGGPU_CRTC_HSYNC_END_SHIFT);
	if (mode->flags & DRM_MODE_FLAG_NHSYNC)
		hsync |= LOONGGPU_CRTC_HSYNC_POL;
	vdisplay = ((mode->vdisplay & LOONGGPU_CRTC_VPIXEL_MASK) <<
		    LOONGGPU_CRTC_VPIXEL_SHIFT) |
		   ((mode->vtotal & LOONGGPU_CRTC_VTOTAL_MASK) <<
		    LOONGGPU_CRTC_VTOTAL_SHIFT);
	vsync = LOONGGPU_CRTC_VSYNC_PULSE |
		((mode->vsync_start & LOONGGPU_CRTC_VSYNC_START_MASK) <<
		 LOONGGPU_CRTC_VSYNC_START_SHIFT) |
		((mode->vsync_end & LOONGGPU_CRTC_VSYNC_END_MASK) <<
		 LOONGGPU_CRTC_VSYNC_END_SHIFT);
	/*
	 * LOONGGPU_DELTA: use a non-inverted vertical input for LG200 eDP and
	 * HDMI, as in the reference driver. The NL60R panel's native mode and
	 * DELL ST2410 HDMI at 1024x768 both go black with this bit set. With
	 * the same BO and timings, clearing only this bit restores the image;
	 * setting it again reproduces the failure. Negative HSync works on
	 * HDMI. Keep the workaround at the DC-to-transport boundary: do not
	 * rewrite EDID or userspace mode flags. The exact wire-level polarity
	 * contract remains UNRESOLVED; external DP is untested.
	 */
	if (ltype != LOONGGPU_DC_LINK_EDP &&
	    ltype != LOONGGPU_DC_LINK_HDMI &&
	    (mode->flags & DRM_MODE_FLAG_NVSYNC))
		vsync |= LOONGGPU_CRTC_VSYNC_POL;

	panel = lg200_panel_cfg(hw, regs, link);
	/*
	 * Decide before writing any timing registers. Matching the active size
	 * alone let fbdev replace the boot pulse while skipping the transport
	 * setup and pulse workaround. Require all requested and live timings to
	 * match the snapshot; a stale snapshot must not bypass a new modeset.
	 * External DP lacks sink identity tracking; HDMI has no validated clock
	 * readback. Only a live, locked eDP link can use this shortcut.
	 */
	reuse_boot = lg200_boot_timing_shortcut &&
		ltype == LOONGGPU_DC_LINK_EDP &&
		hw->boot_timing[link].valid &&
		hw->boot_timing[link].hdisplay == hdisplay &&
		hw->boot_timing[link].hsync == hsync &&
		hw->boot_timing[link].vdisplay == vdisplay &&
		hw->boot_timing[link].vsync == vsync &&
		loonggpu_dc_read32(hw, regs->hdisplay) == hdisplay &&
		loonggpu_dc_read32(hw, regs->hsync) == hsync &&
		loonggpu_dc_read32(hw, regs->vdisplay) == vdisplay &&
		loonggpu_dc_read32(hw, regs->vsync) == vsync &&
		lg200_phy_matches_mode(hw, link, mode) &&
		loonggpu_dc_dp_can_reuse_boot(hw, link, mode);

	/*
	 * Program the timing with the pipe disabled, keeping bit 20 as read:
	 * clearing it would trigger the manual's soft reset (manual:173-174).
	 * The firmware leaves this pipe enabled (round-2 dmesg: CRTC0
	 * cfg=0x00100104) and the vendor driver also clears ENABLE here before
	 * touching the timing registers (vendor loonggpu_dc_crtc.c:334-343), so
	 * a mode change no longer re-times a scanning pipe.
	 */
	cur_cfg = loonggpu_dc_read32(hw, regs->cfg) & LOONGGPU_CRTC_CFG_MASK;
	if (cur_cfg & LOONGGPU_CRTC_CFG_ENABLE)
		loonggpu_dc_write32(hw, regs->cfg,
				    cur_cfg & ~LOONGGPU_CRTC_CFG_ENABLE);
	/* Do not switch the source of a running scanout. */
	lg200_pixelclk_select(hw, link);

	/*
	 * The stride belongs to the framebuffer, so plane_update() programs it;
	 * writing width*4 here would overwrite the real pitch on the initial
	 * enable, where atomic_enable runs after the plane commit.
	 */
	loonggpu_dc_write32(hw, regs->hdisplay, hdisplay);
	loonggpu_dc_write32(hw, regs->hsync, hsync);
	loonggpu_dc_write32(hw, regs->vdisplay, vdisplay);
	loonggpu_dc_write32(hw, regs->vsync, vsync);
	loonggpu_dc_write32(hw, regs->panelcfg, panel);
	/*
	 * 0x50 is not defined by chapter 27 (27.4.16 ends at panelConfig 0x4c and
	 * 27.4.17 starts at HDisplay 0x54, manual:254-265), and manual:32 declares
	 * unnamed offsets reserved.  It is left alone rather than zeroed on every
	 * mode set.
	 */

	/*
	 * ditherConfig (0x40) and SyncDeviation (0x5c) are deliberately NOT written
	 * here by default.
	 *
	 * A revision that cleared both in every mode set was the first one whose
	 * shortcut path stopped displaying: with the firmware's timing, buffer and
	 * registers otherwise bit-identical, the panel went black.  Dropping the two
	 * writes brought the picture back (hardware, 2026-11-13).  They are therefore
	 * behind parameters, off by default, so the A/B that isolates which of the two
	 * matters can be run without a rebuild.
	 *
	 * Manual 27.4.12: dither is off at reset and its lookup table is only consulted
	 * while the enable bit is set.  Manual 27.4.21: SyncDeviation (bit 31 enable,
	 * Num[12:0] pixels) shifts the field sync on top of the H/V timing registers,
	 * so a firmware value that exists to make its own timings work must survive a
	 * mode set that reuses the rest of its configuration - clearing it is a
	 * mode-set decision, not an invariant, and on this panel it is destructive.
	 */
	if (lg200_clear_dither)
		loonggpu_dc_write32(hw, regs->ditcfg, 0);
	if (lg200_clear_syncdev)
		loonggpu_dc_write32(hw, regs->syncdev, 0);

	/*
	 * LOONGGPU_DELTA: retain the pre-existing origin as the reference driver
	 * does. This board has origin 0, including the verified nonzero-address
	 * scanout. Nonzero origin semantics and the effect of writing this register
	 * remain unverified; fullscreen geometry alone does not establish them.
	 */

	/* DP/eDP modes require AUX training; HDMI programs its pixel-clock PLL. */

	/*
	 * Preserve the eDP transport only when both timing and live link checks
	 * succeeded. Plane updates program the framebuffer independently.
	 */
	if (reuse_boot) {
		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: link %u keeps the boot timing %ux%u (its clock is already running)\n",
			 link, mode->hdisplay, mode->vdisplay);

		loonggpu_dc_write32(hw, regs->cfg, cfg);
		return 0;
	}

	/*
	 * Vendor parity: frameBufferConfig is zeroed while the DP PHY (or the HDMI
	 * PLL) is reprogrammed (vendor loonggpu_dc_dp.c:1127).  The 1->0 edge of bit
	 * 20 is the manual's soft reset (27.4.1); what it re-initialises - timing
	 * registers, the frame in flight, the pixel-clock alignment - is UNRESOLVED,
	 * which is why the timing is written again right below instead of assumed
	 * intact.  The caller writes cfg back below.
	 */
	loonggpu_dc_write32(hw, regs->cfg, 0);
	/*
	 * The manual defines the 1->0 transition of bit 20 as a soft reset but not
	 * what state the timing registers come out of it in (UNRESOLVED), and the
	 * timing above was written before the reset; writing it again afterwards is
	 * idempotent if the reset left it alone and necessary if it did not.
	 */
	loonggpu_dc_write32(hw, regs->hdisplay, hdisplay);
	loonggpu_dc_write32(hw, regs->hsync, hsync);
	loonggpu_dc_write32(hw, regs->vdisplay, vdisplay);
	loonggpu_dc_write32(hw, regs->vsync, vsync);
	loonggpu_dc_write32(hw, regs->panelcfg, panel);

	if (ltype == LOONGGPU_DC_LINK_EDP || ltype == LOONGGPU_DC_LINK_DP) {
		ret = loonggpu_dc_dp_train(hw, link, mode);
		if (ret) {
			dev_err(hw->pdev ? &hw->pdev->dev : NULL,
				"LG200 DC: link %u DP/eDP bring-up failed: %d, pipe stays off\n",
				link, ret);
			return ret;
		}
	} else if (mode->clock) {
		ret = lg200_hdmi_pll_program(hw, link, mode->clock);
		if (ret) {
			dev_err(hw->pdev ? &hw->pdev->dev : NULL,
				"LG200 DC: link %u HDMI PHY clock programming failed: %d, pipe stays off\n",
				link, ret);
			return ret;
		}
	}

	/*
	 * Apply the transfer-unit vsync pulse before the pipe is enabled: the
	 * reference rewrites the register after the link is trained and before the
	 * CRTC is switched on (reference loonggpu_dc_crtc.c:358-366), which is
	 * exactly this point in the sequence - training has returned, the pipe is
	 * still disabled, and crtc_enable() only adds the ENABLE bit.
	 */
	vsync = lg200_vsync_fixed_pulse(hw, link, mode, vsync);
	loonggpu_dc_write32(hw, regs->vsync, vsync);

	loonggpu_dc_write32(hw, regs->cfg, cfg);

	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u (DC%u) %ux%u@%u clock %u kHz panelcfg 0x%08x (ClockPol %u) cfg 0x%08x\n",
		 link, dc, mode->hdisplay, mode->vdisplay,
		 drm_mode_vrefresh(mode), mode->clock, panel,
		 !!(panel & LOONGGPU_CRTC_PANCFG_CLKPOL),
		 loonggpu_dc_read32(hw, regs->cfg));

	return 0;
}


static int lg200_dc_flip_bank(struct loonggpu_dc_hw *hw,
			      const struct loonggpu_dc_crtc_regs *regs,
			      u64 address, u32 cfg, u32 active_bank,
			      const struct loonggpu_dc_flip_notify *notify)
{
	u32 low = active_bank ? regs->fbaddr0_lo : regs->fbaddr1_lo;
	u32 high = active_bank ? regs->fbaddr0_hi : regs->fbaddr1_hi;
	u32 status;
	int ret;

	/* Only the inactive bank is written while the pipe is scanning. */
	loonggpu_dc_write32(hw, high, upper_32_bits(address));
	loonggpu_dc_write32(hw, low, lower_32_bits(address));
	if (notify)
		notify->arm(notify->data, !active_bank);
	loonggpu_dc_write32(hw, regs->cfg, cfg | LOONGGPU_CRTC_CFG_FB_SWITCH);
	/*
	 * The old bank is retained by the DRM layer until the vblank handler
	 * observes FB_NUMBER. Poll only for a switch already in flight. If the
	 * frame boundary has not arrived yet, leave FB_SWITCH armed and let the
	 * asynchronous vblank path retire the old scanout safely.
	 */
	ret = read_poll_timeout(loonggpu_dc_read32, status,
			       (status & LOONGGPU_CRTC_CFG_FB_NUMBER) != active_bank,
			       10, 500, false, hw, regs->cfg);
	if (ret)
		return 0;
	loonggpu_dc_write32(hw, regs->cfg, cfg);
	loonggpu_dc_read32(hw, regs->cfg);
	return 0;
}

static bool lg200_dc_plane_bank_active(struct loonggpu_dc_hw *hw, u32 link,
				       u32 bank)
{
	const struct loonggpu_dc_crtc_regs *regs =
		&hw->regs->crtc[lg200_crtc_index(hw, link)];
	u32 cfg = loonggpu_dc_read32(hw, regs->cfg);

	return (cfg & LOONGGPU_CRTC_CFG_ENABLE) &&
		!!(cfg & LOONGGPU_CRTC_CFG_FB_NUMBER) == bank;
}

static void lg200_dc_plane_bank_clear_switch(struct loonggpu_dc_hw *hw,
					     u32 link)
{
	const struct loonggpu_dc_crtc_regs *regs =
		&hw->regs->crtc[lg200_crtc_index(hw, link)];
	u32 cfg = loonggpu_dc_read32(hw, regs->cfg);

	if (!(cfg & LOONGGPU_CRTC_CFG_FB_SWITCH))
		return;
	loonggpu_dc_write32(hw, regs->cfg, cfg & ~LOONGGPU_CRTC_CFG_FB_SWITCH);
	loonggpu_dc_read32(hw, regs->cfg);
}

static int lg200_dc_plane_update(struct loonggpu_dc_hw *hw, u32 link,
				 u64 address, u32 pitch, u32 format,
				 const struct loonggpu_dc_flip_notify *notify)
{
	const struct loonggpu_dc_crtc_regs *regs =
		&hw->regs->crtc[lg200_crtc_index(hw, link)];
	u32 cfg = loonggpu_dc_read32(hw, regs->cfg);

	cfg &= LOONGGPU_CRTC_CFG_MASK;
	/*
	 * The mask above keeps bit 4 (TileModeEn, manual 27.4.1) from the read
	 * value, and the firmware leaves it clear - but a plane update that runs
	 * before mode_set would then scan a linear buffer as 4x4 tiles if it were
	 * ever set.  This driver only ever scans linear layouts, so clear it.
	 */
	cfg &= ~LOONGGPU_CRTC_CFG_TILE4x4;
	cfg &= ~LOONGGPU_CRTC_CFG_FORMAT_MASK;
	cfg |= lg200_format_from_fourcc(format);
	if ((cfg & LOONGGPU_CRTC_CFG_ENABLE) &&
	    cfg == (loonggpu_dc_read32(hw, regs->cfg) & LOONGGPU_CRTC_CFG_MASK) &&
	    pitch == loonggpu_dc_read32(hw, regs->stride))
		return lg200_dc_flip_bank(hw, regs, address, cfg,
			loonggpu_dc_read32(hw, regs->cfg) & LOONGGPU_CRTC_CFG_FB_NUMBER,
			notify);

	/*
	 * After a failed resume KMS can still describe an active CRTC.
	 * A tracked flip on a stopped pipe cannot arm a latch. Return it to
	 * the disarm path to release the old BO and request a full modeset.
	 */
	if (notify && !(cfg & LOONGGPU_CRTC_CFG_ENABLE))
		return -EAGAIN;

	/*
	 * Modesets program both banks with the pipe stopped. The atomic check
	 * requires a modeset for shared stride/format changes. The firmware may
	 * still be scanning on first takeover, so also disable it here before
	 * changing shared fields or the active address. atomic_enable restarts it.
	 */
	cfg &= ~LOONGGPU_CRTC_CFG_ENABLE;
	if (cfg != (loonggpu_dc_read32(hw, regs->cfg) & LOONGGPU_CRTC_CFG_MASK))
		loonggpu_dc_write32(hw, regs->cfg, cfg);
	loonggpu_dc_read32(hw, regs->cfg);
	loonggpu_dc_write32(hw, regs->fbaddr0_hi, upper_32_bits(address));
	loonggpu_dc_write32(hw, regs->fbaddr0_lo, lower_32_bits(address));
	loonggpu_dc_write32(hw, regs->fbaddr1_hi, upper_32_bits(address));
	loonggpu_dc_write32(hw, regs->fbaddr1_lo, lower_32_bits(address));
	/*
	 * Manual 27.4.10: the stride register holds the row size rounded up to
	 * 256 bytes, and the DC scans exactly this value.  The KMS layer refuses
	 * a framebuffer whose pitch is not 256-aligned, so the pitch is programmed
	 * as-is (rounding it here would silently scan a layout the buffer does not
	 * have).
	 */
	if (pitch && pitch != loonggpu_dc_read32(hw, regs->stride))
		loonggpu_dc_write32(hw, regs->stride, pitch);
	/* fborigin is left as the firmware left it; see lg200_dc_crtc_mode_set(). */

	return 0;
}

/*
 * Stop the DC from scanning this framebuffer.
 *
 * The generation has no plane-enable bit of its own: the CRTC output-enable
 * (CRTC_CFG bit 8, manual 27.4.1) gates the fetch and PANELCFG DE/CLKEN gate the
 * visible output, so disabling a plane while its CRTC stays enabled has to
 * clear both and zero the address registers.  Otherwise the CRTC keeps
 * CFG.ENABLE set and FBADDR pointing at a buffer DRM unpins right after the
 * commit, and the DC reads freed VRAM (kms-audit P1-3).
 *
 * Bit 20 (soft reset) is preserved through the read-modify-write: clearing it
 * would reset the whole pipe (manual:173-174) instead of only stopping the
 * scanout, and would also drop the timing the next plane update expects.
 */
static int lg200_dc_plane_disable(struct loonggpu_dc_hw *hw, u32 link)
{
	const struct loonggpu_dc_crtc_regs *regs =
		&hw->regs->crtc[lg200_crtc_index(hw, link)];
	u32 cfg = loonggpu_dc_read32(hw, regs->cfg) & LOONGGPU_CRTC_CFG_MASK;
	u32 pan = loonggpu_dc_read32(hw, regs->panelcfg);

	/* Stop the fetch first, then blank what the pipe still outputs. */
	cfg &= ~LOONGGPU_CRTC_CFG_ENABLE;
	loonggpu_dc_write32(hw, regs->cfg, cfg);

	pan &= ~(LOONGGPU_CRTC_PANCFG_DE | LOONGGPU_CRTC_PANCFG_CLKEN);
	loonggpu_dc_write32(hw, regs->panelcfg, pan);

	/*
	 * The address is zeroed but the stride is not: the address must stop
	 * pointing at a buffer DRM is about to unpin (that is the use-after-free
	 * this path exists for), while the stride means nothing while no fetch is
	 * running and the vendor driver never writes it in its stop path either.
	 */
	loonggpu_dc_write32(hw, regs->fbaddr0_lo, 0);
	loonggpu_dc_write32(hw, regs->fbaddr0_hi, 0);
	loonggpu_dc_write32(hw, regs->fbaddr1_lo, 0);
	loonggpu_dc_write32(hw, regs->fbaddr1_hi, 0);

	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u (DC%u) plane off: cfg=0x%08x panelcfg=0x%08x fbaddr=0\n",
		 link, lg200_crtc_index(hw, link),
		 loonggpu_dc_read32(hw, regs->cfg),
		 loonggpu_dc_read32(hw, regs->panelcfg));

	return 0;
}

/* ------------------------------------------------------------------ */
/* HDMI PHY pixel clock (LS2K3000 HDMI MPLL)                          */
/* ------------------------------------------------------------------ */

struct lg200_mpll {
	u32 multiplier;
	u32 tx_clkdiv;
	u32 tx_rate;
};

static u32 lg200_tx_clkdiv_field(u32 tx_clkdiv)
{
	switch (tx_clkdiv) {
	case 1: return 0;
	case 2: return 1;
	case 3: return 4;
	case 4: return 2;
	case 5: return 5;
	case 6: return 6;
	case 8: return 3;
	case 10: return 7;
	default: return 0;
	}
}

static u32 lg200_tx_rate_field(u32 tx_rate)
{
	switch (tx_rate) {
	case 1: return 0;
	case 2: return 1;
	case 4: return 2;
	case 8: return 3;
	default: return 0;
	}
}

/*
 * Use the reference driver's divider set and multiplier range. Compare the
 * rational pixel clocks in kHz before division: truncating both sides to MHz
 * can classify a clock almost 1 MHz away as an exact match.
 */
static bool lg200_calc_phy_clk(u32 pixclock_khz, struct lg200_mpll *cfg)
{
	static const u32 tx_clkdiv_set[] = { 1, 2, 3, 4, 5, 6, 8, 10 };
	static const u32 tx_rate_set[] = { 1, 2, 4, 8 };
	u32 multiplier_min = (4500 / 27) / 2;
	u32 multiplier_max = (6500 / 27) / 2;
	u64 best_error = 0;
	u32 best_den = 1;
	bool found = false;
	size_t i, j;

	if (!pixclock_khz)
		return false;

	for (i = 0; i < ARRAY_SIZE(tx_clkdiv_set); i++) {
		for (j = 0; j < ARRAY_SIZE(tx_rate_set); j++) {
			u32 den = 5 * tx_clkdiv_set[i] * tx_rate_set[j];
			u64 requested = (u64)pixclock_khz * den;
			u32 multiplier;

			for (multiplier = multiplier_min;
			     multiplier <= multiplier_max; multiplier++) {
				u64 actual = 2ull * multiplier * 27000;
				u64 error = actual > requested ? actual - requested :
								requested - actual;

				/* The largest u32 clock and denominator fit in u64. */
				if (found && error * best_den >= best_error * den)
					continue;
				best_error = error;
				best_den = den;
				cfg->multiplier = multiplier;
				cfg->tx_clkdiv = tx_clkdiv_set[i];
				cfg->tx_rate = tx_rate_set[j];
				found = true;
				if (!error)
					return true;
			}
		}
	}

	return found;
}

static enum drm_mode_status
lg200_hdmi_clock_valid(u32 clock_khz, struct lg200_mpll *cfg)
{
	u64 requested, actual, error;

	if (!clock_khz)
		return MODE_CLOCK_LOW;
	/* RGB 8bpc only; higher TMDS rates require unimplemented SCDC setup. */
	if (clock_khz > 340000)
		return MODE_CLOCK_HIGH;
	if (!lg200_calc_phy_clk(clock_khz, cfg))
		return MODE_NOCLOCK;

	requested = (u64)clock_khz * 5 * cfg->tx_clkdiv * cfg->tx_rate;
	actual = 54000ull * cfg->multiplier;
	error = actual > requested ? actual - requested : requested - actual;
	/* HDMI permits at most 0.5% clock error. */
	return error * 200 <= requested ? MODE_OK : MODE_NOCLOCK;
}

static enum drm_mode_status
lg200_dc_mode_valid(struct loonggpu_dc_hw *hw, u32 link,
		    const struct drm_display_mode *mode)
{
	struct lg200_mpll cfg;

	if (link >= LOONGGPU_DC_MAX_LINKS)
		return MODE_BAD;
	switch (hw->link_type[link]) {
	case LOONGGPU_DC_LINK_HDMI:
		return lg200_hdmi_clock_valid(mode->clock, &cfg);
	case LOONGGPU_DC_LINK_DP:
	case LOONGGPU_DC_LINK_EDP:
		return loonggpu_dc_dp_mode_valid(mode);
	default:
		return MODE_BAD;
	}
}

/*
 * The PHY handshake polls hardware bits; bound every wait so a missing or
 * unfirmware PHY cannot hang the kernel on the mode set.
 */
static int lg200_hdmi_pll_program(struct loonggpu_dc_hw *hw, u32 link,
				  u32 clock_khz)
{
	int ret;

	mutex_lock(&hw->pll_lock);
	ret = lg200_hdmi_pll_program_locked(hw, link, clock_khz);
	mutex_unlock(&hw->pll_lock);

	return ret;
}

static int lg200_wait_mask(struct loonggpu_dc_hw *hw, u32 reg, u32 mask,
			   bool set)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(10);

	do {
		if (!!(loonggpu_dc_read32(hw, reg) & mask) == set)
			return 0;
		usleep_range(10, 20);
	} while (time_before(jiffies, timeout));

	return -ETIMEDOUT;
}

static int lg200_hdmi_cr_access(struct loonggpu_dc_hw *hw, u32 write,
			       u32 data, u32 addr, u32 *out)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(10);
	void __iomem *io = hw->io_base;
	u32 tmp;

	if (!io)
		return -ENODEV;

	writel(data, io + 0x790);
	/* write = 0: read, write = 1: write */
	writel(addr | (write << 26) | (1 << 27), io + 0x794);
	tmp = readl(io + 0x794);
	writel(tmp & ~(1 << 27), io + 0x794);
	do {
		if (!(readl(io + 0x79c) & (1 << 31)))
			break;
		usleep_range(10, 20);
	} while (time_before(jiffies, timeout));

	if (readl(io + 0x79c) & (1 << 31))
		return -ETIMEDOUT;

	if (!write && out)
		*out = readl(io + 0x798) & 0xffff;

	return 0;
}

/* Keep the reference CR order, but stop at the first failed transaction. */
static int lg200_hdmi_cr_program(struct loonggpu_dc_hw *hw,
				const struct lg200_mpll *cfg, u32 tmds_clk_ratio)
{
	u32 tx_clkdiv = lg200_tx_clkdiv_field(cfg->tx_clkdiv);
	u32 tx_rate = lg200_tx_rate_field(cfg->tx_rate);
	const struct {
		u32 addr;
		u32 data;
	} writes[] = {
		{ 0x4000, 0x1f },
		{ 0x4001, cfg->multiplier << 8 },
		{ 0x4002, (tx_clkdiv << 12) | 0x800 },
		{ 0x4003, 0x0 },
		{ 0x4006, tx_rate << 11 },
		{ 0x4042, 0x226 },
		{ 0x5011, tmds_clk_ratio },
		{ 0x5000, 0x718 },
		{ 0x5001, 0x0 },
		{ 0x5111, tmds_clk_ratio },
		{ 0x5100, 0x718 },
		{ 0x5101, 0x0 },
		{ 0x5211, tmds_clk_ratio },
		{ 0x5200, 0x718 },
		{ 0x5201, 0x0 },
		{ 0x5311, tmds_clk_ratio },
		{ 0x5300, 0x718 },
		{ 0x5301, 0x0 },
		{ 0x4041, 0x5811 },
		{ 0x4040, 0x0 },
		{ 0x4042, 0x224 },
	};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(writes); i++) {
		ret = lg200_hdmi_cr_access(hw, 1, writes[i].data,
					  writes[i].addr, NULL);
		if (ret) {
			DRM_ERROR("LG200 HDMI: PHY CR write 0x%04x failed: %d\n",
				  writes[i].addr, ret);
			return ret;
		}
	}

	return 0;
}

/*
 * Preserve the reference LG200 GPIO_EN workaround around HDMI configuration
 * and TX enable transitions. The reference attributes it to global register
 * reads disturbing PHY accesses, but the mechanism is undocumented. These
 * helpers do not provide mutual exclusion; callers hold pll_lock.
 */
static void lg200_hdmi_global_lock(struct loonggpu_dc_hw *hw, u32 *saved)
{
	*saved = loonggpu_dc_read32(hw, hw->regs->global.gpio_cfg_off);
	/*
	 * Vendor workaround for the HDMI PHY CR sequence.  Manual 27.4.30 defines
	 * only bits 3:0 of GPIO_EN (1 = input); 0xffff also writes the reserved
	 * bits 31:4 and turns all four DC GPIOs into inputs (manual:440-445).  The
	 * value is UNRESOLVED against chapter 27: the vendor writes it, so it is
	 * kept, with 0x0000000f (documented bits only) as the A/B alternative.
	 */
	loonggpu_dc_write32(hw, hw->regs->global.gpio_cfg_off, 0xffff);
}

static void lg200_hdmi_global_unlock(struct loonggpu_dc_hw *hw, u32 saved)
{
	loonggpu_dc_write32(hw, hw->regs->global.gpio_cfg_off, saved);
}

static int lg200_hdmi_pll_program_locked(struct loonggpu_dc_hw *hw,
					 u32 link, u32 clock_khz)
{
	const struct loonggpu_dc_hdmi_regs *regs = &hw->regs->hdmi[LG200_HDMI_IFACE];
	struct lg200_mpll pll;
	const struct lg200_mpll *cfg = &pll;
	u32 pixel_clock_khz, tmds_clk_ratio, val;
	u32 saved;
	int ret = 0;

	/*
	 * The link number is part of the API because a later generation can have
	 * more than one HDMI interface; LG200 has exactly one.
	 */
	(void)link;

	if (!hw->io_base)
		return -ENODEV;

	if (lg200_hdmi_clock_valid(clock_khz, &pll) != MODE_OK) {
		DRM_ERROR("LG200 HDMI: no PLL setting for %u kHz\n", clock_khz);
		return -EINVAL;
	}

	if (!cfg->tx_clkdiv || !cfg->tx_rate) {
		DRM_ERROR("LG200 HDMI: refusing mode, PLL divisors are zero\n");
		return -EINVAL;
	}

	pixel_clock_khz = DIV_ROUND_CLOSEST(2 * cfg->multiplier * 27000,
					 5 * cfg->tx_clkdiv * cfg->tx_rate);
	tmds_clk_ratio = pixel_clock_khz > 340000;

	DRM_DEBUG_KMS("HDMI clock %u kHz, PLL estimate %u kHz (mult %u div %u rate %u)\n",
		      clock_khz, pixel_clock_khz, cfg->multiplier,
		      cfg->tx_clkdiv, cfg->tx_rate);

	lg200_hdmi_global_lock(hw, &saved);

	loonggpu_dc_write32(hw, regs->phy_cfg1, 0x33330000);
	if (lg200_wait_mask(hw, regs->phy_monitor, 1 << 14, true)) {
		DRM_ERROR("LG200 HDMI: PHY SRAM init timed out\n");
		lg200_hdmi_global_unlock(hw, saved);
		return -ETIMEDOUT;
	}

	val = loonggpu_dc_read32(hw, regs->phy_cfg2);
	loonggpu_dc_write32(hw, regs->phy_cfg2, val & ~(1 << 29));
	loonggpu_dc_write32(hw, regs->phy_cfg2, val | (1 << 29));

	if (lg200_wait_mask(hw, regs->phy_monitor, 0xf << 4, false)) {
		DRM_ERROR("LG200 HDMI: PHY boot timed out\n");
		lg200_hdmi_global_unlock(hw, saved);
		return -ETIMEDOUT;
	}

	ret = lg200_hdmi_cr_program(hw, cfg, tmds_clk_ratio);
	if (ret) {
		lg200_hdmi_global_unlock(hw, saved);
		return ret;
	}

	loonggpu_dc_write32(hw, regs->phy_cfg1, 0);

	val = loonggpu_dc_read32(hw, regs->phy_cfg0);
	loonggpu_dc_write32(hw, regs->phy_cfg0, val & ~(1 << 29));
	loonggpu_dc_write32(hw, regs->phy_cfg0, val | (1 << 29));

	loonggpu_dc_write32(hw, regs->phy_cfg1, 0x33330000);
	msleep(10);
	loonggpu_dc_write32(hw, regs->phy_cfg1, 0);

	lg200_hdmi_global_unlock(hw, saved);
	DRM_INFO("LG200 HDMI PHY PLL programmed\n");

	return 0;
}

static void lg200_dc_cursor_move(struct loonggpu_dc_hw *hw, u32 link, int x, int y)
{
	u32 dc = lg200_crtc_index(hw, link);
	const struct loonggpu_dc_cursor_regs *regs = &hw->regs->cursor[dc];
	u32 old_cfg = loonggpu_dc_read32(hw, regs->cfg);
	u32 cfg = old_cfg, pos, hot_x = 0, hot_y = 0;

	/* Reference LG200 convention: hotspot skips pixels at the left/top. */
	if (x < 0) {
		hot_x = -x;
		x = 0;
	}
	if (y < 0) {
		hot_y = -y;
		y = 0;
	}
	cfg &= ~(LOONGGPU_CURSOR_DC1 |
		 (LOONGGPU_CURSOR_HOT_Y_MASK << LOONGGPU_CURSOR_HOT_Y_SHIFT) |
		 (LOONGGPU_CURSOR_HOT_X_MASK << LOONGGPU_CURSOR_HOT_X_SHIFT));
	cfg |= LOONGGPU_CURSOR_FORMAT_ARGB8888 | LOONGGPU_CURSOR_MODE_64x64;
	cfg |= hot_x << LOONGGPU_CURSOR_HOT_X_SHIFT;
	cfg |= hot_y << LOONGGPU_CURSOR_HOT_Y_SHIFT;
	if (dc)
		cfg |= LOONGGPU_CURSOR_DC1;
	pos = ((u32)y << LOONGGPU_CURSOR_POS_Y_SHIFT) |
	      ((u32)x << LOONGGPU_CURSOR_POS_X_SHIFT);

	loonggpu_dc_write32(hw, regs->position, pos);
	if (old_cfg != cfg)
		loonggpu_dc_write32(hw, regs->cfg, cfg);
}

static int lg200_dc_cursor_update(struct loonggpu_dc_hw *hw, u32 link,
				 u64 fb_addr, int x, int y, bool enable)
{
	const struct loonggpu_dc_cursor_regs *regs;
	u32 dc = lg200_crtc_index(hw, link);
	u32 cfg;

	/* Two cursor blocks, indexed by physical DC rather than VBIOS order. */
	if (dc > 1)
		return -EOPNOTSUPP;
	if (enable && (x < -(int)LOONGGPU_CURSOR_HOT_X_MASK ||
		       y < -(int)LOONGGPU_CURSOR_HOT_Y_MASK ||
		       x > LOONGGPU_CURSOR_POS_MASK || y > LOONGGPU_CURSOR_POS_MASK))
		return -EINVAL;
	regs = &hw->regs->cursor[dc];
	cfg = loonggpu_dc_read32(hw, regs->cfg);

	/*
	 * The reference LG200 driver disables through format 0. Bit 4 selects
	 * the DC; it is not an enable bit. Disable before changing either half
	 * of the address, and flush the posted write. Cursor fetch/latch timing
	 * is not documented by chapter 27; readback alone is not a drain fence.
	 */
	cfg &= ~LOONGGPU_CURSOR_FORMAT_MASK;
	loonggpu_dc_write32(hw, regs->cfg, cfg);
	loonggpu_dc_read32(hw, regs->cfg);
	if (!enable) {
		loonggpu_dc_write32(hw, regs->laddr, 0);
		loonggpu_dc_write32(hw, regs->haddr, 0);
		loonggpu_dc_write32(hw, regs->position, 0);
		return 0;
	}

	loonggpu_dc_write32(hw, regs->laddr, lower_32_bits(fb_addr));
	loonggpu_dc_write32(hw, regs->haddr, upper_32_bits(fb_addr));
	lg200_dc_cursor_move(hw, link, x, y);
	return 0;
}

static struct i2c_adapter *lg200_dc_get_ddc(struct loonggpu_dc_hw *hw, u32 link)
{
	if (link >= LOONGGPU_DC_MAX_LINKS)
		return NULL;

	return loonggpu_dc_i2c_adapter(hw->ddc[link]);
}

/* Mask device sources independently of Linux IRQ ownership. */
/*
 * Interrupt register 0 (0x7C) status bits this driver acts on (manual 27.4.25,
 * manual:854-920): bit 2 = Display0 vsync, i.e. the DC0 block (eDP), bit 0 =
 * Display1 vsync, i.e. DC1 (HDMI/DP).  The enable for status bit n is bit n+16
 * of the same register, so DC0 uses BIT(18) and DC1 uses BIT(16).  Which pair a
 * link needs is decided by the DC block it scans through (manual 27.3), not by
 * the VBIOS link number: a board that enumerates HDMI on link 0 still drives
 * DC1.
 */
#define LOONGGPU_DC_IRQ_VSYNC0		BIT(2)
#define LOONGGPU_DC_IRQ_VSYNC1		BIT(0)
#define LOONGGPU_DC_IRQ_VSYNC0_EN	BIT(18)
#define LOONGGPU_DC_IRQ_VSYNC1_EN	BIT(16)
/* Bits 0-15 of 0x7C are write-1-to-clear status, bits 16-31 are enables. */
#define LOONGGPU_DC_IRQ_ENABLE_MASK	0xffff0000
/*
 * Interrupt register 0 (0x7C) is status bits 0-15 (write 1 to clear) plus the
 * enable bits 16-31 for status n-16 (manual 27.4.25, manual:845-955).  Bits 13
 * and 14 are the HDMI0/HDMI1 hotplug *status* bits; BIT(16)/BIT(17) are the
 * enables for status bits 0/1, not events, so they must not be in this mask:
 * with them, enabling link-1 vblank turned every vsync into a hotplug re-probe.
 */
#define LOONGGPU_DC_IRQ_HPD_MASK	(BIT(13) | BIT(14))

/*
 * HDMI hotplug enable: intr0 enable bit 29 drives status bit 13 (HDMI0), per
 * manual 27.4.25 (status bits 0-15, enable = status + 16).  The driver used to
 * write only 0xE0 - the register-1 eDP/DP enable - so HDMI HPD was never
 * unmasked (kms-audit-2 P1-3).  HDMI interface 1 (enable bit 30) is not wired
 * on this part.
 */
#define LOONGGPU_DC_IRQ_HDMI0_HPD_EN	BIT(29)

/* The vsync status bit of the DC block a link scans through (manual 27.3). */
static u32 lg200_vsync_status(struct loonggpu_dc_hw *hw, u32 link)
{
	if (loonggpu_dc_crtc_index(hw->link_type, link))
		return LOONGGPU_DC_IRQ_VSYNC1;

	return LOONGGPU_DC_IRQ_VSYNC0;
}

/* The matching enable bit: status n is enabled by bit n+16 (manual:912-920). */
static u32 lg200_vsync_enable(struct loonggpu_dc_hw *hw, u32 link)
{
	if (loonggpu_dc_crtc_index(hw->link_type, link))
		return LOONGGPU_DC_IRQ_VSYNC1_EN;

	return LOONGGPU_DC_IRQ_VSYNC0_EN;
}

/*
 * Arm or disarm one link's vsync interrupt.  Only the enable half of 0x7C is
 * written: the low half is the write-1-to-clear status, so a read-modify-write
 * of the whole register would acknowledge whatever was latched (and racing a
 * vblank acknowledge can lose an interrupt).
 */
static void lg200_vblank_set(struct loonggpu_dc_hw *hw, u32 link,
					bool enable, bool trace)
{
	u32 bits = lg200_vsync_enable(hw, link);
	u32 value;
	unsigned long flags;

	spin_lock_irqsave(&hw->irq_lock, flags);
	value = loonggpu_dc_read32(hw, hw->regs->global.intr) &
		LOONGGPU_DC_IRQ_ENABLE_MASK;
	if (enable)
		value |= bits;
	else
		value &= ~bits;

	loonggpu_dc_write32(hw, hw->regs->global.intr, value);
	spin_unlock_irqrestore(&hw->irq_lock, flags);

	/*
	 * The vsync source is a bring-up unknown: log what the register answers so a
	 * "the source never latches" report can be told apart from "the enable write
	 * was lost" (0x7C is status[15:0] + enable[31:16], manual 27.4.25).
	 */
	if (trace) {
		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "DC vsync arm link %u %s: 0x7C value=0x%08x readback=0x%08x\n",
			 link, enable ? "on" : "off", value,
			 loonggpu_dc_read32(hw, hw->regs->global.intr));
	}
}

/*
 * LOONGGPU_DELTA: LG200 scan position has Y in [31:16] and X in [15:0],
 * opposite to the labels in manual 27.4.22. Both eDP and HDMI IRQ samples
 * match this layout, also used by the vendor's dc_crtc_get_scanoutpos().
 * X counts pixel pairs: its observed wrap is htotal / 2 on eDP 1920x1200
 * and HDMI 1920x1080 and 1024x768. DRM expects pixel units.
 * These observations do not establish the active scan origin or align the
 * vsync counter with vblank start. Keep precise timestamps disabled for now.
 */
static bool lg200_scanout_position(struct loonggpu_dc_hw *hw, u32 link,
				   int *vpos, int *hpos, ktime_t *stime, ktime_t *etime,
				   const struct drm_display_mode *mode)
{
	const struct loonggpu_dc_crtc_regs *regs;
	u32 pos;

	if (!hw || !hw->regs)
		return false;

	if (stime)
		*stime = ktime_get();
	regs = &hw->regs->crtc[loonggpu_dc_crtc_index(hw->link_type, link)];
	pos = loonggpu_dc_read32(hw, regs->display_pos);
	if (etime)
		*etime = ktime_get();

	*hpos = (int)(pos & 0xffff) * 2;
	*vpos = (int)(pos >> 16);
	if (*hpos >= mode->crtc_htotal || *vpos >= mode->crtc_vtotal)
		return false;
	if (*vpos >= mode->crtc_vdisplay)
		*vpos -= mode->crtc_vtotal;
	return true;
}

static bool lg200_irq_ack(struct loonggpu_dc_hw *hw, u32 *vblank_links, bool *hpd)
{
	u32 link;
	u32 status, status1, intr;
	unsigned long flags;

	spin_lock_irqsave(&hw->irq_lock, flags);
	intr = loonggpu_dc_read32(hw, hw->regs->global.intr);
	status = (intr & LOONGGPU_DC_IRQ_STATUS_MASK) & (intr >> 16);
	status1 = loonggpu_dc_read32(hw, hw->regs->global.intr_1) &
		  loonggpu_dc_read32(hw, hw->regs->global.intr_en) &
		  LOONGGPU_DC_IRQ1_MASK;
	if (status)
		loonggpu_dc_write32(hw, hw->regs->global.intr,
				    (intr & LOONGGPU_DC_IRQ_ENABLE_MASK) | status);
	if (status1)
		loonggpu_dc_write32(hw, hw->regs->global.intr_1, status1);
	spin_unlock_irqrestore(&hw->irq_lock, flags);

	/* Return firmware link IDs, independent of compacted KMS indices. */
	*vblank_links = 0;
	for (link = 0; link < hw->links; link++)
		if (hw->link_type[link] && (status & lg200_vsync_status(hw, link)))
			*vblank_links |= BIT(link);

	*hpd = (status & LOONGGPU_DC_IRQ_HPD_MASK) || status1;
	return status || status1;
}

static bool lg200_hpd_supported(struct loonggpu_dc_hw *hw, u32 link)
{
	return hw->link_type[link] == LOONGGPU_DC_LINK_HDMI;
}

/* Preserve vblank enables and never acknowledge unrelated W1C status. */
static void lg200_hpd_set(struct loonggpu_dc_hw *hw, bool enable)
{
	unsigned long flags;
	u32 intr;

	spin_lock_irqsave(&hw->irq_lock, flags);
	intr = loonggpu_dc_read32(hw, hw->regs->global.intr) &
		LOONGGPU_DC_IRQ_ENABLE_MASK;
	intr &= ~LOONGGPU_DC_IRQ_HDMI0_HPD_EN;
	if (enable)
		intr |= LOONGGPU_DC_IRQ_HDMI0_HPD_EN;
	loonggpu_dc_write32(hw, hw->regs->global.intr, intr);
	/* The mask must reach the device before synchronize_irq(). */
	loonggpu_dc_read32(hw, hw->regs->global.intr);
	spin_unlock_irqrestore(&hw->irq_lock, flags);
}

static void lg200_irq_quiesce(struct loonggpu_dc_hw *hw)
{
	unsigned long flags;
	u32 intr, enable;

	if (!hw || !hw->regs || !hw->mmio)
		return;

	spin_lock_irqsave(&hw->irq_lock, flags);
	intr = loonggpu_dc_read32(hw, hw->regs->global.intr);
	enable = loonggpu_dc_read32(hw, hw->regs->global.intr_en);
	/* AUX uses upper bits of 0xe0; only the four HPD enables belong here. */
	loonggpu_dc_write32(hw, hw->regs->global.intr_en,
			    enable & ~LOONGGPU_DC_IRQ1_MASK);
	loonggpu_dc_write32(hw, hw->regs->global.intr, 0);
	loonggpu_dc_write32(hw, hw->regs->global.intr_1, LOONGGPU_DC_IRQ1_MASK);
	loonggpu_dc_write32(hw, hw->regs->global.intr,
			    intr & LOONGGPU_DC_IRQ_STATUS_MASK);
	/* Flush masking and acknowledgment before request_irq()/free_irq(). */
	loonggpu_dc_read32(hw, hw->regs->global.intr);
	spin_unlock_irqrestore(&hw->irq_lock, flags);
}

static int lg200_irq_install(struct loonggpu_dc_hw *hw, irq_handler_t handler, void *data)
{
	/* PCI can assign the sibling's dedicated INTx after DC discovery. */
	if (hw->pdev && hw->pdev->irq > 0)
		hw->irq = hw->pdev->irq;
	hw->irq_vectors = hw->irq > 0;
	if (!hw->irq_vectors)
		return -ENODEV;
	return request_irq(hw->irq, handler, 0, "loonggpu-dc", data);
}

static void lg200_irq_sync(struct loonggpu_dc_hw *hw)
{
	synchronize_irq(hw->irq);
}

static void lg200_irq_remove(struct loonggpu_dc_hw *hw, void *data)
{
	free_irq(hw->irq, data);
}

static u32 lg200_vblank_counter(struct loonggpu_dc_hw *hw, u32 link)
{
	u32 dc = loonggpu_dc_crtc_index(hw->link_type, link);

	if (!hw->mmio || !hw->regs)
		return 0;
	return loonggpu_dc_read32(hw, hw->regs->crtc[dc].vsync_counter);
}

const struct loonggpu_dc_backend_ops loonggpu_dc_lg200_ops = {
	.name = "lg200",
	.generation = LOONGGPU_DC_LG200,
	.link_supplier = lg200_dc_link_supplier,
	.acquire = lg200_dc_acquire,
	.release = lg200_dc_release,
	.crtc_index = lg200_crtc_index,
	.irq_sync = lg200_irq_sync,
	.irq_ack = lg200_irq_ack,
	.hpd_supported = lg200_hpd_supported,
	.hpd_set = lg200_hpd_set,
	.vblank_set = lg200_vblank_set,
	.scanout_position = lg200_scanout_position,
	.irq_quiesce = lg200_irq_quiesce,
	.irq_install = lg200_irq_install,
	.irq_remove = lg200_irq_remove,
	.vblank_counter = lg200_vblank_counter,
	.max_vblank_count = U32_MAX,
	.init = lg200_dc_init,
	.fini = lg200_dc_fini,
	.mode_valid = lg200_dc_mode_valid,
	.crtc_enable = lg200_dc_crtc_enable,
	.link_enable = lg200_dc_link_enable,
	.crtc_mode_set = lg200_dc_crtc_mode_set,
	.plane_update = lg200_dc_plane_update,
	.plane_bank_active = lg200_dc_plane_bank_active,
	.plane_bank_clear_switch = lg200_dc_plane_bank_clear_switch,
	.plane_disable = lg200_dc_plane_disable,
	.get_ddc = lg200_dc_get_ddc,
	.ddc_resume = lg200_dc_ddc_resume,
	.cursor_move = lg200_dc_cursor_move,
	.cursor_update = lg200_dc_cursor_update,
};
