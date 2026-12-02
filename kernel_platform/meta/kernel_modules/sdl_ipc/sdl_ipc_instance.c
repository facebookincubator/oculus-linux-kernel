// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */

#include "sdl_ipc.h"

#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/spi/spi.h>
#include <linux/suspend.h>
#include <linux/of_gpio.h>

#define SET_AP_AWAKE_MODE 1 // On active low pin, this will set the pin low
#define SET_AP_SLEEP_MODE 0 // On active low pin, this will set the pin high

/* Disabled by default */
int sdl_ipc_poll_max_poll = -1;
module_param(sdl_ipc_poll_max_poll, int, 0644);
MODULE_PARM_DESC(sdl_ipc_poll_max_poll,
	"Number of pollings prior to enabling ready_in irq. Set -1 to disable the polling");

int sdl_ipc_poll_wait_interval_us = 1000;
module_param(sdl_ipc_poll_wait_interval_us, int, 0644);
MODULE_PARM_DESC(sdl_ipc_poll_wait_interval_us, "Polling wait duration in usecs.");

/*
 * Debug only: report at least this many ms in ms_in_desync, so the userspace
 * wedge/restart policy can be exercised without a wedged remote. Reporting a
 * floor rather than driving the state machine keeps a healthy link undisturbed.
 */
unsigned int sdl_ipc_debug_desync_ms;
module_param(sdl_ipc_debug_desync_ms, uint, 0644);
MODULE_PARM_DESC(sdl_ipc_debug_desync_ms,
	"Debug: floor (in ms) reported by the ms_in_desync sysfs node. 0 = report the real value.");

int sdl_ipc_crc_algorithm = CRC16_CCITT;
module_param(sdl_ipc_crc_algorithm, int, 0644);
MODULE_PARM_DESC(sdl_ipc_crc_algorithm,
    "CRC algorithm selection: 0=CRC16_CCITT (default, polynomial 0x1021), "
    "1=CRC16 (polynomial 0x8005), 2=CRC_LEGACY (for legacy MCU compatibility). ");

static ssize_t cop_boot_cnt_sysfs_read(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct sdl_ipc_instance *sdl_instance = container_of(attr, struct sdl_ipc_instance, cop_status_attr);
	return sprintf(buf, "%u\n", sdl_instance->cop_boot_count);
}

static ssize_t ms_in_desync_sysfs_read(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, desync_attr);
	unsigned int ms = READ_ONCE(sdl_instance->datalink.desync_ms);

	if (sdl_ipc_debug_desync_ms > ms)
		ms = sdl_ipc_debug_desync_ms;

	return sprintf(buf, "%u\n", ms);
}

/*
 * Hangs off the same /sys/kernel/<devname>/ directory as cop_boot_count, which
 * setup_cop_status_handler() creates -- so call this after it. That directory is
 * tied to the optional cop-status GPIO; on a board without one there is nowhere
 * to put this attribute, so skip it. The link still works, userspace just has no
 * wedge detection.
 */
static int setup_desync_attr(struct sdl_ipc_instance *sdl_instance)
{
	int ret;

	if (!sdl_instance->status_in_kobject)
		return 0;

	sdl_instance->desync_attr.attr.name = "ms_in_desync";
	sdl_instance->desync_attr.attr.mode = S_IRUGO;
	sdl_instance->desync_attr.show = ms_in_desync_sysfs_read;
	sdl_instance->desync_attr.store = NULL;
	sysfs_attr_init(&sdl_instance->desync_attr.attr);

	ret = sysfs_create_file(sdl_instance->status_in_kobject,
				&sdl_instance->desync_attr.attr);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to create ms_in_desync sysfs file; ret=%d\n",
			__func__, ret);

	return ret;
}

static irqreturn_t cop_status_irq_handler(int irq, void *priv)
{
	struct sdl_ipc_instance *sdl_instance = priv;
	sdl_instance->cop_boot_count++;
	/* wake any poll()/select() waiter (e.g. subsys_controller) on resume */
	if (sdl_instance->status_in_kobject)
		sysfs_notify(sdl_instance->status_in_kobject, NULL,
				"cop_boot_count");
	return IRQ_HANDLED;
}

static void free_cop_status_irq(struct sdl_ipc_instance *sdl_instance)
{
	if (WARN_ON(sdl_instance->irq_cop_status_in < 0))
		return;

	if (sdl_instance->cop_status_irq_wake_enabled) {
		disable_irq_wake(sdl_instance->irq_cop_status_in);
		sdl_instance->cop_status_irq_wake_enabled = false;
	}
	free_irq(sdl_instance->irq_cop_status_in, sdl_instance);
	sdl_instance->irq_cop_status_in = -1;
}

static void put_cop_kobject(struct sdl_ipc_instance *sdl_instance)
{
	dev_info(&sdl_instance->spi->dev,
		"%s Cleaning cop status sysfs directory\n", __func__);

	if (WARN_ON(!sdl_instance->status_in_kobject))
		return;

	kobject_put(sdl_instance->status_in_kobject);
	sdl_instance->status_in_kobject = NULL;
}

static int setup_cop_status_handler(struct sdl_ipc_instance *sdl_instance)
{
	int ret = 0;
	int val;

	struct device_node *of_node = sdl_instance->spi->dev.of_node;

	ret = of_property_read_bool(of_node, "cop-status-in-gpios");
	if (!ret) {
		dev_info(&sdl_instance->spi->dev,
				"%s: cop-status-in-gpios not found, disabling feature\n",
                                  __func__);
		return 0;
	}

	sdl_instance->gpio_cop_status_in = devm_gpiod_get(&sdl_instance->spi->dev,
			"cop-status-in", GPIOD_IN);
	if (IS_ERR(sdl_instance->gpio_cop_status_in)) {
		ret = PTR_ERR(sdl_instance->gpio_cop_status_in);
		dev_info(&sdl_instance->spi->dev,
				"%s: failed to get cop-status-in; ret=%d\n",
				__func__, ret);
		return ret;
	}
	sdl_instance->irq_cop_status_in = gpiod_to_irq(sdl_instance->gpio_cop_status_in);
	if (sdl_instance->irq_cop_status_in < 0) {
		ret = sdl_instance->irq_cop_status_in;
		dev_err(&sdl_instance->spi->dev,
				"%s: failed to map cop-status-in to irq; ret=%d\n",
				__func__, ret);
		return ret;
	}

	val = gpiod_get_value(sdl_instance->gpio_cop_status_in);
	sdl_instance->cop_boot_count = val;
	dev_info(&sdl_instance->spi->dev,
				"COP Status Pin is %s\n", val ? "HIGH":"LOW");
	sdl_instance->cop_status_attr.attr.name = "cop_boot_count";
	sdl_instance->cop_status_attr.attr.mode = S_IRUGO;
	sdl_instance->cop_status_attr.show = cop_boot_cnt_sysfs_read;
	sdl_instance->cop_status_attr.store = NULL;
	// Create the kobject under /sys/kernel/cop
	sdl_instance->status_in_kobject = kobject_create_and_add(dev_name(&sdl_instance->spi->dev), kernel_kobj);
	if (!sdl_instance->status_in_kobject) {
		dev_err(&sdl_instance->spi->dev,
				"%s Failed to create cop sysfs directory\n",
				__func__);
		ret = -ENOMEM;
		goto err;
	}

	// Create the sysfs entry 'cop_boot_count' under /sys/kernel/cop
	sysfs_attr_init(&sdl_instance->cop_status_attr.attr);
	ret = sysfs_create_file(sdl_instance->status_in_kobject, &sdl_instance->cop_status_attr.attr);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
				"%s Failed to create cop status sysfs file\n",
				__func__);
		goto err;
	}
	// Request the interrupt
	ret = request_threaded_irq(sdl_instance->irq_cop_status_in,
			NULL,
			cop_status_irq_handler,
			IRQF_TRIGGER_RISING | IRQF_ONESHOT,
			dev_name(&sdl_instance->spi->dev),
			sdl_instance);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
				"%s: failed to request irq; ret=%d\n",
				__func__, ret);
		goto err;
	}

	/*
	 * A COP/Alif crash toggles cop-status-in while the AP may be suspended;
	 * arm it as a wakeup source so the edge pulls us out of deep sleep and
	 * the count/notify is not lost (mirrors request-rdy-in).
	 */
	ret = enable_irq_wake(sdl_instance->irq_cop_status_in);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
				"%s: failed to enable_irq_wake; ret=%d\n",
				__func__, ret);
		goto err;
	}
	sdl_instance->cop_status_irq_wake_enabled = true;

  // Set gpio_soc_status_out_cop to fetch soc-status-out-cop gpio from dtsi
  ret = of_property_read_bool(of_node, "soc-status-out-cop-gpios");
  if(!ret) {
    dev_info(&sdl_instance->spi->dev,
        "%s: soc-status-out-cop-gpios not found, disabling feature\n",
                                  __func__);
    return 0;
  }

  sdl_instance->gpio_soc_status_out_cop = devm_gpiod_get(&sdl_instance->spi->dev, "soc-status-out-cop", GPIOD_OUT_LOW);
  if(IS_ERR(sdl_instance->gpio_soc_status_out_cop)) {
    ret = PTR_ERR(sdl_instance->gpio_soc_status_out_cop);
    dev_info(&sdl_instance->spi->dev,
        "%s: failed to get soc-status-out-cop; ret=%d\n",
        __func__, ret);
  } else {
    gpiod_set_value(sdl_instance->gpio_soc_status_out_cop, SET_AP_AWAKE_MODE);
  }

  return 0;
 err:
	free_cop_status_irq(sdl_instance);
	put_cop_kobject(sdl_instance);
	return ret;
}

static int sdl_ipc_probe(struct spi_device *spi)
{
	struct sdl_ipc_instance *sdl_instance;
	struct device_node *of_node;
	const char *devname = NULL;
	int ret;

	dev_dbg(&spi->dev, "%s\n", __func__);

	/* allocate our driver priv data */
	sdl_instance = devm_kzalloc(&spi->dev, sizeof(*sdl_instance),
				    GFP_KERNEL);
	if (!sdl_instance) {
		dev_err(&spi->dev, "%s: failed to allocate sdl_instance\n",
			__func__);
		return -ENOMEM;
	}
	sdl_instance->spi = spi;
	spi_set_drvdata(spi, sdl_instance);

	of_node = sdl_instance->spi->dev.of_node;
	if (!of_node) {
		dev_err(&spi->dev, "%s: !of_node\n", __func__);
		return -EINVAL;
	}

	if (!of_property_read_string(of_node, "devname", &devname)) {
		dev_dbg(&spi->dev, "%s: using devname=\"%s\"\n",
			__func__, devname);
		ret = dev_set_name(&spi->dev, "%s", devname);
		if (ret) {
			dev_err(&spi->dev,
				"%s: failed to set devname; ret=%d\n",
				__func__, ret);
			return ret;
		}
	}

	spin_lock_init(&sdl_instance->pm_ws_lock);
	/*
	 * register a wakeup source for the sdl instance
	 */
	sdl_instance->ws = wakeup_source_register(NULL,
						  dev_name(&spi->dev));
	if (!sdl_instance->ws) {
		dev_err(&spi->dev,
			"%s: failed to register wakeup source\n",
			__func__);
		return -EEXIST;
	}

	/* initialize our datalink layer */
	ret = sdl_ipc_datalink_init(sdl_instance, &sdl_instance->datalink);
	if (ret) {
		dev_err(&spi->dev, "%s: failed datalink init; ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}

	ret = setup_cop_status_handler(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to init cop status irq; ret=%d\n",
			__func__, ret);
	}

	/*
	 * Not fatal: losing the desync counter costs userspace its wedge
	 * detection, but the link itself still works.
	 */
	ret = setup_desync_attr(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to export ms_in_desync; ret=%d\n",
			__func__, ret);
	}

	/* determine how many sessions we will be supporting */
	ret = sdl_ipc_session_get_count_from_of(sdl_instance,
						&sdl_instance->num_sessions);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to determine session count; ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}
	if (sdl_instance->num_sessions == 0 ||
	    sdl_instance->num_sessions > SDL_IPC_SESSION_MAX_COUNT) {
		dev_err(&spi->dev,
			"%s: unsupported session count=%u\n",
			__func__, sdl_instance->num_sessions);
		ret = -EINVAL;
		goto err_wakeup;
	}

	/* allocate sufficient space for our sessions */
	sdl_instance->sessions = devm_kzalloc(&spi->dev,
					      sizeof(struct sdl_ipc_session) * sdl_instance->num_sessions,
					      GFP_KERNEL);
	if (!sdl_instance->sessions) {
		dev_err(&spi->dev,
			"%s: failed to allocate sessions array\n",
			__func__);
		ret = -ENOMEM;
		goto err_wakeup;
	}

	/* now initialize our sessions */
	ret = sdl_ipc_session_init(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed session init; ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}

	/* initialize our transport layer */
	ret = sdl_ipc_transport_init(sdl_instance, &sdl_instance->transport);
	if (ret) {
		dev_err(&spi->dev, "%s: failed transport init; ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}

	/* as part of our init, we may have altered the spi device config */
	ret = spi_setup(spi);
	if (ret) {
		dev_err(&spi->dev, "%s: failed spi_setup(); ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}

	/* now let's kick things off */
	ret = sdl_ipc_datalink_run(&sdl_instance->datalink);
	if (ret) {
		dev_err(&spi->dev, "%s: failed datalink run; ret=%d\n",
			__func__, ret);
		goto err;
	}

	return 0;

err:
	if (sdl_ipc_transport_cleanup(&sdl_instance->transport))
		dev_warn(&spi->dev, "%s: transport cleanup failed\n", __func__);
err_wakeup:
	wakeup_source_unregister(sdl_instance->ws);
	free_cop_status_irq(sdl_instance);
	put_cop_kobject(sdl_instance);
	return ret;
}

static void sdl_ipc_remove(struct spi_device *spi)
{
	struct sdl_ipc_instance *sdl_instance = spi_get_drvdata(spi);

	dev_info(&sdl_instance->spi->dev, "%s\n", __func__);

	free_cop_status_irq(sdl_instance);

	if (sdl_ipc_datalink_remove(&sdl_instance->datalink))
		dev_warn(&spi->dev, "%s: datalink remove failed\n", __func__);

	if (sdl_ipc_transport_cleanup(&sdl_instance->transport))
		dev_warn(&spi->dev, "%s: transport cleanup failed\n", __func__);

	if (sdl_ipc_session_cleanup(sdl_instance))
		dev_warn(&spi->dev, "%s: sessions cleanup failed\n", __func__);

	/* must be called after sdl_ipc_session_cleanup() */
	put_cop_kobject(sdl_instance);

	wakeup_source_unregister(sdl_instance->ws);
}

static void sdl_ipc_shutdown(struct spi_device *spi)
{
	struct sdl_ipc_instance *sdl_instance = spi_get_drvdata(spi);

	dev_info(&sdl_instance->spi->dev, "%s\n", __func__);
	sdl_ipc_remove(spi);
}

static int sdl_ipc_pm_prepare(struct device *dev)
{
	dev_dbg(dev, "%s\n", __func__);
	return 0;
}

static void sdl_ipc_pm_complete(struct device *dev)
{
	dev_dbg(dev, "%s\n", __func__);
}

static int sdl_ipc_pm_suspend(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct sdl_ipc_instance *sdl_instance = spi_get_drvdata(spi);
	int ret;

	dev_info(dev, "%s\n", __func__);

	ret = sdl_ipc_datalink_suspend(&sdl_instance->datalink);
	if (ret) {
		dev_err(dev,
			"%s: failed datalink suspend; ret=%d\n",
			__func__, ret);
		return ret;
	}

	ret = sdl_ipc_transport_suspend(&sdl_instance->transport);
	if (ret) {
		dev_err(dev,
			"%s: failed transport suspend; ret=%d\n",
			__func__, ret);
		return ret;
	}

  gpiod_set_value(sdl_instance->gpio_soc_status_out_cop, SET_AP_SLEEP_MODE);
	return 0;
}

static int sdl_ipc_pm_resume(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct sdl_ipc_instance *sdl_instance = spi_get_drvdata(spi);
	int ret;

	dev_info(dev, "%s\n", __func__);

  gpiod_set_value(sdl_instance->gpio_soc_status_out_cop, SET_AP_AWAKE_MODE);

	ret = sdl_ipc_datalink_resume(&sdl_instance->datalink);
	if (ret) {
		dev_err(dev,
			"%s: failed datalink resume; ret=%d\n",
			__func__, ret);
		return ret;
	}

	ret = sdl_ipc_transport_resume(&sdl_instance->transport);
	if (ret) {
		dev_err(dev,
			"%s: failed transport resume; ret=%d\n",
			__func__, ret);
		return ret;
	}

	return 0;
}

#define SDL_PM_WS_REFCOUNT_WARN_THRESH	20
void sdl_ipc_pm_stay_awake(struct sdl_ipc_instance *sdl)
{
	struct device *dev = &sdl->spi->dev;
	unsigned long flags;

	spin_lock_irqsave(&sdl->pm_ws_lock, flags);

	if (unlikely(sdl->pm_ws_refcount < 0)) {
		dev_err(dev, "%s: invalid refcount=%d\n",
			__func__, sdl->pm_ws_refcount);
		sdl->pm_ws_refcount = 0;
	}

	if (sdl->pm_ws_refcount == 0)
		__pm_stay_awake(sdl->ws);

	++sdl->pm_ws_refcount;

	/* detect mismatched stay_awake()/relax() usage */
	if (unlikely(sdl->pm_ws_refcount >= SDL_PM_WS_REFCOUNT_WARN_THRESH))
		dev_warn_ratelimited(dev,
				     "%s: likely mismatched WS usage refcount=%d\n",
				     __func__, sdl->pm_ws_refcount);

	spin_unlock_irqrestore(&sdl->pm_ws_lock, flags);
}

void sdl_ipc_pm_relax(struct sdl_ipc_instance *sdl)
{
	struct device *dev = &sdl->spi->dev;
	unsigned long flags;

	spin_lock_irqsave(&sdl->pm_ws_lock, flags);
	if (unlikely(sdl->pm_ws_refcount < 0)) {
		dev_err(dev, "%s: invalid refcount=%d\n",
			__func__, sdl->pm_ws_refcount);
		sdl->pm_ws_refcount = 0;
	}

	if (sdl->pm_ws_refcount == 1)
		__pm_relax(sdl->ws);

	/* detect mismatched stay_awake()/relax() usage */
	if (unlikely(sdl->pm_ws_refcount == 0))
		dev_warn(dev, "%s: called relax with refcount=0\n",
			 __func__);
	else
		--sdl->pm_ws_refcount;

	spin_unlock_irqrestore(&sdl->pm_ws_lock, flags);
}

static const struct of_device_id sdl_ipc_of_match[] = {
	{ .compatible = "meta,sdl-ipc", },
	{ }
};
MODULE_DEVICE_TABLE(of, sdl_ipc_of_match);

static const struct spi_device_id sdl_ipc_id_table[] = {
	{ .name = "sdl-ipc", },
	{},
};
MODULE_DEVICE_TABLE(spi, sdl_ipc_id_table);

static const struct dev_pm_ops sdl_ipc_pm = {
	.prepare = sdl_ipc_pm_prepare,
	.complete = sdl_ipc_pm_complete,
	.suspend = sdl_ipc_pm_suspend,
	.resume = sdl_ipc_pm_resume,
};

static struct spi_driver sdl_ipc_spi_driver = {
	.driver = {
		.name = "sdl_ipc",
		.of_match_table = sdl_ipc_of_match,
		.pm = &sdl_ipc_pm,
	},
	.id_table = sdl_ipc_id_table,
	.probe = sdl_ipc_probe,
	.remove = sdl_ipc_remove,
	.shutdown = sdl_ipc_shutdown,
};

module_spi_driver(sdl_ipc_spi_driver);
MODULE_SOFTDEP("pre: rpmsg_ctrl");
MODULE_DESCRIPTION("SPI DataLink IPC driver");
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Daniel J. Ogorchock");
