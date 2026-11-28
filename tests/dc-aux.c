// SPDX-License-Identifier: MIT
/* Native AUX callback contracts; hardware transaction result is scripted. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define AUX_TRANSFER_MAX 16
#define AUX_RETRIES 20
#define DP_AUX_NATIVE_WRITE 8
#define DP_AUX_NATIVE_READ 9
#define DP_AUX_NATIVE_REPLY_ACK 0
#define DP_AUX_NATIVE_REPLY_NACK 1
#define DP_AUX_NATIVE_REPLY_DEFER 2
struct drm_device { bool unplugged; };
struct drm_dp_aux { struct drm_device *drm_dev; };
struct drm_dp_aux_msg { unsigned int address; u8 request, reply; void *buffer; size_t size; };
struct loonggpu_dc_hw { int aux_lock[2]; };
struct loonggpu_dc_aux {
	struct drm_dp_aux base;
	struct loonggpu_dc_hw *hw;
	struct drm_device *drm;
	u32 link;
};
static int transfers, scripted_ret, exits, lock_depth;
static bool last_read;
static void mutex_lock(int *lock) { assert(!lock_depth++); }
static void mutex_unlock(int *lock) { assert(!--lock_depth); }
static int loonggpu_dc_dp_index(struct loonggpu_dc_hw *hw, int link) { return link; }
static bool drm_dev_enter(struct drm_device *drm, int *idx)
{
	assert(drm);
	*idx = 1;
	return !drm->unplugged;
}
static void drm_dev_exit(int idx) { assert(idx == 1); exits++; }
static int lg200_aux_xfer_once_locked(struct loonggpu_dc_hw *hw, int link, bool read,
				      u32 addr, u8 len, u8 *buf)
{
	assert(lock_depth == 1);
	transfers++;
	last_read = read;
	assert(len == 1);
	if (read && !scripted_ret)
		*buf = addr & 0xff;
	return scripted_ret;
}
#include "aux.inc"

int main(void)
{
	struct drm_device drm = { 0 };
	struct loonggpu_dc_hw hw = { 0 };
	/* The core clears base.drm_dev on unregister; the guard must stay valid. */
	struct loonggpu_dc_aux aux = { .hw = &hw, .drm = &drm };
	u8 bytes[17] = { 0 };
	struct drm_dp_aux_msg msg = { .address = 0x100, .request = DP_AUX_NATIVE_READ,
		.buffer = bytes, .size = 16 };
	struct drm_dp_aux_msg before = msg;

	assert(loonggpu_dp_aux_transfer(&aux.base, &msg) == 16);
	assert(transfers == 16 && last_read && exits == 1 && !lock_depth);
	for (int i = 0; i < 16; i++)
		assert(bytes[i] == i);
	assert(msg.reply == DP_AUX_NATIVE_REPLY_ACK);
	assert(!memcmp(&msg, &before, sizeof(msg)));
	msg.request = DP_AUX_NATIVE_WRITE;
	assert(loonggpu_dp_aux_transfer(&aux.base, &msg) == 16 && !last_read);
	for (int i = 0; i < 5; i++) {
		const int errors[] = { -ENXIO, -EAGAIN, -ETIMEDOUT, -EPROTO, -EIO };
		int prev = transfers;

		scripted_ret = errors[i];
		assert(loonggpu_dp_aux_transfer(&aux.base, &msg) == (i < 2 ? 16 : errors[i]));
		assert(transfers == prev + 1); /* core owns retries, not the callback */
		if (i < 2)
			assert(msg.reply == (i ? DP_AUX_NATIVE_REPLY_DEFER :
						DP_AUX_NATIVE_REPLY_NACK));
	}
	for (int i = 0; i < 6; i++) {
		int prev = transfers;

		msg = before;
		switch (i) {
		case 0:
			msg.request = 1; /* I2C read: never issue a DPCD access */
			break;
		case 1:
			msg.size = 0;
			break;
		case 2:
			msg.size = 17;
			break;
		case 3:
			msg.buffer = NULL;
			break;
		case 4:
			msg.address = 0xfffff;
			break;
		case 5:
			msg.address = 0x100000;
			break;
		}
		assert(loonggpu_dp_aux_transfer(&aux.base, &msg) == (i ? -EINVAL : -EOPNOTSUPP));
		assert(transfers == prev);
	}
	msg = before;
	drm.unplugged = true;
	assert(loonggpu_dp_aux_transfer(&aux.base, &msg) == -ENODEV);
	assert(!lock_depth && exits == 7);
	lock_depth = 1;
	transfers = 0;
	scripted_ret = -EAGAIN;
	assert(lg200_aux_xfer_locked(&hw, 0, true, 0, 1, bytes) == -ETIMEDOUT);
	assert(transfers == AUX_RETRIES);
	transfers = 0;
	scripted_ret = -EPROTO;
	assert(lg200_aux_xfer_locked(&hw, 0, true, 0, 1, bytes) == -EPROTO);
	assert(transfers == 1);
	transfers = 0;
	scripted_ret = 0;
	assert(!lg200_aux_xfer_locked(&hw, 0, true, 0x200, 16, bytes));
	assert(transfers == 16);
	for (int i = 0; i < 16; i++)
		assert(bytes[i] == i);
	puts("AUX: byte access, replies, bounds, unsupported I2C, unplug, bounded training PASS");
	return 0;
}
