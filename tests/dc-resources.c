// SPDX-License-Identifier: MIT
/* Check resource ownership across optional display initialization. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

struct loonggpu_device;
struct loonggpu_dc_hw;
struct loonggpu_dc_backend_ops {
	int (*acquire)(struct loonggpu_device *, struct loonggpu_dc_hw *);
	void (*release)(struct loonggpu_dc_hw *);
	int (*init)(struct loonggpu_dc_hw *);
	void (*fini)(struct loonggpu_dc_hw *);
	void (*irq_quiesce)(struct loonggpu_dc_hw *);
	unsigned int (*crtc_index)(struct loonggpu_dc_hw *, unsigned int);
};
struct loonggpu_dc_hw {
	const struct loonggpu_dc_backend_ops *ops;
	unsigned long vram_base, vram_size;
};
struct chip { const struct loonggpu_dc_backend_ops *dc; };
struct loonggpu_device {
	struct chip *chip;
	struct loonggpu_dc_hw *dc_hw;
	unsigned long vram_base, vram_size;
	int drm;
};

static struct loonggpu_dc_hw state;
static int phase, fail;
#define GFP_KERNEL 0
static void *drmm_kzalloc(int *drm, size_t bytes, int flags)
{
	assert(bytes == sizeof(state) && !phase);
	memset(&state, 0, bytes);
	return fail == 1 ? NULL : &state;
}

static int acquire(struct loonggpu_device *dev, struct loonggpu_dc_hw *hw)
{
	assert(hw == &state && hw->ops == dev->chip->dc && !dev->dc_hw);
	assert(hw->vram_base == 32 && hw->vram_size == 64);
	assert(phase++ == 0);
	return fail == 2 ? -EBUSY : 0;
}
static int init(struct loonggpu_dc_hw *hw)
{
	assert(hw == &state && phase++ == 1);
	return fail == 3 ? -EIO : 0;
}
static void quiesce(struct loonggpu_dc_hw *hw)
{
	assert(hw == &state && phase++ == 2);
}
static void fini(struct loonggpu_dc_hw *hw)
{
	assert(hw == &state && phase++ == 3);
}
static void release(struct loonggpu_dc_hw *hw)
{
	assert(hw == &state && phase++ == 4);
}
static unsigned int index_of(struct loonggpu_dc_hw *hw, unsigned int link)
{
	return link;
}

#include "dc-resources.inc"

int main(void)
{
	const struct loonggpu_dc_backend_ops ops = {
		acquire, release, init, fini, quiesce, index_of,
	};
	struct chip chip = {0};
	struct loonggpu_device dev = { &chip, NULL, 32, 64, 0 };
	const int errors[] = {0, -ENOMEM, -EBUSY, -EIO};
	const int ends[] = {5, 0, 1, 5};

	assert(loonggpu_dc_hw_init(&dev) == -EOPNOTSUPP);
	chip.dc = &ops;
	for (fail = 0; fail < 4; fail++) {
		phase = 0;
		assert(loonggpu_dc_hw_init(&dev) == errors[fail]);
		assert(dev.dc_hw == (fail ? NULL : &state));
		loonggpu_dc_hw_fini(&dev);
		loonggpu_dc_hw_fini(&dev);
		assert(!dev.dc_hw && phase == ends[fail]);
	}
	puts("DC resources: acquisition, partial init, quiesce and release PASS");
	return 0;
}
