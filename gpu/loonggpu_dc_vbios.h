/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_DC_VBIOS_H_
#define _LOONGGPU_DC_VBIOS_H_

#include <linux/types.h>

struct loonggpu_dc_hw;

/*
 * The firmware image sits at the top of the VRAM carveout and is exactly this
 * large (prototype: VBIOS_SIZE, loonggpu_dkms-refactor/loonggpu/loonggpu_dc_vbios.c:10).
 */
#define LOONGGPU_VBIOS_OFFSET	0x100000	/* from the top of VRAM */
#define LOONGGPU_VBIOS_SIZE	0x40000

/* Parse the topology out of the image and fill the link arrays of @hw. */
int loonggpu_dc_vbios_load(struct loonggpu_dc_hw *hw);

/*
 * Copy a window of the raw image out for the debugfs dump.  Stateless: the
 * window is ioremapped for the copy and unmapped again, so a reader cannot
 * leave anything behind.  @copied receives the number of bytes copied, which
 * is zero at the end of the image.
 */
int loonggpu_dc_vbios_read_image(struct loonggpu_dc_hw *hw, loff_t pos,
				 void *dst, size_t len, size_t *copied);

#endif
