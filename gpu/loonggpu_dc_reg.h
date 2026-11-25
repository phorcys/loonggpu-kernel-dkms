/* SPDX-License-Identifier: MIT */
/*
 * LG200 display-controller register layout.
 *
 * The offsets are the ones the vendor firmware tables and the frozen prototype
 * use for this generation (LG200 = the 2K3000 display block).  They are plain
 * BAR0 offsets of the DC PCI function; the values live in this table so the
 * generation backend owns them (design decision D9) and a second generation can
 * bring its own table.
 */
#ifndef _LOONGGPU_DC_REG_H_
#define _LOONGGPU_DC_REG_H_

#include <linux/types.h>

#define LOONGGPU_DC_MAX_LINKS	4

/* Manual 27.4.25-27: W1C status fields and the matching HPD enables. */
#define LOONGGPU_DC_IRQ_STATUS_MASK	0xffff
#define LOONGGPU_DC_IRQ1_MASK		0xf

/*
 * Manual 27.3: DC0 corresponds to eDP, DC1 to HDMI and DP.  The VBIOS link
 * index is the firmware's enumeration order (descriptor "link" field), so the
 * CRTC/DC register block a link scans through is chosen by connector type, not
 * by link number: a board whose VBIOS enumerates HDMI on link 0 must still
 * drive it through DC1.
 *
 * enum loonggpu_dc_link_type lives in loonggpu_dc_hw.h, which includes this
 * header, so the three values are mirrored here; the LG200 backend pins them to
 * the enum with static_assert() so they cannot drift.
 */
#define LOONGGPU_DC_LINK_TYPE_HDMI	1
#define LOONGGPU_DC_LINK_TYPE_DP	2
#define LOONGGPU_DC_LINK_TYPE_EDP	3

static inline u32 loonggpu_dc_crtc_index(const u8 *link_type, u32 link)
{
	if (!link_type || link >= LOONGGPU_DC_MAX_LINKS)
		return 0;

	switch (link_type[link]) {
	case LOONGGPU_DC_LINK_TYPE_EDP:
		return 0;
	case LOONGGPU_DC_LINK_TYPE_HDMI:
	case LOONGGPU_DC_LINK_TYPE_DP:
		return 1;
	default:
		/*
		 * There are only two CRTC blocks (manual 27.3: DC0 at 0x000 for eDP,
		 * DC1 at 0x400 for HDMI/DP), so an unknown connector type must not
		 * index past them: the tables fill two entries and a link number would
		 * land on mmio+0.
		 */
		return 0;
	}
}

struct loonggpu_dc_global_regs {
	u32 intr;
	u32 hdmi_hp_stat;
	u32 vga_hp_cfg;
	u32 i2c_addr;
	u32 gpio_cfg_off;
	u32 gpio_in_off;
	u32 gpio_out_off;
	u32 intr_1;
	u32 intr_en;
	u32 general_ctrl;	/* 0x90: bit0/1 write 1 gates the DC0/DC1 clock */
	u32 pixelclk_sel;	/* 0xE4: bit0/1 select the HDMI PHY as pixelclk */
};

struct loonggpu_dc_crtc_regs {
	u32 cfg;
	u32 fbaddr0_lo;
	u32 fbaddr1_lo;
	u32 fbaddr0_hi;
	u32 fbaddr1_hi;
	u32 stride;
	u32 fborigin;
	u32 ditcfg;
	u32 dittab_lo;
	u32 dittab_hi;
	u32 panelcfg;
	u32 paneltim;
	u32 hdisplay;
	u32 hsync;
	u32 vdisplay;
	u32 vsync;
	u32 gamindex;
	u32 gamdata;
	u32 syncdev;
	u32 display_pos;
	u32 meta0_l;
	u32 meta0_h;
	u32 meta1_l;
	u32 meta1_h;
	u32 vsync_counter;
	u32 hpsr;		/* HDMI hotplug status, manual 27.4.31 */
};

struct loonggpu_dc_dp_regs {
	u32 link_cfg0;
	u32 link_cfg1;
	u32 link_cfg2;
	u32 link_cfg3;
	u32 link_cfg4;
	u32 link_cfg5;
	u32 link_cfg6;
	u32 aux_channel[10];
	u32 aux_monitor[8];
	u32 sdp_cfg0;
	u32 sdp_cfg5;
	u32 sdp_cfg7;
	u32 sdp_cfg61;
	u32 sdp_cfg62;
	u32 sdp_cfg63;
	u32 sdp_cfg64;
	u32 sdp_cfg65;
	u32 phy_cfg0;
	u32 phy_cfg1;
	u32 phy_cfg2;
	u32 phy_cfg3;
	u32 phy_cfg4;
	u32 phy_cfg5;
	u32 phy_cfg6;
	u32 phy_cfg7;
	u32 phy_cfg8;
	u32 phy_cfg12;
	u32 phy_monitor0;
	u32 phy_monitor1;
	u32 phy_monitor2;
};

struct loonggpu_dc_cursor_regs {
	u32 cfg;
	u32 laddr;
	u32 haddr;
	u32 position;
	u32 back;
	u32 fore;
};

struct loonggpu_dc_hdmi_regs {
	u32 zoneidle;
	u32 ctrl;
	u32 phy_cfg0;
	u32 phy_cfg1;
	u32 phy_cfg2;
	u32 phy_monitor;
};

struct loonggpu_dc_regs {
	struct loonggpu_dc_global_regs global;
	struct loonggpu_dc_crtc_regs crtc[LOONGGPU_DC_MAX_LINKS];
	struct loonggpu_dc_hdmi_regs hdmi[LOONGGPU_DC_MAX_LINKS];
	struct loonggpu_dc_cursor_regs cursor[LOONGGPU_DC_MAX_LINKS];
	struct loonggpu_dc_dp_regs dp[LOONGGPU_DC_MAX_LINKS];
};

extern const struct loonggpu_dc_regs loonggpu_dc_regs_lg200;

/* CRTC_CFG */
/*
 * Read-modify-write mask only: it is not a register value.  A modeset value
 * must be built from scratch (see lg200_crtc_cfg_from_mode()), because a value
 * derived from an all-ones constant would set the FB-switch (bit 7),
 * switch-panel (bit 9), read-only FB-number (bit 11) and gamma (bit 12) bits on
 * every modeset.
 */
/*
 * Bits the read-modify-write paths own: Reset(20), DMA(17:16), Enable(8),
 * TileModeEn(4), Format(2:0).  The old 0x131b97 also covered bit 7 (FB switch),
 * bit 9 (Switch Panel), bit 11 (read-only FB number) and bit 12 (Gamma), so
 * every RMW wrote the read-only field back and re-enabled the firmware's FB
 * switching.  Keep them out of the mask.
 */
#define LOONGGPU_CRTC_CFG_MASK		0x130117
#define LOONGGPU_CRTC_CFG_FORMAT_MASK	0x7
#define LOONGGPU_CRTC_CFG_FORMAT32	(1 << 2)
#define LOONGGPU_CRTC_CFG_FORMAT16	(3 << 0)
#define LOONGGPU_CRTC_CFG_FORMAT15	(1 << 1)
#define LOONGGPU_CRTC_CFG_FORMAT12	(1 << 0)
#define LOONGGPU_CRTC_CFG_TILE4x4	BIT(4)
/* Mask, not a value: clear bit 4 for linear scanout. */
#define LOONGGPU_CRTC_CFG_LINEAR_MASK	(~LOONGGPU_CRTC_CFG_TILE4x4)
/* Bit 5 has no definition in chapter 27; the vendor calls it TILE8/zip. */
#define LOONGGPU_CRTC_CFG_UNDOC_BIT5	BIT(5)
#define LOONGGPU_CRTC_CFG_TILE8_ENABLE	BIT(5)
#define LOONGGPU_CRTC_CFG_TILE8_DISABLE	0xFFFFFFDFu
#define LOONGGPU_CRTC_CFG_FB_SWITCH	BIT(7)	/* switch banks on the next frame */
#define LOONGGPU_CRTC_CFG_ENABLE	BIT(8)
/*
 * Bit 9 (Switch Panel) and bit 11 (FB number, read-only per manual 27.4.1):
 * bit 11 reports which buffer is in use and must not be programmed, bit 9
 * selects the other display output and is never set here.
 */
#define LOONGGPU_CRTC_CFG_SWITCH_PANEL	BIT(9)	/* never set: no panel swap */
#define LOONGGPU_CRTC_CFG_FB_NUMBER	BIT(11)	/* read-only: buffer in use */
#define LOONGGPU_CRTC_CFG_GAMMA		BIT(12)	/* never set: no LUT programmed */
#define LOONGGPU_CRTC_CFG_DMA_MASK	(0x3 << 16)
#define LOONGGPU_CRTC_CFG_DMA_32	(0x3 << 16)
#define LOONGGPU_CRTC_CFG_DMA_64	(0x2 << 16)
#define LOONGGPU_CRTC_CFG_DMA_128	(0x1 << 16)
#define LOONGGPU_CRTC_CFG_DMA_256	(0x0 << 16)
#define LOONGGPU_CRTC_CFG_RESET		BIT(20)
#define LOONGGPU_CRTC_CFG_OVERFLOW	BIT(24)

/* CRTC_STRIDE */
/*
 * Manual 27.4.10 (frameBufferStride, 0x24 / 0x424): the caller must round the row
 * size up to 256 bytes.  The manual does not say whether the hardware rounds as
 * well, so this driver enforces the requirement at the KMS boundary and programs
 * the pitch verbatim - a mismatch cannot be silently "fixed" by the DC.  The
 * dumb-buffer path allocates 256-aligned pitches for the same reason.
 */
#define LOONGGPU_CRTC_STRIDE_ALIGN	256

/* CRTC_PANELCFG */
#define LOONGGPU_CRTC_PANCFG_BASE	0x80001010
#define LOONGGPU_CRTC_PANCFG_DE		BIT(0)
#define LOONGGPU_CRTC_PANCFG_DEPOL	BIT(1)	/* write 1 inverts DE */
#define LOONGGPU_CRTC_PANCFG_CLKEN	BIT(8)
#define LOONGGPU_CRTC_PANCFG_CLKPOL	BIT(9)	/* write 1 inverts the pixel clock */

/* CRTC_HDISPLAY / VSYNC field layout */
/* HDisplay (manual 27.4.17, 0x54): Total[28:16], Display[12:0]. */
#define LOONGGPU_CRTC_HPIXEL_SHIFT	0
#define LOONGGPU_CRTC_HPIXEL_MASK	0x1FFF
#define LOONGGPU_CRTC_HTOTAL_SHIFT	16
#define LOONGGPU_CRTC_HTOTAL_MASK	0x1FFF
/*
 * Hsync (manual 27.4.18, 0x58): Pol[31] inverts the pulse, Pulse[30] enables
 * it (reset value 1), End[28:16], Start[12:0].  The vendor calls bit 30
 * "POLSE"; the manual defines it as the enable, and bit 31 as the polarity.
 */
#define LOONGGPU_CRTC_HSYNC_POL		BIT(31)
#define LOONGGPU_CRTC_HSYNC_PULSE	BIT(30)
#define LOONGGPU_CRTC_HSYNC_START_SHIFT	0
#define LOONGGPU_CRTC_HSYNC_START_MASK	0x1FFF
#define LOONGGPU_CRTC_HSYNC_END_SHIFT	16
#define LOONGGPU_CRTC_HSYNC_END_MASK	0x1FFF
/* VDisplay (manual 27.4.19, 0x68): Total[27:16], Display[11:0]. */
#define LOONGGPU_CRTC_VPIXEL_SHIFT	0
#define LOONGGPU_CRTC_VPIXEL_MASK	0xFFF
#define LOONGGPU_CRTC_VTOTAL_SHIFT	16
#define LOONGGPU_CRTC_VTOTAL_MASK	0xFFF
/* VSync (manual 27.4.20, 0x6C): Pol[31], Pulse[30], End[27:16], Start[11:0]. */
#define LOONGGPU_CRTC_VSYNC_POL		BIT(31)
#define LOONGGPU_CRTC_VSYNC_PULSE	BIT(30)
#define LOONGGPU_CRTC_VSYNC_START_SHIFT	0
#define LOONGGPU_CRTC_VSYNC_START_MASK	0xFFF
#define LOONGGPU_CRTC_VSYNC_END_SHIFT	16
#define LOONGGPU_CRTC_VSYNC_END_MASK	0xFFF

/* CURSOR */
/*
 * Manual chapter 27 does not describe the cursor register block: it only fixes
 * the block map ("the cursor registers, the DC GPIO registers and the interrupt
 * registers live in DC0 space", manual:149-150).  The offsets (0xA0/0xB8) and
 * the field layout below therefore come from the vendor and prototype register
 * headers (vendor include/loonggpu_dc_reg.h, refactor
 * include/loonggpu_dc_reg.h); they are UNRESOLVED against the manual and have
 * to be confirmed on the first hardware cursor test.
 *
 * cfg:      [1:0] format (0 disables, ARGB8888 = 2), [2] 64x64 mode,
 *           [4] DC selection (0 = DC0, 1 = DC1),
 *           [13:8] hotspot Y, [21:16] hotspot X (6 bits each)
 * position: [11:0] X, [27:16] Y
 *
 * Vendor/prototype behaviour (UNRESOLVED against chapter 27): the cursor is one
 * fixed 64x64 ARGB8888 image, i.e. rows of 256 bytes starting at the programmed
 * address, which is why the framebuffer pitch must be 256.
 */
#define LOONGGPU_CURSOR_FORMAT_ARGB8888	2
#define LOONGGPU_CURSOR_FORMAT_MASK	0x3
#define LOONGGPU_CURSOR_MODE_64x64	BIT(2)
#define LOONGGPU_CURSOR_DC1		BIT(4)
#define LOONGGPU_CURSOR_HOT_Y_SHIFT	8
#define LOONGGPU_CURSOR_HOT_Y_MASK	0x3F
#define LOONGGPU_CURSOR_HOT_X_SHIFT	16
#define LOONGGPU_CURSOR_HOT_X_MASK	0x3F
#define LOONGGPU_CURSOR_POS_X_SHIFT	0
#define LOONGGPU_CURSOR_POS_Y_SHIFT	16
#define LOONGGPU_CURSOR_POS_MASK	0xFFF
#define LOONGGPU_CURSOR_STRIDE		256	/* 64 px * 4 B, fixed in hardware */

#endif /* _LOONGGPU_DC_REG_H_ */
