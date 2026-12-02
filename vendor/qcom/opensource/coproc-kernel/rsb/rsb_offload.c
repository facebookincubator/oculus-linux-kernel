/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(msg) "rsb-offload:" msg

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/pm_wakeup.h>
#include "rsb_offload.h"
#include "rsb_rpmsg.h"
#include "pixart_ots.h"

struct rsb_offload_data {
	struct mutex glink_mutex;
	bool rsb_rpmsg;
	bool rsb_resp_cmplt;
	void *lhndl;
	char rx_buf[RSB_GLINK_INTENT_SIZE];
	wait_queue_head_t link_state_wait;
	int state;
	bool is_offloaded;
	struct kobject *kobj;
	atomic_t offload;
	struct mutex offload_mutex;
};

static struct class *rsb_class = NULL;
static struct rsb_offload_data *rsb_data = NULL;
static void *rsb_offload_drv = NULL;
static ots_sensor_egpio_offload_cb_t ots_cb = NULL;
static int rsb_enable_state = 1;

bool rsb_is_offloaded(void)
{
	if (!rsb_data)
		return false;

	return rsb_data->is_offloaded;
}
EXPORT_SYMBOL(rsb_is_offloaded);

void rsb_notify_glink_channel_state(bool state)
{
	if (!rsb_offload_drv) {
		pr_err("rsb_offload_drv is NULL in glink_channel_state\n");
		return;
	}
	struct rsb_offload_data *data = container_of(rsb_offload_drv, struct rsb_offload_data, lhndl);
	pr_err("%s: RSB-CTRL channel state: %d\n", __func__, state);
	data->rsb_rpmsg = state;
}

void rsb_rx_msg(void *data_ptr, int len)
{
	if (!rsb_offload_drv) {
		pr_err("rsb_offload_drv is NULL in rx_msg\n");
		return;
	}
	struct rsb_offload_data *data = container_of(rsb_offload_drv, struct rsb_offload_data, lhndl);
	struct rsb_gmi_msg *msg = (struct rsb_gmi_msg *)data_ptr;

	if (len < sizeof(u32)) {
		pr_err("Received message too short (%d bytes)\n", len);
		return;
	}
	mutex_lock(&data->glink_mutex);
	switch (msg->opcode) {
	case RSB_GMI_ACK_OFFLOAD:
		pr_err("Received ACK_OFFLOAD (%d bytes), resp=%u\n", len, msg->ack_data.resp);
		if (msg->ack_data.resp == RSB_GMI_SUCCESS)
			data->state = RSB_OFFLOAD_ENTER;
		else
			data->state = RSB_OFFLOAD_EXIT;
		pr_err("RSB state updated to %d after ACK\n", data->state);
		break;
	default:
		pr_err("Unknown ACK [opcode:%d] (%d bytes)\n", msg->opcode, len);
		break;
	}

	if (len > sizeof(data->rx_buf)) {
		pr_err("Received message too large (%d bytes), max allowed %zu\n", len, sizeof(data->rx_buf));
		mutex_unlock(&data->glink_mutex);
		return;
	}
	memcpy(data->rx_buf, data_ptr, len);
	data->rsb_resp_cmplt = true;
	wake_up(&data->link_state_wait);
	mutex_unlock(&data->glink_mutex);
}

int rsb_tx_msg(struct rsb_offload_data *data, void *msg, size_t len)
{
	int rc = 0;
	struct rsb_gmi_msg *resp_msg = NULL;

	if (!data) {
		pr_err("rsb_tx_msg: data is NULL\n");
		return -ENODEV;
	}
	mutex_lock(&data->glink_mutex);

	if (!data->rsb_rpmsg) {
		pr_err("rsb rpmsg not ready\n");
		rc = -ENODEV;
		goto out;
	}

	// Reset before sending
	WRITE_ONCE(data->rsb_resp_cmplt, false);

	rc = rsb_rpmsg_tx_msg(msg, len);
	if (rc) {
		pr_err("Failed to transmit message, rc=%d\n", rc);
		goto out;
	}

	mutex_unlock(&data->glink_mutex);
	rc = wait_event_timeout(data->link_state_wait,
				READ_ONCE(data->rsb_resp_cmplt),
				msecs_to_jiffies(TIMEOUT_MS));
	mutex_lock(&data->glink_mutex);
	if (rc == 0) {
		pr_err("RSB state at timeout: %d, resp_cmplt: %d\n", data->state, data->rsb_resp_cmplt);
		rc = -ETIMEDOUT;
		goto out;
	}

	resp_msg = (struct rsb_gmi_msg *)data->rx_buf;

	switch (resp_msg->ack_data.resp) {
	case RSB_GMI_SUCCESS:
		pr_info("rproc response: SUCCESS\n");
		rc = 0;
		break;
	case RSB_GMI_CONFIG_INVALID:
		pr_err("rproc response: config Invalid (code=%u)\n", resp_msg->ack_data.resp);
		rc = -EINVAL;
		break;
	case RSB_GMI_FAIL:
	default:
		pr_err("rproc response: FAILURE (code=%u)\n", resp_msg->ack_data.resp);
		rc = -EINVAL;
		break;
	}

out:
	mutex_unlock(&data->glink_mutex);
	return rc;
}

/**
 * rsb_offload_start - Sends an offload start/stop command to the remote processor
 * @enable: true to start offload, false to stop
 *
 * Constructs and sends an RSB message to control offload behavior on the remote processor.
 */

int rsb_offload_start(bool enable)
{
	int rc = 0;
	struct rsb_gmi_msg msg = {0};

	if (!rsb_offload_drv) {
		pr_err("rsb_offload_drv is NULL\n");
		return -ENODEV;
	}
	struct rsb_offload_data *data = container_of(rsb_offload_drv, struct rsb_offload_data, lhndl);

	msg.opcode = enable ? RSB_GMI_START_OFFLOAD : RSB_GMI_STOP_OFFLOAD;
	msg.start_data.config.op_mode = 2;

	if (enable) {
		msg.start_data.enable_voting = 1;
		msg.start_data.config_param = QAPI_RSB_CFG_SLEEP_MODE |
							QAPI_RSB_CFG_SLEEP1_PARAM |
							QAPI_RSB_CFG_SLEEP2_PARAM |
							QAPI_RSB_CFG_SLEEP3_PARAM |
							QAPI_RSB_CFG_MOTION_INT_INTERVAL |
							QAPI_RSB_CFG_MOTION_INT_THRESHOLD |
							QAPI_RSB_CFG_X_RESOLUTION;
		msg.start_data.config.res_x_lo = PIXART_PAT9401_DELTA_X_LO_DATA;
		msg.start_data.config.res_x_hi = PIXART_PAT9401_DELTA_X_HI_DATA;
		msg.start_data.config.sleep1 = PIXART_PAT9401_SLEEP1_SAMPLING_FREQ;
		msg.start_data.config.sleep2 = PIXART_PAT9401_SLEEP2_SAMPLING_FREQ;
		msg.start_data.config.sleep3 = PIXART_PAT9401_SLEEP3_SAMPLING_FREQ;
		msg.start_data.config.motion_interval = PIXART_PAT9401_MOTION_INETRVAL_DATA;
		msg.start_data.config.motion_threshold = PIXART_PAT9401_MOTION_THERSOLD_DATA;
	} else {
		msg.start_data.enable_voting = 0;
	}

	rc = rsb_tx_msg(data, &msg, sizeof(msg));
	if (rc)
		pr_err("RSB offload %s failed, rc=%d\n", enable ? "start" : "stop", rc);
	return rc;
}

void rsb_register_offload_cb(ots_sensor_egpio_offload_cb_t cb)
{
	ots_cb = cb;
}
EXPORT_SYMBOL(rsb_register_offload_cb);

/**
 * offload_store:
 * Handles writes to /sys/class/rsb/offload.
 * Behavior:
 * - mode = 1 → Offload RSB sensor to co-processor (disable locally).
 * - mode = 0 → Exit offload and regain control on main processor.
 *
 * @param buf: Input string ("0" or "1").
 * @return count on success, or error code.
 */
static ssize_t offload_store(const struct class *class,
							 const struct class_attribute *attr,
							 const char *buf,
							 size_t count)
{
	int mode = -EINVAL, rc = 0;

	if (!rsb_data) {
		pr_err("rsb/rpmsg not ready\n");
		return -ENODEV;
	}

	if (kstrtoint(buf, 10, &mode))
		return -EINVAL;

	if (!ots_cb) {
		pr_warn("ots_sensor_egpio_offload callback not registered\n");
		return -EAGAIN;
	}

	/* Early exit before locking */
	mutex_lock(&rsb_data->offload_mutex);

	if (mode == 1 &&
		(rsb_data->is_offloaded ||
		 rsb_data->state == RSB_OFFLOAD_IN_PROGRESS ||
		 rsb_data->state == RSB_OFFLOAD_ENTER)) {
		pr_err("RSB is already in offload or waiting for ACK, skipping\n");
		mutex_unlock(&rsb_data->offload_mutex);
		return count;
	}

	if (mode == 0 && !rsb_data->is_offloaded) {
		pr_err("RSB is already in active state, skipping\n");
		mutex_unlock(&rsb_data->offload_mutex);
		return count;
	}

	if (mode == 1) {
		rc = ots_cb(true);
		if (rc) {
			mutex_unlock(&rsb_data->offload_mutex);
			return rc;
		}

		rsb_data->state = RSB_OFFLOAD_IN_PROGRESS;
		rc = rsb_offload_start(true);
		if (rc) {
			pr_err("RSB offload entry failed with rc=%d (RPMSG timeout or remote not ready)", rc);
			rsb_data->state = RSB_OFFLOAD_EXIT;
			ots_cb(false);  // Revert eGPIO states
			rsb_data->is_offloaded = false;
			mutex_unlock(&rsb_data->offload_mutex);
			return rc;
		}

		rsb_data->is_offloaded = true;
		rsb_enable_state = 0;

	} else if (mode == 0) {
		rc = rsb_offload_start(false);
		if (rc)
			pr_err("RSB offload exit message failed, rc=%d\n", rc);

		rsb_data->state = RSB_OFFLOAD_EXIT;
		rsb_data->is_offloaded = false;

		rc = ots_cb(false);
		if (rc) {
			pr_err("RSB offload exit failed with rc=%d (GPIO/pinctrl restore issue)", rc);
			rsb_data->is_offloaded = true;
			rsb_data->state = RSB_OFFLOAD_ENTER;
			mutex_unlock(&rsb_data->offload_mutex);
			return rc;
		}
	} else {
		pr_err("Invalid RSB mode, skipping\n");
		mutex_unlock(&rsb_data->offload_mutex);
		return -EINVAL;
	}

	mutex_unlock(&rsb_data->offload_mutex);

	pr_debug("RSB offload mode set to %d\n", mode);
	return count;
}

/**
 * offload_show:
 * Displays current RSB offload state.
 * Returns:
 * - "unavailable" if rsb_data is not ready.
 * - Current state value otherwise.
 */
static ssize_t offload_show(const struct class *class,
							const struct class_attribute *attr,
							char *buf)
{
	if (!rsb_data)
		return sysfs_emit(buf, "unavailable\n");

	return sysfs_emit(buf, "%d\n", rsb_data->state);
}

static CLASS_ATTR_RW(offload);

/**
 * enable_store:
 * Handles writes to /sys/class/rsb/enable.
 * Behavior:
 * - mode = 0 → Disable RSB sensor (no-offload case).
 * - mode = 1 → Enable RSB sensor and regain control.
 */
static ssize_t enable_store(const struct class *class,
							const struct class_attribute *attr,
							const char *buf,
							size_t count)
{
	int mode = -EINVAL, rc = 0;

	if (!rsb_data) {
		pr_err("rsb/rpmsg not ready\n");
		return -ENODEV;
	}

	if (!ots_cb) {
		pr_warn("ots_sensor_egpio_offload callback not registered\n");
		return -EAGAIN;
	}

	if (kstrtoint(buf, 10, &mode))
		return -EINVAL;

	mutex_lock(&rsb_data->offload_mutex);

	/* Early exit if state is unchanged */
	if (mode == rsb_enable_state) {
		pr_debug("RSB enable state already %d, skipping\n", mode);
		mutex_unlock(&rsb_data->offload_mutex);
		return count;
	}

	if (mode == 0) {
		/* Power HAL disabling local ownership. */
		if (rsb_data->is_offloaded) {
			pr_debug("RSB already offloaded, keeping APPS disabled\n");
			rsb_enable_state = 0;
			mutex_unlock(&rsb_data->offload_mutex);
			return count;
		}

		rc = ots_cb(true);
		if (rc) {
			pr_err("RSB disable failed with rc=%d\n", rc);
			mutex_unlock(&rsb_data->offload_mutex);
			return rc;
		}
		rsb_enable_state = 0;

	} else if (mode == 1) {
		/*
		 * Never let APPS regain control while remote offload still owns
		 * the sensor. Power HAL will re-enable again after offload exit.
		 */
		if (rsb_data->is_offloaded ||
		    rsb_data->state == RSB_OFFLOAD_IN_PROGRESS ||
		    rsb_data->state == RSB_OFFLOAD_ENTER) {
			pr_info("Ignoring local enable while RSB is offloaded\n");
			rsb_enable_state = 1;
			mutex_unlock(&rsb_data->offload_mutex);
			return count;
		}

		rc = ots_cb(false);
		if (rc) {
			pr_err("RSB enable failed with rc=%d\n", rc);
			mutex_unlock(&rsb_data->offload_mutex);
			return rc;
		}
		rsb_enable_state = 1;

	} else {
		pr_err("Invalid RSB enable mode, skipping\n");
		mutex_unlock(&rsb_data->offload_mutex);
		return -EINVAL;
	}

	mutex_unlock(&rsb_data->offload_mutex);

	pr_debug("RSB enable state set to %d\n", mode);
	return count;
}

/**
 * enable_show:
 * Displays current RSB enable state.
 * Returns "1" if enabled, "0" if disabled.
 */
static ssize_t enable_show(const struct class *class,
						const struct class_attribute *attr,
						char *buf)
{
	if (!rsb_data)
		return sysfs_emit(buf, "unavailable\n");

	return sysfs_emit(buf, "%d\n", rsb_enable_state);
}
static CLASS_ATTR_RW(enable);

int rsb_offload_init(void)
{
	int ret = 0;

	rsb_data = kzalloc(sizeof(*rsb_data), GFP_KERNEL);
	if (!rsb_data)
		return -ENOMEM;
	rsb_offload_drv = &rsb_data->lhndl;
	mutex_init(&rsb_data->glink_mutex);
	mutex_init(&rsb_data->offload_mutex);
	init_waitqueue_head(&rsb_data->link_state_wait);
	rsb_data->state = RSB_OFFLOAD_EXIT;

	rsb_class = class_create("rsb");
	if (IS_ERR(rsb_class)) {
		ret = PTR_ERR(rsb_class);
		goto err_free_data;
	}

	ret = class_create_file(rsb_class, &class_attr_offload);
	if (ret)
		goto err_destroy_class;
	ret = class_create_file(rsb_class, &class_attr_enable);
	if (ret)
		goto err_destroy_class;
	rsb_channel_init(&rsb_notify_glink_channel_state, &rsb_rx_msg);
	pr_info("RSB offload sysfs interface initialized\n");
	return 0;

err_destroy_class:
	class_destroy(rsb_class);
err_free_data:
	kfree(rsb_data);
	rsb_data = NULL;
	return ret;
}

void rsb_offload_exit(void)
{
	if (rsb_class) {
		class_remove_file(rsb_class, &class_attr_offload);
		class_remove_file(rsb_class, &class_attr_enable);
		class_destroy(rsb_class);
	}
	kfree(rsb_data);
	rsb_data = NULL;
}

module_init(rsb_offload_init);
module_exit(rsb_offload_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm Technologies, Inc. RSB Offload Sysfs Driver");

