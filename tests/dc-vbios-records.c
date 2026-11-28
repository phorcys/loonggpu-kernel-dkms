// SPDX-License-Identifier: MIT
/* Firmware structure boundaries; connector interpretation is a separate layer. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#include "../gpu/loonggpu_dc_reg.h"

/* Host builds have no kernel compiler-attributes header. */
#define __packed __attribute__((packed))
#define LOONGGPU_VBIOS_SIZE 0x40000
#define min_t(type, a, b) ({ \
	type min_a = (a); \
	type min_b = (b); \
	min_a < min_b ? min_a : min_b; \
})
#define dev_warn(dev, ...) ((void)(dev))
#define dev_info(dev, ...) ((void)(dev))
struct device { int unused; };
struct pci_dev { struct device dev; };
struct loonggpu_dc_hw { struct pci_dev *pdev; };

#include "vbios-layout.inc"

static unsigned int applied;
static struct loonggpu_vbios_connector observed;

static void loonggpu_vbios_apply_connector(struct loonggpu_dc_hw *hw, u32 link,
					   const struct loonggpu_vbios_connector *rec)
{
	assert(link < LOONGGPU_DC_MAX_LINKS);
	applied++;
	observed = *rec;
}

static void loonggpu_vbios_dump_hex(const char *tag, const void *buf, size_t len)
{
}

static void loonggpu_vbios_encoder_desc(struct loonggpu_dc_hw *hw,
					const struct loonggpu_vbios_desc *desc,
					const u8 *image)
{
}

#include "vbios-records.inc"

static u8 image[LOONGGPU_VBIOS_SIZE];

int main(void)
{
	struct loonggpu_dc_hw hw = {};
	struct loonggpu_vbios_connector rec = {
		.type = VBIOS_CONNECTOR_EDP,
		.edid_method = VBIOS_EDID_VIA_VBIOS,
	};
	struct loonggpu_vbios_desc desc = {
		.type = VBIOS_DESC_CONNECTOR, .link = 0,
		.offset = 0x8000, .size = sizeof(rec),
	};
	bool seen[LOONGGPU_DC_MAX_LINKS] = {};
	struct loonggpu_vbios_desc *table = (void *)(image + LOONGGPU_VBIOS_DESC_OFFSET);
	struct loonggpu_vbios_header *header = (void *)(image + 0x7000);

	/* A rejected partial record must neither apply data nor claim its link. */
	memcpy(image + desc.offset, &rec, sizeof(rec));
	for (desc.size = 0; desc.size < LOONGGPU_VBIOS_CONNECTOR_BASE_SIZE; desc.size++) {
		assert(!loonggpu_vbios_connector_desc(&hw, &desc, image, seen));
		assert(!seen[0] && !applied);
	}
	/* Feature zero omits the trailing byte; data after its record is unrelated. */
	image[desc.offset + desc.size] = 0xff;
	assert(loonggpu_vbios_connector_desc(&hw, &desc, image, seen) == 1);
	assert(seen[0] && applied == 1 && !observed.multi_interface);
	assert(observed.type == rec.type && observed.edid_method == rec.edid_method);
	assert(!loonggpu_vbios_connector_desc(&hw, &desc, image, seen));
	assert(applied == 1);

	seen[0] = false;
	applied = 0;
	rec.feature = 1;
	rec.multi_interface = 7;
	memcpy(image + desc.offset, &rec, sizeof(rec));
	assert(!loonggpu_vbios_connector_desc(&hw, &desc, image, seen));
	assert(!seen[0] && !applied);
	desc.size = sizeof(rec);
	assert(loonggpu_vbios_connector_desc(&hw, &desc, image, seen) == 1);
	assert(seen[0] && applied == 1 && observed.multi_interface == 7);
	memset(seen, 0, sizeof(seen));
	desc.link = LOONGGPU_DC_MAX_LINKS;
	assert(!loonggpu_vbios_connector_desc(&hw, &desc, image, seen));
	assert(applied == 1);
	desc.link = 0;

	/* Malformed first descriptor must not hide a later valid record of that link. */
	table[0] = (struct loonggpu_vbios_desc) {
		.type = VBIOS_DESC_HEADER, .offset = 0x7000, .size = sizeof(*header),
	};
	header->desc_offset = LOONGGPU_VBIOS_DESC_OFFSET;
	header->desc_size = 4;
	table[1] = desc;
	table[1].size = 0;
	table[2] = desc;
	table[3].type = VBIOS_DESC_MAX;
	applied = 0;
	assert(loonggpu_vbios_walk(&hw, image) == 1);
	assert(applied == 1 && observed.multi_interface == 7);
	/* No valid record means the loader can take its legacy fallback. */
	table[2].size = LOONGGPU_VBIOS_CONNECTOR_BASE_SIZE;
	applied = 0;
	assert(!loonggpu_vbios_walk(&hw, image) && !applied);
	/* Complete feature-zero records remain valid at the image boundary. */
	rec.feature = 0;
	desc.size = LOONGGPU_VBIOS_CONNECTOR_BASE_SIZE;
	desc.offset = LOONGGPU_VBIOS_SIZE - desc.size;
	memcpy(image + desc.offset, &rec, desc.size);
	table[1] = desc;
	table[2].type = VBIOS_DESC_MAX;
	assert(loonggpu_vbios_walk(&hw, image) == 1 && applied == 1);
	desc.offset++;
	table[1] = desc;
	applied = 0;
	assert(!loonggpu_vbios_walk(&hw, image) && !applied);
	puts("VBIOS: short records, feature lengths, duplicate links and fallback PASS");
	return 0;
}
