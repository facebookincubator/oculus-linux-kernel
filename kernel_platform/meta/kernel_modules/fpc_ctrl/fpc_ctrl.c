// SPDX-License-Identifier: GPL-2.0
/*
 * fpc_ctrl.c — Solvang fingerprint sensor power/control driver.
 *
 * Brings up the fingerprint sensor rail and pins on Solvang boards:drives EC*
 *  and enables the interupt
 * at probe so the sensor is ready before userspace opens the SPI device.
 *
 * Bound by DT compatible "meta,fpc-ctrl".
 *
 * DT bindings (see solvang-common-overlay.dtsi):
 *   interrupts / interrupt-names "fpc-irq" - sensor finger-down line
 *   ec-state-gpio   - EC_STATE line
 *   ec-ctrl-gpio    - EC_CTRL input line (read EC control state)
 */

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>

struct fpc_ctrl_ctx {
	int ec_state_gpio;	/* EC_STATE - output */
	int ec_ctrl_gpio;	/* EC_CTRL  - input  */
	int irq;
	struct input_dev *input;
};

/* Reported to userspace on a finger-down (sensor IRQ) edge. */
#define FPC_KEY_FINGER_DOWN	KEY_WAKEUP

static ssize_t ec_state_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct fpc_ctrl_ctx *c = dev_get_drvdata(dev);

	if (!gpio_is_valid(c->ec_state_gpio))
		return -ENODEV;

	return sysfs_emit(buf, "%d\n", gpio_get_value(c->ec_state_gpio));
}

static ssize_t ec_state_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct fpc_ctrl_ctx *c = dev_get_drvdata(dev);
	bool val;

	if (!gpio_is_valid(c->ec_state_gpio))
		return -ENODEV;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	gpio_set_value(c->ec_state_gpio, val ? 1 : 0);
	return count;
}
static DEVICE_ATTR_RW(ec_state);

static ssize_t ec_ctrl_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct fpc_ctrl_ctx *c = dev_get_drvdata(dev);

	if (!gpio_is_valid(c->ec_ctrl_gpio))
		return -ENODEV;

	return sysfs_emit(buf, "%d\n", gpio_get_value(c->ec_ctrl_gpio));
}
static DEVICE_ATTR_RO(ec_ctrl);

static irqreturn_t fpc_ctrl_irq_handler(int irq, void *data)
{
	struct fpc_ctrl_ctx *c = data;

	input_report_key(c->input, FPC_KEY_FINGER_DOWN, 1);
	input_sync(c->input);
	input_report_key(c->input, FPC_KEY_FINGER_DOWN, 0);
	input_sync(c->input);

	return IRQ_HANDLED;
}

static struct attribute *fpc_attrs[] = {
	&dev_attr_ec_state.attr,
	&dev_attr_ec_ctrl.attr,
	NULL,
};

ATTRIBUTE_GROUPS(fpc);

static int fpc_ctrl_setup_irq(struct platform_device *pdev,
			      struct fpc_ctrl_ctx *c)
{
	struct device *dev = &pdev->dev;
	int ret;

	c->irq = platform_get_irq_byname(pdev, "fpc-irq");
	if (c->irq < 0)
		return c->irq;

	c->input = devm_input_allocate_device(dev);
	if (!c->input)
		return -ENOMEM;

	c->input->name = "fpc_fingerprint";
	input_set_capability(c->input, EV_KEY, FPC_KEY_FINGER_DOWN);

	ret = input_register_device(c->input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input dev\n");

	/* Latch one finger-down edge at a time; trigger type comes from DT. */
	ret = devm_request_threaded_irq(dev, c->irq, NULL, fpc_ctrl_irq_handler,
					IRQF_ONESHOT, "fpc-irq", c);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request irq %d\n",
				     c->irq);

	/* Allow a finger-down to wake the system. */
	device_init_wakeup(dev, true);
	enable_irq_wake(c->irq);

	return 0;
}

static int fpc_ctrl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fpc_ctrl_ctx *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	platform_set_drvdata(pdev, ctx);

	ctx->ec_state_gpio = of_get_named_gpio(dev->of_node, "ec-state-gpio", 0);
	ctx->ec_ctrl_gpio = of_get_named_gpio(dev->of_node, "ec-ctrl-gpio", 0);

	if (gpio_is_valid(ctx->ec_state_gpio)) {
		ret = devm_gpio_request_one(dev, ctx->ec_state_gpio,
					    GPIOF_OUT_INIT_LOW, "fpc_ec_state");
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to request ec_state gpio\n");
	}

	/* EC_CTRL is sampled by the AP - request it as an input. */
	if (gpio_is_valid(ctx->ec_ctrl_gpio)) {
		ret = devm_gpio_request_one(dev, ctx->ec_ctrl_gpio,
					    GPIOF_IN, "fpc_ec_ctrl");
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to request ec_ctrl gpio\n");
	}

	return fpc_ctrl_setup_irq(pdev, ctx);
}

static void fpc_ctrl_remove(struct platform_device *pdev)
{
	struct fpc_ctrl_ctx *c = platform_get_drvdata(pdev);

	if (c && c->irq > 0)
		disable_irq_wake(c->irq);
}

static const struct of_device_id of_fpc_ctrl_match[] = {
	{ .compatible = "meta,fpc-ctrl", },
	{},
};
MODULE_DEVICE_TABLE(of, of_fpc_ctrl_match);

static struct platform_driver fpc_ctrl_driver = {
	.probe	= fpc_ctrl_probe,
	.remove	= fpc_ctrl_remove,
	.driver	= {
		.name		= "fpc-ctrl",
		.of_match_table	= of_fpc_ctrl_match,
		.dev_groups	= fpc_groups,
	},
};
module_platform_driver(fpc_ctrl_driver);

MODULE_ALIAS("platform:fpc-ctrl");
MODULE_DESCRIPTION("Solvang fingerprint sensor control driver");
MODULE_LICENSE("GPL");
