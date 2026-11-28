// SPDX-License-Identifier: MIT
/* Production cursor routing and register ordering, with no DMA timing claim. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define BIT(n) (1u << (n))
#define lower_32_bits(v) ((u32)(v))
#define upper_32_bits(v) ((u32)((v) >> 32))
#include "../gpu/loonggpu_dc_reg.h"
struct loonggpu_dc_hw { const struct loonggpu_dc_regs *regs; u32 dc; };
static const struct loonggpu_dc_regs layout = {
	.cursor = {{ .cfg = 0, .laddr = 1, .haddr = 2, .position = 3 },
		   { .cfg = 4, .laddr = 5, .haddr = 6, .position = 7 }},
};
static u32 mmio[8];
static bool disabled_flushed;
static int writes;
static u32 lg200_crtc_index(struct loonggpu_dc_hw *hw, u32 link) { return hw->dc; }
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	assert(reg / 4 == hw->dc);
	if (!(reg % 4) && !(mmio[reg] & LOONGGPU_CURSOR_FORMAT_MASK))
		disabled_flushed = true;
	return mmio[reg];
}
static void loonggpu_dc_write32(struct loonggpu_dc_hw *hw, u32 reg, u32 value)
{
	assert(reg / 4 == hw->dc);
	if (reg % 4 == 1 || reg % 4 == 2) {
		assert(!(mmio[hw->dc * 4] & LOONGGPU_CURSOR_FORMAT_MASK));
		assert(disabled_flushed);
	}
	if (!(reg % 4))
		disabled_flushed = false;
	mmio[reg] = value;
	writes++;
}
#include "cursor.inc"

int main(void)
{
	struct loonggpu_dc_hw hw = { .regs = &layout };
	const u32 hotspot =
		(LOONGGPU_CURSOR_HOT_Y_MASK << LOONGGPU_CURSOR_HOT_Y_SHIFT) |
		(LOONGGPU_CURSOR_HOT_X_MASK << LOONGGPU_CURSOR_HOT_X_SHIFT);

	for (int dc = 0; dc < 2; dc++) {
		u32 *regs = mmio + dc * 4;

		memset(mmio, 0, sizeof(mmio));
		hw.dc = dc;
		regs[0] = hotspot | LOONGGPU_CURSOR_FORMAT_ARGB8888 |
			(dc ? 0 : LOONGGPU_CURSOR_DC1); /* stale opposite route */
		/* VBIOS index deliberately differs from physical DC. */
		assert(!lg200_dc_cursor_update(&hw, 1 - dc, 0x4001234000ull,
					      37, 42, true));
		assert(!!(regs[0] & LOONGGPU_CURSOR_DC1) == dc);
		assert((regs[0] & LOONGGPU_CURSOR_FORMAT_MASK) == 2);
		assert((regs[0] & LOONGGPU_CURSOR_MODE_64x64) && !(regs[0] & hotspot));
		assert(regs[1] == 0x01234000 && regs[2] == 0x40);
		assert(regs[3] == (42u << 16 | 37));
		/* Independent axes, largest representable crop, then clear it. */
		assert(!lg200_dc_cursor_update(&hw, 1 - dc, 0x4001234000ull,
					      -63, 42, true));
		assert((regs[0] & hotspot) == (63u << LOONGGPU_CURSOR_HOT_X_SHIFT));
		assert(regs[3] == 42u << 16);
		assert(!lg200_dc_cursor_update(&hw, 1 - dc, 0x4001234000ull,
					      37, -1, true));
		assert((regs[0] & hotspot) == (1u << LOONGGPU_CURSOR_HOT_Y_SHIFT));
		assert(regs[3] == 37);
		assert(!lg200_dc_cursor_update(&hw, 1 - dc, 0x4001234000ull,
					      -32, -32, true));
		assert((regs[0] & hotspot) == ((32u << LOONGGPU_CURSOR_HOT_X_SHIFT) |
					     (32u << LOONGGPU_CURSOR_HOT_Y_SHIFT)));
		assert(!regs[3]);
		assert(!lg200_dc_cursor_update(&hw, 1 - dc, 0x4001234000ull,
					      4095, 4095, true));
		assert(!(regs[0] & hotspot));
		assert(regs[3] == 0x0fff0fff);
		assert(!lg200_dc_cursor_update(&hw, 1 - dc, 0, 0, 0, false));
		assert(!(regs[0] & LOONGGPU_CURSOR_FORMAT_MASK));
		assert(!!(regs[0] & LOONGGPU_CURSOR_DC1) == dc);
		assert(!regs[1] && !regs[2] && !regs[3]);
	}
	writes = 0;
	assert(lg200_dc_cursor_update(&hw, 0, 0, -64, 0, true) == -EINVAL);
	assert(lg200_dc_cursor_update(&hw, 0, 0, 0, -64, true) == -EINVAL);
	assert(lg200_dc_cursor_update(&hw, 0, 0, INT32_MIN, 0, true) == -EINVAL);
	assert(lg200_dc_cursor_update(&hw, 0, 0, 4096, 0, true) == -EINVAL);
	assert(lg200_dc_cursor_update(&hw, 0, 0, 0, 4096, true) == -EINVAL);
	hw.dc = 2;
	assert(lg200_dc_cursor_update(&hw, 0, 0, 0, 0, true) == -EOPNOTSUPP);
	assert(!writes);
	puts("Cursor: DC routing, format disable, write ordering, hotspot, bounds PASS");
	return 0;
}
