// SPDX-License-Identifier: MIT
/* Actual AUX PM and entry points; scripted MMIO and pthread lock ordering. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define dev_dbg(...) ((void)0)
#define dev_info(...) ((void)0)
#define DRM_WARN(...) ((void)0)
#define AUX_TRANSFER_MAX 16
#define AUX_RETRIES 20
#define AUX_STEP_MS 10
#define AUX_MON0_DONE BIT(1)
#define AUX_MON0_FAIL BIT(0)
#define AUX_ERR_TIMEOUT BIT(0)
#define AUX_ERR_LEN BIT(1)
#define AUX_ERR_REPLY BIT(2)
#define AUX_ERR_NACK BIT(3)
#define AUX_ERR_DEFER_SINK BIT(4)
#define AUX_ERR_I2C_DEFER BIT(7)
#define DP_AUX_NATIVE_WRITE 8
#define DP_AUX_NATIVE_READ 9
#define DP_AUX_NATIVE_REPLY_ACK 0
#define DP_AUX_NATIVE_REPLY_NACK 1
#define DP_AUX_NATIVE_REPLY_DEFER 2
#define LOONGGPU_DC_LINK_EDP 3
#define LOONGGPU_DC_LINK_DP 2
#define LOONGGPU_DC_LINK_HDMI 1
#include "../gpu/loonggpu_dc_reg.h"
struct drm_device { bool unplugged; };
struct drm_dp_aux { pthread_mutex_t hw_mutex; bool powered_down; };
struct drm_dp_aux_msg { u32 address; u8 request, reply; void *buffer; size_t size; };
struct loonggpu_dc_aux {
	struct drm_dp_aux base;
	struct loonggpu_dc_hw *hw;
	struct drm_device *drm;
	u32 link;
};
struct loonggpu_dc_hw {
	const struct loonggpu_dc_regs *regs;
	u32 links;
	u8 link_type[LOONGGPU_DC_MAX_LINKS];
	pthread_mutex_t aux_lock[LOONGGPU_DC_MAX_LINKS];
	bool aux_suspended[LOONGGPU_DC_MAX_LINKS], dp_sink[LOONGGPU_DC_MAX_LINKS];
	u8 dpcd[LOONGGPU_DC_MAX_LINKS][16];
	struct loonggpu_dc_aux aux[LOONGGPU_DC_MAX_LINKS];
	u8 *mmio;
};
struct drm_display_mode { int clock; };
enum drm_mode_status { MODE_OK, MODE_CLOCK_LOW };

static enum drm_mode_status dp_mode_status;
static enum drm_mode_status loonggpu_dc_dp_mode_valid(const struct drm_display_mode *mode)
{
	return dp_mode_status;
}
struct lg200_dp_param { int pixclk_khz; };
static struct loonggpu_dc_hw hw;
static struct drm_device drm;
static struct loonggpu_dc_regs layout;
static u32 mmio[128];
static _Thread_local int held;
static int accesses, starts, train_calls, fail_reg = -1;
static int pattern_results[2], pattern_calls, setup_calls, retry_waits;
static int restore_calls, override_calls, train_lock_balance;
static bool loonggpu_dp_reset_sink;
static int loonggpu_dp_force_lanes;
static atomic_int exits, blocked, closed;
static pthread_mutex_t rendezvous = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool hold_transfer, in_transfer, release_transfer;

static void lock_observed(pthread_mutex_t *lock)
{
	int ret = pthread_mutex_trylock(lock);

	if (ret == EBUSY) {
		atomic_store(&blocked, 1);
		ret = pthread_mutex_lock(lock);
	}
	assert(!ret);
}

static void mutex_lock(pthread_mutex_t *lock)
{
	assert(!held);
	lock_observed(lock);
	held++;
}

static void mutex_unlock(pthread_mutex_t *lock)
{
	assert(held == 1);
	held--;
	assert(!pthread_mutex_unlock(lock));
}

static u32 loonggpu_dc_dp_index(struct loonggpu_dc_hw *h, u32 link)
{
	return h->link_type[link] == LOONGGPU_DC_LINK_DP ? 1 : 0;
}

static void drm_dp_dpcd_set_powered(struct drm_dp_aux *aux, bool powered)
{
	/* Detect reverse aux_lock -> core hw_mutex nesting. */
	assert(!held);
	lock_observed(&aux->hw_mutex);
	if (powered) {
		struct loonggpu_dc_aux *owner = container_of(aux, struct loonggpu_dc_aux, base);
		u32 block = loonggpu_dc_dp_index(owner->hw, owner->link);

		assert(!(mmio[layout.dp[block].sdp_cfg5] & BIT(31)));
		assert(!(mmio[layout.dp[block].sdp_cfg7] & (BIT(31) | BIT(30))));
	}
	aux->powered_down = !powered;
	assert(!pthread_mutex_unlock(&aux->hw_mutex));
}

static bool drm_dev_enter(struct drm_device *dev, int *idx)
{
	*idx = 1;
	return !dev->unplugged;
}

static void drm_dev_exit(int idx)
{
	assert(idx == 1 && !held);
	atomic_fetch_add(&exits, 1);
}

static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *h, u32 reg)
{
	assert(held == 1 && reg < 128);
	accesses++;
	return mmio[reg];
}

static void loonggpu_dc_write32(struct loonggpu_dc_hw *h, u32 reg, u32 value)
{
	assert(held == 1 && reg < 128);
	accesses++;
	if ((int)reg != fail_reg) {
		/* Working hardware does not retain the init write of link bit 31. */
		if (reg == layout.dp[0].link_cfg0 || reg == layout.dp[1].link_cfg0)
			value &= ~BIT(31);
		mmio[reg] = value;
	}
}

static u8 readb(const u8 *addr)
{
	assert(held == 1);
	accesses++;
	return *addr;
}

static void msleep(int ms)
{
	assert(held == 1);
	if (ms == 50)
		retry_waits++;
	if (ms != AUX_STEP_MS)
		return;
	assert(!pthread_mutex_lock(&rendezvous));
	if (hold_transfer) {
		in_transfer = true;
		pthread_cond_broadcast(&changed);
		while (!release_transfer)
			pthread_cond_wait(&changed, &rendezvous);
	}
	assert(!pthread_mutex_unlock(&rendezvous));
}

static void lg200_aux_start(struct loonggpu_dc_hw *h, int link, bool read,
			    u32 addr, u8 len, const u8 *buf)
{
	u32 index = loonggpu_dc_dp_index(h, link);

	assert(held == 1 && !h->aux_suspended[index]);
	starts++;
	mmio[layout.dp[index].aux_monitor[0]] = AUX_MON0_DONE;
	h->mmio[layout.dp[index].aux_monitor[1]] = addr & 0xff;
}

static int lg200_dp_aux_lock(struct loonggpu_dc_hw *h, int link, bool lock)
{
	assert(held == 1);
	assert(train_lock_balance == !lock);
	train_lock_balance += lock ? 1 : -1;
	train_calls++;
	return 0;
}

static int lg200_dp_sink_power_cycle(struct loonggpu_dc_hw *h, int link)
{
	train_calls++;
	return 0;
}

static int lg200_dp_train_setup(struct loonggpu_dc_hw *h, int link,
				struct lg200_dp_param *param)
{
	train_calls++;
	setup_calls++;
	return 0;
}

static int lg200_dp_phy_init(struct loonggpu_dc_hw *h, int link,
			     struct lg200_dp_param *param)
{
	train_calls++;
	return 0;
}

static void lg200_dp_link_init(struct loonggpu_dc_hw *h, int link,
			       struct lg200_dp_param *param,
			       const struct drm_display_mode *mode)
{
	train_calls++;
}

static int lg200_dp_train_patterns(struct loonggpu_dc_hw *h, int link,
				   struct lg200_dp_param *param)
{
	train_calls++;
	assert(pattern_calls < 2);
	return pattern_results[pattern_calls++];
}

static void lg200_dp_restore_boot_link(struct loonggpu_dc_hw *h, int link)
{
	restore_calls++;
	train_calls++;
}

static void lg200_dp_apply_overrides(struct loonggpu_dc_hw *h, int link)
{
	override_calls++;
	train_calls++;
}

#include "aux-pm.inc"

static ssize_t transfer(u32 link)
{
	u8 buf[3] = { 0 };
	struct drm_dp_aux_msg msg = { .address = 0x100, .request = DP_AUX_NATIVE_READ,
		.buffer = buf, .size = sizeof(buf), .reply = 0xff };
	ssize_t ret = loonggpu_dp_aux_transfer(&hw.aux[link].base, &msg);

	if (ret == 3)
		assert(!msg.reply && buf[0] == 0 && buf[1] == 1 && buf[2] == 2);
	else
		assert(ret == -ESHUTDOWN && msg.reply == 0xff && !buf[0] && !buf[1]);
	return ret;
}

static void assert_closed(void)
{
	struct drm_display_mode mode = { .clock = 157250 };
	int before = accesses, old_starts = starts, old_train = train_calls;
	u8 byte = 0xa5;

	for (u32 link = 0; link < 2; link++) {
		u32 index = loonggpu_dc_dp_index(&hw, link);

		assert(hw.aux_suspended[index] && hw.aux[link].base.powered_down);
		assert(transfer(link) == -ESHUTDOWN);
		assert(loonggpu_dc_dp_probe_sink(&hw, link) == -ESHUTDOWN);
		assert(loonggpu_dc_dp_train(&hw, link, &mode) == -ESHUTDOWN);
		mutex_lock(&hw.aux_lock[index]);
		assert(lg200_aux_xfer_once_locked(&hw, link, true, 0, 1, &byte) == -ESHUTDOWN);
		assert(lg200_aux_xfer_locked(&hw, link, true, 0, 1, &byte) == -ESHUTDOWN);
		mutex_unlock(&hw.aux_lock[index]);
	}
	assert(accesses == before && starts == old_starts && train_calls == old_train);
	assert(byte == 0xa5 && !held && !hw.aux[2].base.powered_down);
}

static void *reader(void *arg)
{
	/* DRM owns core hw_mutex while calling the driver's transfer callback. */
	if (arg)
		pthread_mutex_lock(&hw.aux[0].base.hw_mutex);
	assert(transfer(0) == 3);
	if (arg)
		pthread_mutex_unlock(&hw.aux[0].base.hw_mutex);
	return NULL;
}

static void *suspender(void *arg)
{
	loonggpu_dc_dp_aux_suspend(&hw);
	atomic_store(&closed, 1);
	return NULL;
}

static void test_training_retry(void)
{
	struct drm_display_mode mode = { .clock = 157250 };
	const struct { int first, second, result, calls; } cases[] = {
		{ 0, 0, 0, 1 },
		{ -EAGAIN, 0, 0, 2 },
		{ -EAGAIN, -EAGAIN, -EIO, 2 },
		{ -ETIMEDOUT, 0, -ETIMEDOUT, 1 },
		{ -ENXIO, 0, -ENXIO, 1 },
		{ -EPROTO, 0, -EPROTO, 1 },
		{ -EIO, 0, -EIO, 1 },
		{ -EAGAIN, -ETIMEDOUT, -ETIMEDOUT, 2 },
		{ -EAGAIN, -ENXIO, -ENXIO, 2 },
		{ -EAGAIN, -EPROTO, -EPROTO, 2 },
		{ -EAGAIN, -EIO, -EIO, 2 },
	};

	for (int link = 0; link < 2; link++) {
		for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
			pattern_results[0] = cases[i].first;
			pattern_results[1] = cases[i].second;
			pattern_calls = 0;
			setup_calls = 0;
			retry_waits = 0;
			restore_calls = 0;
			override_calls = 0;
			assert(loonggpu_dc_dp_train(&hw, link, &mode) == cases[i].result);
			assert(pattern_calls == cases[i].calls && setup_calls == cases[i].calls);
			assert(retry_waits == cases[i].calls - 1);
			assert(restore_calls == !!cases[i].result);
			assert(override_calls == !cases[i].result);
			assert(!held && !train_lock_balance);
		}
	}
}

int main(void)
{
	pthread_t read_thread, suspend_thread;
	struct drm_display_mode mode = { .clock = 157250 };

	hw.regs = &layout;
	hw.links = 3;
	hw.mmio = (u8 *)mmio;
	/* Reverse firmware order to exercise logical-link / physical-block mapping. */
	hw.link_type[0] = LOONGGPU_DC_LINK_DP;
	hw.link_type[1] = LOONGGPU_DC_LINK_EDP;
	hw.link_type[2] = LOONGGPU_DC_LINK_HDMI;
	for (int i = 0; i < LOONGGPU_DC_MAX_LINKS; i++) {
		pthread_mutex_init(&hw.aux_lock[i], NULL);
		pthread_mutex_init(&hw.aux[i].base.hw_mutex, NULL);
		hw.aux[i].hw = &hw;
		hw.aux[i].drm = &drm;
		hw.aux[i].link = i;
	}
	for (int i = 0; i < 2; i++) {
		layout.dp[i].link_cfg0 = i * 32;
		layout.dp[i].aux_channel[0] = i * 32 + 1;
		layout.dp[i].aux_channel[8] = i * 32 + 2;
		layout.dp[i].aux_channel[9] = i * 32 + 3;
		layout.dp[i].aux_monitor[0] = i * 32 + 4;
		layout.dp[i].aux_monitor[1] = 300 + i;
		layout.dp[i].sdp_cfg5 = i * 32 + 5;
		layout.dp[i].sdp_cfg7 = i * 32 + 6;
	}
	dp_mode_status = MODE_CLOCK_LOW;
	assert(loonggpu_dc_dp_train(&hw, 0, &mode) == -EINVAL);
	assert(!accesses && !starts && !train_calls && !held);
	dp_mode_status = MODE_OK;
	loonggpu_dc_dp_aux_suspend(NULL);
	assert(!loonggpu_dc_dp_aux_resume(NULL));
	for (int cycle = 0; cycle < 3; cycle++) {
		loonggpu_dc_dp_aux_suspend(&hw);
		loonggpu_dc_dp_aux_suspend(&hw);
		assert_closed();
		memset(mmio, 0, sizeof(mmio));
		/* Firmware may re-enable audio; retain every unrelated SDP field. */
		for (int block = 0; block < 2; block++) {
			mmio[layout.dp[block].sdp_cfg5] = 0xdeadbeef ^ (cycle + block);
			mmio[layout.dp[block].sdp_cfg7] = 0xfedcba98 ^ (cycle + block);
		}
		assert(!loonggpu_dc_dp_aux_resume(&hw));
		for (int block = 0; block < 2; block++) {
			assert(mmio[layout.dp[block].sdp_cfg5] ==
			       (0x5eadbeefU ^ (cycle + block)));
			assert(mmio[layout.dp[block].sdp_cfg7] ==
			       (0x3edcba98U ^ (cycle + block)));
		}
		for (int link = 0; link < 2; link++) {
			assert(!hw.aux[link].base.powered_down);
			assert(transfer(link) == 3);
			assert(!loonggpu_dc_dp_probe_sink(&hw, link));
		}
	}
	for (int block = 0; block < 2; block++) {
		for (int field = 0; field < 4; field++) {
			loonggpu_dc_dp_aux_suspend(&hw);
			memset(mmio, 0, sizeof(mmio));
			fail_reg = block * 32 + field;
			assert(loonggpu_dc_dp_aux_resume(&hw) == -EIO);
			assert_closed();
			fail_reg = -1;
			assert(!loonggpu_dc_dp_aux_resume(&hw));
		}
	}
	/* Check both DRM-core clients and direct/internal AUX users. */
	for (int core = 0; core < 2; core++) {
		hold_transfer = true;
		in_transfer = release_transfer = false;
		atomic_store(&blocked, 0);
		atomic_store(&closed, 0);
		assert(!pthread_create(&read_thread, NULL, reader, core ? &hw : NULL));
		pthread_mutex_lock(&rendezvous);
		while (!in_transfer)
			pthread_cond_wait(&changed, &rendezvous);
		assert(!pthread_create(&suspend_thread, NULL, suspender, NULL));
		while (!atomic_load(&blocked) && !atomic_load(&closed))
			sched_yield();
		assert(atomic_load(&blocked) && !atomic_load(&closed));
		release_transfer = true;
		pthread_cond_broadcast(&changed);
		pthread_mutex_unlock(&rendezvous);
		assert(!pthread_join(read_thread, NULL));
		assert(!pthread_join(suspend_thread, NULL));
		assert(atomic_load(&closed));
		hold_transfer = false;
		assert_closed();
		assert(!loonggpu_dc_dp_aux_resume(&hw) && transfer(0) == 3);
	}
	test_training_retry();
	puts("AUX PM: closed access, mapping, restore failures, retry and in-flight drain PASS");
	return 0;
}
