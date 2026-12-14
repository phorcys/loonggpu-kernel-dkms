// SPDX-License-Identifier: MIT
/*
 * DP AUX / DPCD access for the LG200 display controller.
 *
 * The eDP panel is on link 0; before any link training or mode set the driver
 * has to know whether a sink answers on AUX at all.  The register protocol is
 * the prototype's: aux_channel0 carries direction/trigger, aux_channel1 the
 * address, aux_channel2 the length, aux_channel3.. the payload, and the
 * aux_monitor block reports completion and error bits.
 *
 * Everything here is polled with a bounded budget: there is no display
 * interrupt yet, and an AUX read must never spin forever on a dead panel.
 */
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>

#include <drm/drm_print.h>
#include <drm/drm_drv.h>

#include <drm/drm_modes.h>

#include "loonggpu_diag.h"
#include "loonggpu_dc_dp.h"
#include "loonggpu_dc_hw.h"

#define AUX_CH0_GO		BIT(2)
#define AUX_CH0_WRITE		BIT(3)

#define AUX_MON0_DONE		BIT(1)
#define AUX_MON0_FAIL		BIT(0)

#define AUX_ERR_TIMEOUT		BIT(0)
#define AUX_ERR_LEN		BIT(1)
#define AUX_ERR_REPLY		BIT(2)
#define AUX_ERR_NACK		BIT(3)
#define AUX_ERR_DEFER_SINK	BIT(4)
#define AUX_ERR_I2C		BIT(5)
#define AUX_ERR_I2C_REPLY	BIT(6)
#define AUX_ERR_I2C_DEFER	BIT(7)

#define AUX_RETRIES		20
#define AUX_STEP_MS		10
#define AUX_TRANSFER_MAX	16

/*
 * Power the DP/eDP block up before the first AUX transaction.
 *
 * The AUX channel only answers once link_cfg0 bit 31 has asserted the block, the
 * channel enable (aux_channel0 bit 1) is set and its timing registers are loaded,
 * and the link itself is enabled.  This sequence used to live only in the sink
 * probe, which an internal panel never reaches - so every AUX read from the
 * training path came back dead and the driver concluded "no DPCD responder" for
 * a panel that has one and needs the link trained.
 */
/*
 * Experiment knobs for the link parameters.
 *
 * The firmware left this panel trained at two lanes, while the bandwidth table
 * picks four for the same clock; an eDP panel that physically has two lanes
 * would train all four and still receive nothing.  These let that be tested
 * without another rebuild.
 */
static int loonggpu_dp_force_lanes;
loonggpu_diag_param(dp_force_lanes, loonggpu_dp_force_lanes, int,
		 "Force the DP lane count (0 = from the table)");

static int loonggpu_dp_force_rate;
loonggpu_diag_param(dp_force_rate, loonggpu_dp_force_rate, int,
		 "Force the DP link rate code, e.g. 0x0a = 2.7 Gb/s (0 = from the table)");

/*
 * Power the sink through D3 before training.
 *
 * A sink keeps its link receiver exactly as the last training left it, so a link
 * that was trained for one configuration cannot be re-configured by rewriting
 * the source registers: hardware showed the panel staying dark after the boot
 * configuration was fully restored.  D3 makes the sink re-initialise, so the next
 * training starts from a known state.  Off by default because it blanks the
 * panel for ~250 ms.
 */
static bool loonggpu_dp_reset_sink;
loonggpu_diag_param(dp_reset_sink, loonggpu_dp_reset_sink, bool,
		 "Power the DP sink through D3 before training, to recover a link stuck in an old configuration");

/*
 * Raw override knobs for the registers that still differ from the firmware's
 * working configuration after a mode set (phy_cfg0's rate/lane fields, the
 * vswing/pre-emphasis pair and the transfer-unit size in link_cfg4).
 *
 * They exist to bisect *which* of those differences costs the picture: the
 * firmware's own values can be written back one at a time, on top of a normal
 * training, without rebuilding.  -1 means "keep what training produced"; the
 * transfer-unit size 0 means "keep the computed value".
 */
static int loonggpu_dp_phy_cfg0_force = -1;
loonggpu_diag_param(dp_phy_cfg0, loonggpu_dp_phy_cfg0_force, int,
		 "Force phy_cfg0 after training (-1 = keep)");

static int loonggpu_dp_phy_cfg2_force = -1;
loonggpu_diag_param(dp_phy_cfg2, loonggpu_dp_phy_cfg2_force, int,
		 "Force phy_cfg2 after training (-1 = keep)");

static int loonggpu_dp_phy_cfg7_force = -1;
loonggpu_diag_param(dp_phy_cfg7, loonggpu_dp_phy_cfg7_force, int,
		 "Force phy_cfg7 after training (-1 = keep)");

static int loonggpu_dp_tu_size;
loonggpu_diag_param(dp_tu_size, loonggpu_dp_tu_size, int,
		 "Force link_cfg4 transfer-unit size (0 = computed)");

static void lg200_dp_aux_power_on(struct loonggpu_dc_hw *hw, int link)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	u32 value;

	value = loonggpu_dc_read32(hw, dp->link_cfg0);
	loonggpu_dc_write32(hw, dp->link_cfg0, value | BIT(31));
	msleep(100);

	value = loonggpu_dc_read32(hw, dp->aux_channel[0]);
	loonggpu_dc_write32(hw, dp->aux_channel[0], value | BIT(1));
	loonggpu_dc_write32(hw, dp->aux_channel[8], 0x1a0ffff8);
	loonggpu_dc_write32(hw, dp->aux_channel[9], 0x0004aeae);

	value = loonggpu_dc_read32(hw, dp->link_cfg0);
	loonggpu_dc_write32(hw, dp->link_cfg0, value | BIT(0));
	msleep(50);
}

static void lg200_aux_start(struct loonggpu_dc_hw *hw, int link, bool read,
			    u32 addr, u8 len, const u8 *wbuf)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	u32 ch0;
	int i;

	ch0 = loonggpu_dc_read32(hw, dp->aux_channel[0]);
	ch0 &= ~(AUX_CH0_GO | AUX_CH0_WRITE);
	if (!read)
		ch0 |= AUX_CH0_WRITE;
	loonggpu_dc_write32(hw, dp->aux_channel[0], ch0);

	loonggpu_dc_write32(hw, dp->aux_channel[1], addr & 0xfffff);
	/* The validated byte transaction uses the reference count-minus-one. */
	loonggpu_dc_write32(hw, dp->aux_channel[2], len - 1);

	if (!read) {
		for (i = 0; i < len; i++)
			writeb(wbuf[i], hw->mmio + dp->aux_channel[3] + i);
	}

	/*
	 * Re-read channel 0 before setting GO: writing the address/length registers
	 * may have changed bits there, and the reference driver re-reads for exactly
	 * that reason (ref dc_dp.c:195-197).
	 */
	ch0 = loonggpu_dc_read32(hw, dp->aux_channel[0]);
	loonggpu_dc_write32(hw, dp->aux_channel[0], ch0 | AUX_CH0_GO);
}

static int lg200_aux_xfer_once_locked(struct loonggpu_dc_hw *hw, int link, bool read,
			  u32 addr, u8 len, u8 *buf)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	u32 mon, err;
	int i;

	if (!buf || len != 1 ||
	    addr > 0xfffff || len - 1U > 0xfffff - addr)
		return -EINVAL;

	if (hw->aux_suspended[loonggpu_dc_dp_index(hw, link)])
		return -ESHUTDOWN;

	lg200_aux_start(hw, link, read, addr, len, read ? NULL : buf);

	msleep(AUX_STEP_MS);
	mon = loonggpu_dc_read32(hw, dp->aux_monitor[0]);

	if (mon & AUX_MON0_DONE) {
		if (read) {
			for (i = 0; i < len; i++)
				buf[i] = readb(hw->mmio +
					       dp->aux_monitor[1] + i);
		}
		return 0;
	}

	if (!mon) {
		u32 m5 = loonggpu_dc_read32(hw, dp->aux_monitor[5]);
		u32 m6 = loonggpu_dc_read32(hw, dp->aux_monitor[6]);
		u32 m7 = loonggpu_dc_read32(hw, dp->aux_monitor[7]);

		if (!m5 && !m6 && !m7) {
			/* Nothing latched at all: the block never ran. */
			dev_dbg(&hw->pdev->dev,
				"AUX link %d silent: ch0 %08x mon0 %08x ch1 %08x ch2 %08x\n",
				 link,
				 loonggpu_dc_read32(hw, dp->aux_channel[0]),
				 mon,
				 loonggpu_dc_read32(hw, dp->aux_channel[1]),
				 loonggpu_dc_read32(hw, dp->aux_channel[2]));
			return -EIO;
		}
	}

	if (mon & AUX_MON0_FAIL) {
		err = loonggpu_dc_read32(hw, dp->aux_monitor[5]);
		dev_dbg(&hw->pdev->dev,
			"AUX link %d: mon0 %08x err %08x (addr %05x len %u %s)\n",
			 link, mon, err, addr, len, read ? "read" : "write");

		/*
		 * A DEFER or a timeout is retried by re-issuing the whole
		 * transaction, not by re-reading the old status.
		 */
		if (err & (AUX_ERR_DEFER_SINK | AUX_ERR_I2C_DEFER))
			return -EAGAIN;
		if (err & AUX_ERR_TIMEOUT)
			return -ETIMEDOUT;
		if (err & AUX_ERR_NACK)
			return -ENXIO;
		/*
		 * The hardware distinguishes a malformed/short reply (bits 1 and
		 * 2) from a timeout; reporting both as -EIO is what made a length
		 * error look like an absent sink.
		 */
		if (err & (AUX_ERR_LEN | AUX_ERR_REPLY))
			return -EPROTO;
		return -EIO;
	}

	return -ETIMEDOUT;
}

/* Training holds aux_lock across the complete sequence. */
static int lg200_aux_xfer_locked(struct loonggpu_dc_hw *hw, int link, bool read,
			       u32 addr, u8 len, u8 *buf)
{
	int attempt, i, ret;

	if (!buf || !len || len > AUX_TRANSFER_MAX ||
	    addr > 0xfffff || len - 1U > 0xfffff - addr)
		return -EINVAL;
	for (i = 0; i < len; i++) {
		for (attempt = 0; attempt < AUX_RETRIES; attempt++) {
			ret = lg200_aux_xfer_once_locked(hw, link, read, addr + i, 1, buf + i);
			if (ret != -EAGAIN && ret != -ETIMEDOUT)
				break;
		}
		if (ret)
			return ret == -EAGAIN ? -ETIMEDOUT : ret;
	}
	return 0;
}

static ssize_t loonggpu_dp_aux_transfer(struct drm_dp_aux *base,
				      struct drm_dp_aux_msg *msg)
{
	struct loonggpu_dc_aux *aux = container_of(base, struct loonggpu_dc_aux, base);
	u8 *buffer = msg->buffer;
	size_t i;
	bool read;
	int idx, ret;

	/*
	 * The recovered GO/WRITE protocol only establishes native AUX requests.
	 * I2C-over-AUX/MOT encoding is UNRESOLVED; never translate it into a
	 * native DPCD access. Internal-panel EDID still comes from the VBIOS.
	 */
	switch (msg->request) {
	case DP_AUX_NATIVE_READ:
		read = true;
		break;
	case DP_AUX_NATIVE_WRITE:
		read = false;
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (!msg->buffer || !msg->size || msg->size > AUX_TRANSFER_MAX ||
	    msg->address > 0xfffff || msg->size - 1 > 0xfffff - msg->address)
		return -EINVAL;
	if (!drm_dev_enter(aux->drm, &idx))
		return -ENODEV;

	mutex_lock(&aux->hw->aux_lock[loonggpu_dc_dp_index(aux->hw, aux->link)]);
	/*
	 * LOONGGPU_DELTA: multi-byte native reads report length errors on this
	 * controller, and retrying them has returned shifted data. Use the
	 * validated byte transactions, as sink probing already does, keeping
	 * the whole message serialized against link training. The core owns
	 * retries; do not multiply its budget by the training retry loop.
	 */
	for (i = 0; i < msg->size; i++) {
		ret = lg200_aux_xfer_once_locked(aux->hw, aux->link, read,
					       msg->address + i, 1, buffer + i);
		if (ret)
			break;
	}
	mutex_unlock(&aux->hw->aux_lock[loonggpu_dc_dp_index(aux->hw, aux->link)]);
	drm_dev_exit(idx);
	if (ret == -ENXIO || ret == -EAGAIN) {
		msg->reply = ret == -ENXIO ? DP_AUX_NATIVE_REPLY_NACK :
					   DP_AUX_NATIVE_REPLY_DEFER;
		return msg->size;
	}
	if (ret)
		return ret;
	msg->reply = DP_AUX_NATIVE_REPLY_ACK;
	return msg->size;
}

void loonggpu_dc_dp_aux_init(struct loonggpu_dc_hw *hw, struct drm_device *drm)
{
	u32 link;

	for (link = 0; link < LOONGGPU_DC_MAX_LINKS; link++) {
		struct loonggpu_dc_aux *aux = &hw->aux[link];

		aux->hw = hw;
		aux->drm = drm;
		aux->link = link;
		snprintf(aux->name, sizeof(aux->name), "loonggpu-%s-aux%u",
			 pci_name(hw->pdev), link);
		aux->base.name = aux->name;
		aux->base.dev = &hw->pdev->dev;
		aux->base.drm_dev = drm;
		aux->base.transfer = loonggpu_dp_aux_transfer;
		aux->base.no_zero_sized = true;
		drm_dp_aux_init(&aux->base);
	}
}

/* Modeset and HPD are stopped before closing the transports. */
void loonggpu_dc_dp_aux_suspend(struct loonggpu_dc_hw *hw)
{
	u32 link, index;

	if (!hw || !hw->regs)
		return;
	for (link = 0; link < hw->links; link++) {
		if (hw->link_type[link] != LOONGGPU_DC_LINK_DP &&
		    hw->link_type[link] != LOONGGPU_DC_LINK_EDP)
			continue;
		/* Core order is hw_mutex -> aux_lock; never take it in reverse. */
		drm_dp_dpcd_set_powered(&hw->aux[link].base, false);
		index = loonggpu_dc_dp_index(hw, link);
		mutex_lock(&hw->aux_lock[index]);
		hw->aux_suspended[index] = true;
		mutex_unlock(&hw->aux_lock[index]);
	}
}

int loonggpu_dc_dp_aux_resume(struct loonggpu_dc_hw *hw)
{
	const struct loonggpu_dc_dp_regs *dp;
	u32 link, index;
	int ret;

	if (!hw || !hw->regs)
		return 0;
	loonggpu_dc_dp_aux_suspend(hw);
	for (link = 0; link < hw->links; link++) {
		if (hw->link_type[link] != LOONGGPU_DC_LINK_DP &&
		    hw->link_type[link] != LOONGGPU_DC_LINK_EDP)
			continue;
		index = loonggpu_dc_dp_index(hw, link);
		dp = &hw->regs->dp[index];
		mutex_lock(&hw->aux_lock[index]);
		/* LG200 loses these enables across sleep (vendor dp_aux_init). */
		lg200_dp_aux_power_on(hw, link);
		ret = 0;
		/* Bit 31 is not retained in the observed working configuration. */
		if (!(loonggpu_dc_read32(hw, dp->link_cfg0) & BIT(0)) ||
		    !(loonggpu_dc_read32(hw, dp->aux_channel[0]) & BIT(1)) ||
		    loonggpu_dc_read32(hw, dp->aux_channel[8]) != 0x1a0ffff8 ||
		    loonggpu_dc_read32(hw, dp->aux_channel[9]) != 0x0004aeae)
			ret = -EIO;
		/* Restore the video-only policy before reopening AUX and modesetting. */
		if (!ret)
			ret = loonggpu_dc_dp_noaudio_init(hw, link);
		if (!ret)
			hw->aux_suspended[index] = false;
		mutex_unlock(&hw->aux_lock[index]);
		if (ret) {
			loonggpu_dc_dp_aux_suspend(hw);
			return ret;
		}
		drm_dp_dpcd_set_powered(&hw->aux[link].base, true);
	}
	return 0;
}

void loonggpu_dc_dp_aux_fini(struct loonggpu_dc_hw *hw)
{
	u32 link;

	for (link = 0; link < LOONGGPU_DC_MAX_LINKS; link++) {
		struct loonggpu_dc_aux *aux = &hw->aux[link];

		if (aux->registered) {
			drm_dp_aux_unregister(&aux->base);
			aux->registered = false;
		}
	}
}

int loonggpu_dc_dpcd_read(struct loonggpu_dc_hw *hw, int link, u32 addr,
			  u8 *buf, u8 len)
{
	int ret;

	if (!hw || !hw->mmio || !hw->regs || !buf || !len || len > AUX_TRANSFER_MAX ||
	    addr > 0xfffff || len - 1U > 0xfffff - addr ||
	    link < 0 || link >= LOONGGPU_DC_MAX_LINKS ||
	    (hw->link_type[link] != LOONGGPU_DC_LINK_EDP &&
	     hw->link_type[link] != LOONGGPU_DC_LINK_DP))
		return -EINVAL;

	ret = drm_dp_dpcd_read(&hw->aux[link].base, addr, buf, len);
	return ret < 0 ? ret : ret == len ? 0 : -EPROTO;
}

int loonggpu_dc_dp_probe_sink(struct loonggpu_dc_hw *hw, int link)
{
	u8 dpcd[16] = { 0 };
	int ret, i;

	mutex_lock(&hw->aux_lock[loonggpu_dc_dp_index(hw, link)]);
	if (hw->aux_suspended[loonggpu_dc_dp_index(hw, link)]) {
		ret = -ESHUTDOWN;
		goto out_unlock;
	}
	hw->dp_sink[link] = false;

	lg200_dp_aux_power_on(hw, link);

	/*
	 * One byte per transaction, like the training path: a sink answers with
	 * fewer bytes than a multi-byte request asks for, and the controller reports
	 * that as a length error - which used to be read as "no DPCD responder".
	 */
	for (i = 0; i < sizeof(dpcd); i++) {
		ret = lg200_aux_xfer_locked(hw, link, true, 0x00000 + i, 1, &dpcd[i]);
		if (ret)
			goto out_unlock;
	}

	hw->dp_sink[link] = true;
	memcpy(hw->dpcd[link], dpcd, sizeof(dpcd));

	ret = 0;
out_unlock:
	mutex_unlock(&hw->aux_lock[loonggpu_dc_dp_index(hw, link)]);
	return ret;
}

/* ------------------------------------------------------------------ */
/* DP link training                                                    */
/* ------------------------------------------------------------------ */

/* DPCD addresses, mirroring the prototype's header. */
#define DPCD_REV			0x000
#define DPCD_MAX_LINK_RATE		0x001
#define DPCD_MAX_LANE_COUNT		0x002
#define DPCD_TRAINING_AUX_RD_INTERVAL	0x00e
#define DPCD_LINK_BW_SET		0x100
#define DPCD_LANE_COUNT_SET		0x101
#define DPCD_TRAINING_PATTERN_SET	0x102
#define DPCD_TRAINING_LANE0_SET		0x103
#define DPCD_DOWNSPREAD_CTRL		0x107
#define DPCD_LANE0_1_STATUS		0x202
#define DPCD_LANE_ALIGN_STATUS		0x204
#define DPCD_ADJUST_REQ_LANE0_1		0x206

#define DP_TRAIN_PATTERN_1		0x21
#define DP_TRAIN_PATTERN_2		0x22
#define DP_TRAIN_PATTERN_3		0x23
#define DP_TRAIN_PATTERN_OFF		0x00

#define DP_LINK_1P62G			0x06
#define DP_LINK_2P16G			0x08
#define DP_LINK_2P43G			0x09
#define DP_LINK_2P7G			0x0a

#define DP_PHY_1P62G			0x0
#define DP_PHY_2P16G			0x1
#define DP_PHY_2P43G			0x2
#define DP_PHY_2P7G			0x3

#define DP_TRAIN_MAX_ATTEMPTS		4
#define DP_LOCK_POLL_TRIES		100
#define DP_PHY_READY_TIMEOUT_MS		100

struct lg200_dp_param {
	u8 link_rate;
	u8 link_lanes;
	u8 phy_rate;
	u8 phy_lanes;
	u32 pixclk_khz;
};

#define LG200_DP_PIXEL_PLL_KHZ 2700000

static const struct {
	u32 bw;		/* kHz the link can carry at 24 bpp */
	u8 phy_rate;
	u8 phy_lanes;
	u8 link_rate;
	u8 link_lanes;
} lg200_dp_bw[] = {
	{ 162000 * 1 / 3, DP_PHY_1P62G, 0, DP_LINK_1P62G, 1 },
	{ 162000 * 2 / 3, DP_PHY_1P62G, 1, DP_LINK_1P62G, 2 },
	{ 162000 * 4 / 3, DP_PHY_1P62G, 2, DP_LINK_1P62G, 4 },
	{ 216000 * 1 / 3, DP_PHY_2P16G, 0, DP_LINK_2P16G, 1 },
	{ 216000 * 2 / 3, DP_PHY_2P16G, 1, DP_LINK_2P16G, 2 },
	{ 216000 * 4 / 3, DP_PHY_2P16G, 2, DP_LINK_2P16G, 4 },
	{ 243000 * 1 / 3, DP_PHY_2P43G, 0, DP_LINK_2P43G, 1 },
	{ 243000 * 2 / 3, DP_PHY_2P43G, 1, DP_LINK_2P43G, 2 },
	{ 243000 * 4 / 3, DP_PHY_2P43G, 2, DP_LINK_2P43G, 4 },
	{ 270000 * 1 / 3, DP_PHY_2P7G, 0, DP_LINK_2P7G, 1 },
	{ 270000 * 2 / 3, DP_PHY_2P7G, 1, DP_LINK_2P7G, 2 },
	{ 270000 * 4 / 3, DP_PHY_2P7G, 2, DP_LINK_2P7G, 4 },
};

static const struct {
	u8 link_rate;
	u8 phy_rate;
	u16 clk_mbps;
} lg200_dp_rate[] = {
	{ DP_LINK_1P62G, DP_PHY_1P62G, 162 },
	{ DP_LINK_2P16G, DP_PHY_2P16G, 216 },
	{ DP_LINK_2P43G, DP_PHY_2P43G, 243 },
	{ DP_LINK_2P7G, DP_PHY_2P7G, 270 },
};

enum drm_mode_status loonggpu_dc_dp_mode_valid(const struct drm_display_mode *mode)
{
	unsigned int i;

	/* N occupies eight bits in the existing vendor N/F divider encoding. */
	if (mode->clock <= 0 || LG200_DP_PIXEL_PLL_KHZ / mode->clock > 0xff)
		return MODE_CLOCK_LOW;
	/* Source table only; training still checks the current sink and overrides. */
	for (i = 0; i < ARRAY_SIZE(lg200_dp_bw); i++)
		if (mode->clock <= lg200_dp_bw[i].bw)
			return MODE_OK;
	return MODE_CLOCK_HIGH;
}

enum drm_mode_status
loonggpu_dc_dp_sink_mode_valid(const struct drm_display_mode *mode, const u8 *dpcd)
{
	enum drm_mode_status status = loonggpu_dc_dp_mode_valid(mode);
	u8 max_rate = dpcd[DPCD_MAX_LINK_RATE];
	u8 max_lanes = dpcd[DPCD_MAX_LANE_COUNT] & DP_MAX_LANE_COUNT_MASK;
	unsigned int i;

	if (status != MODE_OK)
		return status;

	/* RGB 8bpc, using the same supported link tuples as training. */
	for (i = 0; i < ARRAY_SIZE(lg200_dp_bw); i++) {
		if (lg200_dp_bw[i].link_rate <= max_rate &&
		    lg200_dp_bw[i].link_lanes <= max_lanes &&
		    lg200_dp_bw[i].bw >= mode->clock)
			return MODE_OK;
	}

	return MODE_CLOCK_HIGH;
}

/*
 * Vendor AUX-lock convention: bits 30/31 (link 0) and 26/27 (link 1) of 0xe0 are
 * treated as an AUX busy/lock handshake.  Manual 27.4.27 defines only bits 3:0 of
 * that register (interrupt enables per DC), so writing these bits is UNRESOLVED
 * against chapter 27; the vendor driver and the frozen prototype both do it, so
 * it is kept, with the bits named instead of spelled inline.
 */
#define LOONGGPU_AUX_LOCK_MASK(link) \
	((link) ? (BIT(26) | BIT(27)) : (BIT(30) | BIT(31)))

static int lg200_dp_aux_lock(struct loonggpu_dc_hw *hw, int link, bool lock)
{
	u32 mask = LOONGGPU_AUX_LOCK_MASK(loonggpu_dc_dp_index(hw, link));
	u32 value;
	unsigned long flags;
	int tries = DP_LOCK_POLL_TRIES;

	if (lock) {
		while (tries--) {
			value = loonggpu_dc_read32(hw, hw->regs->global.intr_en);
			if (!(value & mask))
				break;
			msleep(1);
		}
		if (tries < 0)
			return -ETIMEDOUT;
	}

	spin_lock_irqsave(&hw->irq_lock, flags);
	value = loonggpu_dc_read32(hw, hw->regs->global.intr_en);
	if (lock)
		value |= mask;
	else
		value &= ~mask;
	loonggpu_dc_write32(hw, hw->regs->global.intr_en, value);
	spin_unlock_irqrestore(&hw->irq_lock, flags);
	return 0;
}

int loonggpu_dc_dpcd_write(struct loonggpu_dc_hw *hw, int link, u32 addr,
			   const u8 *buf, u8 len)
{
	u8 payload[AUX_TRANSFER_MAX];
	int ret;

	if (!hw || !hw->mmio || !hw->regs || !buf || !len || len > AUX_TRANSFER_MAX ||
	    addr > 0xfffff || len - 1U > 0xfffff - addr ||
	    link < 0 || link >= LOONGGPU_DC_MAX_LINKS ||
	    (hw->link_type[link] != LOONGGPU_DC_LINK_EDP &&
	     hw->link_type[link] != LOONGGPU_DC_LINK_DP))
		return -EINVAL;

	/* Older DRM helpers take a mutable buffer even for a write. Keep the
	 * caller's read-only storage outside that interface. */
	memcpy(payload, buf, len);
	ret = drm_dp_dpcd_write(&hw->aux[link].base, addr, payload, len);
	return ret < 0 ? ret : ret == len ? 0 : -EPROTO;
}

/*
 * Turn the audio stream off in the DP main-stream attribute registers.
 *
 * Match the LG200 vendor ls2k3000_dp_noaudio_init masks. The detailed SDP field
 * semantics are not described in the DC manual; this is the vendor's video-only
 * configuration, not evidence that these fields caused earlier black screens.
 * Restore it both at probe and after display suspend, preserving all other bits.
 */
int loonggpu_dc_dp_noaudio_init(struct loonggpu_dc_hw *hw, int link)
{
	const struct loonggpu_dc_dp_regs *dp;
	u32 cfg5, cfg7;

	if (!hw || !hw->regs ||
	    link < 0 || link >= LOONGGPU_DC_MAX_LINKS)
		return -EINVAL;

	dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	cfg5 = loonggpu_dc_read32(hw, dp->sdp_cfg5);
	cfg7 = loonggpu_dc_read32(hw, dp->sdp_cfg7);
	loonggpu_dc_write32(hw, dp->sdp_cfg5, cfg5 & ~BIT(31));
	loonggpu_dc_write32(hw, dp->sdp_cfg7, cfg7 & ~(0x3u << 30));

	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DP: link %d audio off: sdp_cfg5 0x%08x -> 0x%08x, sdp_cfg7 0x%08x -> 0x%08x\n",
		 link, cfg5, (u32)(cfg5 & ~BIT(31)), cfg7,
		 (u32)(cfg7 & ~(0x3u << 30)));
	return 0;
}

/* Caller holds aux_lock; the public DRM power helpers would take it again. */
static int lg200_dp_set_power_locked(struct loonggpu_dc_hw *hw, int link,
				     u8 revision, u8 state)
{
	u8 value;
	int ret;

	if (revision < DP_DPCD_REV_11)
		return 0;
	ret = lg200_aux_xfer_locked(hw, link, true, DP_SET_POWER, 1, &value);
	if (ret)
		return ret;
	value = (value & ~DP_SET_POWER_MASK) | state;
	return lg200_aux_xfer_locked(hw, link, false, DP_SET_POWER, 1, &value);
}

static int lg200_dp_sink_power_cycle(struct loonggpu_dc_hw *hw, int link)
{
	u8 revision;
	int ret;

	ret = lg200_aux_xfer_locked(hw, link, true, DPCD_REV, 1, &revision);
	if (ret)
		return ret;
	/* An explicitly requested cycle cannot be performed on a DP 1.0 sink. */
	if (revision < DP_DPCD_REV_11)
		return -EOPNOTSUPP;

	/* DPCD power states do not guarantee a panel rail or TCON reset. */
	ret = lg200_dp_set_power_locked(hw, link, revision, DP_SET_POWER_D3);
	if (ret)
		return ret;
	msleep(2000);
	ret = lg200_dp_set_power_locked(hw, link, revision, DP_SET_POWER_D0);
	if (ret)
		return ret;
	msleep(500);
	return 0;
}

static void lg200_dp_restore_source(struct loonggpu_dc_hw *hw, int link)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];

	loonggpu_dc_write32(hw, dp->link_cfg1, hw->boot_link[link].link_cfg1);
	loonggpu_dc_write32(hw, dp->link_cfg4, hw->boot_link[link].link_cfg4);
	loonggpu_dc_write32(hw, dp->phy_cfg0, hw->boot_link[link].phy_cfg0);
	loonggpu_dc_write32(hw, dp->phy_cfg12, hw->boot_link[link].phy_cfg12);

	loonggpu_dc_write32(hw, dp->link_cfg0, 0x3830038b);
	{
		u32 cur = loonggpu_dc_read32(hw, dp->link_cfg0);

		loonggpu_dc_write32(hw, dp->link_cfg0, cur | (0x3 << 20));
	}
}

/* After S3 the local AUX enables can read back correctly while every
 * monitor remains silent or the initial read times out. Restore the
 * known working source once, before
 * any DPCD writes. Only an embedded panel has a fixed boot link.
 */
static int lg200_dp_read_revision(struct loonggpu_dc_hw *hw, int link, u8 *rev)
{
	int ret = lg200_aux_xfer_locked(hw, link, true, DPCD_REV, 1, rev);

	if ((ret != -EIO && ret != -ETIMEDOUT) ||
	    hw->link_type[link] != LOONGGPU_DC_LINK_EDP ||
	    !hw->boot_link[link].valid)
		return ret;

	lg200_dp_restore_source(hw, link);
	lg200_dp_aux_power_on(hw, link);
	ret = lg200_aux_xfer_locked(hw, link, true, DPCD_REV, 1, rev);
	dev_dbg(&hw->pdev->dev, "link %d DPCD revision after source restore: %d\n",
		link, ret);
	return ret;
}

static int lg200_dp_train_setup(struct loonggpu_dc_hw *hw, int link,
				struct lg200_dp_param *param)
{
	u8 caps[3] = { 0 };
	u8 max_rate, max_lanes;
	int i, ret, fallback = -1;

	/* AUX cannot answer before the block is powered. */
	lg200_dp_aux_power_on(hw, link);

	/* DPCD revision is readable in D3; SET_POWER only exists from DP 1.1. */
	ret = lg200_dp_read_revision(hw, link, &caps[0]);
	if (ret)
		return ret;
	if (caps[0] >= DP_DPCD_REV_11) {
		u8 power;

		ret = lg200_dp_set_power_locked(hw, link, caps[0], DP_SET_POWER_D0);
		if (ret)
			return ret;
		usleep_range(10000, 11000);
		if (!lg200_aux_xfer_locked(hw, link, true, DP_SET_POWER, 1, &power))
			DRM_INFO("LG200 DP: link %d sink power read-back 0x%02x\n",
				 link, power);
	}

	/*
	 * One byte per transaction.
	 *
	 * The vendor driver never asks for more than a byte or two at a time, and a
	 * sink that answers with fewer bytes than requested makes the controller
	 * report a length error (bit 1) - which is exactly what a multi-byte read
	 * produced here.  Reading byte by byte keeps the request inside what any
	 * sink answers.
	 */
	for (i = 1; i < sizeof(caps); i++) {
		ret = lg200_aux_xfer_locked(hw, link, true, DPCD_REV + i, 1, &caps[i]);
		if (ret) {
			DRM_INFO("LG200 DP: link %d DPCD byte %d unreadable\n",
				 link, i);
			return ret;
		}
	}

	max_rate = caps[DPCD_MAX_LINK_RATE];
	max_lanes = caps[DPCD_MAX_LANE_COUNT] & 0x1f;

	/*
	 * Choose the first source-table entry whose payload bandwidth covers
	 * the pixel clock and whose rate and lane count the sink supports.
	 * Reject the mode if no compatible entry has enough bandwidth.
	 */
	for (i = 0; i < ARRAY_SIZE(lg200_dp_bw); i++) {
		if (lg200_dp_bw[i].link_rate > max_rate ||
		    lg200_dp_bw[i].link_lanes > max_lanes)
			continue;

		fallback = i;
		if (lg200_dp_bw[i].bw >= param->pixclk_khz) {
			fallback = i;
			break;
		}
	}

	if (fallback < 0 || lg200_dp_bw[fallback].bw < param->pixclk_khz)
		return -ENOSPC;

	param->link_rate = lg200_dp_bw[fallback].link_rate;
	param->link_lanes = lg200_dp_bw[fallback].link_lanes;
	param->phy_rate = lg200_dp_bw[fallback].phy_rate;
	param->phy_lanes = lg200_dp_bw[fallback].phy_lanes;

	/*
	 * Prefer the link the firmware left trained - but only when it can carry this
	 * mode.  The firmware's link is whatever the panel booted with (one lane
	 * here), and a single 2.7 Gb/s lane moves 90 Mpixel/s at 24 bpp after
	 * 8b/10b: training it for a 157.25 MHz mode succeeds and then starves the
	 * stream, which is a black panel from a link that reports success.  So the
	 * table's entry is kept whenever the boot link is too narrow.
	 */
	if (hw->boot_link[link].valid) {
		u32 lc1 = hw->boot_link[link].link_cfg1;
		u32 pc0 = hw->boot_link[link].phy_cfg0;
		u32 boot_rate = lc1 & 0xff;
		u32 boot_lanes = (lc1 >> 8) & 0xff;
		u32 rate_khz = boot_rate == 0x0a ? 270000 :
			       (boot_rate == 0x06 ? 162000 : 0);
		u32 capacity_khz = rate_khz * boot_lanes / 3;

		/*
		 * Too narrow at the firmware's rate: keep the rate and raise the lane
		 * count before dropping to a lower rate.  This panel is known to work at
		 * the firmware's rate; a second lane costs nothing, while a rate change
		 * re-opens the equalisation problem the boot link never had.
		 */
		if (boot_rate && boot_lanes && boot_rate <= max_rate &&
		    capacity_khz < param->pixclk_khz && rate_khz) {
			u32 need = roundup_pow_of_two(DIV_ROUND_UP(param->pixclk_khz * 3,
							     rate_khz));

			if (need > boot_lanes && need <= 4 && need <= max_lanes) {
				dev_info(hw->pdev ? &hw->pdev->dev : NULL,
					 "LG200 DP: link %d keeps rate 0x%02x and raises lanes %u -> %u for %u kHz\n",
					 link, boot_rate, boot_lanes, need,
					 param->pixclk_khz);
				param->link_rate = boot_rate;
				param->link_lanes = need;
				param->phy_rate = (pc0 >> 8) & 0x7;
				param->phy_lanes = ilog2(need);
				goto overrides;
			}
		}

		if (boot_rate && boot_lanes && boot_rate <= max_rate &&
		    boot_lanes <= max_lanes &&
		    capacity_khz >= param->pixclk_khz) {
			dev_info(hw->pdev ? &hw->pdev->dev : NULL,
				 "LG200 DP: link %d keeps the firmware link %u lanes @ 0x%02x (table had %u @ 0x%02x)\n",
				 link, boot_lanes, boot_rate,
				 lg200_dp_bw[fallback].link_lanes,
				 lg200_dp_bw[fallback].link_rate);
			param->link_rate = boot_rate;
			param->link_lanes = boot_lanes;
			param->phy_rate = (pc0 >> 8) & 0x7;
			param->phy_lanes = (pc0 >> 1) & 0x3;
		} else if (boot_rate && boot_lanes) {
			dev_info(hw->pdev ? &hw->pdev->dev : NULL,
				 "LG200 DP: link %d firmware link %u lanes @ 0x%02x carries %u kHz, %u kHz needed: using %u lanes @ 0x%02x\n",
				 link, boot_lanes, boot_rate, capacity_khz,
				 param->pixclk_khz,
				 lg200_dp_bw[fallback].link_lanes,
				 lg200_dp_bw[fallback].link_rate);
		}
	}

overrides:
	if (loonggpu_dp_force_lanes) {
		int i;

		param->link_lanes = loonggpu_dp_force_lanes;
		for (i = 0; i < ARRAY_SIZE(lg200_dp_bw); i++) {
			if (lg200_dp_bw[i].link_lanes ==
			    loonggpu_dp_force_lanes) {
				param->phy_lanes = lg200_dp_bw[i].phy_lanes;
				break;
			}
		}
	}
	if (loonggpu_dp_force_rate) {
		int i;

		param->link_rate = loonggpu_dp_force_rate;
		for (i = 0; i < ARRAY_SIZE(lg200_dp_bw); i++) {
			if (lg200_dp_bw[i].link_rate ==
			    loonggpu_dp_force_rate) {
				param->phy_rate = lg200_dp_bw[i].phy_rate;
				break;
			}
		}
	}

	if ((param->link_lanes != 1 && param->link_lanes != 2 &&
	     param->link_lanes != 4) || param->link_lanes > max_lanes ||
	    param->link_rate > max_rate)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(lg200_dp_bw); i++) {
		if (lg200_dp_bw[i].link_lanes != param->link_lanes ||
		    lg200_dp_bw[i].link_rate != param->link_rate)
			continue;
		if (lg200_dp_bw[i].bw < param->pixclk_khz)
			return -ENOSPC;
		param->phy_rate = lg200_dp_bw[i].phy_rate;
		param->phy_lanes = lg200_dp_bw[i].phy_lanes;
		return 0;
	}
	return -EINVAL;
}

/*
 * A timing match alone does not establish a usable main link. Restrict reuse
 * to the fixed eDP panel: external DP needs hotplug/sink identity tracking
 * before a firmware snapshot can identify its current receiver.
 *
 * This check never powers or retrains the transport. AUX errors reject reuse;
 * the normal modeset path then owns recovery. The mutex excludes training and
 * public AUX accesses while source and sink state are compared.
 */
bool loonggpu_dc_dp_can_reuse_boot(struct loonggpu_dc_hw *hw, int link,
				 const struct drm_display_mode *mode)
{
	const struct loonggpu_dc_dp_regs *dp;
	u8 caps[3], config[3], status[DP_LINK_STATUS_SIZE], power;
	u32 cfg1, phy0, rate, lanes;
	bool reusable = false;
	int i;

	if (!hw || !hw->regs || !mode || mode->clock <= 0 ||
	    link < 0 || link >= LOONGGPU_DC_MAX_LINKS ||
	    hw->link_type[link] != LOONGGPU_DC_LINK_EDP ||
	    !hw->boot_link[link].valid)
		return false;
	/* Overrides request a new transport setup even for an identical mode. */
	if (loonggpu_dp_force_lanes || loonggpu_dp_force_rate ||
	    loonggpu_dp_reset_sink || loonggpu_dp_phy_cfg0_force != -1 ||
	    loonggpu_dp_phy_cfg2_force != -1 || loonggpu_dp_phy_cfg7_force != -1 ||
	    loonggpu_dp_tu_size)
		return false;

	dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	mutex_lock(&hw->aux_lock[loonggpu_dc_dp_index(hw, link)]);
	if (hw->aux_suspended[loonggpu_dc_dp_index(hw, link)])
		goto out;
	cfg1 = loonggpu_dc_read32(hw, dp->link_cfg1);
	phy0 = loonggpu_dc_read32(hw, dp->phy_cfg0);
	if (loonggpu_dc_read32(hw, dp->link_cfg0) != hw->boot_link[link].link_cfg0 ||
	    cfg1 != hw->boot_link[link].link_cfg1 ||
	    loonggpu_dc_read32(hw, dp->link_cfg4) != hw->boot_link[link].link_cfg4 ||
	    phy0 != hw->boot_link[link].phy_cfg0 ||
	    loonggpu_dc_read32(hw, dp->phy_cfg12) != hw->boot_link[link].phy_cfg12 ||
	    !(loonggpu_dc_read32(hw, dp->link_cfg0) & BIT(0)) ||
	    (loonggpu_dc_read32(hw, dp->phy_monitor0) & 3) != 3)
		goto out;

	rate = cfg1 & 0xff;
	lanes = (cfg1 >> 8) & 0xff;
	for (i = 0; i < ARRAY_SIZE(lg200_dp_bw); i++) {
		if (lg200_dp_bw[i].link_rate == rate &&
		    lg200_dp_bw[i].link_lanes == lanes &&
		    lg200_dp_bw[i].phy_rate == ((phy0 >> 8) & 7) &&
		    lg200_dp_bw[i].phy_lanes == ((phy0 >> 1) & 3) &&
		    lg200_dp_bw[i].bw >= mode->clock)
			break;
	}
	if (i == ARRAY_SIZE(lg200_dp_bw))
		goto out;

	/* One attempt per byte: failure only declines the optional shortcut. */
	for (i = 0; i < sizeof(caps); i++) {
		if (lg200_aux_xfer_once_locked(hw, link, true, DP_DPCD_REV + i,
					       1, &caps[i]))
			goto out;
	}
	if (caps[0] < 0x10 || rate > caps[1] ||
	    lanes > (caps[2] & DP_MAX_LANE_COUNT_MASK))
		goto out;
	for (i = 0; i < sizeof(config); i++) {
		if (lg200_aux_xfer_once_locked(hw, link, true, DP_LINK_BW_SET + i,
					       1, &config[i]))
			goto out;
	}
	if (config[0] != rate || (config[1] & DP_LANE_COUNT_MASK) != lanes ||
	    (config[2] & (DP_TRAINING_PATTERN_MASK | DP_LINK_SCRAMBLING_DISABLE)))
		goto out;
	if (caps[0] >= 0x11) {
		if (lg200_aux_xfer_once_locked(hw, link, true, DP_SET_POWER, 1, &power) ||
		    (power & DP_SET_POWER_MASK) != DP_SET_POWER_D0)
			goto out;
	}
	for (i = 0; i < sizeof(status); i++) {
		if (lg200_aux_xfer_once_locked(hw, link, true, DP_LANE0_1_STATUS + i,
					       1, &status[i]))
			goto out;
	}
	reusable = drm_dp_channel_eq_ok(status, lanes);
out:
	mutex_unlock(&hw->aux_lock[loonggpu_dc_dp_index(hw, link)]);
	return reusable;
}

static int lg200_dp_wait_phy_ready(struct loonggpu_dc_hw *hw, int link)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	unsigned long deadline = jiffies + msecs_to_jiffies(DP_PHY_READY_TIMEOUT_MS);

	while (time_before(jiffies, deadline)) {
		if ((loonggpu_dc_read32(hw, dp->phy_monitor0) & 0x3) == 0x3)
			return 0;
		usleep_range(100, 200);
	}

	return -ETIMEDOUT;
}

/*
 * Pixel-clock divider: N is the integer part and F the fractional part in
 * 1/65536 units, written to phy_cfg12 as BIT(31) | F << 8 | N.  Identical to the
 * prototype and the vendor driver (refactor loonggpu_dc_dp.c:593-606).
 *
 * The 2700 MHz reference and the N/F layout are vendor/prototype convention:
 * chapter 27 has no DP/PHY section at all, and this was inferred from the boot
 * registers.  It is used to decide whether the boot timing can be reused and to
 * program the PHY - UNRESOLVED against the manual.
 */
static void lg200_dp_phy_div(u32 pixclk_khz, u32 *div_n, u32 *div_f)
{
	u64 clk_hs = LG200_DP_PIXEL_PLL_KHZ;

	*div_n = (u32)(clk_hs / pixclk_khz);
	*div_f = (u32)(clk_hs * 65536 / pixclk_khz -
		       (u64)(*div_n) * 65536);
}

static int lg200_dp_phy_init(struct loonggpu_dc_hw *hw, int link,
			     const struct lg200_dp_param *param)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	u32 n, f;
	u32 value;

	/* Enable per-lane vswing control. */
	value = loonggpu_dc_read32(hw, dp->phy_cfg0 + 0x2c);
	loonggpu_dc_write32(hw, dp->phy_cfg0 + 0x2c, value | (0xf << 6));

	value = loonggpu_dc_read32(hw, dp->phy_cfg0);
	value |= BIT(31);
	value &= ~(0x7 << 8);
	value |= param->phy_rate << 8;
	value &= ~(0x3 << 1);
	value |= param->phy_lanes << 1;
	loonggpu_dc_write32(hw, dp->phy_cfg0, value);

	/* vswing 0 and pre-emphasis 0 for all lanes at the start of training */
	loonggpu_dc_write32(hw, dp->phy_cfg7, 0);
	msleep(100);

	value = loonggpu_dc_read32(hw, dp->phy_cfg2);
	value |= 0xf;
	value &= ~(0xff << 8);
	loonggpu_dc_write32(hw, dp->phy_cfg2, value);
	msleep(100);

	/* Pixel clock divider against the 2700 MHz PHY clock (prototype values). */
	lg200_dp_phy_div(param->pixclk_khz, &n, &f);
	value = BIT(31) | (f << 8) | n;
	loonggpu_dc_write32(hw, dp->phy_cfg12, value);

	value = loonggpu_dc_read32(hw, dp->phy_cfg0);
	value &= ~0x1;
	loonggpu_dc_write32(hw, dp->phy_cfg0, value);
	value = loonggpu_dc_read32(hw, dp->phy_cfg0);
	loonggpu_dc_write32(hw, dp->phy_cfg0, value | 0x1);

	return lg200_dp_wait_phy_ready(hw, link);
}

static void lg200_dp_link_init(struct loonggpu_dc_hw *hw, int link,
			      const struct lg200_dp_param *param,
			      const struct drm_display_mode *mode)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	u32 value, tu_size;
	u64 link_clk = 0, tmp;
	int i;

	value = loonggpu_dc_read32(hw, dp->sdp_cfg0);
	loonggpu_dc_write32(hw, dp->sdp_cfg0, value | BIT(30) | 0xf);

	value = ((mode->vtotal - mode->vsync_start) << 16) |
		(mode->htotal - mode->hsync_start);
	loonggpu_dc_write32(hw, dp->sdp_cfg62, value);
	value = (mode->vtotal << 16) | mode->htotal;
	loonggpu_dc_write32(hw, dp->sdp_cfg63, value);
	value = (mode->vdisplay << 16) | mode->hdisplay;
	loonggpu_dc_write32(hw, dp->sdp_cfg64, value);
	value = ((mode->vsync_end - mode->vsync_start) << 16) |
		(mode->hsync_end - mode->hsync_start);
	loonggpu_dc_write32(hw, dp->sdp_cfg65, value);
	loonggpu_dc_write32(hw, dp->sdp_cfg61, 0x1);

	value = loonggpu_dc_read32(hw, dp->link_cfg1);
	value &= ~(0xf << 16);
	value &= ~0xff;
	value |= param->link_rate;
	value &= ~(0xff << 8);
	value |= (param->link_lanes << 8);
	loonggpu_dc_write32(hw, dp->link_cfg1, value);

	for (i = 0; i < ARRAY_SIZE(lg200_dp_rate); i++) {
		if (lg200_dp_rate[i].link_rate == param->link_rate &&
		    lg200_dp_rate[i].phy_rate == param->phy_rate) {
			link_clk = lg200_dp_rate[i].clk_mbps;
			break;
		}
	}

	if (!link_clk) {
		DRM_WARN("LG200 DP: unknown rate, not programming TU size\n");
		return;
	}

	/* 8 bpc, 24 bpp: TU size as the prototype computes it. */
	tmp = ((u64)param->pixclk_khz * 3 * 64) / (link_clk * 1000 * param->link_lanes);
	tu_size = min_t(u32, (u32)tmp + 1, 52);

	value = loonggpu_dc_read32(hw, dp->link_cfg4);
	value &= ~0xff;
	value |= tu_size;
	loonggpu_dc_write32(hw, dp->link_cfg4, value);
}

static u8 lg200_dp_training_set(u8 request)
{
	u8 vs = request & 0x3;
	u8 pe = (request >> 2) & 0x3;
	u8 set;

	/* DP limits the sum of swing and pre-emphasis levels to three. */
	vs = min_t(u8, vs, 3 - pe);
	set = vs | (pe << DP_TRAIN_PRE_EMPHASIS_SHIFT);
	if (vs == 3)
		set |= DP_TRAIN_MAX_SWING_REACHED;
	if (pe == 3)
		set |= DP_TRAIN_MAX_PRE_EMPHASIS_REACHED;
	return set;
}

static void lg200_dp_apply_phy_levels(struct loonggpu_dc_hw *hw, int link,
				      const u8 *adj, int lanes)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	u32 preemp = 0, vswing = 0;
	int i;

	for (i = 0; i < 4; i++) {
		u8 vs = 0, pe = 0;

		if (i < lanes) {
			u8 set = lg200_dp_training_set(adj[i >> 1] >> (4 * (i & 1)));

			vs = set & DP_TRAIN_VOLTAGE_SWING_MASK;
			pe = (set & DP_TRAIN_PRE_EMPHASIS_MASK) >> DP_TRAIN_PRE_EMPHASIS_SHIFT;
		}

		preemp |= (u32)pe << (8 + 2 * i);
		vswing |= (u32)(4 - vs) << (3 * i);
	}

	{
		u32 value = loonggpu_dc_read32(hw, dp->phy_cfg2);

		value |= 0xf;
		value &= ~(0xff << 8);
		value |= preemp;
		loonggpu_dc_write32(hw, dp->phy_cfg2, value);
	}
	msleep(100);

	loonggpu_dc_write32(hw, dp->phy_cfg7, vswing);
	msleep(100);
}

/*
 * -EAGAIN means only CR/EQ failed to converge, so the caller may try again.
 * The locked AUX helper exhausts DEFER retries itself and returns transport
 * errors unchanged (including -ETIMEDOUT when DEFER never completes).
 */
static int lg200_dp_train_patterns(struct loonggpu_dc_hw *hw, int link,
				   const struct lg200_dp_param *param)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	u8 lane_cap = 0, adj[2] = { 0 }, status[2] = { 0 }, align = 0;
	u8 rev = 0, cap = 0;
	int lanes = param->link_lanes;
	int bytes = lanes > 2 ? 2 : 1;
	int attempt, i, ret, cleanup_ret, tps3, cr_ms = 2, eq_ms = 8;

	ret = lg200_aux_xfer_locked(hw, link, true, DPCD_REV, 1, &rev);
	if (ret)
		return ret;
	ret = lg200_aux_xfer_locked(hw, link, true, DPCD_MAX_LANE_COUNT, 1, &lane_cap);
	if (ret)
		return ret;
	tps3 = !!(lane_cap & 0x40);

	/*
	 * TPS1 has to be selected before the sink is powered and the link is
	 * configured: the reference driver writes link_cfg0 = 0x3850038b before its
	 * first AUX transaction and keeps the transmitter in TPS1 until TPS2/TPS3
	 * (ref dc_dp.c:749).  Here the TX was idle (0x3830038b) while the sink came
	 * up, which is the one structural difference left in the sequence.
	 */
	loonggpu_dc_write32(hw, dp->link_cfg0, 0x3850038b);

	/* Preserve the validated D3/D0/D0 sequence where SET_POWER exists. */
	if (rev >= DP_DPCD_REV_11) {
		u8 power;

		ret = lg200_dp_set_power_locked(hw, link, rev, DP_SET_POWER_D3);
		if (ret)
			goto out_off;
		usleep_range(10000, 11000);
		ret = lg200_dp_set_power_locked(hw, link, rev, DP_SET_POWER_D0);
		if (ret)
			goto out_off;
		usleep_range(10000, 11000);
		/* Keep the reference's second D0 write even if already powered. */
		ret = lg200_dp_set_power_locked(hw, link, rev, DP_SET_POWER_D0);
		if (ret)
			goto out_off;
		usleep_range(10000, 11000);
		if (!lg200_aux_xfer_locked(hw, link, true, DP_SET_POWER, 1, &power))
			DRM_INFO("LG200 DP: link %d sink power before training: 0x%02x\n",
				 link, power);
	}

	cap = param->link_rate;
	ret = lg200_aux_xfer_locked(hw, link, false, DPCD_LINK_BW_SET, 1, &cap);
	if (ret)
		goto out_off;
	cap = 0x80 | lanes;
	ret = lg200_aux_xfer_locked(hw, link, false, DPCD_LANE_COUNT_SET, 1, &cap);
	if (ret)
		goto out_off;
	cap = 0x10;	/* down-spread */
	ret = lg200_aux_xfer_locked(hw, link, false, DPCD_DOWNSPREAD_CTRL, 1, &cap);
	if (ret)
		goto out_off;
	/* The reference programs the lane count again after down-spread. */
	cap = 0x80 | lanes;
	ret = lg200_aux_xfer_locked(hw, link, false, DPCD_LANE_COUNT_SET, 1, &cap);
	if (ret)
		goto out_off;

	/* Soft-reset the DP controller before training from a clean state. */
	{
		u32 v = loonggpu_dc_read32(hw, dp->link_cfg0);

		loonggpu_dc_write32(hw, dp->link_cfg0, v | BIT(31));
	}

	{
		u8 interval = 0;

		ret = lg200_aux_xfer_locked(hw, link, true,
					    DPCD_TRAINING_AUX_RD_INTERVAL, 1, &interval);
		if (ret)
			goto out_off;
		interval &= 0x7f;
		if (!interval) {
			cr_ms = 10;
			eq_ms = 10;
		} else if (interval <= 4) {
			cr_ms = eq_ms = interval * 4;
		} else {
			cr_ms = 10;
			eq_ms = 20;
		}
		if (rev < 0x12) {
			cr_ms = 10;
			eq_ms = 40;
		}
	}

	/* Clock recovery: TPS1. */
	cap = DP_TRAIN_PATTERN_1;
	ret = lg200_aux_xfer_locked(hw, link, false, DPCD_TRAINING_PATTERN_SET, 1, &cap);
	if (ret)
		goto out_off;
	loonggpu_dc_write32(hw, dp->link_cfg0, 0x3850038b);

	for (attempt = 0; attempt < DP_TRAIN_MAX_ATTEMPTS; attempt++) {
		u8 cr = 0x1;

		msleep(cr_ms);
		ret = lg200_aux_xfer_locked(hw, link, true, DPCD_ADJUST_REQ_LANE0_1,
					    bytes, adj);
		if (ret)
			goto out_off;

		/* Source levels must match the sink settings for every DP revision. */
		lg200_dp_apply_phy_levels(hw, link, adj, lanes);

		for (i = 0; i < lanes; i++) {
			u8 set = lg200_dp_training_set(adj[i >> 1] >> (4 * (i & 1)));

			ret = lg200_aux_xfer_locked(hw, link, false,
						    DPCD_TRAINING_LANE0_SET + i, 1, &set);
			if (ret)
				goto out_off;
		}

		msleep(cr_ms);
		ret = lg200_aux_xfer_locked(hw, link, true, DPCD_LANE0_1_STATUS, bytes,
					    status);
		if (ret)
			goto out_off;

		for (i = 0; i < lanes; i++)
			cr &= (status[i >> 1] >> (4 * (i & 1))) & 0x1;

		DRM_INFO("LG200 DP: link %d CR attempt %d: lane status %02x %02x cr=%d\n",
			 link, attempt, status[0], status[1], cr);

		if (cr)
			break;
	}

	if (attempt == DP_TRAIN_MAX_ATTEMPTS) {
		DRM_WARN("LG200 DP: clock recovery failed on link %d\n", link);
		ret = -EAGAIN;
		goto out_off;
	}

	/* Channel equalisation: TPS2, or TPS3 when the sink supports it. */
	cap = tps3 ? DP_TRAIN_PATTERN_3 : DP_TRAIN_PATTERN_2;
	ret = lg200_aux_xfer_locked(hw, link, false, DPCD_TRAINING_PATTERN_SET, 1, &cap);
	if (ret)
		goto out_off;
	loonggpu_dc_write32(hw, dp->link_cfg0,
			    0x3810038b | ((tps3 ? 0x4 : 0x2) << 22));

	for (attempt = 0; attempt < DP_TRAIN_MAX_ATTEMPTS; attempt++) {
		u8 ok = 1;

		msleep(eq_ms);
		ret = lg200_aux_xfer_locked(hw, link, true, DPCD_ADJUST_REQ_LANE0_1,
					    bytes, adj);
		if (ret)
			goto out_off;

		lg200_dp_apply_phy_levels(hw, link, adj, lanes);

		for (i = 0; i < lanes; i++) {
			u8 set = lg200_dp_training_set(adj[i >> 1] >> (4 * (i & 1)));

			ret = lg200_aux_xfer_locked(hw, link, false,
						    DPCD_TRAINING_LANE0_SET + i, 1, &set);
			if (ret)
				goto out_off;
		}

		msleep(eq_ms);
		ret = lg200_aux_xfer_locked(hw, link, true, DPCD_LANE0_1_STATUS, bytes,
					    status);
		if (ret)
			goto out_off;
		ret = lg200_aux_xfer_locked(hw, link, true, DPCD_LANE_ALIGN_STATUS, 1,
					    &align);
		if (ret)
			goto out_off;

		ok &= !!(align & 0x1);
		for (i = 0; i < lanes; i++) {
			u8 s = status[i >> 1] >> (4 * (i & 1));

			ok &= (s & 0x1) && (s & 0x2) && (s & 0x4);
		}

		if (ok) {
			ret = 0;
			break;
		}
	}

	if (attempt == DP_TRAIN_MAX_ATTEMPTS) {
		DRM_WARN("LG200 DP: equalisation failed on link %d\n", link);
		ret = -EAGAIN;
	}

out_off:
	cap = DP_TRAIN_PATTERN_OFF;
	cleanup_ret = lg200_aux_xfer_locked(hw, link, false,
					    DPCD_TRAINING_PATTERN_SET, 1, &cap);
	/* A failed exit also prevents retrying a merely unconverged link. */
	if (cleanup_ret && (!ret || ret == -EAGAIN))
		ret = cleanup_ret;

	/*
	 * Leave the transmitter in its normal video state.
	 *
	 * Training ends with the link constants still describing the training
	 * pattern, and the reference driver always finishes by writing the idle
	 * constant and then bits 20-21 (ref dc_dp.c:1069-1073: 0x3830038b, then
	 * link_cfg0 | (0x3 << 20)).  Without this the panel keeps receiving a
	 * training pattern and shows nothing, however well the link trained.
	 */
	loonggpu_dc_write32(hw, dp->link_cfg0, 0x3830038b);
	{
		u32 v = loonggpu_dc_read32(hw, dp->link_cfg0);

		loonggpu_dc_write32(hw, dp->link_cfg0, v | (0x3 << 20));
	}

	if (!ret)
		DRM_INFO("LG200 DP: link %d trained (%u lanes, rate 0x%02x)\n",
			 link, param->link_lanes, param->link_rate);
	return ret;
}

static void lg200_dp_apply_overrides(struct loonggpu_dc_hw *hw, int link)
{
	const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	u32 v;

	if (loonggpu_dp_phy_cfg0_force >= 0)
		loonggpu_dc_write32(hw, dp->phy_cfg0,
				    (u32)loonggpu_dp_phy_cfg0_force);
	if (loonggpu_dp_phy_cfg2_force >= 0)
		loonggpu_dc_write32(hw, dp->phy_cfg2,
				    (u32)loonggpu_dp_phy_cfg2_force);
	if (loonggpu_dp_phy_cfg7_force >= 0)
		loonggpu_dc_write32(hw, dp->phy_cfg7,
				    (u32)loonggpu_dp_phy_cfg7_force);
	if (loonggpu_dp_tu_size) {
		v = loonggpu_dc_read32(hw, dp->link_cfg4);
		loonggpu_dc_write32(hw, dp->link_cfg4,
				    (v & ~0xffu) |
				    ((u32)loonggpu_dp_tu_size & 0xff));
	}
	if (loonggpu_dp_phy_cfg0_force >= 0 ||
	    loonggpu_dp_phy_cfg2_force >= 0 ||
	    loonggpu_dp_phy_cfg7_force >= 0 || loonggpu_dp_tu_size)
		DRM_INFO("LG200 DP: link %d register overrides applied (phy_cfg0 %d phy_cfg2 %d phy_cfg7 %d tu %d)\n",
			 link, loonggpu_dp_phy_cfg0_force,
			 loonggpu_dp_phy_cfg2_force,
			 loonggpu_dp_phy_cfg7_force, loonggpu_dp_tu_size);
}

/*
 * Put the link back the way the firmware left it.
 *
 * A failed training otherwise leaves the PHY and the sink describing a link
 * nobody programmed: every later mode set inherits it and fails the same way,
 * and the panel stays dark until the machine reboots.  The boot configuration
 * may come from firmware or an earlier module load. Restoring the source
 * registers is only best effort: it has not restored this panel after a failed
 * training, and sink recovery remains UNRESOLVED.
 */
static void lg200_dp_restore_boot_link(struct loonggpu_dc_hw *hw, int link)
{
	u8 v;

	if (!hw->boot_link[link].valid)
		return;

	v = hw->boot_link[link].link_cfg1 & 0xff;
	lg200_aux_xfer_locked(hw, link, false, DPCD_LINK_BW_SET, 1, &v);
	v = ((hw->boot_link[link].link_cfg1 >> 8) & 0xff) | 0x80;
	lg200_aux_xfer_locked(hw, link, false, DPCD_LANE_COUNT_SET, 1, &v);
	v = 0;
	lg200_aux_xfer_locked(hw, link, false, DPCD_TRAINING_PATTERN_SET, 1, &v);

	lg200_dp_restore_source(hw, link);

	DRM_WARN("LG200 DP: link %d restored to the firmware's link (%u lanes @ 0x%02x), pipe stays off\n",
		 link, (hw->boot_link[link].link_cfg1 >> 8) & 0xff,
		 hw->boot_link[link].link_cfg1 & 0xff);
}

int loonggpu_dc_dp_train(struct loonggpu_dc_hw *hw, int link,
			 const struct drm_display_mode *mode)
{
	struct lg200_dp_param param;
	int ret, attempts;

	if (!hw || !hw->regs || !mode ||
	    link < 0 || link >= LOONGGPU_DC_MAX_LINKS || mode->clock <= 0)
		return -EINVAL;
	if (loonggpu_dc_dp_mode_valid(mode) != MODE_OK)
		return -EINVAL;
	if (loonggpu_dp_force_lanes && loonggpu_dp_force_lanes != 1 &&
	    loonggpu_dp_force_lanes != 2 && loonggpu_dp_force_lanes != 4)
		return -EINVAL;

	mutex_lock(&hw->aux_lock[loonggpu_dc_dp_index(hw, link)]);
	if (hw->aux_suspended[loonggpu_dc_dp_index(hw, link)]) {
		ret = -ESHUTDOWN;
		goto out_mutex;
	}
	ret = lg200_dp_aux_lock(hw, link, true);
	if (ret)
		goto out_mutex;
	if (loonggpu_dp_reset_sink) {
		lg200_dp_aux_power_on(hw, link);
		ret = lg200_dp_sink_power_cycle(hw, link);
		if (ret)
			goto out_aux;
	}

	for (attempts = 0; attempts < 2; attempts++) {
		param = (struct lg200_dp_param) { .pixclk_khz = mode->clock };
		ret = lg200_dp_train_setup(hw, link, &param);
		if (ret)
			break;
		ret = lg200_dp_phy_init(hw, link, &param);
		if (ret)
			break;
		lg200_dp_link_init(hw, link, &param, mode);
		ret = lg200_dp_train_patterns(hw, link, &param);
		if (!ret)
			break;
		DRM_WARN("LG200 DP: link %d training attempt %d failed (%d)\n",
			 link, attempts + 1, ret);
		/* AUX already owns transport retries; only retry CR/EQ convergence. */
		if (ret != -EAGAIN || attempts == 1)
			break;
		/*
		 * Clock recovery after a cold boot can fail because the sink keeps
		 * the link receiver in the configuration it powered up with (the
		 * symptom is CR attempt 0 with lane status 0, then a success after a
		 * power cycle).  D3 makes the sink re-initialise before the retry.
		 */
		if (!attempts) {
			lg200_dp_aux_power_on(hw, link);
			lg200_dp_sink_power_cycle(hw, link);
		} else {
			msleep(50);
		}
	}

	if (ret == -EAGAIN)
		ret = -EIO;
	if (ret)
		lg200_dp_restore_boot_link(hw, link);
	else
		lg200_dp_apply_overrides(hw, link);
out_aux:
	lg200_dp_aux_lock(hw, link, false);
out_mutex:
	mutex_unlock(&hw->aux_lock[loonggpu_dc_dp_index(hw, link)]);
	return ret;
}
