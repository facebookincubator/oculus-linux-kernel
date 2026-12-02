// SPDX-License-Identifier: GPL+
/*
 * Copyright (c) 2019 The Linux Foundation. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regmap.h>

#include "mfi_i2c_common.h"
#include "mfi_i2c_driver.h"

struct mfi_priv {
	struct i2c_client *i2c;
	struct device *dev;
	struct i2c_adapter *adapter;
	unsigned short addr;
};

static struct mfi_priv *cdata;

/*
 * The MFi coprocessor enters low-power sleep when idle. The first I2C
 * transaction after idle is consumed waking the chip and returns -ENOTCONN
 * (address NACK); the following transaction succeeds. Wrap i2c_transfer()
 * so this expected wake-NACK (and any transient bus error) is absorbed by
 * re-issuing the transfer with a short settle delay, and callers never see
 * it. The delay is a sleeping wait (process context), not a busy-wait.
 */
#define MFI_XFER_ATTEMPTS	5
#define MFI_WAKE_DELAY_US	2000

static int mfi_xfer(struct i2c_msg *msgs, int num)
{
	int ret = -ENODEV, attempt;

	for (attempt = 1; attempt <= MFI_XFER_ATTEMPTS; attempt++) {
		ret = i2c_transfer(cdata->adapter, msgs, num);
		if (ret >= 0)
			return ret;

		/* expected CP wake-NACK on first access after idle; retry */
		dev_dbg(cdata->dev, "i2c xfer attempt %d/%d failed (%d), retrying\n",
			attempt, MFI_XFER_ATTEMPTS, ret);
		if (attempt < MFI_XFER_ATTEMPTS)
			usleep_range(MFI_WAKE_DELAY_US, 2 * MFI_WAKE_DELAY_US);
	}

	return ret;
}

int mfi_write(u8 reg, const void *buffer, unsigned int len)
{
	struct i2c_msg msg;
	u8 *write_buf;
	int ret;

	write_buf = devm_kzalloc(cdata->dev, len + 1, GFP_KERNEL);
	if (!write_buf)
		return -ENOMEM;

	write_buf[0] = reg;
	if (len)
		memcpy(write_buf + 1, buffer, len);

	msg.addr = cdata->addr;
	msg.flags = I2C_M_STOP | I2C_M_DMA_SAFE;
	msg.len = len + 1;
	msg.buf = write_buf;

	ret = mfi_xfer(&msg, 1);
	if (ret < 0)
		dev_err(cdata->dev, "Failed to write register %x: %d\n", reg, ret);

	devm_kfree(cdata->dev, write_buf);
	return ret;
}

int mfi_read(u8 reg, void *buffer, unsigned int len)
{
	void *read_buf = devm_kzalloc(cdata->dev, len, GFP_KERNEL);
	struct i2c_msg msg;
	int ret;

	if (!read_buf)
		return -ENOMEM;

	/* set the register pointer; this also wakes the CP if it was asleep */
	ret = mfi_write(reg, NULL, 0);
	if (ret < 0)
		goto err;

	msg.addr = cdata->addr;
	msg.flags = I2C_M_RD | I2C_M_STOP | I2C_M_DMA_SAFE;
	msg.len = len;
	msg.buf = (u8 *)read_buf;

	ret = mfi_xfer(&msg, 1);
	if (ret < 0)
		dev_err(cdata->dev, "Failed to read register %x: %d\n", reg, ret);
	else
		memcpy(buffer, read_buf, len);

err:
	devm_kfree(cdata->dev, read_buf);

	return ret;
}


static int mfi_probe(struct i2c_client *i2c)
{
	int rc = 0;

	if (!i2c_check_functionality(i2c->adapter, I2C_FUNC_I2C)) {
		dev_err(&i2c->dev, "No I2C functionality present\n");
		return -ENODEV;
	}

	cdata = devm_kzalloc(&i2c->dev, sizeof(struct mfi_priv), GFP_KERNEL);
	if (cdata == NULL)
		return -ENOMEM;

	rc = mfi_dev_init(&i2c->dev);
	if (rc != 0) {
		dev_err(&i2c->dev, "Failed to init mfi_dev %d\n", rc);
		goto error;
	}

	cdata->i2c = i2c;
	cdata->dev = &i2c->dev;
	cdata->adapter = i2c->adapter;
	cdata->addr = i2c->addr;
	i2c_set_clientdata(i2c, cdata);

	return 0;

error:
	devm_kfree(&i2c->dev, cdata);
	return rc;
}

static void mfi_remove(struct i2c_client *i2c)
{
	mfi_dev_remove();
}

static const struct of_device_id match_table[] = {
	{
		.compatible = "meta,mfi-i2c",
	},
	{}
};

static struct i2c_driver mfi_driver = {
	.driver = {
		.name = "mfi-i2c-driver",
		.of_match_table = match_table,
	},
	.probe = mfi_probe,
	.remove = mfi_remove,
};

module_i2c_driver(mfi_driver);

MODULE_DESCRIPTION("MFi I2C driver");
MODULE_LICENSE("GPL");
