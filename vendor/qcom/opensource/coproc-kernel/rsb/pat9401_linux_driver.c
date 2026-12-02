/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2016, The Linux Foundation. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/qcom-pinctrl.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>
#include "pixart_ots.h"

#ifdef CONFIG_RSB_OFFLOAD
#include "rsb_offload.h"
#endif

#define NUM_REGS	2
static DEFINE_MUTEX(regulator_lock);
#ifdef CONFIG_RSB_OFFLOAD
static struct i2c_client *global_client = NULL;
#endif

struct pixart_pat9401_data {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *irq_gpio;
	bool inverse_x;
	struct regulator *vdd;
	struct regulator *vld;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pinctrl_state_active;
	struct pinctrl_state *pinctrl_state_suspend;
	struct pinctrl_state *pinctrl_state_release;
	s32 x_sum;
	s32 ds_x_sum;
	s32 pre_dsCountX;
	u8 last_read_addr;
	int last_read_value;
	int status_irq;
	bool low_power_active;
};
enum reg_index {
	VDD,
	VLD,
};
static unsigned int regs[NUM_REGS];

/**
 * enable_regulator - enable a regulator using its config index.
 * @reg: Regulator handle
 * @reg_id: Index into regulator_info array
 * Returns 0 on success or negative error code.
 */
int enable_regulator(struct regulator *reg, int reg_id)
{
	int ret = 0;

	if (!reg) {
		pr_err("Regulator handle is NULL for id %d\n", reg_id);
		return -EINVAL;
	}

	mutex_lock(&regulator_lock);

	if (regs[reg_id]) {
		pr_debug("%s Already enabled regulator", __func__);
		mutex_unlock(&regulator_lock);
		return 0;
	}

	ret = regulator_enable(reg);
	if (ret) {
		pr_err("Failed to enable : %d\n", ret);
		mutex_unlock(&regulator_lock);
		return ret;
	}

	regs[reg_id] = 1; // Mark as enabled
	pr_debug("%s Enabled regulator", __func__);

	mutex_unlock(&regulator_lock);
	return 0;
}

/**
 * disable_regulator - disable a regulator.
 * @reg: Regulator handle
 * @reg_id: Index into regulator_info array
 * Returns 0 on success or negative error code.
 */

int disable_regulator(struct regulator *reg, int reg_id)
{
	int ret = 0;

	if (!reg) {
		pr_err("Regulator handle is NULL for id %d\n", reg_id);
		return -EINVAL;
	}

	mutex_lock(&regulator_lock);

	if (!regs[reg_id]) {
		pr_debug("%s Already disabled regulator", __func__);
		mutex_unlock(&regulator_lock);
		return 0;
	}

	ret = regulator_disable(reg);
	if (ret) {
		pr_err("Failed to disable : %d\n", ret);
		mutex_unlock(&regulator_lock);
		return ret;
	}

	regs[reg_id] = 0; // Mark as disabled
	pr_debug("%s Disabled regulator", __func__);

	mutex_unlock(&regulator_lock);
	return 0;
}

/**
 * Write data to a specific register over I2C.
 * @client: I2C client structure
 * @reg: Register address to write to
 * @data: Pointer to data buffer
 * @len: Number of bytes to write
 * Returns number of bytes written or negative error code.
 */
static int pat9401_i2c_write(struct i2c_client *client, u8 reg, u8 *data,
		int len)
{
	u8 buf[MAX_BUF_SIZE] = {0};
	int ret = 0;
	struct device *dev = &client->dev;

	if (len >= MAX_BUF_SIZE) {
		dev_err(dev, "%s: Buffer size %d exceeds max %d\n", __func__, len, MAX_BUF_SIZE);
		return -ENODEV;
	}
	buf[0] = reg;
	memcpy(&buf[1], data, len);

	/* Returns negative errno, or else the number of bytes written. */
	ret = i2c_master_send(client, buf, len+1);
	if (ret != len+1)
		dev_err(dev, "%s: Failed to write to reg 0x%x\n", __func__, reg);
	return ret;
}

/**
 * Read a single byte from a specific register over I2C.
 * @client: I2C client structure
 * @reg: Register address to read from
 * @data: Pointer to store the read byte
 * Returns number of bytes read or negative error code.
 */
static int pat9401_i2c_read(struct i2c_client *client, u8 reg, u8 *data)
{
	u8 buf = reg;
	int ret = 0;
	struct device *dev = &client->dev;

	/*
	 * If everything went ok (1 msg transmitted), return #bytes transmitted,
	 * else error code. thus if transmit is ok return value 1
	 */
	ret = i2c_master_send(client, &buf, 1);
	if (ret != 1) {
		dev_err(dev, "%s: Failed to write reg 0x%x\n", __func__, reg);
		return ret;
	}
	/* returns negative errno, or else the number of bytes read */
	ret = i2c_master_recv(client, data, 1);
	if (ret != 1) {
		dev_err(dev, "%s: Failed to read reg 0x%x\n", __func__, reg);
		return ret;
	}
	return ret;
}

/**
 * Read a byte from a register and log errors.
 */
u8 read_data(struct i2c_client *client, u8 addr)
{
	u8 data = 0xFF;
	int ret = pat9401_i2c_read(client, addr, &data);
	if (ret != 1) {
		pr_err("read_data failed at reg 0x%02x, ret=%d\n", addr, ret);
	}
	return data;
}

/**
 * Write a byte to a register and log errors.
 */
void write_data(struct i2c_client *client, u8 addr, u8 data)
{
	int ret = pat9401_i2c_write(client, addr, &data, 1);
	if (ret != 2) { // 1 byte for register + 1 byte for data
		pr_err("write_data failed at reg 0x%02x, ret=%d\n", addr, ret);
	}
}

/**
 * pat9401_irq - Threaded IRQ handler for PAT9401 motion sensor
 *
 * Reads motion data, applies optional X-axis inversion (via "pixart,inverse-x"),
 * and reports wheel movement. Uses IRQF_ONESHOT to prevent re-entry.
 */
static irqreturn_t pat9401_irq(int irq, void *dev_data)
{
	struct pixart_pat9401_data *data = dev_data;
	struct input_dev *ipdev = data->input;
	u8 motion = 0, delta_xlo = 0, delta_xhi = 0;
	s16 delta_x = 0;

	// Read motion status register
	motion = read_data(data->client, PIXART_PAT9401_MOTION_STATUS_REG);
	if (!(motion & PIXART_PAT9401_VALID_MOTION_DATA))
		return IRQ_HANDLED;

	// Read delta X (low and high bytes)
	delta_xlo = read_data(data->client, PIXART_PAT9401_DELTA_X_LO_REG);
	delta_xhi = read_data(data->client, PIXART_PAT9401_DELTA_X_HI_REG);
	delta_x = (s16)((delta_xhi << 8) | delta_xlo);

	// Inverse X if configured
	if (data->inverse_x)
		delta_x = -delta_x;

	// Report wheel movement
	if (delta_x) {
		input_report_rel(ipdev, REL_WHEEL, (s8)delta_x);
		input_sync(ipdev);
	}

	return IRQ_HANDLED;
}

/**
 * Power on or off the PAT9401 sensor.
 * Handles enabling/disabling regulators and initializing the sensor.
 */
static int pat9401_power_on(struct pixart_pat9401_data *data, bool on)
{
	int err = 0;
	struct device *dev = &data->client->dev;

	if (on) {
		err = enable_regulator(data->vdd, VDD);
		if (err) {
			dev_err(dev, "Failed to enable vdd reg %d\n", err);
			return err;
		}
		// Allow sensor to stabilize after power-up
		usleep_range(DELAY_BETWEEN_REG_US, DELAY_BETWEEN_REG_US + 1);
		/*
		 * Initialize pixart sensor after some delay, when vdd
		 * regulator is enabled
		 */
		if (!ots_sensor_init(data->client)) {
			err = -ENODEV;
			dev_err(dev, "Failed to initialize sensor %d\n", err);
			return err;
		}

		err = enable_regulator(data->vld, VLD);
		if (err) {
			dev_err(dev, "Failed to enable vld reg %d\n", err);
			return err;
		}
	} else {
		err = disable_regulator(data->vld, VLD);
		if (err) {
			dev_err(dev, "Failed to disable vld reg %d\n", err);
			return err;
		}

		err = disable_regulator(data->vdd, VDD);
		if (err) {
			dev_err(dev, "Failed to disable vdd reg %d\n", err);
			return err;
		}
	}

	return 0;
}

/* Helper functions for dynamic load switching */
static int pat9401_set_sleep_load(struct pixart_pat9401_data *data)
{
	regulator_set_load(data->vdd, VDD_SLEEP_LOAD_UA);
	regulator_set_load(data->vld, VLD_SLEEP_LOAD_UA);
	return 0;
}

static int pat9401_set_active_load(struct pixart_pat9401_data *data)
{
	regulator_set_load(data->vdd, VDD_ACTIVE_LOAD_UA);
	regulator_set_load(data->vld, VLD_ACTIVE_LOAD_UA);
	return 0;
}

/* Unified low-power helpers for PM and sysfs offload */
static int pat9401_enter_low_power(struct pixart_pat9401_data *data)
{
	int rc = 0;

	if (data->low_power_active)
		return 0;

	/* Prevent further IRQ handling */
	disable_irq(data->status_irq);

	/* Minimize regulator quiescent current votes in suspend */
	pat9401_set_sleep_load(data);

	/* Ensure sensor enters lowest-power state before changing pins/rails */
	ots_sensor_enter_power_down(data->client);

	/* Move pins to suspend state */
	if (data->pinctrl && !IS_ERR_OR_NULL(data->pinctrl_state_suspend)) {
		rc = pinctrl_select_state(data->pinctrl, data->pinctrl_state_suspend);
		if (rc < 0)
			dev_err(&data->client->dev, "Failed to set suspend pinctrl state, rc=%d\n", rc);
	}

	/* Disable rails (VLD first, then VDD if allowed) */
	rc = pat9401_power_on(data, false);
	if (rc) {
		dev_err(&data->client->dev, "Failed to disable regulators %d\n", rc);
		return rc;
	}

	data->low_power_active = true;
	return 0;
}

static int pat9401_exit_low_power(struct pixart_pat9401_data *data)
{
	int rc = 0;

	if (!data->low_power_active)
		return 0;

	/* Power on rails + re-init sensor (VDD/VLD, I2C, config) */
	rc = pat9401_power_on(data, true);
	if (rc) {
		dev_err(&data->client->dev,
				"Failed to power-on and re-init the sensor, rc=%d\n", rc);
		/* Stay in low_power_active, do NOT enable IRQ */
		return rc;
	}

	/* Restore pins to active TLMM state */
	if (data->pinctrl && !IS_ERR_OR_NULL(data->pinctrl_state_active)) {
		rc = pinctrl_select_state(data->pinctrl, data->pinctrl_state_active);
		if (rc < 0)
			dev_err(&data->client->dev,
					"Failed to set active pinctrl state, rc=%d\n", rc);
	}

	/* Switch back to active load AFTER rails are on */
	pat9401_set_active_load(data);

	/* Re-enable IRQ only when everything is sane */
	enable_irq(data->status_irq);

	data->low_power_active = false;
	return 0;
}

#ifdef CONFIG_RSB_OFFLOAD

int pat9401_enter_offload_mode(struct pixart_pat9401_data *data)
{
	int err = 0;
	struct device *dev = &data->client->dev;

	dev_info(dev, "powering down sensor and disabling VLD & VDD regulators");

	// Put sensor into power-down mode
	ots_sensor_enter_power_down(data->client);

	// Disable VLD regulator
	err = disable_regulator(data->vld, VLD);
	if (err) {
		dev_err(dev, "Failed to disable vld reg %d\n", err);
		return err;
	}

	err = disable_regulator(data->vdd, VDD);
	if (err) {
		dev_err(dev, "Failed to disable vdd reg %d\n", err);
		return err;
	}


	return 0;
}

/**
 * ots_sensor_egpio_offload - Handles sensor suspend/resume transitions for offload
 * @enable: true to enter offload (suspend), false to exit offload (resume)
 *
 * This function is called by the rsb_offload sysfs driver to manage
 * sensor state transitions before triggering offload messaging.
 *
 * Return: 0 on success, negative error code on failure.
 */
int ots_sensor_egpio_offload(bool enable)
{
	struct pixart_pat9401_data *data = i2c_get_clientdata(global_client);

	if (!data)
		return -ENODEV;

	if (enable)
		return pat9401_enter_low_power(data);
	else
		return pat9401_exit_low_power(data);
}
EXPORT_SYMBOL(ots_sensor_egpio_offload);
#endif

static ssize_t pat9401_test_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct pixart_pat9401_data *data = dev_get_drvdata(dev);
	struct i2c_client *client = data->client;
	char op = '\0';
	unsigned int addr = 0, val = 0;
	int ret = 0;

	/* Parse input: expecting "r XX" or "w XX YY" */
	ret = sscanf(buf, "%c %x %x", &op, &addr, &val);

	if (op == 'w' && ret == 3) {
		write_data(client, (u8)addr, (u8)val);
		dev_dbg(dev, "Write: 0x%02x = 0x%02x\n", addr, val);
	} else if (op == 'r' && ret >= 2) {
		int reg_val = read_data(client, (u8)addr);
		data->last_read_addr = (u8)addr;
		data->last_read_value = reg_val;
		dev_dbg(dev, "Read: 0x%02x = 0x%02x\n", addr, reg_val);
	} else {
		dev_err(dev, "Invalid input format. Use 'r XX' or 'w XX YY'\n");
		return -EINVAL;
	}

	return count;
}

static ssize_t pat9401_test_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pixart_pat9401_data *data = dev_get_drvdata(dev);
	return sysfs_emit(buf, "0x%02x: 0x%02x\n", data->last_read_addr, data->last_read_value);
}

static DEVICE_ATTR(test, S_IRUGO | S_IWUSR | S_IWGRP,
		pat9401_test_show, pat9401_test_store);
static struct attribute *pat9401_attr_list[] = {
	&dev_attr_test.attr,
	NULL,
};
static struct attribute_group pat9401_attr_grp = {
	.attrs = pat9401_attr_list,
};

/**
 * Initialize voltage regulators for the PAT9401 sensor.
 * This includes acquiring, setting voltage, and configuring load for power efficiency.
 */
static int pat9401_regulator_init(struct pixart_pat9401_data *data)
{
	int err = 0;
	struct device *dev = &data->client->dev;

	/* Get regulators */
	data->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(data->vdd))
		return dev_err_probe(dev, PTR_ERR(data->vdd), "Failed to get vdd regulator\n");

	data->vld = devm_regulator_get(dev, "vld");
	if (IS_ERR(data->vld))
		return dev_err_probe(dev, PTR_ERR(data->vld), "Failed to get vld regulator\n");

	/* Set voltage ranges */
	err = regulator_set_voltage(data->vdd, VDD_VTG_MIN_UV, VDD_VTG_MAX_UV);
	if (err)
		return dev_err_probe(dev, err, "Failed to set vdd voltage\n");

	err = regulator_set_voltage(data->vld, VLD_VTG_MIN_UV, VLD_VTG_MAX_UV);
	if (err)
		return dev_err_probe(dev, err, "Failed to set vld voltage\n");

	/* Set active load for run state */
	err = regulator_set_load(data->vdd, VDD_ACTIVE_LOAD_UA);
	if (err < 0)
		return dev_err_probe(dev, err, "Failed to set vdd load\n");

	err = regulator_set_load(data->vld, VLD_ACTIVE_LOAD_UA);
	if (err < 0)
		return dev_err_probe(dev, err, "Failed to set vld load\n");

	return 0;
}

/**
 * Parse device tree to get IRQ GPIO.
 */
static int pat9401_parse_dt(struct device *dev, struct pixart_pat9401_data *data)
{
	struct device_node *np = dev->of_node;

	data->inverse_x = of_property_read_bool(np, "pixart,inverse-x");
	data->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(data->irq_gpio)) {
		dev_err(dev, "Failed to get IRQ GPIO\n");
		return PTR_ERR(data->irq_gpio);
	}
	return 0;
}

/**
 * Initialize input device for reporting sensor events.
 */
static int pat9401_init_input_device(struct device *dev, struct pixart_pat9401_data *data)
{
	struct input_dev *input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	input_set_capability(input, EV_REL, REL_WHEEL);
	input->name = PAT9401_DEV_NAME;
	input_set_drvdata(input, data);
	data->input = input;

	return input_register_device(input);
}

/**
 * Initialize pinctrl states for the sensor.
 */
static int pat9401_init_pinctrl(struct device *dev, struct pixart_pat9401_data *data)
{
	data->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR_OR_NULL(data->pinctrl))
		return PTR_ERR(data->pinctrl);

	data->pinctrl_state_active = pinctrl_lookup_state(data->pinctrl, "default");
	data->pinctrl_state_suspend = pinctrl_lookup_state(data->pinctrl, "suspend");
	data->pinctrl_state_release = pinctrl_lookup_state(data->pinctrl, "release");

	if (IS_ERR(data->pinctrl_state_active) ||
		IS_ERR(data->pinctrl_state_suspend) ||
		IS_ERR(data->pinctrl_state_release))
		return -EINVAL;

	return pinctrl_select_state(data->pinctrl, data->pinctrl_state_active);
}

/**
 * Initialize and register the IRQ for the sensor using GPIO from device tree.
 */
static int pat9401_init_irq(struct device *dev, struct pixart_pat9401_data *data)
{
	int irq = 0, err = 0;
	err = pat9401_parse_dt(dev, data);
	if (err)
		return err;

	irq = gpiod_to_irq(data->irq_gpio);
	if (irq < 0)
		return irq;

	data->status_irq = irq;

	err = devm_request_threaded_irq(dev, irq, NULL, pat9401_irq,
	IRQF_ONESHOT | IRQF_TRIGGER_FALLING,
	"pixart_pat9401_irq", data);
	return err;
}

static int pat9401_i2c_probe(struct i2c_client *client)
{
	int err = 0;
	struct pixart_pat9401_data *data;
	struct device *dev = &client->dev;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE))
		return -ENXIO;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	i2c_set_clientdata(client, data);
	data->low_power_active = false;

	err = pat9401_regulator_init(data);
	if (err)
		return err;

	err = pat9401_init_pinctrl(dev, data);
	if (err)
		return err;

	err = pat9401_power_on(data, true);
	if (err)
		goto err_power_on;

	err = pat9401_init_input_device(dev, data);
	if (err)
		goto err_input;

	err = pat9401_init_irq(dev, data);
	if (err)
		goto err_irq;

	err = sysfs_create_group(&data->input->dev.kobj, &pat9401_attr_grp);
	if (err)
		goto err_sysfs;

	#ifdef CONFIG_RSB_OFFLOAD
	global_client = client;
	rsb_register_offload_cb(ots_sensor_egpio_offload);
	#endif

	return 0;

err_sysfs:
err_irq:
err_input:
	pat9401_power_on(data, false);
err_power_on:
	regulator_set_load(data->vdd, 0);
	regulator_set_load(data->vld, 0);
	if (!IS_ERR_OR_NULL(data->pinctrl_state_release))
		pinctrl_select_state(data->pinctrl, data->pinctrl_state_release);
	return err;

}

static void pat9401_i2c_remove(struct i2c_client *client)
{
	struct pixart_pat9401_data *data = i2c_get_clientdata(client);
	struct device *dev = &client->dev;

	sysfs_remove_group(&data->input->dev.kobj, &pat9401_attr_grp);

	/* Set pinctrl to release state if available */
	if (data->pinctrl && !IS_ERR_OR_NULL(data->pinctrl_state_release)) {
		if (pinctrl_select_state(data->pinctrl, data->pinctrl_state_release) < 0)
			dev_err(dev, "Couldn't set pin to release state\n");
	}
	/* Power off the sensor and release regulators */
	pat9401_power_on(data, false);
	regulator_set_load(data->vld, 0);
	regulator_set_load(data->vdd, 0);
}

static int pat9401_suspend(struct device *dev)
{
	struct pixart_pat9401_data *data =
		(struct pixart_pat9401_data *) dev_get_drvdata(dev);

#ifdef CONFIG_RSB_OFFLOAD
	if (rsb_is_offloaded()) {
		dev_info(dev, "Skipping suspend transition while RSB is offloaded\n");
		return 0;
	}
#endif

	return pat9401_enter_low_power(data);
}

static int pat9401_resume(struct device *dev)
{
	struct pixart_pat9401_data *data =
		(struct pixart_pat9401_data *) dev_get_drvdata(dev);

#ifdef CONFIG_RSB_OFFLOAD
	if (rsb_is_offloaded()) {
		dev_info(dev, "Skipping resume transition while RSB is offloaded\n");
		return 0;
	}
#endif

	return pat9401_exit_low_power(data);
}

static const struct dev_pm_ops pat9401_pm_ops = {
	.suspend = pat9401_suspend,
	.resume = pat9401_resume
};

static const struct of_device_id pixart_pat9401_match_table[] = {
	{ .compatible = "pixart,pat9401"},
	{ },
};

static const struct i2c_device_id pat9401_device_id[] = {
	{PAT9401_DEV_NAME, 0},
	{ }
};
MODULE_DEVICE_TABLE(i2c, pat9401_device_id);
static struct i2c_driver pat9401_i2c_driver = {
	.driver = {
			.name = PAT9401_DEV_NAME,
			.owner = THIS_MODULE,
			.pm = &pat9401_pm_ops,
			.of_match_table = pixart_pat9401_match_table,
		},
	.probe = pat9401_i2c_probe,
	.remove = pat9401_i2c_remove,
	.id_table = pat9401_device_id,
};

module_i2c_driver(pat9401_i2c_driver);
MODULE_DESCRIPTION("Pixart PAT9401 I2C RSB Sensor Driver");
MODULE_LICENSE("GPL v2");
