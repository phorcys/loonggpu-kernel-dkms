// SPDX-License-Identifier: MIT
/* Actual connector callbacks with DRM EDID acquisition/parsing substituted. */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned int u32;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1u << (n))
#define EDID_LENGTH 128
#define DRM_MODE_CONNECTOR_HDMIA 11
#define DRM_MODE_CONNECTOR_eDP 14
#define LOONGGPU_DC_LINK_EDP 3
#define LOONGGPU_DC_LINK_HDMI 1
#define LOONGGPU_DC_LINK_DP 2
enum drm_mode_status { MODE_OK, MODE_CLOCK_HIGH };
enum drm_connector_status { connector_status_connected, connector_status_disconnected };
struct loonggpu_dc_regs { struct { u32 hdmi_hp_stat; } global; };

struct drm_display_mode { int clock; };
struct drm_display_info { int max_tmds_clock; u32 bus_flags; };
struct drm_connector {
	void *dev, *ddc;
	int connector_type;
	struct drm_display_info display_info;
};

struct loonggpu_dc_hw {
	bool edid_valid[4];
	bool dp_sink[4];
	const struct loonggpu_dc_regs *regs;
	u8 edid[4][256];
	u8 dpcd[4][16];
	u32 bus_flags[4], link_type[4];
};

struct loonggpu_device { struct loonggpu_dc_hw *dc_hw; };
struct loonggpu_display_link { u32 link; };
struct drm_edid { int modes; u32 flags; };

static struct loonggpu_device device;
static struct loonggpu_display_link link = { .link = 2 };
static struct drm_edid firmware = { .modes = 3, .flags = 0x11 };
static struct drm_edid override = { .modes = 7, .flags = 0x22 };
static struct drm_edid monitor = { .modes = 5, .flags = 0x33 };
static const struct drm_edid *property;
static bool override_present, read_failure, update_failure, fallback;
static unsigned int custom_reads, block_reads, ddc_reads, adds, frees, fallbacks;
static unsigned int hpd_reads, ddc_probes;
static u32 hpd;
static bool ddc_present;

static struct loonggpu_device *to_loonggpu(void *dev) { return &device; }
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	assert(hw->regs && reg == hw->regs->global.hdmi_hp_stat);
	hpd_reads++;
	return hpd;
}
static bool drm_probe_ddc(void *ddc)
{
	assert(ddc);
	ddc_probes++;
	return ddc_present;
}
static struct loonggpu_display_link *loonggpu_connector_to_link(struct drm_connector *c)
{
	return &link;
}

static int sink_checks;
static enum drm_mode_status sink_status;
static enum drm_mode_status
loonggpu_dc_dp_sink_mode_valid(const struct drm_display_mode *mode, const u8 *dpcd)
{
	assert(mode->clock == 148500);
	assert(dpcd == device.dc_hw->dpcd[link.link]);
	sink_checks++;
	return sink_status;
}

typedef int read_block_fn(void *context, u8 *buf, unsigned int block, size_t len);

static const struct drm_edid *
drm_edid_read_custom(struct drm_connector *connector, read_block_fn *read_block,
		     void *context)
{
	u8 buf[EDID_LENGTH];

	custom_reads++;
	assert(context == connector);
	if (override_present)
		return &override;
	if (read_failure)
		return NULL;
	block_reads++;
	if (read_block(context, buf, 0, sizeof(buf)))
		return NULL;
	assert(!memcmp(buf, device.dc_hw->edid[2], sizeof(buf)));
	if (buf[126]) {
		block_reads++;
		assert(!read_block(context, buf, 1, sizeof(buf)));
		assert(!memcmp(buf, device.dc_hw->edid[2] + EDID_LENGTH, sizeof(buf)));
	}
	return &firmware;
}

static const struct drm_edid *drm_edid_read_ddc(struct drm_connector *connector, void *ddc)
{
	assert(ddc == connector->ddc && ddc);
	ddc_reads++;
	return read_failure ? NULL : &monitor;
}

static int drm_edid_connector_update(struct drm_connector *connector,
				     const struct drm_edid *edid)
{
	connector->display_info.bus_flags = edid ? edid->flags : 0;
	if (update_failure)
		return -ENOMEM;
	property = edid;
	return 0;
}

static int drm_edid_connector_add_modes(struct drm_connector *connector)
{
	adds++;
	assert(!update_failure);
	return property ? property->modes : 0;
}

static void drm_edid_free(const struct drm_edid *edid)
{
	assert(!edid || edid == &firmware || edid == &override || edid == &monitor);
	frees++;
}

static bool loonggpu_internal_panel_mode(struct loonggpu_dc_hw *hw, u32 index,
					 struct drm_connector *connector)
{
	assert(hw == device.dc_hw && index == 2);
	fallbacks++;
	return fallback;
}

#include "connector.inc"

static void reset(void)
{
	custom_reads = 0;
	block_reads = 0;
	ddc_reads = 0;
	adds = 0;
	frees = 0;
	fallbacks = 0;
	hpd_reads = ddc_probes = 0;
	hpd = 0;
	ddc_present = false;
	override_present = false;
	read_failure = false;
	update_failure = false;
	fallback = false;
	/* Simulate a property from an earlier probe, to catch stale mode reuse. */
	property = &monitor;
}

int main(void)
{
	struct loonggpu_dc_hw hw = { .edid_valid = { false, false, true } };
	struct drm_connector connector = { .connector_type = DRM_MODE_CONNECTOR_eDP };
	u8 out[EDID_LENGTH + 2], untouched[sizeof(out)];
	const unsigned int bad_blocks[] = { 2, 3, UINT_MAX };
	const size_t bad_lengths[] = { EDID_LENGTH + 1, SIZE_MAX };

	device.dc_hw = &hw;
	hw.link_type[2] = LOONGGPU_DC_LINK_EDP;
	for (unsigned int i = 0; i < sizeof(hw.edid[2]); i++)
		hw.edid[2][i] = (u8)(i * 17 + 5);
	hw.edid[2][126] = 1;
	memset(untouched, 0xa5, sizeof(untouched));
	for (unsigned int block = 0; block < 2; block++) {
		memcpy(out, untouched, sizeof(out));
		assert(!loonggpu_vbios_edid_read_block(&connector, out + 1, block, EDID_LENGTH));
		assert(out[0] == 0xa5 && out[sizeof(out) - 1] == 0xa5);
		assert(!memcmp(out + 1, hw.edid[2] + block * EDID_LENGTH, EDID_LENGTH));
	}
	memcpy(out, untouched, sizeof(out));
	for (unsigned int i = 0; i < ARRAY_SIZE(bad_blocks); i++)
		assert(loonggpu_vbios_edid_read_block(&connector, out,
						      bad_blocks[i], 1) == -EINVAL);
	for (unsigned int i = 0; i < ARRAY_SIZE(bad_lengths); i++)
		assert(loonggpu_vbios_edid_read_block(&connector, out,
						      0, bad_lengths[i]) == -EINVAL);
	hw.edid[2][126] = 0;
	assert(loonggpu_vbios_edid_read_block(&connector, out, 1, EDID_LENGTH) == -EINVAL);
	hw.edid_valid[2] = false;
	assert(loonggpu_vbios_edid_read_block(&connector, out, 0, EDID_LENGTH) == -ENODEV);
	device.dc_hw = NULL;
	assert(loonggpu_vbios_edid_read_block(&connector, out, 0, EDID_LENGTH) == -ENODEV);
	assert(!memcmp(out, untouched, sizeof(out)));
	device.dc_hw = &hw;
	hw.edid_valid[2] = true;
	hw.edid[2][126] = 1;

	reset();
	assert(loonggpu_connector_get_modes(&connector) == 3);
	assert(custom_reads == 1 && block_reads == 2 && !ddc_reads && !fallbacks);
	assert(adds == 1 && frees == 1 && hw.bus_flags[2] == firmware.flags);
	reset();
	override_present = true;
	assert(loonggpu_connector_get_modes(&connector) == 7);
	assert(custom_reads == 1 && !block_reads && !ddc_reads && frees == 1);
	assert(hw.bus_flags[2] == override.flags);
	reset();
	update_failure = true;
	fallback = true;
	assert(!loonggpu_connector_get_modes(&connector));
	assert(!adds && !fallbacks && frees == 1);
	reset();
	read_failure = true;
	fallback = true;
	assert(loonggpu_connector_get_modes(&connector) == 1);
	assert(fallbacks == 1 && !property && frees == 1 && !hw.bus_flags[2]);
	/* No VBIOS EDID: fixed-panel presence is independent of mode metadata. */
	reset();
	hw.edid_valid[2] = false;
	hw.dp_sink[2] = true;
	fallback = true;
	assert(loonggpu_connector_detect(&connector, false) == connector_status_connected);
	assert(loonggpu_connector_get_modes(&connector) == 1);
	assert(custom_reads == 1 && block_reads == 1 && fallbacks == 1 && !property);
	assert(!ddc_reads && !ddc_probes && !hpd_reads);
	/* An override remains usable even though the VBIOS read callback fails. */
	reset();
	override_present = true;
	assert(loonggpu_connector_get_modes(&connector) == 7);
	assert(custom_reads == 1 && !block_reads && !fallbacks && !ddc_reads);
	assert(hw.bus_flags[2] == override.flags);
	reset();
	hw.dp_sink[2] = false;
	assert(loonggpu_connector_detect(&connector, true) == connector_status_disconnected);
	/* Cached DPCD is not a live hotplug signal for a removable external DP. */
	hw.link_type[2] = LOONGGPU_DC_LINK_DP;
	hw.dp_sink[2] = true;
	connector.ddc = &connector;
	ddc_present = true;
	assert(loonggpu_connector_detect(&connector, true) == connector_status_disconnected);
	assert(!ddc_probes && !hpd_reads);
	/* HDMI uses HPD even if stale EDID/DPCD data or working DDC exists. */
	{
		const struct loonggpu_dc_regs regs = { .global = { .hdmi_hp_stat = 0xd0 } };

		hw.regs = &regs;
		hw.link_type[2] = LOONGGPU_DC_LINK_HDMI;
		hw.edid_valid[2] = true;
		assert(loonggpu_connector_detect(&connector, false) ==
		       connector_status_disconnected);
		hpd = BIT(0);
		assert(loonggpu_connector_detect(&connector, false) == connector_status_connected);
		assert(hpd_reads == 2 && !ddc_probes);
		hw.regs = NULL;
	}
	reset();
	connector.ddc = &connector;
	hw.edid_valid[2] = false;
	hw.link_type[2] = 1;
	assert(loonggpu_connector_get_modes(&connector) == 5);
	assert(ddc_reads == 1 && !custom_reads && hw.bus_flags[2] == monitor.flags);
	reset();
	read_failure = true;
	assert(!loonggpu_connector_get_modes(&connector));
	assert(!property && !fallbacks && frees == 1);
	reset();
	connector.ddc = NULL;
	device.dc_hw = NULL;
	assert(loonggpu_connector_detect(&connector, false) == connector_status_disconnected);
	assert(!loonggpu_connector_get_modes(&connector));
	assert(!custom_reads && !ddc_reads && !property && frees == 1);

	/* Sink limits filter HDMI modes; they do not constrain eDP or unknown EDIDs. */
	connector.connector_type = DRM_MODE_CONNECTOR_HDMIA;
	for (int limit = 0; limit <= 340000; limit += 170000) {
		struct drm_display_mode mode = { .clock = limit + 1 };

		connector.display_info.max_tmds_clock = limit;
		assert(loonggpu_connector_mode_valid(&connector, &mode) ==
		       (limit ? MODE_CLOCK_HIGH : MODE_OK));
		mode.clock = limit;
		assert(loonggpu_connector_mode_valid(&connector, &mode) == MODE_OK);
	}
	connector.connector_type = DRM_MODE_CONNECTOR_eDP;
	{
		struct drm_display_mode mode = { .clock = 594000 };

		assert(loonggpu_connector_mode_valid(&connector, &mode) == MODE_OK);
	}
	/* Only known DP receivers constrain the mode, using their own cache. */
	device.dc_hw = &hw;
	for (unsigned int type = LOONGGPU_DC_LINK_HDMI; type <= LOONGGPU_DC_LINK_EDP; type++) {
		for (int present = 0; present < 2; present++) {
			struct drm_display_mode mode = { .clock = 148500 };
			bool checked = present && type != LOONGGPU_DC_LINK_HDMI;

			hw.link_type[2] = type;
			hw.dp_sink[2] = present;
			for (sink_status = MODE_OK; sink_status <= MODE_CLOCK_HIGH; sink_status++) {
				sink_checks = 0;
				assert(loonggpu_connector_mode_valid(&connector, &mode) ==
				       (checked ? sink_status : MODE_OK));
				assert(sink_checks == checked);
			}
		}
	}
	puts("Connector: presence, absent EDID/override, bounds, ownership and sink limits PASS");
	return 0;
}
