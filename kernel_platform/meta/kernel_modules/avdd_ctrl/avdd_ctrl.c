// SPDX-License-Identifier: GPL-2.0
/*
 * avdd_ctrl.c — Redacted_a SiP analog-VDD rail control driver.
 *
 * Drives a PMIC GPIO HIGH at boot to enable the panel AVDD rail on
 * displayless (SiP/SMT) Redacted_a boards where the DSI panel driver is not
 * managing it. Exposes /sys/devices/platform/soc/soc:avdd_ctrl/avdd_ctrl_en
 * for kirin manufacturing-test toggling.
 *
 * Activates only when bootargs contain `mdss_dsi_rm6d030_amoled_139_cmd`
 * (the dummy displayless panel name selected by UEFI for OEM_ID 0xFF).
 *
 * Ported from factory-v8 (kernel_platform/soc-repo/drivers/misc/avdd/) into
 * the Meta-owned kernel_modules tree for mainline.
 */

#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>

struct avdd_ctrl_ctx {
	int avdd_ctrl_gpio;
};

static struct avdd_ctrl_ctx *ctx;

static int is_default_display(void)
{
	struct device_node *of_chosen = NULL;
	char *bootargs = NULL;
	int ret = -1;

	of_chosen = of_find_node_by_path("/chosen");
	if (of_chosen) {
		bootargs = (char *)of_get_property(of_chosen, "bootargs", NULL);
		if (!bootargs) {
			pr_err("%s: failed to get bootargs", __func__);
			return ret;
		}
	} else {
		pr_err("%s: failed to get /chosen", __func__);
		return ret;
	}

	if (strstr(bootargs, "mdss_dsi_rm6d030_amoled_139_cmd")) {
		pr_err("%s: success to get mdss_dsi_rm6d030_amoled_139_cmd in bootargs!", __func__);
		ret = 1;
	} else {
		pr_err("%s: fail to get mdss_dsi_rm6d030_amoled_139_cmd in bootargs!", __func__);
	}

	return ret;
}

static void gpio_func_config(struct device_node *np, struct avdd_ctrl_ctx *ctx)
{
	int ret = -1;

	pr_err("[avdd] gpio_func_config enter success\n");
	ctx->avdd_ctrl_gpio = of_get_named_gpio(np, "qcom,ctrl-gpio", 0);
	if (ctx->avdd_ctrl_gpio < 0)
		pr_err("[avdd] qcom,ctrl-gpio of_get_named_gpio_flags failed\n");
	pr_err("[avdd] ctx->avdd_ctrl_gpio = %d\n", ctx->avdd_ctrl_gpio);

	if (gpio_is_valid(ctx->avdd_ctrl_gpio)) {
		ret = gpio_request(ctx->avdd_ctrl_gpio, "avdd,ctrl-gpio");
		if (ret) {
			pr_err("[avdd] Failed requesting ctx->avdd gpio %d, ret=%d\n",
			       ctx->avdd_ctrl_gpio, ret);
			gpio_free(ctx->avdd_ctrl_gpio);
		}
	}

	ret = gpio_direction_output(ctx->avdd_ctrl_gpio, 1);
	if (ret != 0)
		pr_err("[avdd] gpio_func_config gpio_direction_output avdd rst fail ret = %d\n", ret);
	pr_err("[avdd] gpio_func_config finish\n");
}

static ssize_t show_avdd_ctrl_en(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	int ret = -1;

	ret = gpio_get_value(ctx->avdd_ctrl_gpio);
	if (ret < 0)
		pr_err("[avdd] avdd_ctrl_gpio get status fail ret = %d\n", ret);
	return sprintf(buf, "%d\n", ret);
}

static ssize_t store_avdd_ctrl_en(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	bool val = 0;
	int ret = 0;

	pr_err("[avdd] store_boost_en status %s\n", buf);
	if (kstrtobool(buf, &val))
		return -EINVAL;

	if (val == 1) {
		pr_err("[avdd] store_boost_en status %d\n", val);
		ret = gpio_direction_output(ctx->avdd_ctrl_gpio, 1);
		if (ret != 0)
			pr_err("[avdd] gpio_direction_output avdd_ctrl_gpio en fail ret = %d\n", ret);
	} else {
		ret = gpio_direction_output(ctx->avdd_ctrl_gpio, 0);
		pr_err("[avdd] store_boost_en status %d\n", val);
		if (ret != 0)
			pr_err("[avdd] gpio_direction_output avdd_ctrl_gpio disable fail ret = %d\n", ret);
	}
	pr_err("[avdd] store_boost_en status %d\n", val);
	return count;
}

static DEVICE_ATTR(avdd_ctrl_en, 0664, show_avdd_ctrl_en, store_avdd_ctrl_en);

static struct attribute *avdd_attrs[] = {
	&dev_attr_avdd_ctrl_en.attr,
	NULL,
};

static struct attribute_group avdd_attr_group = {
	.attrs = avdd_attrs,
};

static int avdd_ctrl_probe(struct platform_device *pdev)
{
	int ret;

	pr_err("[avdd] avdd_ctrl_probe enter success\n");
	if (is_default_display() != 1) {
		pr_err("[avdd] This is not default display, do not init gpio\n");
		return 0;
	}

	ctx = devm_kzalloc(&pdev->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	gpio_func_config(pdev->dev.of_node, ctx);
	platform_set_drvdata(pdev, ctx);

	ret = sysfs_create_group(&(pdev->dev.kobj), &avdd_attr_group);
	if (ret < 0)
		pr_err("[avdd] sysfs_create_group failed\n");
	pr_err("[avdd] avdd_ctrl_probe finish\n");
	return 0;
}

static void avdd_ctrl_remove(struct platform_device *pdev)
{
}

#ifdef CONFIG_PM_SLEEP
static int avdd_ctrl_suspend(struct device *dev)
{
	return 0;
}

static int avdd_ctrl_resume(struct device *dev)
{
	return 0;
}
#endif

static SIMPLE_DEV_PM_OPS(avdd_ctrl_pm, avdd_ctrl_suspend, avdd_ctrl_resume);

static const struct of_device_id of_avdd_ctrl_match[] = {
	{ .compatible = "redacted_a,avdd_ctrl", },
	{},
};
MODULE_DEVICE_TABLE(of, of_avdd_ctrl_match);

static struct platform_driver avdd_ctrl_driver = {
	.probe		= avdd_ctrl_probe,
	.remove		= avdd_ctrl_remove,
	.driver	= {
		.name		= "avdd-ctrl",
		.pm		= &avdd_ctrl_pm,
		.of_match_table	= of_avdd_ctrl_match,
	},
};
module_platform_driver(avdd_ctrl_driver);

MODULE_AUTHOR("Made by HQ");
MODULE_ALIAS("platform:avdd-ctrl");
MODULE_DESCRIPTION("avdd ctrl driver");
MODULE_LICENSE("GPL");
