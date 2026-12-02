// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026, Meta Platforms, Inc. and affiliates.
 *
 * Novatek NT383xx Touch Inject Driver
 *
 * This module implements a sysfs interface for injecting synthetic
 * touch events into the Linux input subsystem via input_mt_slot()
 * and input_report_abs(). Events appear on the same eventX device
 * (NVTCapacitiveTouchScreen) as real hardware touches, so Android's
 * InputDispatcher processes them identically.
 *
 * Usage from userspace:
 *   echo "finger_id type x y pressure" > /sys/bus/i2c/devices/<bus>-<addr>/novatek_touch_inject
 *
 * Where:
 *   finger_id: 0 or 1 (2-finger panel)
 *   type:      1=DOWN, 2=MOVE, 3=UP
 *   x:         0-465
 *   y:         0-465
 *   pressure:  0-255
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/sysfs.h>

#include "nt383xx.h"

/* Touch event types matching Novatek IC protocol */
#define NVT_TOUCH_TYPE_NONE	0
#define NVT_TOUCH_TYPE_DOWN	1
#define NVT_TOUCH_TYPE_MOVE	2
#define NVT_TOUCH_TYPE_UP	3

/* Maximum fingers supported by NT383xx */
#define NVT_INJECT_MAX_FINGERS	2

/* Panel resolution */
#define NVT_INJECT_MAX_X	465
#define NVT_INJECT_MAX_Y	465

/*
 * novatek_touch_inject_store - Sysfs store for touch event injection
 *
 * Format: "finger_id type x y pressure"
 *   finger_id: 0 or 1
 *   type: 1=DOWN, 2=MOVE, 3=UP
 *   x: 0-465
 *   y: 0-465
 *   pressure: 0-255
 *
 * Multiple events can be written in one call, separated by newlines.
 * A SYN_REPORT is sent after all events in a single write are processed.
 */
static ssize_t novatek_touch_inject_store(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t count)
{
	struct nvt_ts_data *ts_data = dev_get_drvdata(dev);
	const char *p = buf;
	int finger_id, type, x, y, pressure;
	int parsed = 0;
	int ret;

	if (!ts_data) {
		NVT_ERR("Touch data not available\n");
		return -ENODEV;
	}

	if (!ts_data->input_dev) {
		NVT_ERR("Input device not available\n");
		return -ENODEV;
	}

	/* Reject injection if touch is offloaded to MCU */
	if (ts_data->touch_offload != 0) {
		NVT_ERR("Cannot inject: touch offloaded to MCU (state=%d)\n",
			ts_data->touch_offload);
		return -EBUSY;
	}

	mutex_lock(&ts_data->lock);

	/* Parse one or more "finger_id type x y pressure" lines */
	while (p < buf + count) {
		/* Skip whitespace/newlines between entries */
		while (p < buf + count && (*p == '\n' || *p == '\r' ||
		       *p == ' ' || *p == '\t'))
			p++;

		if (p >= buf + count)
			break;

		ret = sscanf(p, "%d %d %d %d %d",
			     &finger_id, &type, &x, &y, &pressure);
		if (ret != 5) {
			NVT_ERR("Invalid format at offset %td, expected "
				"'finger_id type x y pressure'\n", p - buf);
			break;
		}

		/* Validate parameters */
		if (finger_id < 0 || finger_id >= NVT_INJECT_MAX_FINGERS) {
			NVT_ERR("Invalid finger_id %d (max %d)\n",
				finger_id, NVT_INJECT_MAX_FINGERS - 1);
			break;
		}
		if (type < NVT_TOUCH_TYPE_DOWN || type > NVT_TOUCH_TYPE_UP) {
			NVT_ERR("Invalid type %d (1=DOWN, 2=MOVE, 3=UP)\n",
				type);
			break;
		}
		if (x < 0 || x > NVT_INJECT_MAX_X ||
		    y < 0 || y > NVT_INJECT_MAX_Y) {
			NVT_ERR("Coordinates out of range: (%d,%d) max (%d,%d)\n",
				x, y, NVT_INJECT_MAX_X, NVT_INJECT_MAX_Y);
			break;
		}
		if (pressure < 0 || pressure > 255)
			pressure = (type == NVT_TOUCH_TYPE_UP) ? 0 : 50;

		/* Report touch event via input subsystem */
		input_mt_slot(ts_data->input_dev, finger_id);

		if (type == NVT_TOUCH_TYPE_UP) {
			input_mt_report_slot_state(ts_data->input_dev,
						   MT_TOOL_FINGER, false);
		} else {
			input_mt_report_slot_state(ts_data->input_dev,
						   MT_TOOL_FINGER, true);
			input_report_abs(ts_data->input_dev,
					 ABS_MT_POSITION_X, x);
			input_report_abs(ts_data->input_dev,
					 ABS_MT_POSITION_Y, y);
			input_report_abs(ts_data->input_dev,
					 ABS_MT_PRESSURE, pressure);
			input_report_abs(ts_data->input_dev,
					 ABS_MT_TOUCH_MAJOR, pressure);
		}

		parsed++;

		/* Advance to next line */
		while (p < buf + count && *p != '\n')
			p++;
	}

	if (parsed > 0) {
		/* Send SYN_REPORT after all events in this write */
		input_mt_report_pointer_emulation(ts_data->input_dev, false);
		input_sync(ts_data->input_dev);
		NVT_LOG("Injected %d touch event(s)\n", parsed);
	}

	mutex_unlock(&ts_data->lock);

	return count;
}

/*
 * novatek_touch_inject_show - Show injection status
 */
static ssize_t novatek_touch_inject_show(struct device *dev,
					 struct device_attribute *attr,
					 char *buf)
{
	struct nvt_ts_data *ts_data = dev_get_drvdata(dev);

	if (!ts_data)
		return scnprintf(buf, PAGE_SIZE, "error: no ts_data\n");

	return scnprintf(buf, PAGE_SIZE,
			 "inject_supported=1\n"
			 "touch_offload=%d\n"
			 "irq_enabled=%d\n"
			 "format: finger_id type x y pressure\n"
			 "  finger_id: 0-%d\n"
			 "  type: 1=DOWN, 2=MOVE, 3=UP\n"
			 "  x: 0-%d, y: 0-%d\n"
			 "  pressure: 0-255\n",
			 ts_data->touch_offload,
			 ts_data->irq_enabled,
			 NVT_INJECT_MAX_FINGERS - 1,
			 NVT_INJECT_MAX_X, NVT_INJECT_MAX_Y);
}

static DEVICE_ATTR_RW(novatek_touch_inject);

static struct attribute *nvt_touch_inject_attrs[] = {
	&dev_attr_novatek_touch_inject.attr,
	NULL
};

static const struct attribute_group nvt_touch_inject_attr_group = {
	.attrs = nvt_touch_inject_attrs,
};

/*
 * nvt_touch_inject_sysfs_init - Create touch inject sysfs node
 *
 * Called from nvt_ts_probe() after input device is registered.
 *
 * Return: 0 on success, negative errno on failure
 */
int nvt_touch_inject_sysfs_init(struct nvt_ts_data *ts_data)
{
	int ret;

	if (!ts_data || !ts_data->client) {
		NVT_ERR("Invalid touch data\n");
		return -EINVAL;
	}

	ret = sysfs_create_group(&ts_data->client->dev.kobj,
				 &nvt_touch_inject_attr_group);
	if (ret) {
		NVT_ERR("Failed to create touch inject sysfs: %d\n", ret);
		return ret;
	}

	NVT_LOG("Touch inject sysfs created: "
		"/sys/bus/i2c/devices/%s/novatek_touch_inject\n",
		dev_name(&ts_data->client->dev));

	return 0;
}

/*
 * nvt_touch_inject_sysfs_deinit - Remove touch inject sysfs node
 */
void nvt_touch_inject_sysfs_deinit(struct nvt_ts_data *ts_data)
{
	if (!ts_data || !ts_data->client) {
		NVT_ERR("Invalid touch data\n");
		return;
	}

	sysfs_remove_group(&ts_data->client->dev.kobj,
			   &nvt_touch_inject_attr_group);

	NVT_LOG("Touch inject sysfs removed\n");
}
