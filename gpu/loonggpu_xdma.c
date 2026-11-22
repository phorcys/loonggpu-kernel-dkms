// SPDX-License-Identifier: MIT
/*
 * LG200/LG210 vendor xdma_emit_copy_buffer()/xdma_emit_fill_buffer().
 * Unlike LG100's GSPKT_COPY, LG2xx uses STSCFG(8 words), then SBMT.
 * Keep transfers linear and split at a full 16-bit row rather than halving
 * odd widths (the old loop can silently drop the final elements).
 * LG210 packet provenance does not establish LG210 hardware validation.
 */
#include <linux/errno.h>
#include <linux/string.h>

#include "loonggpu_xdma.h"

#include <generated/loonggpu_spec.h>

#define XDMA_ROW_ELEMENTS 65535u
#define XDMA_VA_LIMIT (1ULL << 40)

static bool loonggpu_xdma_range_valid(u64 addr, u32 bytes, u32 element)
{
	return bytes && !(addr & (element - 1)) && !(bytes & (element - 1)) &&
	       addr < XDMA_VA_LIMIT && bytes <= XDMA_VA_LIMIT - addr;
}

/*
 * Copy prefers eight-byte elements (RGBA16 lanes) and falls back to four-byte
 * elements (RGBA8 lanes) when the addresses or the length are only four-byte
 * aligned.  The element-size field of the copy state word is 0 for four bytes
 * and 1 for eight bytes, the same encoding as the Mesa/Gallium packer and the
 * genxml "XDMA Copy" description.  Fill only ever uses four-byte elements.
 */
static u32 loonggpu_xdma_element(u64 src, u64 dst, u32 bytes, bool fill)
{
	if (fill)
		return (dst & 3) || (bytes & 3) ? 0 : 4;
	if (!(src & 7) && !(dst & 7) && !(bytes & 7))
		return 8;
	if (!(src & 3) && !(dst & 3) && !(bytes & 3))
		return 4;
	return 0;
}

static int loonggpu_xdma_encode(u32 *ib, u32 capacity, u64 src, u64 dst,
				u32 bytes, u32 value, bool fill)
{
	u32 element = loonggpu_xdma_element(src, dst, bytes, fill);
	u32 elements = element ? bytes / element : 0;
	u32 packets = elements / XDMA_ROW_ELEMENTS + !!(elements % XDMA_ROW_ELEMENTS);
	u32 used = packets * LOONGGPU_XDMA_PACKET_DW;
	u32 offset = 0;

	if (!ib || !element || !loonggpu_xdma_range_valid(dst, bytes, element))
		return -EINVAL;
	if (!fill && (!loonggpu_xdma_range_valid(src, bytes, element) ||
		      (src < dst + bytes && dst < src + bytes)))
		return -EINVAL;
	if (capacity < used)
		return -ENOSPC;

	memset(ib, 0, used * sizeof(*ib));
	while (elements) {
		u32 width = elements < XDMA_ROW_ELEMENTS ? elements : XDMA_ROW_ELEMENTS;
		u32 *packet = ib + offset;

		packet[0] = 0x00800001; /* STSCFG, eight state words starting at zero. */
		packet[1] = fill ? 0x700 : (element == 8 ? 0x101 : 0x100);
		/* memset/RGBA8, L2L/RGBA16, or L2L/RGBA8 for 4-byte copies. */
		packet[2] = (1u << 16) | width;
		packet[3] = fill ? value : (u32)src;
		packet[4] = fill ? 0 : src >> 32;
		packet[5] = (u32)dst;
		packet[6] = dst >> 32;
		packet[7] = fill ? 0 : width * element;
		packet[8] = width * element;
		packet[9] = 0x03; /* SBMT; remaining words are NOP padding. */
		elements -= width;
		src += (u64)width * element;
		dst += (u64)width * element;
		offset += LOONGGPU_XDMA_PACKET_DW;
	}
	return used;
}

int loonggpu_xdma_encode_copy(u32 *ib, u32 capacity, u64 src, u64 dst, u32 bytes)
{
	return loonggpu_xdma_encode(ib, capacity, src, dst, bytes, 0, false);
}

int loonggpu_xdma_encode_fill(u32 *ib, u32 capacity, u64 dst, u32 bytes, u32 value)
{
	return loonggpu_xdma_encode(ib, capacity, 0, dst, bytes, value, true);
}

_Static_assert(XDMA_VA_LIMIT == (1ULL << LOONGGPU_SPEC_VM_VA_BITS),
               "XDMA virtual address width agreement");
