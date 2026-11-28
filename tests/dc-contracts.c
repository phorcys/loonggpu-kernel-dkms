// SPDX-License-Identifier: MIT
/* Scripted transport; the functions under test are extracted from gpu/. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
enum drm_mode_status { MODE_OK, MODE_CLOCK_LOW, MODE_CLOCK_HIGH };

struct drm_display_mode { int clock; };
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DIV_ROUND_UP(a, b) (((a) + (b) - 1) / (b))
#define dev_info(...) ((void)0)
#define dev_dbg(...) ((void)0)
#define DRM_INFO(...) ((void)0)
#define DP_DPCD_REV_11 0x11
#define DP_MAX_LANE_COUNT_MASK 0x1f
#define DP_SET_POWER 0x600
#define DP_SET_POWER_MASK 3
#define DP_SET_POWER_D0 1
#define DP_SET_POWER_D3 2
static u32 roundup_pow_of_two(u32 x) { return 1u << (32 - __builtin_clz(x - 1)); }
static int ilog2(u32 x) { return 31 - __builtin_clz(x); }
static int delayed_ms;
static void msleep(int ms) { delayed_ms += ms; }

static void usleep_range(int min_us, int max_us)
{
	assert(min_us == 10000 && max_us == 11000);
}

struct loonggpu_dc_hw {
	void *pdev;
	struct { bool valid; u32 link_cfg1, phy_cfg0; } boot_link[2];
};
static u8 caps[3];
static u8 power_value;
static unsigned int power_reads, power_writes;
static int loonggpu_dp_force_lanes, loonggpu_dp_force_rate, fail_addr = -1;
static int aux_error = -EIO;
static void lg200_dp_aux_power_on(struct loonggpu_dc_hw *hw, int link) {}
static int lg200_aux_xfer_locked(struct loonggpu_dc_hw *hw, int link, bool read,
				 u32 addr, u8 len, u8 *buf)
{
	if ((int)addr == fail_addr) {
		assert(aux_error < 0);
		return aux_error;
	}
	if (addr == DP_SET_POWER) {
		assert(caps[0] >= 0x11);
		if (read) {
			power_reads++;
			*buf = power_value;
		} else {
			power_writes++;
			assert((*buf & 0xfc) == (power_value & 0xfc));
			power_value = *buf;
		}
		return 0;
	}
	if (read)
		*buf = addr < sizeof(caps) ? caps[addr] : 1;
	return 0;
}
#include "dp.inc"

#define I2C_M_RD 1
#define I2C_M_DMA_SAFE 0x0200
static unsigned long jiffies;
#define msecs_to_jiffies(x) (x)
struct i2c_msg { unsigned short addr, flags, len; u8 *buf; };
struct loonggpu_dc_i2c { u8 *base; unsigned long deadline; };
struct i2c_adapter { struct loonggpu_dc_i2c *data; };
static struct loonggpu_dc_i2c *i2c_get_adapdata(struct i2c_adapter *a) { return a->data; }
static u8 regs[16], commands[64];
static int command_count, idle_count, idle_fail, stop_count, stop_error, nack_at;
static void writeb(u8 v, u8 *addr)
{
	*addr = v;
	if (addr == regs + 4)
		commands[command_count++] = v;
}
static u8 readb(u8 *addr) { return 0x5a; }
static int lg200_i2c_wait_complete(struct loonggpu_dc_i2c *i2c)
{
	idle_count++;
	if (idle_count == idle_fail)
		return -ETIMEDOUT;
	return idle_count == nack_at ? 0x80 : 0;
}
static int lg200_i2c_stop(struct loonggpu_dc_i2c *i2c)
{
	stop_count++;
	writeb(0x41, i2c->base + 4);
	return stop_error;
}
#include "i2c.inc"

static void test_dp(void)
{
	struct loonggpu_dc_hw hw = { .boot_link = {{true, 0x10a, 0x1300}} };
	struct lg200_dp_param p;
	struct drm_display_mode mode;
	const struct { int clock; enum drm_mode_status status; } clocks[] = {
		{ 0, MODE_CLOCK_LOW }, { -1, MODE_CLOCK_LOW }, { 1, MODE_CLOCK_LOW },
		{ 10546, MODE_CLOCK_LOW }, { 10547, MODE_OK }, { 25175, MODE_OK },
		{ 157250, MODE_OK }, { 360000, MODE_OK }, { 360001, MODE_CLOCK_HIGH },
		{ INT32_MAX, MODE_CLOCK_HIGH },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(clocks); i++) {
		mode.clock = clocks[i].clock;
		assert(loonggpu_dc_dp_mode_valid(&mode) == clocks[i].status);
	}

	/* Independent 8b/10b RGB888 payload oracle at each supported tuple. */
	for (unsigned int rate = 6; rate <= 10; rate++) {
		for (unsigned int lanes = 1; lanes <= 4; lanes *= 2) {
			/* Rate 7 has no source tuple: its best available rate is 6. */
			unsigned int source_rate = rate == 7 ? 6 : rate;
			int limit = source_rate * 27000 * lanes / 3;
			u8 sink[3] = { 0x12, rate, lanes | 0x80 };

			for (int delta = -1; delta <= 1; delta++) {
				mode.clock = limit + delta;
				assert(loonggpu_dc_dp_sink_mode_valid(&mode, sink) ==
				       (delta > 0 ? MODE_CLOCK_HIGH : MODE_OK));
			}
		}
	}
	{
		u8 sink[3] = { 0x12, 0x0a, 0x81 };

		mode.clock = 148500; /* 1080p fits the source, not one HBR lane. */
		assert(loonggpu_dc_dp_mode_valid(&mode) == MODE_OK);
		assert(loonggpu_dc_dp_sink_mode_valid(&mode, sink) == MODE_CLOCK_HIGH);
		sink[2] = 0x82;
		assert(loonggpu_dc_dp_sink_mode_valid(&mode, sink) == MODE_OK);
		sink[1] = 0x14; sink[2] = 0x84; /* Faster sink cannot widen source. */
		mode.clock = 360001;
		assert(loonggpu_dc_dp_sink_mode_valid(&mode, sink) == MODE_CLOCK_HIGH);
		mode.clock = 0;
		assert(loonggpu_dc_dp_sink_mode_valid(&mode, sink) == MODE_CLOCK_LOW);
		mode.clock = 25175;
		sink[1] = 0;
		assert(loonggpu_dc_dp_sink_mode_valid(&mode, sink) == MODE_CLOCK_HIGH);
		sink[1] = 0x0a; sink[2] = 0x80;
		assert(loonggpu_dc_dp_sink_mode_valid(&mode, sink) == MODE_CLOCK_HIGH);
	}

	caps[0] = 0x12; caps[1] = 0x0a; caps[2] = 4;
	p.pixclk_khz = 157250;
	assert(!lg200_dp_train_setup(&hw, 0, &p));
	assert(p.link_rate == 0x0a && p.link_lanes == 2 && p.phy_lanes == 1);
	assert(p.phy_rate == DP_PHY_2P7G);
	p.pixclk_khz = 200000;
	assert(!lg200_dp_train_setup(&hw, 0, &p));
	assert(p.link_lanes == 4 && p.phy_lanes == 2); /* never three lanes */
	p.pixclk_khz = 90000;
	assert(!lg200_dp_train_setup(&hw, 0, &p) && p.link_lanes == 1);
	p.pixclk_khz = 90001;
	assert(!lg200_dp_train_setup(&hw, 0, &p) && p.link_lanes == 2);
	loonggpu_dp_force_lanes = 4; loonggpu_dp_force_rate = 6;
	p.pixclk_khz = 157250;
	assert(!lg200_dp_train_setup(&hw, 0, &p));
	assert(p.link_lanes == 4 && p.phy_lanes == 2 && p.phy_rate == DP_PHY_1P62G);
	loonggpu_dp_force_lanes = 1;
	assert(lg200_dp_train_setup(&hw, 0, &p) == -ENOSPC);
	loonggpu_dp_force_lanes = 3;
	assert(lg200_dp_train_setup(&hw, 0, &p) == -EINVAL);
	loonggpu_dp_force_lanes = loonggpu_dp_force_rate = 0;
	caps[2] = 1;
	p.pixclk_khz = 100000;
	assert(lg200_dp_train_setup(&hw, 0, &p) == -ENOSPC);
	caps[2] = 4;
	p.pixclk_khz = 360001;
	assert(lg200_dp_train_setup(&hw, 0, &p) == -ENOSPC);
	fail_addr = 1;
	assert(lg200_dp_train_setup(&hw, 0, &p) == -EIO);
	fail_addr = -1;
	/* Revision 1.0 never touches the unavailable SET_POWER register. */
	p.pixclk_khz = 157250;
	caps[0] = 0x10;
	power_reads = 0;
	power_writes = 0;
	assert(!lg200_dp_train_setup(&hw, 0, &p));
	assert(!power_reads && !power_writes);
	delayed_ms = 0;
	assert(lg200_dp_sink_power_cycle(&hw, 0) == -EOPNOTSUPP);
	assert(!power_reads && !power_writes && !delayed_ms);
	caps[0] = 0x12;
	power_value = 0xa2;
	assert(!lg200_dp_train_setup(&hw, 0, &p));
	assert(power_value == 0xa1 && power_writes == 1);
	delayed_ms = 0;
	assert(!lg200_dp_sink_power_cycle(&hw, 0));
	assert(power_value == 0xa1 && power_writes == 3 && delayed_ms == 2500);
	fail_addr = DP_SET_POWER;
	assert(lg200_dp_train_setup(&hw, 0, &p) == -EIO);
	assert(lg200_dp_sink_power_cycle(&hw, 0) == -EIO);
	assert(power_writes == 3);
	fail_addr = 0;
	assert(lg200_dp_train_setup(&hw, 0, &p) == -EIO);
	assert(lg200_dp_sink_power_cycle(&hw, 0) == -EIO);
	for (int addr = 0; addr < 3; addr++) {
		const int errors[] = { -ETIMEDOUT, -ENXIO, -EPROTO };

		fail_addr = addr;
		for (unsigned int i = 0; i < ARRAY_SIZE(errors); i++) {
			aux_error = errors[i];
			assert(lg200_dp_train_setup(&hw, 0, &p) == errors[i]);
		}
	}
	aux_error = -EIO;
	fail_addr = -1;
	puts("DP: lane promotion, PHY agreement, overrides, payload bounds, AUX error PASS");
}

static void reset_i2c(void)
{
	command_count = idle_count = idle_fail = stop_count = stop_error = nack_at = 0;
}

static void test_i2c(void)
{
	struct loonggpu_dc_i2c bus = { .base = regs };
	struct i2c_adapter a = { &bus };
	u8 offset = 0, data[2];
	struct i2c_msg msgs[] = { {0x50, 0, 1, &offset}, {0x50, I2C_M_RD, 2, data} };
	const u8 expected[] = {CR_START | CR_WRITE, CR_WRITE,
		CR_START | CR_WRITE, CR_READ, CR_READ | CR_ACK, CR_STOP};

	reset_i2c();
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == 2);
	assert(stop_count == 1 && command_count == sizeof(expected));
	assert(!memcmp(commands, expected, sizeof(expected)));
	assert(data[0] == 0x5a && data[1] == 0x5a);
	reset_i2c(); idle_fail = 1;
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == -ETIMEDOUT && stop_count == 1);
	reset_i2c(); nack_at = 1;
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == -ENXIO && stop_count == 1);
	reset_i2c(); idle_fail = 4;
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == -ETIMEDOUT && stop_count == 1);
	reset_i2c(); nack_at = 2; /* data write rejected by slave */
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == -ENXIO && stop_count == 1);
	reset_i2c(); nack_at = 5; /* master NACK on final read is successful */
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == 2 && stop_count == 1);
	reset_i2c(); stop_error = -ETIMEDOUT;
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == -ETIMEDOUT);
	puts("I2C: repeated START, final NACK/STOP, timeout/NACK cleanup PASS");
}

static void test_i2c_requests(void)
{
	struct loonggpu_dc_i2c bus = { .base = regs };
	struct i2c_adapter a = { &bus };
	u8 offset = 0, data = 0xa5;
	struct i2c_msg msgs[] = {
		{0x50, I2C_M_DMA_SAFE, 1, &offset},
		{0x50, I2C_M_RD | I2C_M_DMA_SAFE, 1, &data},
	};
	unsigned int bit, index;

	reset_i2c();
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == 2);
	assert(data == 0x5a && stop_count == 1);
	/* Reject the whole transfer even when only the last message is bad. */
	for (index = 0; index < ARRAY_SIZE(msgs); index++) {
		unsigned short flags = msgs[index].flags;

		for (bit = 1; bit <= 0x8000; bit <<= 1) {
			if (bit & (I2C_M_RD | I2C_M_DMA_SAFE))
				continue;
			reset_i2c();
			data = 0xa5;
			msgs[index].flags = flags | bit;
			assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == -EOPNOTSUPP);
			assert(!command_count && !idle_count && !stop_count);
			assert(data == 0xa5 && offset == 0);
		}
		msgs[index].flags = flags;
		reset_i2c();
		msgs[index].addr = 0x150;
		assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == -EINVAL);
		assert(!command_count && !idle_count && !stop_count);
		msgs[index].addr = 0x50;
	}
	/* The complete seven-bit address field is valid at this layer. */
	msgs[0].addr = 0;
	msgs[1].addr = 0x7f;
	reset_i2c();
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == 2);
	msgs[1].addr = 0x80;
	reset_i2c();
	assert(loonggpu_dc_i2c_xfer(&a, msgs, 2) == -EINVAL);
	assert(!command_count && !idle_count && !stop_count);
	puts("I2C: DMA-safe buffers, flags/address rejection before bus activity PASS");
}

int main(void)
{
	test_dp();
	test_i2c();
	test_i2c_requests();
	return 0;
}
