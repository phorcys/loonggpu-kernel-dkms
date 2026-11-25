// SPDX-License-Identifier: MIT
/*
 * VBIOS parsing: the display topology the firmware publishes.
 *
 * The image sits at the top of the VRAM carveout (vram_base + vram_size -
 * 0x100000) and is 256 KiB.  Its first bytes are a legacy header with the
 * version and the link/connector/encoder counts; the resources themselves are
 * published through a descriptor table:
 *
 *   0x6000				first descriptor, type 0 (header record)
 *   desc[0].offset			struct vbios_header
 *   vbios_header.desc_offset		the descriptor table proper
 *
 * Every descriptor is (u16 type, u8 ver, u8 link, u32 offset, u32 size,
 * u64 ext[2]): the type selects the record layout and @link says which display
 * link the record describes.  This is the format of the frozen prototype's
 * dc_vbios_parse() (loonggpu-dkms-refactor/loonggpu/loonggpu_dc_vbios.c:457) and
 * of the vendor tree it came from.
 *
 * A connector record's type field uses enum vbios_connector_type
 * (loonggpu-dkms-refactor/include/loonggpu_dc_resource.h:268); its values are
 * the DRM_MODE_CONNECTOR_* values up to CONNECTOR_DPI, which is why the
 * prototype compares the raw field against DRM_MODE_CONNECTOR_eDP
 * (loonggpu_dc_dp.c:1472).  No new enum is introduced here.
 *
 * Everything below comes from firmware, so every offset/size is checked
 * against the image before it is dereferenced and every count is clamped.
 */
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <drm/drm_edid.h>

#include "loonggpu_diag.h"
#include "loonggpu_dc_hw.h"
#include "loonggpu_dc_vbios.h"

#define LOONGGPU_VBIOS_TITLE	"Loongson-VBIOS"

/*
 * Where the prototype expects the first descriptor and how many entries it is
 * willing to walk (VBIOS_DESC_OFFSET / VBIOS_DESC_TOTAL, same file:11-12).
 */
#define LOONGGPU_VBIOS_DESC_OFFSET	0x6000
#define LOONGGPU_VBIOS_DESC_TOTAL	0xA00

/* enum desc_type (prototype loonggpu_dc_vbios.h:234). */
#define VBIOS_DESC_HEADER	0
#define VBIOS_DESC_CRTC		1
#define VBIOS_DESC_ENCODER	2
#define VBIOS_DESC_CONNECTOR	3
#define VBIOS_DESC_MAX		0xffff

/* enum vbios_connector_type (prototype loonggpu_dc_resource.h:268). */
#define VBIOS_CONNECTOR_UNKNOWN		0
#define VBIOS_CONNECTOR_VGA		1
#define VBIOS_CONNECTOR_DVI_I		2
#define VBIOS_CONNECTOR_DVI_D		3
#define VBIOS_CONNECTOR_DVI_A		4
#define VBIOS_CONNECTOR_COMPOSITE	5
#define VBIOS_CONNECTOR_SVIDEO		6
#define VBIOS_CONNECTOR_LVDS		7
#define VBIOS_CONNECTOR_COMPONENT	8
#define VBIOS_CONNECTOR_9PINDIN		9
#define VBIOS_CONNECTOR_DISPLAYPORT	10
#define VBIOS_CONNECTOR_HDMI_A		11
#define VBIOS_CONNECTOR_HDMI_B		12
#define VBIOS_CONNECTOR_TV		13
#define VBIOS_CONNECTOR_EDP		14
#define VBIOS_CONNECTOR_VIRTUAL		15
#define VBIOS_CONNECTOR_DSI		16
#define VBIOS_CONNECTOR_DPI		17

/* enum vbios_edid_method (prototype loonggpu_dc_resource.h:186). */
#define VBIOS_EDID_VIA_NULL	0
#define VBIOS_EDID_VIA_I2C	1
#define VBIOS_EDID_VIA_VBIOS	2
#define VBIOS_EDID_VIA_ENCODER	3

/* enum vbios_hotplug (prototype loonggpu_dc_resource.h:255). */
#define VBIOS_HOTPLUG_FORCE_ON	0
#define VBIOS_HOTPLUG_POLLING	1
#define VBIOS_HOTPLUG_IRQ	2

/*
 * Chatty diagnostic, off by default: prints the header, the descriptor table
 * and every connector record as hex to dmesg.  The same bytes are available
 * through the debugfs "vbios" file without a reload.
 */
static bool loonggpu_vbios_hexdump;
loonggpu_diag_param(vbios_hexdump, loonggpu_vbios_hexdump, bool,
		 "Dump the VBIOS header, descriptor table and connector records to dmesg (default: off)");

/* Legacy header at offset 0 (struct vbios_info, prototype loonggpu_dc_vbios.h:20). */
struct loonggpu_vbios_info {
	char title[16];
	u32 version_major;
	u32 version_minor;
	char information[20];
	u32 link_num;
	u32 crtc_offset;
	u32 connector_num;
	u32 connector_offset;
	u32 encoder_num;
	u32 encoder_offset;
} __packed;

/* struct vbios_desc (prototype loonggpu_dc_vbios.h:33). */
struct loonggpu_vbios_desc {
	u16 type;
	u8 ver;
	u8 link;
	u32 offset;
	u32 size;
	u64 ext[2];
} __packed;

/* struct vbios_header (prototype loonggpu_dc_vbios.h:42). */
struct loonggpu_vbios_header {
	u32 feature;
	u8 oem_vendor[32];
	u8 oem_product[32];
	u32 legacy_offset;
	u32 legacy_size;
	u32 desc_offset;
	u32 desc_size;
	u32 data_offset;
	u32 data_size;
} __packed;

/* struct vbios_connector (prototype loonggpu_dc_vbios.h:96). */
struct loonggpu_vbios_connector {
	u32 feature;
	u32 i2c_id;
	u8 internal_edid[256];
	u32 type;
	u32 hotplug;
	u32 edid_method;
	u32 irq_gpio;
	u32 gpio_placement;
	u8 multi_interface;	/* feature = 1 */
} __packed;

/* struct vbios_encoder (prototype loonggpu_dc_vbios.h:85). */
struct loonggpu_vbios_encoder {
	u32 feature;
	u32 i2c_id;
	u32 connector_id;
	u32 type;
	u32 config_type;
	u32 chip;
	u8 chip_addr;
	u32 reset_gpio;		/* feature = 1 */
} __packed;

/*
 * The connector record grew a trailing multi_interface byte with feature 1, so
 * the legacy flat array is walked by its own feature rather than a fixed stride.
 */
#define LOONGGPU_VBIOS_CONNECTOR_BASE_SIZE	offsetof( \
	struct loonggpu_vbios_connector, multi_interface)

static bool loonggpu_vbios_range(u32 offset, u32 size)
{
	if (offset >= LOONGGPU_VBIOS_SIZE)
		return false;

	return size <= LOONGGPU_VBIOS_SIZE - offset;
}

static bool loonggpu_vbios_desc_valid(const struct loonggpu_vbios_desc *desc)
{
	return loonggpu_vbios_range(desc->offset, desc->size);
}

/*
 * The image is 256 KiB of VRAM, not RAM: map the window that is wanted and copy
 * it out.  The prototype copies the whole image once
 * (loonggpu_dc_vbios.c:61-85); doing it per use keeps no state, which is what
 * lets the debugfs dump be a stateless read.
 */
static int loonggpu_vbios_read_window(struct loonggpu_dc_hw *hw, loff_t pos,
				      void *dst, size_t len, size_t *copied)
{
	void __iomem *map;
	u64 base;

	if (!hw || !hw->vram_base || !hw->vram_size ||
	    hw->vram_size < LOONGGPU_VBIOS_OFFSET)
		return -ENODEV;

	if (pos < 0 || (u64)pos >= LOONGGPU_VBIOS_SIZE)
		return 0;
	if (len > LOONGGPU_VBIOS_SIZE - (u64)pos)
		len = LOONGGPU_VBIOS_SIZE - (u64)pos;

	base = hw->vram_base + hw->vram_size - LOONGGPU_VBIOS_OFFSET;
	map = ioremap(base + (u64)pos, len);
	if (!map)
		return -ENOMEM;

	memcpy(dst, map, len);
	iounmap(map);
	*copied = len;

	return 0;
}

int loonggpu_dc_vbios_read_image(struct loonggpu_dc_hw *hw, loff_t pos,
				 void *dst, size_t len, size_t *copied)
{
	if (!copied)
		return -EINVAL;

	*copied = 0;
	if (!dst || !len)
		return 0;

	return loonggpu_vbios_read_window(hw, pos, dst, len, copied);
}

static const char *loonggpu_vbios_connector_name(u32 type)
{
	switch (type) {
	case VBIOS_CONNECTOR_UNKNOWN: return "unknown";
	case VBIOS_CONNECTOR_VGA: return "vga";
	case VBIOS_CONNECTOR_DVI_I: return "dvi-i";
	case VBIOS_CONNECTOR_DVI_D: return "dvi-d";
	case VBIOS_CONNECTOR_DVI_A: return "dvi-a";
	case VBIOS_CONNECTOR_COMPOSITE: return "composite";
	case VBIOS_CONNECTOR_SVIDEO: return "svideo";
	case VBIOS_CONNECTOR_LVDS: return "lvds";
	case VBIOS_CONNECTOR_COMPONENT: return "component";
	case VBIOS_CONNECTOR_9PINDIN: return "9pin-din";
	case VBIOS_CONNECTOR_DISPLAYPORT: return "displayport";
	case VBIOS_CONNECTOR_HDMI_A: return "hdmi-a";
	case VBIOS_CONNECTOR_HDMI_B: return "hdmi-b";
	case VBIOS_CONNECTOR_TV: return "tv";
	case VBIOS_CONNECTOR_EDP: return "edp";
	case VBIOS_CONNECTOR_VIRTUAL: return "virtual";
	case VBIOS_CONNECTOR_DSI: return "dsi";
	case VBIOS_CONNECTOR_DPI: return "dpi";
	default: return "?";
	}
}

static const char *loonggpu_vbios_hotplug_name(u32 hotplug)
{
	switch (hotplug) {
	case VBIOS_HOTPLUG_FORCE_ON: return "force-on";
	case VBIOS_HOTPLUG_POLLING: return "polling";
	case VBIOS_HOTPLUG_IRQ: return "irq";
	default: return "?";
	}
}

static const char *loonggpu_vbios_edid_name(u32 method)
{
	switch (method) {
	case VBIOS_EDID_VIA_NULL: return "none";
	case VBIOS_EDID_VIA_I2C: return "i2c";
	case VBIOS_EDID_VIA_VBIOS: return "vbios";
	case VBIOS_EDID_VIA_ENCODER: return "encoder";
	default: return "?";
	}
}

static u8 loonggpu_vbios_link_type(u32 type)
{
	switch (type) {
	case VBIOS_CONNECTOR_EDP:
	/*
	 * An LVDS record describes the same thing this driver calls an internal
	 * panel: no DDC, EDID inside the record.  DRM has a separate LVDS
	 * connector type, but the link type is what selects the EDID path, and
	 * the panel path is identical.
	 */
	case VBIOS_CONNECTOR_LVDS:
		return LOONGGPU_DC_LINK_EDP;
	case VBIOS_CONNECTOR_DISPLAYPORT:
		return LOONGGPU_DC_LINK_DP;
	case VBIOS_CONNECTOR_HDMI_A:
	case VBIOS_CONNECTOR_HDMI_B:
		return LOONGGPU_DC_LINK_HDMI;
	default:
		return LOONGGPU_DC_LINK_NONE;
	}
}

static void loonggpu_vbios_dump_hex(const char *tag, const void *buf,
				  size_t len)
{
	if (!loonggpu_vbios_hexdump)
		return;

	print_hex_dump(KERN_INFO, tag, DUMP_PREFIX_OFFSET, 16, 1, buf, len,
		       false);
}

/*
 * One decoded connector record -> driver state.
 *
 * The internal EDID is only taken from the record when the firmware says it
 * ships one there (edid_method == via_vbios) and the blob is a valid EDID.  A
 * 256 byte record holds at most one extension block, so an EDID that claims
 * more would make drm_edid_is_valid() walk past the record; such a record is
 * refused instead of read out of bounds.
 */
static void loonggpu_vbios_apply_connector(struct loonggpu_dc_hw *hw, u32 link,
					   const struct loonggpu_vbios_connector *rec)
{
	struct device *dev = hw->pdev ? &hw->pdev->dev : NULL;
	u8 edid[EDID_LENGTH * 2] __aligned(4) = { };

	hw->link_type[link] = loonggpu_vbios_link_type(rec->type);
	hw->edid_valid[link] = false;

	if (rec->edid_method == VBIOS_EDID_VIA_VBIOS) {
		memcpy(edid, rec->internal_edid, sizeof(edid));
		if (edid[126] > 1) {
			dev_warn(dev,
				 "LG200 DC: link %u internal EDID claims %u extensions, record holds one\n",
				 link, edid[126]);
		} else if (drm_edid_is_valid((struct edid *)edid)) {
			memcpy(hw->edid[link], edid, sizeof(hw->edid[link]));
			hw->edid_valid[link] = true;
		}
	}

	if (hw->link_type[link] == LOONGGPU_DC_LINK_NONE) {
		/*
		 * An EDID that ships inside the record can only be consumed by an
		 * internal panel link: no DDC is involved, so the port is the
		 * panel path whatever the type field says.  The vendor image on
		 * this board pairs edid_method "vbios" with the eDP link
		 * (Encoder Parse: #0x44-edp / edid_method:vbios), so the type
		 * field is the part that has been seen wrong before.
		 */
		if (hw->edid_valid[link]) {
			hw->link_type[link] = LOONGGPU_DC_LINK_EDP;
			dev_warn(dev,
				 "LG200 DC: link %u connector type %u unknown but the record carries an EDID, treating it as the internal panel\n",
				 link, rec->type);
		} else {
			dev_warn(dev,
				 "LG200 DC: link %u connector type %u is not a port this driver drives\n",
				 link, rec->type);
		}
	}

	dev_info(dev,
		 "LG200 DC: link %u type %u (%s) hotplug %u (%s) edid_method %u (%s) i2c_id %u multi_interface %u%s\n",
		 link, rec->type, loonggpu_vbios_connector_name(rec->type),
		 rec->hotplug, loonggpu_vbios_hotplug_name(rec->hotplug),
		 rec->edid_method, loonggpu_vbios_edid_name(rec->edid_method),
		 rec->i2c_id, rec->multi_interface,
		 hw->edid_valid[link] ? " (internal EDID)" : "");
}

/*
 * One connector descriptor from the table: @desc->link names the link, the
 * record lives at @desc->offset for @desc->size bytes.  Records whose link is
 * past the hardware or that repeat a link are refused, first record wins.
 */
static u32 loonggpu_vbios_connector_desc(struct loonggpu_dc_hw *hw,
					 const struct loonggpu_vbios_desc *desc,
					 const u8 *image, bool *seen)
{
	struct device *dev = hw->pdev ? &hw->pdev->dev : NULL;
	struct loonggpu_vbios_connector rec;
	u32 link = desc->link;

	if (link >= LOONGGPU_DC_MAX_LINKS) {
		dev_warn(dev,
			 "LG200 DC: connector record for link %u ignored, hardware has %u links\n",
			 link, LOONGGPU_DC_MAX_LINKS);
		return 0;
	}

	if (seen[link]) {
		dev_warn(dev, "LG200 DC: second connector record for link %u ignored\n",
			 link);
		return 0;
	}
	if (desc->size < LOONGGPU_VBIOS_CONNECTOR_BASE_SIZE) {
		dev_warn(dev, "LG200 DC: link %u connector record is truncated (%u bytes)\n",
			 link, desc->size);
		return 0;
	}

	/*
	 * Copy the record out instead of reading it in place: the fields past
	 * desc->size belong to the next record and must read as zero, not as
	 * whatever follows in the image.
	 */
	memset(&rec, 0, sizeof(rec));
	memcpy(&rec, image + desc->offset, min_t(u32, desc->size, sizeof(rec)));
	if (rec.feature && desc->size < sizeof(rec)) {
		dev_warn(dev, "LG200 DC: link %u connector feature record is truncated\n",
			 link);
		return 0;
	}
	seen[link] = true;

	loonggpu_vbios_dump_hex("lg200-vbios connector: ", image + desc->offset,
			       min_t(u32, desc->size, sizeof(rec)));
	loonggpu_vbios_apply_connector(hw, link, &rec);

	return 1;
}

/*
 * Encoder record: evidence only, nothing is driven from it.  Its chip id is how
 * the vendor driver names the port ("#0x44-edp", "#0x02-hdmi"), so logging it
 * lets a hardware run be compared line by line with the vendor's own log.
 */
static void loonggpu_vbios_encoder_desc(struct loonggpu_dc_hw *hw,
					const struct loonggpu_vbios_desc *desc,
					const u8 *image)
{
	struct device *dev = hw->pdev ? &hw->pdev->dev : NULL;
	struct loonggpu_vbios_encoder rec;

	memset(&rec, 0, sizeof(rec));
	memcpy(&rec, image + desc->offset, min_t(u32, desc->size, sizeof(rec)));

	dev_info(dev,
		 "LG200 DC: encoder link %u chip 0x%02x type %u config %u i2c_id %u chip_addr 0x%02x feature %u\n",
		 desc->link, rec.chip, rec.type, rec.config_type, rec.i2c_id,
		 rec.chip_addr, rec.feature);
	loonggpu_vbios_dump_hex("lg200-vbios encoder: ", image + desc->offset,
				min_t(u32, desc->size, sizeof(rec)));
}

/*
 * Walk the descriptor table.  The first descriptor (at VBIOS_DESC_OFFSET in the
 * prototype, still checked here) must be the header record; the table proper
 * starts at vbios_header.desc_offset and ends at the 0xffff sentinel, at the
 * entry count the header claims, at the prototype's hard cap, or at the end of
 * the image - whichever comes first.
 *
 * Returns the number of connector records decoded, zero if the table could not
 * be used at all.
 */
static u32 loonggpu_vbios_walk(struct loonggpu_dc_hw *hw, const u8 *image)
{
	struct device *dev = hw->pdev ? &hw->pdev->dev : NULL;
	const struct loonggpu_vbios_desc *first, *table, *desc;
	const struct loonggpu_vbios_header *header;
	bool seen[LOONGGPU_DC_MAX_LINKS] = { };
	u32 max, i, decoded = 0;

	if (!loonggpu_vbios_range(LOONGGPU_VBIOS_DESC_OFFSET, sizeof(*first))) {
		dev_warn(dev, "LG200 DC: no room for a descriptor at 0x%x\n",
			 LOONGGPU_VBIOS_DESC_OFFSET);
		return 0;
	}

	first = (const struct loonggpu_vbios_desc *)
		(image + LOONGGPU_VBIOS_DESC_OFFSET);
	if (first->type != VBIOS_DESC_HEADER) {
		dev_warn(dev,
			 "LG200 DC: descriptor at 0x%x is type %u, not the header record\n",
			 LOONGGPU_VBIOS_DESC_OFFSET, first->type);
		return 0;
	}

	if (!loonggpu_vbios_desc_valid(first) || first->size < sizeof(*header)) {
		dev_warn(dev,
			 "LG200 DC: header descriptor out of range (offset 0x%x size %u)\n",
			 first->offset, first->size);
		return 0;
	}

	header = (const void *)(image + first->offset);
	dev_info(dev,
		 "LG200 DC: descriptor walk: header desc@0x%x off 0x%x size %u oem %.32s/%.32s\n",
		 LOONGGPU_VBIOS_DESC_OFFSET, first->offset, first->size,
		 (const char *)header->oem_vendor,
		 (const char *)header->oem_product);
	loonggpu_vbios_dump_hex("lg200-vbios header: ", header, sizeof(*header));
	loonggpu_vbios_dump_hex("lg200-vbios desc0: ", first, sizeof(*first));

	if (!loonggpu_vbios_range(header->desc_offset, sizeof(*desc))) {
		dev_warn(dev,
			 "LG200 DC: descriptor table offset 0x%x is outside the image\n",
			 header->desc_offset);
		return 0;
	}

	table = (const void *)(image + header->desc_offset);
	/*
	 * desc_size's unit is not proven: the prototype compares it against a
	 * descriptor index (loonggpu_dc_vbios.c:540), so it is used as an entry
	 * count, with the image end and the prototype's cap as hard bounds.
	 * UNRESOLVED: whether the field is a byte size on some firmware.
	 */
	max = (LOONGGPU_VBIOS_SIZE - header->desc_offset) / sizeof(*desc);
	if (max > LOONGGPU_VBIOS_DESC_TOTAL)
		max = LOONGGPU_VBIOS_DESC_TOTAL;

	dev_info(dev, "LG200 DC: descriptor table at 0x%x desc_size %u (walk cap %u)\n",
		 header->desc_offset, header->desc_size, max);

	for (i = 0; i < max; i++) {
		desc = table + i;

		if (desc->type == VBIOS_DESC_MAX) {
			dev_info(dev, "LG200 DC: descriptor sentinel at index %u\n",
				 i);
			break;
		}
		if (i > header->desc_size) {
			dev_info(dev,
				 "LG200 DC: descriptor walk stopped at desc_size %u\n",
				 header->desc_size);
			break;
		}
		if (desc->type == VBIOS_DESC_HEADER)	/* the header record */
			continue;

		if (!loonggpu_vbios_desc_valid(desc)) {
			dev_warn(dev,
				 "LG200 DC: descriptor[%u] T-%u V-%u link %u offset 0x%x size %u is outside the image, stop\n",
				 i, desc->type, desc->ver, desc->link,
				 desc->offset, desc->size);
			break;
		}

		dev_info(dev,
			 "LG200 DC: desc[%u] T-%u V-%u link %u offset 0x%x size %u\n",
			 i, desc->type, desc->ver, desc->link, desc->offset,
			 desc->size);

		if (desc->type == VBIOS_DESC_CONNECTOR)
			decoded += loonggpu_vbios_connector_desc(hw, desc,
								 image, seen);
		else if (desc->type == VBIOS_DESC_ENCODER)
			loonggpu_vbios_encoder_desc(hw, desc, image);
	}

	return decoded;
}

/*
 * Legacy path: a flat array of connector records at info->connector_offset,
 * walked by feature because only the feature != 0 records carry the trailing
 * multi_interface byte.  This is the only thing earlier versions of this file
 * read; it is kept as the fallback for a firmware whose descriptor table does
 * not carry connector records, and it is what produced the all-zero types seen
 * on the v2.2 image.
 */
static u32 loonggpu_vbios_legacy(struct loonggpu_dc_hw *hw, const u8 *image,
				 const struct loonggpu_vbios_info *info)
{
	struct device *dev = hw->pdev ? &hw->pdev->dev : NULL;
	struct loonggpu_vbios_connector rec;
	const u8 *p, *end = image + LOONGGPU_VBIOS_SIZE;
	u32 i, decoded = 0;

	if (!info->connector_num ||
	    info->connector_offset >= LOONGGPU_VBIOS_SIZE ||
	    (u64)info->connector_num * LOONGGPU_VBIOS_CONNECTOR_BASE_SIZE >
		    LOONGGPU_VBIOS_SIZE - info->connector_offset) {
		dev_warn(dev, "LG200 DC: legacy connector array is outside the VBIOS\n");
		return 0;
	}

	p = image + info->connector_offset;
	for (i = 0; i < info->connector_num && i < LOONGGPU_DC_MAX_LINKS; i++) {
		size_t step;

		if (p + LOONGGPU_VBIOS_CONNECTOR_BASE_SIZE > end)
			break;

		step = ((const struct loonggpu_vbios_connector *)p)->feature ?
		       sizeof(rec) : LOONGGPU_VBIOS_CONNECTOR_BASE_SIZE;
		if (p + step > end)
			break;

		memset(&rec, 0, sizeof(rec));
		memcpy(&rec, p, step);
		loonggpu_vbios_apply_connector(hw, i, &rec);
		decoded++;
		p += step;
	}

	return decoded;
}

int loonggpu_dc_vbios_load(struct loonggpu_dc_hw *hw)
{
	struct device *dev;
	const struct loonggpu_vbios_info *info;
	u8 *image;
	size_t copied = 0;
	u32 records, i;
	int ret;

	if (!hw)
		return -ENODEV;

	dev = hw->pdev ? &hw->pdev->dev : NULL;

	image = kvzalloc(LOONGGPU_VBIOS_SIZE, GFP_KERNEL);
	if (!image)
		return -ENOMEM;

	ret = loonggpu_vbios_read_window(hw, 0, image, LOONGGPU_VBIOS_SIZE,
					 &copied);
	if (ret)
		goto out_free;
	if (copied != LOONGGPU_VBIOS_SIZE) {
		dev_warn(dev, "LG200 DC: short VBIOS read (%zu of %u bytes)\n",
			 copied, (u32)LOONGGPU_VBIOS_SIZE);
		ret = -ENODEV;
		goto out_free;
	}

	info = (const struct loonggpu_vbios_info *)image;
	if (memcmp(info->title, LOONGGPU_VBIOS_TITLE,
		   strlen(LOONGGPU_VBIOS_TITLE))) {
		dev_warn(dev, "LG200 DC: no VBIOS signature at 0x%llx\n",
			 (unsigned long long)(hw->vram_base + hw->vram_size -
					      LOONGGPU_VBIOS_OFFSET));
		ret = -ENODEV;
		goto out_free;
	}

	hw->vbios_links = min_t(u32, info->link_num, LOONGGPU_DC_MAX_LINKS);
	dev_info(dev,
		 "LG200 DC: VBIOS %u.%u links %u connectors %u encoders %u (%.20s)\n",
		 info->version_major, info->version_minor, info->link_num,
		 info->connector_num, info->encoder_num, info->information);
	dev_info(dev,
		 "LG200 DC: legacy array offsets: crtc 0x%x connector 0x%x/%u encoder 0x%x/%u\n",
		 info->crtc_offset, info->connector_offset, info->connector_num,
		 info->encoder_offset, info->encoder_num);
	loonggpu_vbios_dump_hex("lg200-vbios info: ", image, sizeof(*info));

	records = loonggpu_vbios_walk(hw, image);
	if (records) {
		dev_info(dev, "LG200 DC: topology from the descriptor table (%u connector records)\n",
			 records);
	} else {
		dev_warn(dev,
			 "LG200 DC: descriptor table yielded no connector record, falling back to the legacy flat array\n");
		records = loonggpu_vbios_legacy(hw, image, info);
	}

	if (!records) {
		ret = -ENODEV;
		goto out_free;
	}

	hw->active_link = 0;
	for (i = 0; i < LOONGGPU_DC_MAX_LINKS; i++) {
		if (hw->link_type[i] != LOONGGPU_DC_LINK_NONE) {
			hw->active_link = i;
			break;
		}
	}

	ret = 0;

out_free:
	kvfree(image);
	return ret;
}
