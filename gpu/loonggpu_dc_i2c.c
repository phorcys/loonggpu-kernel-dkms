// SPDX-License-Identifier: MIT
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/slab.h>

#include "loonggpu_dc_hw.h"
#include "loonggpu_dc_i2c.h"

/* Register offsets inside the DC I2C block (16 bytes per controller). */
#define DC_I2C_PRER_LO		0x0
#define DC_I2C_PRER_HI		0x1
#define DC_I2C_CTR		0x2
#define DC_I2C_TXR		0x3
#define DC_I2C_RXR		0x3
#define DC_I2C_CR		0x4
#define DC_I2C_SR		0x4

#define CTR_EN			0x80
#define CR_START		0x81
#define CR_STOP			0x41
#define CR_READ			0x21
#define CR_WRITE		0x11
#define CR_ACK			0x08
#define CR_IACK			0x01
#define SR_NOACK		0x80
#define SR_BUSY			0x40
#define SR_TIP			0x02
#define SR_IF			0x01

struct loonggpu_dc_i2c {
	struct i2c_adapter adapter;
	void __iomem *base;
	unsigned long deadline;	/* whole-transfer budget, set per xfer */
};

/* Wait budget for one register handshake, bounded by the transfer budget. */
static unsigned long lg200_i2c_step_timeout(struct loonggpu_dc_i2c *i2c,
					    unsigned long fallback_ms)
{
	unsigned long now = jiffies;
	unsigned long step = now + msecs_to_jiffies(fallback_ms);

	if (time_after_eq(now, i2c->deadline))
		return now;	/* already expired: caller times out immediately */

	/* Absolute jiffies values must be compared across unsigned wrap. */
	return time_before(step, i2c->deadline) ? step : i2c->deadline;
}

static int lg200_i2c_wait_complete(struct loonggpu_dc_i2c *i2c)
{
	unsigned long timeout = lg200_i2c_step_timeout(i2c, 10);

	while (time_before(jiffies, timeout)) {
		u8 sr = readb(i2c->base + DC_I2C_SR);

		/*
		 * Commands clear IF through IACK. TIP can still be clear before
		 * the new command starts, with RXACK left over from an old byte.
		 * Wait for completion as the reference interrupt path does.
		 */
		if ((sr & SR_IF) && !(sr & SR_TIP))
			return sr;
		usleep_range(50, 100);
	}

	return -ETIMEDOUT;
}

static int lg200_i2c_start(struct loonggpu_dc_i2c *i2c, struct i2c_msg *msg,
			   u8 *status)
{
	u8 addr = (msg->addr & 0x7f) << 1;
	int sr;

	addr |= (msg->flags & I2C_M_RD) ? 1 : 0;
	writeb(addr, i2c->base + DC_I2C_TXR);
	writeb(CR_START | CR_WRITE, i2c->base + DC_I2C_CR);

	sr = lg200_i2c_wait_complete(i2c);
	if (sr < 0)
		return sr;
	*status = (u8)sr;

	return 0;
}

static int lg200_i2c_stop(struct loonggpu_dc_i2c *i2c)
{
	unsigned long timeout = lg200_i2c_step_timeout(i2c, 10);

	writeb(CR_STOP, i2c->base + DC_I2C_CR);
	/* Always request STOP, but do not renew an exhausted transfer budget. */
	while (time_before(jiffies, timeout)) {
		u8 sr = readb(i2c->base + DC_I2C_SR);

		if ((sr & SR_IF) && !(sr & (SR_BUSY | SR_TIP)))
			return 0;
		usleep_range(50, 100);
	}

	return -ETIMEDOUT;
}

static int lg200_i2c_xfer_msg(struct loonggpu_dc_i2c *i2c, struct i2c_msg *msg)
{
	int i, ret;
	u8 status = 0;

	ret = lg200_i2c_start(i2c, msg, &status);
	if (ret) {
		lg200_i2c_stop(i2c);
		return ret;
	}
	if (status & SR_NOACK) {
		lg200_i2c_stop(i2c);
		return -ENXIO;
	}

	if (msg->flags & I2C_M_RD) {
		for (i = 0; i < msg->len; i++) {
			u8 cr = CR_READ;

			if (i == msg->len - 1)
				cr |= CR_ACK;
			writeb(cr, i2c->base + DC_I2C_CR);
			ret = lg200_i2c_wait_complete(i2c);
			if (ret < 0) {
				return lg200_i2c_stop(i2c) ? -ETIMEDOUT : ret;
			}
			/* The master sends ACK/NACK after receiving a byte. */
			msg->buf[i] = readb(i2c->base + DC_I2C_RXR);
		}
	} else {
		for (i = 0; i < msg->len; i++) {
			writeb(msg->buf[i], i2c->base + DC_I2C_TXR);
			writeb(CR_WRITE, i2c->base + DC_I2C_CR);
			ret = lg200_i2c_wait_complete(i2c);
			if (ret < 0)
				return lg200_i2c_stop(i2c) ? -ETIMEDOUT : ret;
			if (ret & SR_NOACK)
				return lg200_i2c_stop(i2c) ? -ETIMEDOUT : -ENXIO;
		}
	}

	/* The next message starts with a repeated START, not STOP/START. */
	return 0;
}

static int loonggpu_dc_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
				int num)
{
	struct loonggpu_dc_i2c *i2c = i2c_get_adapdata(adap);
	int i, ret;

	/* Validate every message before issuing even the first START. */
	for (i = 0; i < num; i++) {
		/* DMA_SAFE describes the buffer, not the wire protocol. */
		if (msgs[i].flags & ~(I2C_M_RD | I2C_M_DMA_SAFE))
			return -EOPNOTSUPP;
		if (msgs[i].addr > 0x7f)
			return -EINVAL;
	}

	/* A DDC/EDID read is one transfer; cap the whole exchange instead of
	 * letting each byte of a 128-byte EDID spend its own timeout. */
	i2c->deadline = jiffies + msecs_to_jiffies(500);

	for (i = 0; i < num; i++) {
		ret = lg200_i2c_xfer_msg(i2c, &msgs[i]);
		if (ret) {
			dev_dbg(&adap->dev,
				"DDC message %d addr %#x flags %#x len %u failed: %d\n",
				i, msgs[i].addr, msgs[i].flags, msgs[i].len, ret);
			return ret;
		}
	}

	ret = lg200_i2c_stop(i2c);
	return ret ? ret : num;
}

static u32 loonggpu_dc_i2c_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_adapter_quirks loonggpu_dc_i2c_quirks = {
	.flags = I2C_AQ_NO_ZERO_LEN,
};

static const struct i2c_algorithm loonggpu_dc_i2c_algo = {
	.master_xfer = loonggpu_dc_i2c_xfer,
	.functionality = loonggpu_dc_i2c_func,
};

/* Caller owns the bus lock, or the adapter has not been registered yet. */
static int loonggpu_dc_i2c_hw_init(struct loonggpu_dc_i2c *i2c)
{
	void __iomem *base = i2c->base;

	/* Existing LG200 sequence: disable, program both divisors, enable. */
	writeb(0, base + DC_I2C_CTR);
	writeb(10, base + DC_I2C_PRER_LO);
	writeb(10, base + DC_I2C_PRER_HI);
	writeb(CTR_EN, base + DC_I2C_CTR);

	if (readb(base + DC_I2C_CTR) != CTR_EN ||
	    readb(base + DC_I2C_PRER_LO) != 10 ||
	    readb(base + DC_I2C_PRER_HI) != 10) {
		writeb(0, base + DC_I2C_CTR);
		return -EIO;
	}
	return 0;
}

void loonggpu_dc_i2c_suspend(struct loonggpu_dc_i2c *i2c)
{
	if (i2c)
		i2c_mark_adapter_suspended(&i2c->adapter);
}

int loonggpu_dc_i2c_resume(struct loonggpu_dc_i2c *i2c)
{
	int ret;

	if (!i2c)
		return 0;
	/* Keep transfers rejected until all register writes have completed. */
	i2c_mark_adapter_suspended(&i2c->adapter);
	i2c_lock_bus(&i2c->adapter, I2C_LOCK_ROOT_ADAPTER);
	ret = loonggpu_dc_i2c_hw_init(i2c);
	i2c_unlock_bus(&i2c->adapter, I2C_LOCK_ROOT_ADAPTER);
	if (!ret)
		i2c_mark_adapter_resumed(&i2c->adapter);
	return ret;
}

struct loonggpu_dc_i2c *loonggpu_dc_i2c_create(struct loonggpu_dc_hw *hw,
					       void __iomem *base)
{
	struct loonggpu_dc_i2c *i2c;
	int ret;

	i2c = kzalloc(sizeof(*i2c), GFP_KERNEL);
	if (!i2c)
		return NULL;

	i2c->base = base;
	i2c->adapter.owner = THIS_MODULE;
	i2c->adapter.algo = &loonggpu_dc_i2c_algo;
	i2c->adapter.quirks = &loonggpu_dc_i2c_quirks;
	i2c->adapter.dev.parent = hw->pdev ? &hw->pdev->dev : NULL;
	i2c->adapter.retries = 3;
	i2c->adapter.timeout = msecs_to_jiffies(100);
	snprintf(i2c->adapter.name, sizeof(i2c->adapter.name), "loonggpu-ddc");
	i2c_set_adapdata(&i2c->adapter, i2c);

	ret = loonggpu_dc_i2c_hw_init(i2c);
	if (ret) {
		kfree(i2c);
		return NULL;
	}

	ret = i2c_add_adapter(&i2c->adapter);
	if (ret) {
		kfree(i2c);
		return NULL;
	}

	return i2c;
}

void loonggpu_dc_i2c_destroy(struct loonggpu_dc_i2c *i2c)
{
	if (!i2c)
		return;

	i2c_del_adapter(&i2c->adapter);
	kfree(i2c);
}

struct i2c_adapter *loonggpu_dc_i2c_adapter(struct loonggpu_dc_i2c *i2c)
{
	return i2c ? &i2c->adapter : NULL;
}
