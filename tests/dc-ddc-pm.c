// SPDX-License-Identifier: MIT
/* Actual DDC suspend/restore functions, with I2C core locking and MMIO shims. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#define __iomem
#define I2C_LOCK_ROOT_ADAPTER 2
#define LG200_HDMI_IFACE 0
#define LOONGGPU_DC_LINK_HDMI 1
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
struct i2c_adapter { bool locked, suspended; unsigned int id; };
struct loonggpu_dc_i2c { struct i2c_adapter adapter; u8 *base; };
struct loonggpu_dc_hw;
struct loonggpu_dc_backend_ops {
	int (*ddc_resume)(struct loonggpu_dc_hw *hw, u32 link);
};
struct loonggpu_dc_regs { struct { u32 ctrl, zoneidle; } hdmi[1]; };
struct loonggpu_dc_hw {
	const struct loonggpu_dc_backend_ops *ops;
	const struct loonggpu_dc_regs *regs;
	u32 links, link_type[2];
	struct loonggpu_dc_i2c *ddc[2];
};
static struct loonggpu_dc_i2c buses[2];
static u8 registers[2][8];
static u32 hdmi[2];
static int fail_bus = -1, fail_reg = -1;
static bool fail_route;
static unsigned int phase[2], reads[2], route_writes, unlocks;

static void i2c_lock_bus(struct i2c_adapter *adap, unsigned int flags)
{
	assert(flags == I2C_LOCK_ROOT_ADAPTER && !adap->locked);
	adap->locked = true;
}
static void i2c_unlock_bus(struct i2c_adapter *adap, unsigned int flags)
{
	assert(flags == I2C_LOCK_ROOT_ADAPTER && adap->locked);
	adap->locked = false;
	unlocks++;
}
static void i2c_mark_adapter_suspended(struct i2c_adapter *adap)
{
	i2c_lock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
	adap->suspended = true;
	i2c_unlock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
}
static void i2c_mark_adapter_resumed(struct i2c_adapter *adap)
{
	assert(phase[adap->id] == 4 && reads[adap->id] == 3);
	assert(hdmi[0] == 0x382 && hdmi[1] == 0x00400040);
	i2c_lock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
	adap->suspended = false;
	i2c_unlock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
}
static unsigned int address_bus(void *address, unsigned int *reg)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(buses); i++) {
		uintptr_t offset = (uintptr_t)address - (uintptr_t)registers[i];

		if (offset < sizeof(registers[i])) {
			assert(buses[i].adapter.locked && buses[i].adapter.suspended);
			*reg = offset;
			return i;
		}
	}
	assert(false);
	return 0;
}
static void writeb(u8 value, void *address)
{
	unsigned int reg, id = address_bus(address, &reg);

	if (reg == 2 && !value) {
		phase[id] = 1;
		reads[id] = 0;
	} else if (phase[id] == 1) {
		assert(reg == 0 && value == 10);
		phase[id]++;
	} else if (phase[id] == 2) {
		assert(reg == 1 && value == 10);
		phase[id]++;
	} else {
		assert(phase[id] == 3 && reg == 2 && value == 0x80);
		phase[id]++;
	}
	registers[id][reg] = value;
}
static u8 readb(void *address)
{
	unsigned int reg, id = address_bus(address, &reg);

	assert(phase[id] == 4);
	reads[id]++;
	return registers[id][reg] ^ (id == (unsigned int)fail_bus &&
				    reg == (unsigned int)fail_reg);
}
static void loonggpu_dc_write32(struct loonggpu_dc_hw *hw, u32 reg, u32 value)
{
	/* All adapters must be closed before routing can change. */
	for (u32 i = 0; i < hw->links; i++)
		if (hw->ddc[i])
			assert(hw->ddc[i]->adapter.suspended || route_writes >= 2);
	assert(reg < ARRAY_SIZE(hdmi));
	hdmi[reg] = value;
	route_writes++;
}
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	return hdmi[reg] & ~(fail_route && !reg ? BIT(8) : 0);
}
#include "ddc-pm.inc"

int main(void)
{
	const struct loonggpu_dc_backend_ops ops = {.ddc_resume = lg200_dc_ddc_resume};
	const struct loonggpu_dc_regs regs = {.hdmi = {{0, 1}}};
	struct loonggpu_dc_hw hw = {
		.ops = &ops, .regs = &regs, .links = 2,
		.link_type = {LOONGGPU_DC_LINK_HDMI, LOONGGPU_DC_LINK_HDMI},
		.ddc = {&buses[0], &buses[1]},
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(buses); i++) {
		buses[i].base = registers[i];
		buses[i].adapter.id = i;
	}
	loonggpu_dc_ddc_suspend(NULL);
	assert(!loonggpu_dc_ddc_resume(NULL));
	assert(!loonggpu_dc_i2c_resume(NULL));
	for (unsigned int cycle = 0; cycle < 3; cycle++) {
		loonggpu_dc_ddc_suspend(&hw);
		assert(buses[0].adapter.suspended && buses[1].adapter.suspended);
		memset(registers, 0, sizeof(registers));
		memset(hdmi, 0, sizeof(hdmi));
		route_writes = 0;
		assert(!loonggpu_dc_ddc_resume(&hw));
		assert(!buses[0].adapter.suspended && !buses[1].adapter.suspended);
		assert(route_writes == 4 && !buses[0].adapter.locked && !buses[1].adapter.locked);
	}
	/* Each lost config field keeps every adapter closed; retry is possible. */
	for (fail_bus = 0; fail_bus < 2; fail_bus++) {
		for (fail_reg = 0; fail_reg < 3; fail_reg++) {
			route_writes = 0;
			assert(loonggpu_dc_ddc_resume(&hw) == -EIO);
			assert(buses[0].adapter.suspended && buses[1].adapter.suspended);
			assert(!registers[fail_bus][2]);
		}
	}
	fail_bus = fail_reg = -1;
	assert(!loonggpu_dc_ddc_resume(&hw));
	fail_route = true;
	assert(loonggpu_dc_ddc_resume(&hw) == -EIO);
	assert(buses[0].adapter.suspended && buses[1].adapter.suspended);
	fail_route = false;
	assert(!loonggpu_dc_ddc_resume(&hw));
	hw.ops = NULL;
	assert(loonggpu_dc_ddc_resume(&hw) == -EOPNOTSUPP);
	assert(buses[0].adapter.suspended && buses[1].adapter.suspended);
	hw.ddc[0] = hw.ddc[1] = NULL;
	assert(!loonggpu_dc_ddc_resume(&hw));
	assert(unlocks && lg200_dc_ddc_resume(&hw, 2) == -EINVAL);
	puts("DDC PM: blocked transfers, routing, lost config, failed restore and retry PASS");
	return 0;
}
