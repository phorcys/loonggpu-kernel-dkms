// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
#include "profile.inc"

struct chip { const struct loonggpu_ring_desc *rings; };
struct loonggpu_device { const struct chip *chip; };
struct loonggpu_ring {
	struct loonggpu_device *adev;
	enum loonggpu_ring_type type;
	u32 wptr, frame_dw;
};
#include "production.inc"

int main(void)
{
	const struct chip chip = { lg200_rings };
	struct loonggpu_device dev = { &chip };
	struct loonggpu_ring ring = { .adev = &dev };
	const char *names[] = { "gpipe", "cpipe", "bpipe", "xdma" };
	const u32 wptr[] = { 0x18, 0x38, 0x30, 0x20 };
	const u32 mop[] = { 1, 3, 2, 4 };
	const int bind[] = { 0, -EOPNOTSUPP, 1, 4 };

	for (unsigned int i = 0; i < LOONGGPU_RING_COUNT; i++) {
		const struct loonggpu_ring_desc *desc;

		ring.type = i;
		desc = loonggpu_ring_desc(&ring);
		assert(!strcmp(desc->name, names[i]));
		assert(desc->wptr == wptr[i] && desc->rptr == wptr[i] + 4);
		assert(desc->mop == mop[i] && desc->align_dw == 16);
		assert(desc->mq_timeout == (i == LOONGGPU_RING_CPIPE));
		assert(loonggpu_ring_vm_bind_type(&ring) == bind[i]);
		for (u32 offset = 0; offset < 32; offset++) {
			ring.wptr = 496;
			ring.frame_dw = offset;
			for (u32 n = 0; n <= 512; n++) {
				u32 pad = loonggpu_ring_pad(&ring, n);

				assert(pad < 16 && (496 + offset + n + pad) % 16 == 0);
			}
		}
	}
	puts("LG200 ring ports, VM binding, timeout and frame padding PASS");
	return 0;
}
