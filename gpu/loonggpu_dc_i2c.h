/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_DC_I2C_H_
#define _LOONGGPU_DC_I2C_H_

#include <linux/i2c.h>
#include <linux/types.h>

struct loonggpu_dc_hw;
struct loonggpu_dc_i2c;

struct loonggpu_dc_i2c *loonggpu_dc_i2c_create(struct loonggpu_dc_hw *hw,
					       void __iomem *base);
void loonggpu_dc_i2c_suspend(struct loonggpu_dc_i2c *i2c);
int loonggpu_dc_i2c_resume(struct loonggpu_dc_i2c *i2c);
void loonggpu_dc_i2c_destroy(struct loonggpu_dc_i2c *i2c);
struct i2c_adapter *loonggpu_dc_i2c_adapter(struct loonggpu_dc_i2c *i2c);

#endif
