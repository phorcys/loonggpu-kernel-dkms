// SPDX-License-Identifier: MIT
/* Actual driver and Linux eDP helper; DPCD/backlight-core shims. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define clamp(v, a, b) ((v) < (a) ? (a) : (v) > (b) ? (b) : (v))
#define DIV_ROUND_CLOSEST(a, b) (((a) + (b) / 2) / (b))
#define unlikely(x) (x)
#define drm_err(...) ((void)0)
#define drm_dbg_kms(...) ((void)0)
#define LOONGGPU_DC_MAX_LINKS 4
#define LOONGGPU_DC_LINK_EDP 3
#define GFP_KERNEL 0
#define kzalloc_obj(p) kzalloc(sizeof(p), GFP_KERNEL)
#define BACKLIGHT_RAW 1
#define BACKLIGHT_POWER_ON 0
#define BACKLIGHT_POWER_OFF 4
#define BL_CORE_SUSPENDED 1
#define BL_CORE_FBBLANK 2
#define IS_ERR(p) ((uintptr_t)(p) > (uintptr_t)-4096)
#define PTR_ERR(p) ((long)(p))
#define ERR_PTR(n) ((void *)(long)(n))
struct mutex { bool held; };
struct device { int unused; };
struct pci_dev { struct device dev; };
struct drm_dp_aux { u8 regs[0x800]; bool suspended; };
#include "backlight-defs.inc"
struct backlight_properties { int type, max_brightness, brightness, power, state; };
struct backlight_device;
struct backlight_ops { int (*update_status)(struct backlight_device *bd); };
struct backlight_device {
	struct backlight_properties props;
	const struct backlight_ops *ops;
	void *data;
	bool updating;
	char name[64];
};
struct loonggpu_dc_hw {
	struct pci_dev *pdev;
	u32 links, link_type[4];
	struct { struct drm_dp_aux base; } aux[4];
	struct backlight_device *backlight[4];
};
static int allocations, devices, updates, io_calls, failed_at = -1;
static int alloc_error, register_error, held;
static u32 writes[64];
static unsigned int nwrites;

static void mutex_init(struct mutex *m)
{
	m->held = false;
}
static void mutex_lock(struct mutex *m)
{
	assert(!m->held);
	m->held = true;
	held++;
}
static void mutex_unlock(struct mutex *m)
{
	assert(m->held && held > 0);
	m->held = false;
	held--;
}
static void *kzalloc(size_t size, int flags)
{
	if (alloc_error)
		return NULL;
	allocations++;
	return calloc(1, size);
}
static void kfree(void *p)
{
	assert(p && allocations > 0);
	allocations--;
	free(p);
}
static const char *pci_name(struct pci_dev *pdev) { return "0000:00:06.0"; }
static void *bl_get_data(struct backlight_device *bd) { return bd->data; }
static int backlight_get_brightness(struct backlight_device *bd)
{
	assert(bd->updating && held == 1);
	return bd->props.power || bd->props.state ? 0 : bd->props.brightness;
}
static int backlight_update_status(struct backlight_device *bd)
{
	int ret;

	assert(!bd->updating && !held);
	bd->updating = true;
	updates++;
	ret = bd->ops->update_status(bd);
	bd->updating = false;
	return ret;
}
static struct backlight_device *backlight_device_register(const char *name,
		struct device *dev, void *data, const struct backlight_ops *ops,
		const struct backlight_properties *props)
{
	struct backlight_device *bd;

	if (register_error)
		return ERR_PTR(register_error);
	bd = calloc(1, sizeof(*bd));
	assert(bd);
	bd->data = data;
	bd->ops = ops;
	bd->props = *props;
	snprintf(bd->name, sizeof(bd->name), "%s", name);
	devices++;
	return bd;
}
static void backlight_device_unregister(struct backlight_device *bd)
{
	assert(!bd->updating && !held && devices > 0);
	devices--;
	free(bd);
}
static int transport(struct drm_dp_aux *aux, u32 addr, size_t len)
{
	assert(addr + len <= sizeof(aux->regs));
	io_calls++;
	if (aux->suspended)
		return -EBUSY;
	return io_calls == failed_at ? -EIO : 0;
}
static int drm_dp_dpcd_read_data(struct drm_dp_aux *aux, u32 addr, void *buf, size_t len)
{
	int ret = transport(aux, addr, len);

	if (!ret)
		memcpy(buf, aux->regs + addr, len);
	return ret;
}
static int drm_dp_dpcd_write_data(struct drm_dp_aux *aux, u32 addr,
				 const void *buf, size_t len)
{
	int ret = transport(aux, addr, len);

	if (!ret) {
		assert(nwrites < 64);
		writes[nwrites++] = addr;
		memcpy(aux->regs + addr, buf, len);
	}
	return ret;
}
static int drm_dp_dpcd_read_byte(struct drm_dp_aux *aux, u32 addr, u8 *value)
{
	return drm_dp_dpcd_read_data(aux, addr, value, 1);
}
static int drm_dp_dpcd_write_byte(struct drm_dp_aux *aux, u32 addr, u8 value)
{
	return drm_dp_dpcd_write_data(aux, addr, &value, 1);
}
#include "backlight-helper.inc"
#include "backlight-driver.inc"

static void prepare(struct loonggpu_dc_hw *hw, u32 link, int width)
{
	u8 *r = hw->aux[link].base.regs;

	memset(r, 0, sizeof(hw->aux[link].base.regs));
	hw->link_type[link] = LOONGGPU_DC_LINK_EDP;
	r[DP_EDP_DPCD_REV] = DP_EDP_14;
	r[DP_EDP_GENERAL_CAP_1] = DP_EDP_TCON_BACKLIGHT_ADJUSTMENT_CAP |
		DP_EDP_BACKLIGHT_AUX_ENABLE_CAP;
	r[DP_EDP_BACKLIGHT_ADJUSTMENT_CAP] = DP_EDP_BACKLIGHT_BRIGHTNESS_AUX_SET_CAP |
		(width > 8 ? DP_EDP_BACKLIGHT_BRIGHTNESS_BYTE_COUNT : 0);
	r[DP_EDP_PWMGEN_BIT_COUNT] = width;
	r[DP_EDP_PWMGEN_BIT_COUNT_CAP_MIN] = 8;
	r[DP_EDP_PWMGEN_BIT_COUNT_CAP_MAX] = 16;
	r[DP_EDP_BACKLIGHT_MODE_SET_REGISTER] = DP_EDP_BACKLIGHT_CONTROL_MODE_DPCD;
	r[DP_EDP_BACKLIGHT_BRIGHTNESS_MSB] = width > 8 ? 0x02 : 0x70;
	r[DP_EDP_BACKLIGHT_BRIGHTNESS_LSB] = width > 8 ? 0x34 : 0xee;
	r[DP_EDP_DISPLAY_CONTROL_REGISTER] = 0xa0;
	nwrites = io_calls = 0;
	failed_at = -1;
}

int main(void)
{
	struct pci_dev pci = { 0 };
	struct loonggpu_dc_hw hw = { .pdev = &pci, .links = 2 };
	struct backlight_device *bd;
	struct loonggpu_edp_backlight *bl;

	for (int width = 8; width <= 16; width += 4) {
		u8 *r = hw.aux[0].base.regs;
		int original = width > 8 ? 0x234 : 0x70;

		prepare(&hw, 0, width);
		assert(!loonggpu_dc_backlight_init(&hw, 0));
		bd = hw.backlight[0];
		bl = bl_get_data(bd);
		assert(bd->props.brightness == original);
		assert(bd->props.max_brightness == (1 << width) - 1);
		assert(!nwrites && !bl->configured && !bl->panel_enabled);
		assert(loonggpu_dc_backlight_init(&hw, 0) == -EEXIST);
		assert(!loonggpu_dc_backlight_enable(&hw, 0, true));
		assert(bl->configured && bl->panel_enabled && !held);
		assert(r[DP_EDP_BACKLIGHT_BRIGHTNESS_MSB] == (width > 8 ? 2 : 0x70));
		assert(r[DP_EDP_BACKLIGHT_BRIGHTNESS_LSB] == (width > 8 ? 0x34 : 0));
		assert(r[DP_EDP_DISPLAY_CONTROL_REGISTER] == 0xa1);
		assert(writes[0] == DP_EDP_BACKLIGHT_MODE_SET_REGISTER);
		assert(writes[1] == DP_EDP_BACKLIGHT_BRIGHTNESS_MSB);
		assert(writes[2] == DP_EDP_DISPLAY_CONTROL_REGISTER);
		nwrites = 0;
		bd->props.brightness = 33;
		assert(!backlight_update_status(bd) && nwrites == 1);
		assert(!loonggpu_dc_backlight_enable(&hw, 0, false));
		assert(!bl->configured && bd->props.brightness == 33);
		bd->props.brightness = 55;
		assert(!backlight_update_status(bd));
		assert(r[DP_EDP_DISPLAY_CONTROL_REGISTER] == 0xa0);
		assert(!loonggpu_dc_backlight_enable(&hw, 0, true));
		assert(r[DP_EDP_DISPLAY_CONTROL_REGISTER] == 0xa1);
		for (int blank = 0; blank < 4; blank++) {
			bd->props.brightness = blank ? 55 : 0;
			bd->props.power = blank == 1 ? BACKLIGHT_POWER_OFF : BACKLIGHT_POWER_ON;
			bd->props.state = blank == 2 ? BL_CORE_FBBLANK :
				blank == 3 ? BL_CORE_SUSPENDED : 0;
			assert(!backlight_update_status(bd));
			assert(!bl->configured && r[DP_EDP_DISPLAY_CONTROL_REGISTER] == 0xa0);
			/* A modeset must not override user blank/suspended/zero brightness. */
			assert(!loonggpu_dc_backlight_enable(&hw, 0, true));
			assert(r[DP_EDP_DISPLAY_CONTROL_REGISTER] == 0xa0);
			bd->props.brightness = 55;
			bd->props.state = bd->props.power = 0;
			assert(!backlight_update_status(bd));
		}
		/* Simulated power loss: restore mode and level before enabling again. */
		assert(!loonggpu_dc_backlight_enable(&hw, 0, false));
		r[DP_EDP_BACKLIGHT_MODE_SET_REGISTER] = 0;
		r[DP_EDP_BACKLIGHT_BRIGHTNESS_MSB] = 0;
		r[DP_EDP_BACKLIGHT_BRIGHTNESS_LSB] = 0;
		assert(!loonggpu_dc_backlight_enable(&hw, 0, true));
		assert(r[DP_EDP_BACKLIGHT_MODE_SET_REGISTER] == DP_EDP_BACKLIGHT_CONTROL_MODE_DPCD);
		assert(r[width > 8 ? DP_EDP_BACKLIGHT_BRIGHTNESS_LSB :
			 DP_EDP_BACKLIGHT_BRIGHTNESS_MSB] == 55);
		loonggpu_dc_backlight_fini(&hw);
		assert(!devices && !allocations && !hw.backlight[0]);
	}
	/* Every meaningful enable/level/disable transport failure is propagated. */
	for (int operation = 0; operation < 3; operation++) {
		for (int step = 1; step <= (operation == 0 ? 4 : operation == 1 ? 1 : 2); step++) {
			prepare(&hw, 0, 16);
			assert(!loonggpu_dc_backlight_init(&hw, 0));
			bd = hw.backlight[0];
			bl = bl_get_data(bd);
			if (operation)
				assert(!loonggpu_dc_backlight_enable(&hw, 0, true));
			failed_at = io_calls + step;
			assert(loonggpu_dc_backlight_enable(&hw, 0, operation != 2) == -EIO);
			assert(!bl->configured && !held);
			failed_at = -1;
			assert(!loonggpu_dc_backlight_enable(&hw, 0, true) && bl->configured);
			loonggpu_dc_backlight_fini(&hw);
		}
	}
	/* Probe/read/allocation/registration errors publish no device or owned data. */
	for (int stage = 0; stage < 10; stage++) {
		prepare(&hw, 0, 8);
		alloc_error = stage == 6;
		register_error = stage == 7 ? -ENOSPC : 0;
		failed_at = stage < 6 ? stage + 1 : -1;
		if (stage == 8)
			hw.aux[0].base.regs[DP_EDP_PWMGEN_BIT_COUNT_CAP_MIN] = 17;
		if (stage == 9) {
			hw.aux[0].base.regs[DP_EDP_PWMGEN_BIT_COUNT] = 0;
			hw.aux[0].base.regs[DP_EDP_PWMGEN_BIT_COUNT_CAP_MIN] = 0;
		}
		assert(loonggpu_dc_backlight_init(&hw, 0) < 0);
		assert(!hw.backlight[0] && !devices && !allocations);
	}
	alloc_error = register_error = 0;
	for (int cap = 0; cap < 3; cap++) {
		prepare(&hw, 0, 8);
		if (cap == 0)
			hw.aux[0].base.regs[DP_EDP_GENERAL_CAP_1] &=
				~DP_EDP_TCON_BACKLIGHT_ADJUSTMENT_CAP;
		if (cap == 1)
			hw.aux[0].base.regs[DP_EDP_GENERAL_CAP_1] &=
				~DP_EDP_BACKLIGHT_AUX_ENABLE_CAP;
		if (cap == 2)
			hw.aux[0].base.regs[DP_EDP_BACKLIGHT_ADJUSTMENT_CAP] =
				DP_EDP_BACKLIGHT_BRIGHTNESS_PWM_PIN_CAP;
		assert(loonggpu_dc_backlight_init(&hw, 0) == -EOPNOTSUPP);
		assert(!nwrites && !devices && !allocations);
	}
	/* PWM firmware mode has no usable AUX brightness; DRM chooses its maximum. */
	prepare(&hw, 0, 8);
	hw.aux[0].base.regs[DP_EDP_BACKLIGHT_MODE_SET_REGISTER] = DP_EDP_BACKLIGHT_CONTROL_MODE_PWM;
	assert(!loonggpu_dc_backlight_init(&hw, 0));
	assert(hw.backlight[0]->props.brightness == 255 && !nwrites);
	loonggpu_dc_backlight_fini(&hw);
	prepare(&hw, 0, 8);
	prepare(&hw, 1, 16);
	assert(!loonggpu_dc_backlight_init(&hw, 0) && !loonggpu_dc_backlight_init(&hw, 1));
	assert(hw.backlight[0]->props.max_brightness == 255);
	assert(hw.backlight[1]->props.max_brightness == 65535);
	assert(strcmp(hw.backlight[0]->name, hw.backlight[1]->name));
	hw.aux[0].base.suspended = true;
	assert(loonggpu_dc_backlight_enable(&hw, 0, true) == -EBUSY);
	assert(!loonggpu_dc_backlight_enable(&hw, 1, true));
	loonggpu_dc_backlight_fini(&hw);
	loonggpu_dc_backlight_fini(&hw);
	loonggpu_dc_backlight_fini(NULL);
	assert(!devices && !allocations && !held);
	assert(loonggpu_dc_backlight_init(NULL, 0) == -EINVAL);
	assert(loonggpu_dc_backlight_enable(NULL, 0, true) == -EINVAL);
	assert(!loonggpu_dc_backlight_enable(&hw, 0, true));
	puts("Backlight: VESA encoding, blank/restore, errors, per-panel state and cleanup PASS");
	return 0;
}
