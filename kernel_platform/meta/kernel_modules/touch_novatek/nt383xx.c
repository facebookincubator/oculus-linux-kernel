/*
 * Copyright (C) 2020 Novatek, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/ktime.h>
#include <linux/gpio.h>
#include <linux/proc_fs.h>
#include <linux/input/mt.h>
#include <linux/of_gpio.h>
#include <linux/of_irq.h>
#include <linux/pinctrl/consumer.h>
#include <linux/atomic.h>
#include "nt383xx.h"
#include "meta_touch_analytics.h"

#define CREATE_TRACE_POINTS
#include "trace_nvt_touch.h"

/* Upper bound for the wake IRQ thread to wait for system resume. */
#define NVT_PM_RESUME_TIMEOUT_MS 500

/*
 * Palm detection constants.
 * The Novatek NT383xx IC firmware reports external events (including palm)
 * via a special point_data format:
 *   point_data[1] top 5 bits == 0x1E (0xF0 >> 3) indicates an external event
 *   point_data[2] == func_id: 4 = PALM
 *   point_data[3] == func_type: 1 = palm ON, 0 = palm OFF
 *
 * Note: point_data[0] is the I2C register address (0x01), so actual data
 * starts at point_data[1] -- same offset convention as MCU driver's
 * nvtk_process_event() which checks (point_data[0] >> 3) == NVTK_EXTERN_EVENT.
 */
#define NVT_EXTERN_EVENT_ID  0x1E  /* (0xF0 >> 3) -- external event marker */
#define NVT_PALM_FUNC_ID     4     /* func_id for palm in external event */
#define NVT_PALM_ON          1     /* func_type: palm detected */

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#if defined(CONFIG_DRM_PANEL)
#include <drm/drm_panel.h>
#elif defined(CONFIG_DRM_MSM)
#include <linux/msm_drm_notify.h>
#elif defined(CONFIG_FB)
#include <linux/notifier.h>
#include <linux/fb.h>
#elif defined(CONFIG_HAS_EARLYSUSPEND)
#include <linux/earlysuspend.h>
#endif
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) */
#if IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
#include <linux/soc/qcom/panel_event_notifier.h>
#endif
#endif

#if NVT_TOUCH_ESD_PROTECT
#include <linux/jiffies.h>
#endif /* #if NVT_TOUCH_ESD_PROTECT */

#if NVT_TOUCH_ESD_PROTECT
static struct delayed_work nvt_esd_check_work;
static struct workqueue_struct *nvt_esd_check_wq;
static unsigned long irq_timer = 0;
uint8_t esd_check = false;
uint8_t esd_retry = 0;
#endif /* #if NVT_TOUCH_ESD_PROTECT */

#if NVT_TOUCH_EXT_PROC
extern int32_t nvt_extra_proc_init(void);
extern void nvt_extra_proc_deinit(void);
#endif

#if NVT_TOUCH_MP
extern int32_t nvt_mp_proc_init(void);
extern void nvt_mp_proc_deinit(void);
#endif

struct nvt_ts_data *ts;

#if BOOT_UPDATE_FIRMWARE
#if BOOT_UPDATE_FIRMWARE_SYNC
extern int Update_Firmware_From_File(const char *fw_name);
#else
static struct workqueue_struct *nvt_fwu_wq;
extern void Boot_Update_Firmware(struct work_struct *work);
#endif // BOOT_UPDATE_FIRMWARE_SYNC

#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#if defined(CONFIG_DRM_PANEL)
static struct drm_panel *active_panel;
static int nvt_drm_panel_notifier_callback(struct notifier_block *self, unsigned long event, void *data);
#elif defined(_MSM_DRM_NOTIFY_H_)
static int nvt_drm_notifier_callback(struct notifier_block *self, unsigned long event, void *data);
#elif defined(CONFIG_FB)
static int nvt_fb_notifier_callback(struct notifier_block *self, unsigned long event, void *data);
#elif defined(CONFIG_HAS_EARLYSUSPEND)
static void nvt_ts_early_suspend(struct early_suspend *h);
static void nvt_ts_late_resume(struct early_suspend *h);
#endif
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) */
#if IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
static struct drm_panel *active_panel;
static void *notifier_cookie;
static void nvt_panel_notifier_callback(enum panel_event_notifier_tag tag,
		struct panel_event_notification *event, void *client_data);
#endif
#endif

static int nvt_pinctrl_select_active(struct nvt_ts_data *ts);
static int nvt_pinctrl_select_suspend(struct nvt_ts_data *ts);
static int nvt_pinctrl_select_release(struct nvt_ts_data *ts);

#if TOUCH_KEY_NUM > 0
const uint16_t touch_key_array[TOUCH_KEY_NUM] = {
	KEY_BACK,
	KEY_HOME,
	KEY_MENU
};
#endif

#if WAKEUP_GESTURE
const uint16_t gesture_key_array[] = {
	KEY_POWER,  //GESTURE_WORD_C
	KEY_WAKEUP, //GESTURE_WORD_W
	KEY_WAKEUP, //GESTURE_WORD_V
	KEY_WAKEUP, //GESTURE_DOUBLE_CLICK
	KEY_WAKEUP, //GESTURE_WORD_Z
	KEY_WAKEUP, //GESTURE_WORD_M
	KEY_WAKEUP, //GESTURE_WORD_O
	KEY_WAKEUP, //GESTURE_WORD_e
	KEY_WAKEUP, //GESTURE_WORD_S
	KEY_WAKEUP, //GESTURE_SLIDE_UP
	KEY_WAKEUP, //GESTURE_SLIDE_DOWN
	KEY_WAKEUP, //GESTURE_SLIDE_LEFT
	KEY_WAKEUP, //GESTURE_SLIDE_RIGHT
};
#endif

/*******************************************************
Description:
	Novatek touchscreen irq enable/disable function.

return:
	n.a.
*******************************************************/
void nvt_irq_enable(bool enable)
{
	struct irq_desc *desc;

	if (enable) {
		if (!ts->irq_enabled) {
			ts->irq_enabled = true;
			enable_irq(ts->client->irq);
			nvt_health_event(ts, NVT_HEV_IRQ_ON);
		}
	} else {
		if (ts->irq_enabled) {
			disable_irq(ts->client->irq);
			ts->irq_enabled = false;
			nvt_health_event(ts, NVT_HEV_IRQ_OFF);
		}
	}

	desc = irq_to_desc(ts->client->irq);
	NVT_LOG("enable=%d, desc->depth=%d\n", enable, desc->depth);
}

void nvt_irq_disable_locked(void)
{
	struct irq_desc *desc;

	lockdep_assert_held(&ts->lock);

	if (ts->irq_enabled) {
		ts->irq_enabled = false;
		disable_irq_nosync(ts->client->irq);
		nvt_health_event(ts, NVT_HEV_IRQ_OFF);
	}

	desc = irq_to_desc(ts->client->irq);
	NVT_LOG("enable=0, desc->depth=%d\n", desc->depth);
}

/*******************************************************
Description:
	Novatek touchscreen i2c read function.

return:
	Executive outcomes. 2---succeed. -5---I/O error
*******************************************************/
int32_t CTP_I2C_READ(struct i2c_client *client, uint16_t address, uint8_t *buf, uint16_t len)
{
	struct i2c_msg msgs[2];
	int32_t ret = -1;
	int32_t retries = 0;

	mutex_lock(&ts->xbuf_lock);

	msgs[0].flags = !I2C_M_RD;
	msgs[0].addr  = address;
	msgs[0].len   = 1;
	msgs[0].buf   = &buf[0];

	msgs[1].flags = I2C_M_RD;
	msgs[1].addr  = address;
	msgs[1].len   = len - 1;
	msgs[1].buf   = ts->xbuf;

	while (retries < 5) {
		ret = i2c_transfer(client->adapter, msgs, 2);
		if (ret == 2)	break;
		retries++;
	}

	if (unlikely(retries == 5)) {
		NVT_ERR("error, ret=%d\n", ret);
		soc_analytics_increment_i2c_failure();
		ret = -EIO;
	} else {
		memcpy(buf + 1, ts->xbuf, len - 1);
	}

	mutex_unlock(&ts->xbuf_lock);

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen i2c write function.

return:
	Executive outcomes. 1---succeed. -5---I/O error
*******************************************************/
int32_t CTP_I2C_WRITE(struct i2c_client *client, uint16_t address, uint8_t *buf, uint16_t len)
{
	struct i2c_msg msg;
	int32_t ret = -1;
	int32_t retries = 0;

	mutex_lock(&ts->xbuf_lock);

	msg.flags = !I2C_M_RD;
	msg.addr  = address;
	msg.len   = len;
	memcpy(ts->xbuf, buf, len);
	msg.buf   = ts->xbuf;

	while (retries < 5) {
		ret = i2c_transfer(client->adapter, &msg, 1);
		if (ret == 1)	break;
		retries++;
	}

	if (unlikely(retries == 5)) {
		NVT_ERR("error, ret=%d\n", ret);
		soc_analytics_increment_i2c_failure();
		ret = -EIO;
	}

	mutex_unlock(&ts->xbuf_lock);

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen set index/page/addr address.

return:
	Executive outcomes. 0---succeed. -5---access fail.
*******************************************************/
int32_t nvt_set_page(uint16_t i2c_addr, uint32_t addr)
{
	uint8_t buf[4] = {0};

	buf[0] = 0xFF;	//set index/page/addr command
	buf[1] = (addr >> 16) & 0xFF;
	buf[2] = (addr >> 8) & 0xFF;

	return CTP_I2C_WRITE(ts->client, i2c_addr, buf, 3);
}

int32_t nvt_deep_sleep(void) {
  uint8_t buf[2];
  buf[0] = EVENT_MAP_HOST_CMD;
  buf[1] = 0x11;
  return CTP_I2C_WRITE(ts->client, I2C_FW_Address, buf, 2);
}

/*******************************************************
Description:
	Novatek touchscreen reset MCU then into idle mode
    function.

return:
	n.a.
*******************************************************/
void nvt_sw_reset_idle(void)
{
	uint8_t buf[4]={0};

	//---write i2c cmds to reset idle---
	buf[0]=0x00;
	buf[1]=0xA5;
	CTP_I2C_WRITE(ts->client, I2C_HW_Address, buf, 2);

	msleep(15);
}

/*******************************************************
Description:
	Novatek touchscreen reset MCU (boot) function.

return:
	n.a.
*******************************************************/
void nvt_bootloader_reset(void)
{
	nvt_health_event(ts, NVT_HEV_RESET);
	uint8_t buf[8] = {0};

	NVT_LOG("start\n");

	//---write i2c cmds to reset---
	buf[0] = 0x00;
	buf[1] = 0x69;
	CTP_I2C_WRITE(ts->client, I2C_HW_Address, buf, 2);

	// need 35ms delay after bootloader reset
	msleep(35);

	NVT_LOG("end\n");
}

#define NVT_CMD_RECALIBRATE	0x23

/*
 * Ask the FW to re-baseline in place (host command 0x23 at 0x20050) instead
 * of resetting the IC. Novatek recommends this for display transitions: a TP
 * reset racing the transition can re-baseline against the wrong TX setup,
 * leaving Y-offset or ghost touches.
 */
static int32_t nvt_tp_recalibrate(void)
{
	uint8_t buf[2];
	int32_t ret;

	nvt_health_event(ts, NVT_HEV_RECAL);

	ret = nvt_set_page(I2C_FW_Address,
			   ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HOST_CMD);
	if (ret < 0)
		return ret;

	buf[0] = EVENT_MAP_HOST_CMD;
	buf[1] = NVT_CMD_RECALIBRATE;
	ret = CTP_I2C_WRITE(ts->client, I2C_FW_Address, buf, 2);
	if (ret < 0)
		return ret;

	NVT_LOG("TP recalibration requested\n");
	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen clear FW status function.

return:
	Executive outcomes. 0---succeed. -1---fail.
*******************************************************/
int32_t nvt_clear_fw_status(void)
{
	uint8_t buf[8] = {0};
	int32_t i = 0;
	const int32_t retry = 20;

	for (i = 0; i < retry; i++) {
		//---set xdata index to EVENT BUF ADDR---
		nvt_set_page(I2C_FW_Address, ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE);

		//---clear fw status---
		buf[0] = EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE;
		buf[1] = 0x00;
		CTP_I2C_WRITE(ts->client, I2C_FW_Address, buf, 2);

		//---read fw status---
		buf[0] = EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE;
		buf[1] = 0xFF;
		CTP_I2C_READ(ts->client, I2C_FW_Address, buf, 2);

		if (buf[1] == 0x00)
			break;

		usleep_range(10000, 10000);
	}

	if (i >= retry) {
		NVT_ERR("failed, i=%d, buf[1]=0x%02X\n", i, buf[1]);
		return -1;
	} else {
		return 0;
	}
}

/*******************************************************
Description:
	Novatek touchscreen check FW status function.

return:
	Executive outcomes. 0---succeed. -1---failed.
*******************************************************/
int32_t nvt_check_fw_status(void)
{
	uint8_t buf[8] = {0};
	int32_t i = 0;
	const int32_t retry = 50;

	usleep_range(20000, 20000);

	for (i = 0; i < retry; i++) {
		//---set xdata index to EVENT BUF ADDR---
		nvt_set_page(I2C_FW_Address, ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE);

		//---read fw status---
		buf[0] = EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE;
		buf[1] = 0x00;
		CTP_I2C_READ(ts->client, I2C_FW_Address, buf, 2);

		if ((buf[1] & 0xF0) == 0xA0)
			break;

		usleep_range(10000, 10000);
	}

	if (i >= retry) {
		NVT_ERR("failed, i=%d, buf[1]=0x%02X\n", i, buf[1]);
		return -1;
	} else {
		return 0;
	}
}

/*******************************************************
Description:
	Novatek touchscreen check FW reset state function.

return:
	Executive outcomes. 0---succeed. -1---failed.
*******************************************************/
int32_t nvt_check_fw_reset_state(RST_COMPLETE_STATE check_reset_state)
{
	uint8_t buf[8] = {0};
	int32_t ret = 0;
	int32_t retry = 0;

	while (1) {
		usleep_range(10000, 10000);

		//---read reset state---
		buf[0] = EVENT_MAP_RESET_COMPLETE;
		buf[1] = 0x00;
		CTP_I2C_READ(ts->client, I2C_FW_Address, buf, 6);

		if ((buf[1] >= check_reset_state) && (buf[1] <= RESET_STATE_MAX)) {
			ret = 0;
			break;
		}

		retry++;
		if(unlikely(retry > 100)) {
			NVT_ERR("error, retry=%d, buf[1]=0x%02X, 0x%02X, 0x%02X, 0x%02X, 0x%02X\n",
				retry, buf[1], buf[2], buf[3], buf[4], buf[5]);
			ret = -1;
			break;
		}
	}

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen get firmware related information
	function.

return:
	Executive outcomes. 0---success. -1---fail.
*******************************************************/
int32_t nvt_get_fw_info(void)
{
	uint8_t buf[64] = {0};
	uint32_t retry_count = 0;
	int32_t ret = 0;

info_retry:
	//---set xdata index to EVENT BUF ADDR---
	nvt_set_page(I2C_FW_Address, ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_FWINFO);

	//---read fw info---
	buf[0] = EVENT_MAP_FWINFO;
	CTP_I2C_READ(ts->client, I2C_FW_Address, buf, 39);
	if ((buf[1] + buf[2]) != 0xFF) {
		NVT_ERR("FW info is broken! fw_ver=0x%02X, ~fw_ver=0x%02X\n", buf[1], buf[2]);
		if (retry_count < 3) {
			retry_count++;
			NVT_ERR("retry_count=%d\n", retry_count);
			goto info_retry;
		} else {
			ts->fw_ver = 0;
			ts->max_button_num = TOUCH_KEY_NUM;
			NVT_ERR("Set default fw_ver=%d, max_button_num=%d!\n",
					ts->fw_ver, ts->max_button_num);
			ret = -1;
			goto out;
		}
	}
	ts->fw_ver = buf[1];
	ts->x_num = buf[3];
	ts->y_num = buf[4];
	ts->max_button_num = buf[11];
	ts->nvt_pid = (uint16_t)((buf[36] << 8) | buf[35]);
	NVT_LOG("fw_ver=0x%02X, fw_type=0x%02X, PID=0x%04X\n", ts->fw_ver, buf[14], ts->nvt_pid);

	ret = 0;
out:

	return ret;
}

/*******************************************************
  Create Device Node (Proc Entry)
*******************************************************/
#if NVT_TOUCH_PROC
static struct proc_dir_entry *NVT_proc_entry;
#define DEVICE_NAME	"NVTflash"

/*******************************************************
Description:
	Novatek touchscreen /proc/NVTflash read function.

return:
	Executive outcomes. 2---succeed. -5,-14---failed.
*******************************************************/
static ssize_t nvt_flash_read(struct file *file, char __user *buff, size_t count, loff_t *offp)
{
	uint8_t str[68] = {0};
	int32_t ret = -1;
	int32_t retries = 0;
	int8_t i2c_wr = 0;

	if (count > sizeof(str)) {
		NVT_ERR("error count=%zu\n", count);
		return -EFAULT;
	}

	if (copy_from_user(str, buff, count)) {
		NVT_ERR("copy from user error\n");
		return -EFAULT;
	}

#if NVT_TOUCH_ESD_PROTECT
	/*
	 * stop esd check work to avoid case that 0x77 report righ after here to enable esd check again
	 * finally lead to trigger esd recovery bootloader reset
	 */
	cancel_delayed_work_sync(&nvt_esd_check_work);
	nvt_esd_check_enable(false);
#endif /* #if NVT_TOUCH_ESD_PROTECT */

	i2c_wr = str[0] >> 7;

	if (i2c_wr == 0) {	//I2C write
		while (retries < 20) {
			ret = CTP_I2C_WRITE(ts->client, (str[0] & 0x7F), &str[2], str[1]);
			if (ret == 1)
				break;
			else
				NVT_ERR("error, retries=%d, ret=%d\n", retries, ret);

			retries++;
		}

		if (unlikely(retries == 20)) {
			NVT_ERR("error, ret = %d\n", ret);
			return -EIO;
		}

		return ret;
	} else if (i2c_wr == 1) {	//I2C read
		while (retries < 20) {
			ret = CTP_I2C_READ(ts->client, (str[0] & 0x7F), &str[2], str[1]);
			if (ret == 2)
				break;
			else
				NVT_ERR("error, retries=%d, ret=%d\n", retries, ret);

			retries++;
		}

		// copy buff to user if i2c transfer
		if (retries < 20) {
			if (copy_to_user(buff, str, count))
				return -EFAULT;
		}

		if (unlikely(retries == 20)) {
			NVT_ERR("error, ret = %d\n", ret);
			return -EIO;
		}

		return ret;
	} else {
		NVT_ERR("Call error, str[0]=%d\n", str[0]);
		return -EFAULT;
	}
}

/*******************************************************
Description:
	Novatek touchscreen /proc/NVTflash open function.

return:
	Executive outcomes. 0---succeed. -12---failed.
*******************************************************/
static int32_t nvt_flash_open(struct inode *inode, struct file *file)
{
	struct nvt_flash_data *dev;

	dev = kmalloc(sizeof(struct nvt_flash_data), GFP_KERNEL);
	if (dev == NULL) {
		NVT_ERR("Failed to allocate memory for nvt flash data\n");
		return -ENOMEM;
	}

	rwlock_init(&dev->lock);
	file->private_data = dev;

	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen /proc/NVTflash close function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t nvt_flash_close(struct inode *inode, struct file *file)
{
	struct nvt_flash_data *dev = file->private_data;

	if (dev)
		kfree(dev);

	return 0;
}

#ifdef HAVE_PROC_OPS
static const struct proc_ops nvt_flash_fops = {
	.proc_open = nvt_flash_open,
	.proc_release = nvt_flash_close,
	.proc_read = nvt_flash_read,
};
#else
static const struct file_operations nvt_flash_fops = {
	.owner = THIS_MODULE,
	.open = nvt_flash_open,
	.release = nvt_flash_close,
	.read = nvt_flash_read,
};
#endif

/*******************************************************
Description:
	Novatek touchscreen /proc/NVTflash initial function.

return:
	Executive outcomes. 0---succeed. -12---failed.
*******************************************************/
static int32_t nvt_flash_proc_init(void)
{
	NVT_proc_entry = proc_create(DEVICE_NAME, 0444, NULL,&nvt_flash_fops);
	if (NVT_proc_entry == NULL) {
		NVT_ERR("Failed!\n");
		return -ENOMEM;
	} else {
		NVT_LOG("Succeeded!\n");
	}

	NVT_LOG("============================================================\n");
	NVT_LOG("Create /proc/%s\n", DEVICE_NAME);
	NVT_LOG("============================================================\n");

	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen /proc/NVTflash deinitial function.

return:
	n.a.
*******************************************************/
static void nvt_flash_proc_deinit(void)
{
	if (NVT_proc_entry != NULL) {
		remove_proc_entry(DEVICE_NAME, NULL);
		NVT_proc_entry = NULL;
		NVT_LOG("Removed /proc/%s\n", DEVICE_NAME);
	}
}
#endif

#if WAKEUP_GESTURE
#define GESTURE_WORD_C          12
#define GESTURE_WORD_W          13
#define GESTURE_WORD_V          14
#define GESTURE_DOUBLE_CLICK    15
#define GESTURE_WORD_Z          16
#define GESTURE_WORD_M          17
#define GESTURE_WORD_O          18
#define GESTURE_WORD_e          19
#define GESTURE_WORD_S          20
#define GESTURE_SLIDE_UP        21
#define GESTURE_SLIDE_DOWN      22
#define GESTURE_SLIDE_LEFT      23
#define GESTURE_SLIDE_RIGHT     24
/* customized gesture id */
#define DATA_PROTOCOL           30

/* function page definition */
#define FUNCPAGE_GESTURE         1

/*******************************************************
Description:
	Novatek touchscreen wake up gesture key report function.

return:
	n.a.
*******************************************************/
void nvt_ts_wakeup_gesture_report(uint8_t gesture_id, uint8_t *data)
{
	uint32_t keycode = 0;
	uint8_t func_type = data[2];
	uint8_t func_id = data[3];

	/* support fw specifal data protocol */
	if ((gesture_id == DATA_PROTOCOL) && (func_type == FUNCPAGE_GESTURE)) {
		gesture_id = func_id;
	} else if (gesture_id > DATA_PROTOCOL) {
		NVT_ERR("gesture_id %d is invalid, func_type=%d, func_id=%d\n", gesture_id, func_type, func_id);
		return;
	}

	NVT_LOG("gesture_id = %d\n", gesture_id);

	switch (gesture_id) {
		case GESTURE_WORD_C:
			NVT_LOG("Gesture : Word-C.\n");
			keycode = gesture_key_array[0];
			break;
		case GESTURE_WORD_W:
			NVT_LOG("Gesture : Word-W.\n");
			keycode = gesture_key_array[1];
			break;
		case GESTURE_WORD_V:
			NVT_LOG("Gesture : Word-V.\n");
			keycode = gesture_key_array[2];
			break;
		case GESTURE_DOUBLE_CLICK:
			NVT_LOG("Gesture : Double Click.\n");
			keycode = gesture_key_array[3];
			break;
		case GESTURE_WORD_Z:
			NVT_LOG("Gesture : Word-Z.\n");
			keycode = gesture_key_array[4];
			break;
		case GESTURE_WORD_M:
			NVT_LOG("Gesture : Word-M.\n");
			keycode = gesture_key_array[5];
			break;
		case GESTURE_WORD_O:
			NVT_LOG("Gesture : Word-O.\n");
			keycode = gesture_key_array[6];
			break;
		case GESTURE_WORD_e:
			NVT_LOG("Gesture : Word-e.\n");
			keycode = gesture_key_array[7];
			break;
		case GESTURE_WORD_S:
			NVT_LOG("Gesture : Word-S.\n");
			keycode = gesture_key_array[8];
			break;
		case GESTURE_SLIDE_UP:
			NVT_LOG("Gesture : Slide UP.\n");
			keycode = gesture_key_array[9];
			break;
		case GESTURE_SLIDE_DOWN:
			NVT_LOG("Gesture : Slide DOWN.\n");
			keycode = gesture_key_array[10];
			break;
		case GESTURE_SLIDE_LEFT:
			NVT_LOG("Gesture : Slide LEFT.\n");
			keycode = gesture_key_array[11];
			break;
		case GESTURE_SLIDE_RIGHT:
			NVT_LOG("Gesture : Slide RIGHT.\n");
			keycode = gesture_key_array[12];
			break;
		default:
			break;
	}

	if (keycode > 0) {
		input_report_key(ts->input_dev, keycode, 1);
		input_sync(ts->input_dev);
		input_report_key(ts->input_dev, keycode, 0);
		input_sync(ts->input_dev);
	}
}
#endif

/*******************************************************
Description:
	Novatek touchscreen parse device tree function.

return:
	n.a.
*******************************************************/
static void nvt_parse_dt(struct device *dev)
{
	struct device_node *np = dev->of_node;

#if NVT_TOUCH_SUPPORT_HW_RST
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0))
	ts->reset_gpio = of_get_named_gpio(np, "novatek,reset-gpio", 0);
#else
	ts->reset_gpio = of_get_named_gpio_flags(np, "novatek,reset-gpio", 0, &ts->reset_flags);
#endif
	NVT_INF("novatek,reset-gpio=%d\n", ts->reset_gpio);
#endif
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0))
	ts->irq_gpio = of_get_named_gpio(np, "novatek,irq-gpio", 0);
#else
	ts->irq_gpio = of_get_named_gpio_flags(np, "novatek,irq-gpio", 0, &ts->irq_flags);
#endif
	NVT_INF("novatek,irq-gpio=%d\n", ts->irq_gpio);

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0))
	ts->soc_enable_gpio = of_get_named_gpio(np, "novatek,enable-soc-gpio", 0);
#else
	ts->soc_enable_gpio = of_get_named_gpio_flags(np, "novatek,enable-soc-gpio", 0, &ts->soc_enable_flags);
#endif
	ts->soc_enable_flags = GPIOF_OUT_INIT_HIGH;
	NVT_INF("novatek,soc_enable_gpio=%d flags = %x\n", ts->soc_enable_gpio, ts->soc_enable_flags);

	ts->support_mcu_only_touch = of_property_read_bool(np, "novatek,support-mcu-only-touch");
	NVT_INF("novatek,support-mcu-only-touch=%d\n", ts->support_mcu_only_touch);

	// Either pick up the firmware name from the device tree or use the default
	const char *fw_name = NULL;
	if (of_property_read_string(np, "novatek,fw_name", &fw_name) == 0) {
		strncpy(ts->fw_name, fw_name, MAX_FIRMWARE_NAME_LENGTH-1);
	} else {
		const char *prod_id = NULL;
		if (of_property_read_string(np, "novatek,prodID", &prod_id) == 0) {
			snprintf(ts->fw_name, MAX_FIRMWARE_NAME_LENGTH, "%s%s.bin", BOOT_UPDATE_FIRMWARE_NAME_PFX, prod_id);
		} else {
			NVT_ERR("novatek,prodID not available in DT");
		}
	}
	ts->fw_name[MAX_FIRMWARE_NAME_LENGTH-1] = '\0';
	NVT_INF("novatek,fw_name=%s\n", ts->fw_name);

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0))
	ts->nfc_irq_gpio = of_get_named_gpio(np, "novatek,nfc-gpio", 0);
#else
	ts->nfc_irq_gpio = of_get_named_gpio_flags(np, "novatek,nfc-gpio", 0, NULL);
#endif
	NVT_INF("NFC GPIO: %d\n", ts->nfc_irq_gpio);
}

/*******************************************************
Description:
	Novatek touchscreen config and request gpio

return:
	Executive outcomes. 0---succeed. not 0---failed.
*******************************************************/
static int nvt_gpio_config(struct nvt_ts_data *ts)
{
	int32_t ret = 0;

#if NVT_TOUCH_SUPPORT_HW_RST
	/* request RST-pin (Output/High) */
	if (gpio_is_valid(ts->reset_gpio)) {
		ret = gpio_request_one(ts->reset_gpio, GPIOF_OUT_INIT_HIGH, "NVT-tp-rst");
		if (ret) {
			NVT_ERR("Failed to request NVT-tp-rst GPIO\n");
			goto err_request_reset_gpio;
		}
	} else {
		NVT_ERR("RST is invalid\n");
		goto err_request_reset_gpio;
	}
#endif

	/* request INT-pin (Input) */
	if (gpio_is_valid(ts->irq_gpio)) {
		ret = gpio_request_one(ts->irq_gpio, GPIOF_IN, "NVT-int");
		if (ret) {
			NVT_ERR("Failed to request NVT-int GPIO\n");
			goto err_request_irq_gpio;
		}
	} else {
		NVT_ERR("IRQ gpio is invalid\n");
		goto err_request_irq_gpio;
	}

	if (gpio_is_valid(ts->soc_enable_gpio)) {
		ret = gpio_request_one(ts->soc_enable_gpio, ts->soc_enable_flags, "soc_enable_gpio");
		if (ret) {
			NVT_ERR("Failed to request soc_enble GPIO\n");
		}
	}
	// Not required for soc_enable_gpio to be valid

	return ret;

err_request_irq_gpio:
#if NVT_TOUCH_SUPPORT_HW_RST
	gpio_free(ts->reset_gpio);
err_request_reset_gpio:
#endif
	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen deconfig gpio

return:
	n.a.
*******************************************************/
static void nvt_gpio_deconfig(struct nvt_ts_data *ts)
{
	if (gpio_is_valid(ts->irq_gpio))
		gpio_free(ts->irq_gpio);
#if NVT_TOUCH_SUPPORT_HW_RST
	if (gpio_is_valid(ts->reset_gpio))
		gpio_free(ts->reset_gpio);
#endif
	if (gpio_is_valid(ts->soc_enable_gpio))
		gpio_free(ts->soc_enable_gpio);

	cancel_delayed_work_sync(&ts->nfc_coex_timeout_work);
	if (ts->nfc_irq > 0)
		free_irq(ts->nfc_irq, ts);
	if (gpio_is_valid(ts->nfc_irq_gpio))
		gpio_free(ts->nfc_irq_gpio);
}

/*******************************************************
Description:
	Novatek touchscreen pinctrl initialization function.
	Get pinctrl handle and lookup all pinctrl states.

return:
	Executive outcomes. 0---succeed. not 0---failed.
*******************************************************/
static int nvt_pinctrl_init(struct nvt_ts_data *ts)
{
	int ret = 0;

	ts->ts_pinctrl = devm_pinctrl_get(&ts->client->dev);
	if (IS_ERR_OR_NULL(ts->ts_pinctrl)) {
		ret = PTR_ERR(ts->ts_pinctrl);
		NVT_ERR("Failed to get pinctrl handle, ret=%d\n", ret);
		ts->ts_pinctrl = NULL;
		return ret;
	}

	ts->pinctrl_state_active = pinctrl_lookup_state(ts->ts_pinctrl, "pmx_ts_active");
	if (IS_ERR_OR_NULL(ts->pinctrl_state_active)) {
		ret = PTR_ERR(ts->pinctrl_state_active);
		NVT_ERR("Failed to lookup pmx_ts_active state, ret=%d\n", ret);
		ts->pinctrl_state_active = NULL;
		goto err_pinctrl_lookup;
	}

	ts->pinctrl_state_suspend = pinctrl_lookup_state(ts->ts_pinctrl, "pmx_ts_suspend");
	if (IS_ERR_OR_NULL(ts->pinctrl_state_suspend)) {
		ret = PTR_ERR(ts->pinctrl_state_suspend);
		NVT_ERR("Failed to lookup pmx_ts_suspend state, ret=%d\n", ret);
		ts->pinctrl_state_suspend = NULL;
		goto err_pinctrl_lookup;
	}

	ts->pinctrl_state_release = pinctrl_lookup_state(ts->ts_pinctrl, "pmx_ts_release");
	if (IS_ERR_OR_NULL(ts->pinctrl_state_release)) {
		ret = PTR_ERR(ts->pinctrl_state_release);
		NVT_ERR("Failed to lookup pmx_ts_release state, ret=%d\n", ret);
		ts->pinctrl_state_release = NULL;
		goto err_pinctrl_lookup;
	}

	ret = nvt_pinctrl_select_active(ts);
	if (ret) {
		NVT_ERR("Failed to select pmx_ts_active state, ret=%d\n", ret);
		goto err_pinctrl_select;
	}

	NVT_INF("Pinctrl initialized successfully with all states\n");
	return 0;

err_pinctrl_select:
err_pinctrl_lookup:
	devm_pinctrl_put(ts->ts_pinctrl);
	ts->ts_pinctrl = NULL;
	ts->pinctrl_state_active = NULL;
	ts->pinctrl_state_suspend = NULL;
	ts->pinctrl_state_release = NULL;
	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen pinctrl set active state function.

return:
	Executive outcomes. 0---succeed. not 0---failed.
*******************************************************/
static int nvt_pinctrl_select_active(struct nvt_ts_data *ts)
{
	int ret = 0;

	if (IS_ERR_OR_NULL(ts->ts_pinctrl) || IS_ERR_OR_NULL(ts->pinctrl_state_active)) {
		NVT_ERR("Pinctrl or active state is invalid\n");
		return -EINVAL;
	}

	ret = pinctrl_select_state(ts->ts_pinctrl, ts->pinctrl_state_active);
	if (ret) {
		NVT_ERR("Failed to select pmx_ts_active state, ret=%d\n", ret);
		return ret;
	}

	NVT_LOG("Pinctrl set to active state\n");
	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen pinctrl set suspend state function.

return:
	Executive outcomes. 0---succeed. not 0---failed.
*******************************************************/
static int nvt_pinctrl_select_suspend(struct nvt_ts_data *ts)
{
	int ret = 0;

	if (IS_ERR_OR_NULL(ts->ts_pinctrl) || IS_ERR_OR_NULL(ts->pinctrl_state_suspend)) {
		NVT_ERR("Pinctrl or suspend state is invalid\n");
		return -EINVAL;
	}

	ret = pinctrl_select_state(ts->ts_pinctrl, ts->pinctrl_state_suspend);
	if (ret) {
		NVT_ERR("Failed to select pmx_ts_suspend state, ret=%d\n", ret);
		return ret;
	}

	NVT_LOG("Pinctrl set to suspend state\n");
	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen pinctrl set release state function.

return:
	Executive outcomes. 0---succeed. not 0---failed.
*******************************************************/
static int nvt_pinctrl_select_release(struct nvt_ts_data *ts)
{
	int ret = 0;

	if (IS_ERR_OR_NULL(ts->ts_pinctrl) || IS_ERR_OR_NULL(ts->pinctrl_state_release)) {
		NVT_ERR("Pinctrl or release state is invalid\n");
		return -EINVAL;
	}

	ret = pinctrl_select_state(ts->ts_pinctrl, ts->pinctrl_state_release);
	if (ret) {
		NVT_ERR("Failed to select pmx_ts_release state, ret=%d\n", ret);
		return ret;
	}

	NVT_LOG("Pinctrl set to release state\n");
	return 0;
}

static uint8_t nvt_fw_recovery(uint8_t *point_data)
{
	uint8_t i = 0;
	uint8_t detected = true;

	/* check pattern */
	for (i=1 ; i<7 ; i++) {
		if (point_data[i] != 0x77) {
			detected = false;
			break;
		}
	}

	return detected;
}

#if NVT_TOUCH_ESD_PROTECT
void nvt_esd_check_enable(uint8_t enable)
{
	/* update interrupt timer */
	irq_timer = jiffies;
	/* clear esd_retry counter, if protect function is enabled */
	esd_retry = enable ? 0 : esd_retry;
	/* enable/disable esd check flag */
	esd_check = enable;
}

static void nvt_esd_check_func(struct work_struct *work)
{
	unsigned int timer = jiffies_to_msecs(jiffies - irq_timer);

	//NVT_ERR("esd_check = %d (retry %d)\n", esd_check, esd_retry);	//DEBUG

	if ((timer > NVT_TOUCH_ESD_CHECK_PERIOD) && esd_check) {
		nvt_ts_lock(ts);
		NVT_ERR("do ESD recovery, timer = %d, retry = %d\n", timer, esd_retry);
		/* do esd recovery, bootloader reset */
		nvt_bootloader_reset();
		nvt_ts_unlock(ts);
		/* update interrupt timer */
		irq_timer = jiffies;
		/* update esd_retry counter */
		esd_retry++;
	}

	queue_delayed_work(nvt_esd_check_wq, &nvt_esd_check_work,
			msecs_to_jiffies(NVT_TOUCH_ESD_CHECK_PERIOD));
}
#endif /* #if NVT_TOUCH_ESD_PROTECT */


/*******************************************************
Description:
    NFC coex timeout work function. Called when NFC coex
    has been active for longer than NFC_COEX_TIMEOUT_MS
    without a falling edge. Clears nfc_active to recover
    from a missed falling edge interrupt.
*******************************************************/
static void nvt_nfc_coex_timeout_work_func(struct work_struct *work)
{
    struct nvt_ts_data *ts = container_of(work, struct nvt_ts_data,
        nfc_coex_timeout_work.work);

    if (atomic_read(&ts->nfc_active)) {
        atomic_set(&ts->nfc_active, 0);
        NVT_INF("NFC coex timeout - missed falling edge, clearing nfc_active\n");
    }
}

/**
 * nvt_nfc_irq_handler - NFC interrupt handler
 * @irq: interrupt number
 * @dev_id: pointer to nvt_ts_data
 *
 * Called on both rising and falling edges of NFC GPIO.
 * Minimal handler: just reads GPIO state and sets the atomic flag.
 * All touch-related actions (synthetic UP, suppression) are deferred
 * to nvt_ts_work_func which already owns the mutex and input_dev.
 */
static irqreturn_t nvt_nfc_irq_handler(int irq, void *dev_id)
{
	struct nvt_ts_data *ts = dev_id;
	int nfc_gpio_state;

	/* Read NFC GPIO state to determine which edge */
	nfc_gpio_state = gpio_get_value(ts->nfc_irq_gpio);

	if (nfc_gpio_state) {
		/* Rising edge: NFC becomes ACTIVE */
		/* Set flag to suppress touch events */
		atomic_set(&ts->nfc_active, 1);
		schedule_delayed_work(&ts->nfc_coex_timeout_work, msecs_to_jiffies(NFC_COEX_TIMEOUT_MS));
		NVT_INF("NFC IRQ ACTIVE (rising edge) - suppressing touch\n");
	} else {
		/* Falling edge: NFC becomes INACTIVE */
		/* Clear flag to resume touch events */
		atomic_set(&ts->nfc_active, 0);
		cancel_delayed_work(&ts->nfc_coex_timeout_work);
		NVT_INF("NFC IRQ INACTIVE (falling edge) - resuming touch\n");
	}

	return IRQ_HANDLED;
}

/*******************************************************
Description:
	Novatek touchscreen NFC coexistence initialization.

return:
	0 on success, negative on failure (non-fatal).
*******************************************************/
static int nvt_nfc_coex_init(struct nvt_ts_data *ts)
{
	int ret = 0;

	/* Initialize NFC coexistence state */
	atomic_set(&ts->nfc_active, 0);

	/* Setup NFC interrupt GPIO */
	if (!gpio_is_valid(ts->nfc_irq_gpio)) {
		NVT_INF("NFC GPIO not configured, skipping NFC coex init\n");
		return 0;
	}

	ret = gpio_request_one(ts->nfc_irq_gpio, GPIOF_IN, "nfc_coex_gpio");
	if (ret) {
		NVT_ERR("Failed to request NFC GPIO %d: %d\n", ts->nfc_irq_gpio, ret);
		ts->nfc_irq_gpio = -EINVAL;
		return ret;
	}

	ret = gpio_direction_input(ts->nfc_irq_gpio);
	if (ret) {
		NVT_ERR("Failed to set NFC GPIO as input: %d\n", ret);
		gpio_free(ts->nfc_irq_gpio);
		ts->nfc_irq_gpio = -EINVAL;
		return ret;
	}

	/* Convert GPIO to IRQ number */
	ts->nfc_irq = gpio_to_irq(ts->nfc_irq_gpio);
	if (ts->nfc_irq <= 0) {
		NVT_ERR("Failed to convert GPIO %d to IRQ\n", ts->nfc_irq_gpio);
		gpio_free(ts->nfc_irq_gpio);
		ts->nfc_irq_gpio = -EINVAL;
		return -EINVAL;
	}

	/* Initialize watchdog timer before registering IRQ */
	INIT_DELAYED_WORK(&ts->nfc_coex_timeout_work, nvt_nfc_coex_timeout_work_func);

	/* Request IRQ for both rising and falling edges */
	ret = request_threaded_irq(
		ts->nfc_irq, NULL, nvt_nfc_irq_handler,
		IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
		"nfc_coex_irq", ts);
	if (ret) {
		NVT_ERR("Failed to request NFC IRQ %d: %d\n", ts->nfc_irq, ret);
		gpio_free(ts->nfc_irq_gpio);
		ts->nfc_irq_gpio = -EINVAL;
		ts->nfc_irq = -EINVAL;
		return ret;
	}

	NVT_INF("NFC coex IRQ %d registered (GPIO %d)\n", ts->nfc_irq, ts->nfc_irq_gpio);
	return 0;
}

/*******************************************************
Description:
	NFC coexistence check during touch event processing.
	Suppresses touch events when NFC is active and handles
	post-suppression until all fingers are released.

return:
	true if event was consumed (caller should return),
	false if normal processing should continue.
*******************************************************/
#ifdef CONFIG_NVT_NFC_TOUCH_SUPPRESS
static bool nvt_nfc_coex_handle(uint8_t *point_data)
{
	int nfc_active;
	uint32_t position;
	uint8_t input_id;
	int32_t i;

	nfc_active = atomic_read(&ts->nfc_active);
	if (nfc_active) {
		/*
		 * Release any active touches to prevent stuck fingers.
		 * We're already inside ts->lock and have read I2C data.
		 */
#if MT_PROTOCOL_B
		for (i = 0; i < ts->max_touch_num; i++) {
			if (ts->nfc_finger_active[i]) {
				NVT_INF("NFC coex: releasing finger %d (synthetic UP)\n", i);
				input_mt_slot(ts->input_dev, i);
				input_report_abs(ts->input_dev,
					ABS_MT_TOUCH_MAJOR, 0);
				input_report_abs(ts->input_dev,
					ABS_MT_PRESSURE, 0);
				input_mt_report_slot_state(ts->input_dev,
					MT_TOOL_FINGER, false);
				ts->nfc_finger_active[i] = 0;
			}
		}
#endif
		input_report_key(ts->input_dev, BTN_TOUCH, 0);
#if !MT_PROTOCOL_B
		input_mt_sync(ts->input_dev);
#endif
		input_sync(ts->input_dev);

		/*
		 * Check if we're suppressing a frame with active fingers.
		 * Their DOWNs are being blocked, so set nfc_touch_post_suppression
		 * to also block the subsequent MOVE/UP events after coex
		 * de-asserts.
		 *
		 * If nfc_touch_post_suppression is already set, check whether all
		 * fingers have been released while NFC is still active. If so,
		 * clear the flag now so the next touch after NFC de-asserts
		 * goes through immediately.
		 */
		if (!ts->nfc_touch_post_suppression) {
			for (i = 0; i < ts->max_touch_num; i++) {
				position = 1 + 6 * i;
				input_id = (uint8_t)(point_data[position + 0] >> 3);
				if (input_id >= 1 && input_id <= ts->max_touch_num) {
					ts->nfc_touch_post_suppression = true;
					NVT_INF("NFC: blocking DOWN for finger %d (id=%d), enabling post-NFC suppression\n",
						i, input_id);
					break;
				}
			}
		} else {
			bool any_active = false;

			for (i = 0; i < ts->max_touch_num; i++) {
				position = 1 + 6 * i;
				input_id = (uint8_t)(point_data[position + 0] >> 3);
				if ((input_id == 0) || (input_id > ts->max_touch_num))
					continue;
				if (((point_data[position] & 0x07) == 0x01) ||
				    ((point_data[position] & 0x07) == 0x02)) {
					any_active = true;
					break;
				}
			}
			if (!any_active) {
				ts->nfc_touch_post_suppression = false;
				NVT_INF("NFC: all fingers released during NFC, post suppression cleared\n");
			}
		}
		NVT_INF("NFC: suppressing touch frame\n");
		return true;
	}

	if (ts->nfc_touch_post_suppression) {
		bool any_finger_down = false;

		for (i = 0; i < ts->max_touch_num; i++) {
			position = 1 + 6 * i;
			input_id = (uint8_t)(point_data[position + 0] >> 3);
			if ((input_id == 0) || (input_id > ts->max_touch_num))
				continue;
			if (((point_data[position] & 0x07) == 0x01) ||
			    ((point_data[position] & 0x07) == 0x02)) {
				any_finger_down = true;
				NVT_INF("NFC: post-NFC finger %d (id=%d) still active, dropping\n",
					i, input_id);
				break;
			}
		}

		if (any_finger_down)
			return true;

		ts->nfc_touch_post_suppression = false;
		NVT_INF("NFC: post suppression cleared, all fingers released\n");
		return true;
	}

	return false;
}
#endif /* CONFIG_NVT_NFC_TOUCH_SUPPRESS */

/*******************************************************
Description:
	Handle FW recovery pattern detection and trigger
	ESD recovery if needed.

return:
	true if recovery was triggered (caller should skip
	normal processing), false otherwise.
*******************************************************/
static bool nvt_handle_fw_recovery(uint8_t *point_data)
{
	if (!nvt_fw_recovery(point_data))
		return false;

#if NVT_TOUCH_ESD_PROTECT
	nvt_esd_check_enable(true);
#endif
	return true;
}

/* Release all active multitouch slots; used for frames with no finger data. */
static void nvt_release_all_touches(void)
{
#if MT_PROTOCOL_B
	int32_t i;

	for (i = 0; i < ts->max_touch_num; i++) {
		input_mt_slot(ts->input_dev, i);
		input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0);
		input_report_abs(ts->input_dev, ABS_MT_PRESSURE, 0);
		input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, false);
	}
#endif
	input_report_key(ts->input_dev, BTN_TOUCH, 0);
	input_sync(ts->input_dev);
}

/*******************************************************
Description:
	Handle external events from the touch IC (palm detection).
	point_data[1] top 5 bits == 0x1E indicates an external
	event. Releases active touches (the frame has no finger
	data) and sends KEY_SLEEP on palm-on to trigger AOD entry.

return:
	true if an external event was handled (caller should
	return), false if normal touch processing should continue.
*******************************************************/
static bool nvt_handle_extern_event(uint8_t *point_data)
{
	uint8_t func_id;
	uint8_t func_type;

	if ((point_data[1] >> 3) != NVT_EXTERN_EVENT_ID)
		return false;

	nvt_release_all_touches();

	func_id = point_data[2];
	func_type = point_data[3];

	if (func_id != NVT_PALM_FUNC_ID) {
		ts->health.cnt.ext_other++;
		ts->health.cnt.ext_other_last_id = func_id;
		ts->health.cnt.ext_other_last_type = func_type;
		/* Consumed with all touches released; otherwise invisible. */
		pr_info_ratelimited("[%s] %s: unhandled extern event func_id=0x%02x func_type=0x%02x\n",
				    NVT_I2C_NAME, __func__, func_id, func_type);
	} else if (func_type == NVT_PALM_ON) {
		ts->health.cnt.ext_palm_on++;
	} else {
		ts->health.cnt.ext_palm_off++;
	}

	if (func_id == NVT_PALM_FUNC_ID) {
		if (func_type == NVT_PALM_ON && !ts->is_palm) {
			NVT_INF("Palm detected, sending KEY_SLEEP\n");
			ts->is_palm = true;

			/* Send KEY_SLEEP to trigger AOD entry */
			input_report_key(ts->input_dev, KEY_SLEEP, 1);
			input_sync(ts->input_dev);

			soc_analytics_increment_palm();
		} else if (func_type != NVT_PALM_ON && ts->is_palm) {
			NVT_INF("Palm released\n");
			ts->is_palm = false;

			input_report_key(ts->input_dev, KEY_SLEEP, 0);
			input_sync(ts->input_dev);
		}
	}

	return true;
}

/*******************************************************
Description:
	Handle LP (low power) wakeup gesture events.
	When the touch IC is in gesture mode during AOD,
	it reports gesture IDs instead of touch coordinates.

return:
	true if in LP mode and event was handled,
	false if not in LP mode.
*******************************************************/
static bool nvt_handle_lp_gesture(uint8_t *point_data)
{
	if (!ts->idle_mode)
		return false;

#if NVT_IDLE_MODE_EN
	{
		uint8_t input_id;

		pm_wakeup_event(&ts->input_dev->dev, 5000);
		input_id = (uint8_t)(point_data[1] >> 3);
		switch (input_id) {
		case GESTURE_CLICK:
			NVT_LOG("LP wakeup gesture detected, id=%d\n", input_id);
			ts->health.cnt.lp_wakeup++;
			input_report_key(ts->input_dev, KEY_WAKEUP, 1);
			input_sync(ts->input_dev);
			input_report_key(ts->input_dev, KEY_WAKEUP, 0);
			input_sync(ts->input_dev);
			break;
		default:
			NVT_LOG("LP unsupported wakeup gesture detected, id=%d\n", input_id);
		}
	}
#else
	/* Idle-mode wake-on-touch disabled: consume the LP frame without
	 * reporting KEY_WAKEUP so touch cannot wake the display.
	 */
	NVT_LOG("Idle mode disabled, ignoring LP wakeup gesture\n");
#endif

	return true;
}

/*******************************************************
Description:
	Handle touch frames while the display is in DOZE (AOD) state.

	With idle-mode wake-on-touch disabled (NVT_IDLE_MODE_EN == 0),
	suppress all touch reporting during DOZE: release any active
	touches and drop the frame so touch can neither wake the display
	nor inject input -- only a physical button press wakes it.

	When enabled, this is a no-op (returns false) so the normal
	finger-down handling (which reports KEY_POWER to wake) runs.

return:
	true if the frame was consumed (caller should return),
	false if normal touch processing should continue.
*******************************************************/
static bool nvt_handle_doze_mode(void)
{
#if NVT_IDLE_MODE_EN
	return false;
#else
#if MT_PROTOCOL_B
	int32_t i;
#endif

	if (!ts->doze_mode)
		return false;

	/* Release any active touches and drop the frame so no touch
	 * events are reported while in DOZE.
	 */
#if MT_PROTOCOL_B
	for (i = 0; i < ts->max_touch_num; i++) {
		input_mt_slot(ts->input_dev, i);
		input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0);
		input_report_abs(ts->input_dev, ABS_MT_PRESSURE, 0);
		input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, false);
	}
#endif
	input_report_key(ts->input_dev, BTN_TOUCH, 0);
#if !MT_PROTOCOL_B
	input_mt_sync(ts->input_dev);
#endif
	input_sync(ts->input_dev);

	NVT_LOG("DOZE mode, suppressing touch frame\n");
	return true;
#endif /* NVT_IDLE_MODE_EN */
}

/*******************************************************
Description:
	Process normal touch/finger events from point_data.
	Parses finger positions, reports multitouch events,
	and handles touch key buttons.
*******************************************************/
static void nvt_process_touch_events(uint8_t *point_data)
{
	uint32_t position;
	uint32_t input_x, input_y, input_w, input_p;
	uint8_t input_id;
#if MT_PROTOCOL_B
	uint8_t press_id[TOUCH_MAX_FINGER_NUM] = {0};
#endif
	int32_t i;
	int32_t finger_cnt = 0;
#if NVT_IDLE_MODE_EN
	bool wakeup_sent = false;
#endif

	for (i = 0; i < ts->max_touch_num; i++) {
		position = 1 + 6 * i;
		input_id = (uint8_t)(point_data[position + 0] >> 3);
		if ((input_id == 0) || (input_id > ts->max_touch_num))
			continue;

		if ((point_data[position] & 0x07) > 0x03 ||
		    (point_data[position] & 0x07) == 0x00) {
			ts->health.cnt.slot_other++;
			ts->health.cnt.slot_other_status_mask |=
				BIT(point_data[position] & 0x07);
		}

		if (((point_data[position] & 0x07) == 0x01) || ((point_data[position] & 0x07) == 0x02)) {	//finger down (enter & moving)
#if NVT_TOUCH_ESD_PROTECT
			/* update interrupt timer */
			irq_timer = jiffies;
#endif /* #if NVT_TOUCH_ESD_PROTECT */
			input_x = (uint32_t)(point_data[position + 1] << 4) + (uint32_t) (point_data[position + 3] >> 4);
			input_y = (uint32_t)(point_data[position + 2] << 4) + (uint32_t) (point_data[position + 3] & 0x0F);
			if ((input_x > TOUCH_MAX_WIDTH) || (input_y > TOUCH_MAX_HEIGHT)) {
				ts->health.cnt.bad_coord++;
				continue;
			}
			input_w = (uint32_t)(point_data[position + 4]);
			if (input_w == 0)
				input_w = 1;
			if (i < 2) {
				input_p = (uint32_t)(point_data[position + 5]) + (uint32_t)(point_data[i + 15] << 8);
				if (input_p > TOUCH_FORCE_NUM)
					input_p = TOUCH_FORCE_NUM;
			} else {
				input_p = (uint32_t)(point_data[position + 5]);
			}
			if (input_p == 0)
				input_p = 1;

#if NVT_IDLE_MODE_EN
			if (ts->doze_mode && !wakeup_sent) {
				input_report_key(ts->input_dev, KEY_POWER, 1);
				input_sync(ts->input_dev);
				input_report_key(ts->input_dev, KEY_POWER, 0);
				input_sync(ts->input_dev);
				ts->doze_mode = false;
				wakeup_sent = true;
			}
#endif

#if MT_PROTOCOL_B
			press_id[input_id - 1] = 1;
			input_mt_slot(ts->input_dev, input_id - 1);
			input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, true);
#else /* MT_PROTOCOL_B */
			input_report_abs(ts->input_dev, ABS_MT_TRACKING_ID, input_id - 1);
			input_report_key(ts->input_dev, BTN_TOUCH, 1);
#endif /* MT_PROTOCOL_B */

			input_report_abs(ts->input_dev, ABS_MT_POSITION_X, input_x);
			input_report_abs(ts->input_dev, ABS_MT_POSITION_Y, input_y);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, input_w);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE, input_p);

#if MT_PROTOCOL_B
#else /* MT_PROTOCOL_B */
			input_mt_sync(ts->input_dev);
#endif /* MT_PROTOCOL_B */

			finger_cnt++;
		}
	}

#if MT_PROTOCOL_B
	for (i = 0; i < ts->max_touch_num; i++) {
		if (press_id[i] != 1) {
			input_mt_slot(ts->input_dev, i);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE, 0);
			input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, false);
		}
	}

	input_report_key(ts->input_dev, BTN_TOUCH, (finger_cnt > 0));
#else /* MT_PROTOCOL_B */
	if (finger_cnt == 0) {
		input_report_key(ts->input_dev, BTN_TOUCH, 0);
		input_mt_sync(ts->input_dev);
	}
#endif /* MT_PROTOCOL_B */

#if TOUCH_KEY_NUM > 0
	if (point_data[13] == 0xF8) {
#if NVT_TOUCH_ESD_PROTECT
		/* update interrupt timer */
		irq_timer = jiffies;
#endif /* #if NVT_TOUCH_ESD_PROTECT */
		for (i = 0; i < ts->max_button_num; i++) {
			input_report_key(ts->input_dev, touch_key_array[i], ((point_data[14] >> i) & 0x01));
		}
	} else {
		for (i = 0; i < ts->max_button_num; i++) {
			input_report_key(ts->input_dev, touch_key_array[i], 0);
		}
	}
#endif

	input_sync(ts->input_dev);

	ts->health.cnt.frames++;
	if (finger_cnt > 0) {
		ts->health.cnt.finger_frames++;
		if (ts->health.prev_finger_cnt == 0)
			ts->health.cnt.downs++;
	}
	ts->health.prev_finger_cnt = finger_cnt;
	WRITE_ONCE(ts->health.last_frame_jiffies, jiffies);

#if defined(CONFIG_NVT_NFC_TOUCH_SUPPRESS) && MT_PROTOCOL_B
	/* Update persistent finger state for NFC coex synthetic UP injection */
	memcpy(ts->nfc_finger_active, press_id, sizeof(press_id));
#endif
}

#define POINT_DATA_LEN 17
/*******************************************************
Description:
	Novatek touchscreen work function.

return:
	n.a.
*******************************************************/
static irqreturn_t nvt_ts_work_func(int irq, void *data)
{
	int32_t ret = -1;
	uint8_t point_data[POINT_DATA_LEN + 1] = {0};
	ktime_t irq_timestamp;

#if WAKEUP_GESTURE
	uint8_t input_id = 0;
	if (!ts->bTouchIsAwake)
		pm_wakeup_event(&ts->input_dev->dev, 5000);
#endif

	/*
	 * A touch can wake the SoC from s2idle. The threaded handler then runs
	 * as soon as device IRQs are re-enabled, before the I2C adapter resumes,
	 * and every CTP_I2C_READ retry fails with -EACCES. Wait for this
	 * driver's system-resume callback, which runs after its parent adapter.
	 */
	if (READ_ONCE(ts->dev_pm_suspended) &&
	    !wait_for_completion_timeout(&ts->dev_pm_resume_completion,
					 msecs_to_jiffies(NVT_PM_RESUME_TIMEOUT_MS)))
		NVT_ERR("system resume not done after %d ms\n",
			NVT_PM_RESUME_TIMEOUT_MS);

	soc_analytics_increment_interrupt();
	atomic_inc(&ts->health.irq);
	WRITE_ONCE(ts->health.last_irq_jiffies, jiffies);
	irq_timestamp = ktime_get();
	trace_nvt_irq_enter(irq);
	nvt_ts_lock(ts);
	{
		/* Frames the controller reports while this thread waits are lost. */
		u32 wait_us = (u32)min_t(u64,
			div_u64(ts->health.lk.t0_ns - ktime_to_ns(irq_timestamp),
				NSEC_PER_USEC), U32_MAX);

		if (wait_us > ts->health.lk.irq_wait_max_us)
			ts->health.lk.irq_wait_max_us = wait_us;
		if (wait_us >= READ_ONCE(nvt_lock_long_us))
			ts->health.lk.irq_long_waits++;
	}

	/* A locked disable may leave a handler queued behind this mutex. */
	if (!ts->irq_enabled ||
	    ts->touch_offload != NVT_TOUCH_OFFLOAD_DISABLED) {
		ts->health.cnt.drop_not_owned++;
		trace_nvt_irq_exit(irq);
		nvt_ts_unlock(ts);
		return IRQ_HANDLED;
	}

	/*
	 * Always read I2C data first to clear the touch IC interrupt.
	 * If we don't read the data, the touch IC will keep interrupting us.
	 * We check NFC state after reading and drop the event if NFC is active.
	 */
	if (unlikely(ts->event_page_stale)) {
		/* Reading now would decode the 0x3F0xx registers as fingers. */
		if (nvt_set_page(I2C_FW_Address, ts->mmap->EVENT_BUF_ADDR) < 0) {
			ts->health.cnt.i2c_err++;
			goto XFER_ERROR;
		}
		ts->event_page_stale = false;
	}

	trace_nvt_i2c_read_start(POINT_DATA_LEN + 1);
	ret = CTP_I2C_READ(ts->client, I2C_FW_Address, point_data, POINT_DATA_LEN + 1);
	trace_nvt_i2c_read_done(ret);
	if (ret < 0) {
		NVT_ERR("CTP_I2C_READ failed.(%d)\n", ret);
		ts->health.cnt.i2c_err++;
		goto XFER_ERROR;
	}

#ifdef CONFIG_NVT_NFC_TOUCH_SUPPRESS
	if (nvt_nfc_coex_handle(point_data)) {
		ts->health.cnt.drop_nfc++;
		trace_nvt_irq_exit(irq);
		nvt_ts_unlock(ts);
		return IRQ_HANDLED;
	}
#endif /* CONFIG_NVT_NFC_TOUCH_SUPPRESS */

#if 0
	//--- dump I2C buf ---
	for (i = 0; i < 2; i++) {
		printk("%02X %02X %02X %02X %02X %02X  ",
			point_data[1+i*6], point_data[2+i*6], point_data[3+i*6], point_data[4+i*6], point_data[5+i*6], point_data[6+i*6]);
	}
	printk("\n");
#endif

	if (nvt_handle_fw_recovery(point_data)) {
		ts->health.cnt.drop_fw_recovery++;
		goto XFER_ERROR;
	}

#if WAKEUP_GESTURE
	if (!ts->bTouchIsAwake || ts->idle_mode) {
		input_id = (uint8_t)(point_data[1] >> 3);
		nvt_ts_wakeup_gesture_report(input_id, point_data);
		trace_nvt_irq_exit(irq);
		nvt_ts_unlock(ts);
		return IRQ_HANDLED;
	}
#endif

	if (nvt_handle_lp_gesture(point_data)) {
		ts->health.cnt.drop_lp++;
		trace_nvt_irq_exit(irq);
		nvt_ts_unlock(ts);
		return IRQ_HANDLED;
	}

	if (nvt_handle_extern_event(point_data)) {
		trace_nvt_irq_exit(irq);
		nvt_ts_unlock(ts);
		return IRQ_HANDLED;
	}

	if (nvt_handle_doze_mode()) {
		ts->health.cnt.drop_doze++;
		trace_nvt_irq_exit(irq);
		nvt_ts_unlock(ts);
		return IRQ_HANDLED;
	}

	trace_nvt_process_touch_start(0);
	input_set_timestamp(ts->input_dev, irq_timestamp);
	nvt_process_touch_events(point_data);
	trace_nvt_process_touch_done(0);

	// Distinguish between touch and palm analytic here
	soc_analytics_increment_touch();

XFER_ERROR:

	trace_nvt_irq_exit(irq);
	nvt_ts_unlock(ts);

	return IRQ_HANDLED;
}

/*******************************************************
Description:
	Novatek touchscreen check and stop crc reboot loop.

return:
	n.a.
*******************************************************/
void nvt_stop_crc_reboot(void)
{
	uint8_t buf[8] = {0};
	int32_t retry = 0;

	//read dummy buffer to check CRC fail reboot is happening or not

	//---change I2C index to prevent geting 0xFF, but not 0xFC---
	nvt_set_page(I2C_BLDR_Address, CHIP_VER_TRIM_ADDR);

	//---read to check if buf is 0xFC which means IC is in CRC reboot ---
	buf[0] = CHIP_VER_TRIM_ADDR & 0xFF;
	CTP_I2C_READ(ts->client, I2C_BLDR_Address, buf, 4);

	if ((buf[1] == 0xFC) ||
		((buf[1] == 0xFF) && (buf[2] == 0xFF) && (buf[3] == 0xFF))) {

		//IC is in CRC fail reboot loop, needs to be stopped!
		for (retry = 5; retry > 0; retry--) {

			//---write i2c cmds to reset idle : 1st---
			buf[0]=0x00;
			buf[1]=0xA5;
			CTP_I2C_WRITE(ts->client, I2C_HW_Address, buf, 2);

			//---write i2c cmds to reset idle : 2rd---
			buf[0]=0x00;
			buf[1]=0xA5;
			CTP_I2C_WRITE(ts->client, I2C_HW_Address, buf, 2);
			msleep(1);

			//---clear CRC_ERR_FLAG---
			nvt_set_page(I2C_BLDR_Address, 0x3F135);

			buf[0] = 0x35;
			buf[1] = 0xA5;
			CTP_I2C_WRITE(ts->client, I2C_BLDR_Address, buf, 2);

			//---check CRC_ERR_FLAG---
			nvt_set_page(I2C_BLDR_Address, 0x3F135);

			buf[0] = 0x35;
			buf[1] = 0x00;
			CTP_I2C_READ(ts->client, I2C_BLDR_Address, buf, 2);

			if (buf[1] == 0xA5)
				break;
		}
		if (retry == 0)
			NVT_ERR("CRC auto reboot is not able to be stopped! buf[1]=0x%02X\n", buf[1]);
	}

	return;
}

/*******************************************************
Description:
	Novatek touchscreen check chip version trim function.

return:
	Executive outcomes. 0---NVT IC. -1---not NVT IC.
*******************************************************/
static int8_t nvt_ts_check_chip_ver_trim(uint32_t chip_ver_trim_addr)
{
	uint8_t buf[8] = {0};
	int32_t retry = 0;
	int32_t list = 0;
	int32_t i = 0;
	int32_t found_nvt_chip = 0;
	int32_t ret = -1;

	nvt_bootloader_reset(); // NOT in retry loop

	//---Check for 5 times---
	for (retry = 5; retry > 0; retry--) {
		nvt_sw_reset_idle();

		buf[0] = 0x00;
		buf[1] = 0x35;
		CTP_I2C_WRITE(ts->client, I2C_HW_Address, buf, 2);
		msleep(10);

		nvt_set_page(I2C_BLDR_Address, chip_ver_trim_addr);

		buf[0] = chip_ver_trim_addr & 0xFF;
		buf[1] = 0x00;
		buf[2] = 0x00;
		buf[3] = 0x00;
		buf[4] = 0x00;
		buf[5] = 0x00;
		buf[6] = 0x00;
		CTP_I2C_READ(ts->client, I2C_BLDR_Address, buf, 7);
		NVT_LOG("buf[1]=0x%02X, buf[2]=0x%02X, buf[3]=0x%02X, buf[4]=0x%02X, buf[5]=0x%02X, buf[6]=0x%02X\n",
			buf[1], buf[2], buf[3], buf[4], buf[5], buf[6]);

		//---Stop CRC check to prevent IC auto reboot---
		if ((buf[1] == 0xFC) ||
			((buf[1] == 0xFF) && (buf[2] == 0xFF) && (buf[3] == 0xFF))) {
			nvt_stop_crc_reboot();
			continue;
		}

		// compare read chip id on supported list
		for (list = 0; list < (sizeof(trim_id_table) / sizeof(struct nvt_ts_trim_id_table)); list++) {
			found_nvt_chip = 0;

			// compare each byte
			for (i = 0; i < NVT_ID_BYTE_MAX; i++) {
				if (trim_id_table[list].mask[i]) {
					if (buf[i + 1] != trim_id_table[list].id[i])
						break;
				}
			}

			if (i == NVT_ID_BYTE_MAX) {
				found_nvt_chip = 1;
			}

			if (found_nvt_chip) {
				NVT_LOG("This is NVT touch IC\n");
				ts->mmap = trim_id_table[list].mmap;
				ret = 0;
				goto out;
			} else {
				ts->mmap = NULL;
				ret = -1;
			}
		}

		msleep(10);
	}

out:
	return ret;
}

#if defined(CONFIG_DRM_PANEL) || IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
static int nvt_ts_check_dt(struct device_node *np)
{
	int i;
	int count;
	struct device_node *node;
	struct drm_panel *panel;

	count = of_count_phandle_with_args(np, "panel", NULL);
	if (count <= 0)
		return 0;

	for (i = 0; i < count; i++) {
		node = of_parse_phandle(np, "panel", i);
		panel = of_drm_find_panel(node);
		of_node_put(node);
		if (!IS_ERR(panel)) {
			active_panel = panel;
			return 0;
		}
	}

	return PTR_ERR(panel);
}
#endif

/*******************************************************
Description:
	Novatek touchscreen driver probe function.

return:
	Executive outcomes. 0---succeed. negative---failed
*******************************************************/
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0))
static int32_t nvt_ts_probe(struct i2c_client *client)
#else
static int32_t nvt_ts_probe(struct i2c_client *client, const struct i2c_device_id *id)
#endif
{
	int32_t ret = 0;
#if defined(CONFIG_DRM_PANEL) || IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
	struct device_node *dp = NULL;
#endif
#if IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
	void *cookie = NULL;
#endif
#if ((TOUCH_KEY_NUM > 0) || WAKEUP_GESTURE)
	int32_t retry = 0;
#endif

#if defined(CONFIG_DRM_PANEL) || IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
	dp = client->dev.of_node;

	ret = nvt_ts_check_dt(dp);
	if (ret == -EPROBE_DEFER) {
		return ret;
	}

	if (ret) {
		ret = -ENODEV;
		return ret;
	}
#endif

	NVT_LOG("initializing touch_nt383xx driver\n");

	ts = (struct nvt_ts_data *)kzalloc(sizeof(struct nvt_ts_data), GFP_KERNEL);
	if (ts == NULL) {
		NVT_ERR("failed to allocated memory for nvt ts data\n");
		return -ENOMEM;
	}

	ts->xbuf = (uint8_t *)kzalloc(NVT_XBUF_LEN, GFP_KERNEL);
	if (ts->xbuf == NULL) {
		NVT_ERR("kzalloc for xbuf failed!\n");
		ret = -ENOMEM;
		goto err_malloc_xbuf;
	}

	ts->client = client;
	i2c_set_clientdata(client, ts);

	//---parse dts---
	nvt_parse_dt(&client->dev);

	//---init and set pinctrl to active state---
	ret = nvt_pinctrl_init(ts);
	if (ret) {
		NVT_ERR("pinctrl init error!\n");
		goto err_pinctrl_init_failed;
	}

	//---request and config GPIOs---
	ret = nvt_gpio_config(ts);
	if (ret) {
		NVT_ERR("gpio config error!\n");
		goto err_gpio_config_failed;
	}

	//---check i2c func.---
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		NVT_ERR("i2c_check_functionality failed. (no I2C_FUNC_I2C)\n");
		ret = -ENODEV;
		goto err_check_functionality_failed;
	}

	mutex_init(&ts->lock);
	init_completion(&ts->dev_pm_resume_completion);
	complete_all(&ts->dev_pm_resume_completion);
	nvt_health_init(ts);
	mutex_init(&ts->xbuf_lock);

#if NVT_TOUCH_SUPPORT_HW_RST
	if (gpio_is_valid(ts->reset_gpio)) {
		gpio_set_value(ts->reset_gpio, 1);
		msleep(120);
	}
#endif

	//---check chip version trim---
	ret = nvt_ts_check_chip_ver_trim(CHIP_VER_TRIM_ADDR);
	if (ret) {
		NVT_LOG("try to check from old chip ver trim address\n");
		ret = nvt_ts_check_chip_ver_trim(CHIP_VER_TRIM_OLD_ADDR);
		if (ret) {
			NVT_ERR("chip is not identified\n");
			// Revert to EINVAL after UEFI has display support
			ret = -EPROBE_DEFER;
			goto err_chipvertrim_failed;
		}
	}

	nvt_bootloader_reset();
	nvt_check_fw_reset_state(RESET_STATE_INIT);
	nvt_get_fw_info();

#if BOOT_UPDATE_FIRMWARE
#if BOOT_UPDATE_FIRMWARE_SYNC
	Update_Firmware_From_File(ts->fw_name);
#else
	nvt_fwu_wq = alloc_workqueue("nvt_fwu_wq", WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!nvt_fwu_wq) {
		NVT_ERR("nvt_fwu_wq create workqueue failed\n");
		ret = -ENOMEM;
		goto err_create_nvt_fwu_wq_failed;
	}
	INIT_DELAYED_WORK(&ts->nvt_fwu_work, Boot_Update_Firmware);
	// please make sure boot update start after display reset(RESX) sequence
	// reducing this time as display reset sequence is done in xbl on bootup
	queue_delayed_work(nvt_fwu_wq, &ts->nvt_fwu_work, msecs_to_jiffies(200));
#endif // BOOT_UPDATE_FIRMWARE_SYNC
#endif // BOOT_UPDATE_FIRMWARE

	if (ts->support_mcu_only_touch) {
		active_panel = NULL;
		goto support_mcu_only_touch;
	}

	//---allocate input device---
	ts->input_dev = input_allocate_device();
	if (ts->input_dev == NULL) {
		NVT_ERR("allocate input device failed\n");
		ret = -ENOMEM;
		goto err_input_dev_alloc_failed;
	}

	ts->max_touch_num = TOUCH_MAX_FINGER_NUM;

#if TOUCH_KEY_NUM > 0
	ts->max_button_num = TOUCH_KEY_NUM;
#endif

	ts->int_trigger_type = INT_TRIGGER_TYPE;


	//---set input device info.---
	ts->input_dev->evbit[0] = BIT_MASK(EV_SYN) | BIT_MASK(EV_KEY) | BIT_MASK(EV_ABS);
	ts->input_dev->keybit[BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH);
	ts->input_dev->propbit[0] = BIT(INPUT_PROP_DIRECT);

#if MT_PROTOCOL_B
	input_mt_init_slots(ts->input_dev, ts->max_touch_num, 0);
#endif

	input_set_abs_params(ts->input_dev, ABS_MT_PRESSURE, 0, TOUCH_FORCE_NUM, 0, 0);    //pressure = TOUCH_FORCE_NUM

#if TOUCH_MAX_FINGER_NUM > 1
	input_set_abs_params(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);    //area = 255

	input_set_abs_params(ts->input_dev, ABS_MT_POSITION_X, 0, TOUCH_MAX_WIDTH, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_MT_POSITION_Y, 0, TOUCH_MAX_HEIGHT, 0, 0);
#if MT_PROTOCOL_B
	// no need to set ABS_MT_TRACKING_ID, input_mt_init_slots() already set it
#else
	input_set_abs_params(ts->input_dev, ABS_MT_TRACKING_ID, 0, ts->max_touch_num, 0, 0);
#endif //MT_PROTOCOL_B
#endif //TOUCH_MAX_FINGER_NUM > 1

#if TOUCH_KEY_NUM > 0
	for (retry = 0; retry < ts->max_button_num; retry++) {
		input_set_capability(ts->input_dev, EV_KEY, touch_key_array[retry]);
	}
#endif

#if WAKEUP_GESTURE
	for (retry = 0; retry < (sizeof(gesture_key_array) / sizeof(gesture_key_array[0])); retry++) {
		input_set_capability(ts->input_dev, EV_KEY, gesture_key_array[retry]);
	}
#endif

	/* Register KEY_SLEEP for palm-triggered AOD entry */
	input_set_capability(ts->input_dev, EV_KEY, KEY_SLEEP);

	/* Register KEY_WAKEUP for LP wakeup gesture */
	input_set_capability(ts->input_dev, EV_KEY, KEY_WAKEUP);

	/* Register KEY_POWER for finger-down wake from doze */
	input_set_capability(ts->input_dev, EV_KEY, KEY_POWER);

	sprintf(ts->phys, "input/ts");
	ts->input_dev->name = NVT_TS_NAME;
	ts->input_dev->phys = ts->phys;
	ts->input_dev->id.bustype = BUS_I2C;

	//---register input device---
	ret = input_register_device(ts->input_dev);
	if (ret) {
		NVT_ERR("register input device (%s) failed. ret=%d\n", ts->input_dev->name, ret);
		goto err_input_register_device_failed;
	}

	//---set int-pin & request irq---
	client->irq = gpio_to_irq(ts->irq_gpio);
	if (client->irq) {
		NVT_LOG("int_trigger_type=%d\n", ts->int_trigger_type);
		ts->irq_enabled = true;
		ret = request_threaded_irq(client->irq, NULL, nvt_ts_work_func,
				ts->int_trigger_type | IRQF_ONESHOT, NVT_I2C_NAME, ts);
		if (ret != 0) {
			NVT_ERR("request irq failed. ret=%d\n", ret);
			goto err_int_request_failed;
		} else {
			nvt_irq_enable(false);
			NVT_LOG("request irq %d succeed\n", client->irq);
		}
	}

	enable_irq_wake(client->irq);

	/* Initialize NFC coexistence */
	ret = nvt_nfc_coex_init(ts);
	if (ret) {
		NVT_LOG("NFC coex init failed (non-fatal): %d\n", ret);
	}

	device_init_wakeup(&ts->input_dev->dev, 1);

	NVT_LOG("NVT_TOUCH_ESD_PROTECT is %d\n", NVT_TOUCH_ESD_PROTECT);
#if NVT_TOUCH_ESD_PROTECT
	INIT_DELAYED_WORK(&nvt_esd_check_work, nvt_esd_check_func);
	nvt_esd_check_wq = alloc_workqueue("nvt_esd_check_wq", WQ_MEM_RECLAIM, 1);
	if (!nvt_esd_check_wq) {
		NVT_ERR("nvt_esd_check_wq create workqueue failed\n");
		ret = -ENOMEM;
		goto err_create_nvt_esd_check_wq_failed;
	}
	queue_delayed_work(nvt_esd_check_wq, &nvt_esd_check_work,
			msecs_to_jiffies(NVT_TOUCH_ESD_CHECK_PERIOD));
#endif /* #if NVT_TOUCH_ESD_PROTECT */

	ts->idle_mode = false;
	nvt_irq_enable(true);
	ts->bTouchIsAwake = true;

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#if defined(CONFIG_DRM_PANEL)
	ts->drm_panel_notif.notifier_call = nvt_drm_panel_notifier_callback;
	if (active_panel) {
		ret = drm_panel_notifier_register(active_panel, &ts->drm_panel_notif);
		if (ret < 0) {
			NVT_ERR("register drm_panel_notifier failed. ret=%d\n", ret);
			goto err_register_suspend_resume_failed;
		}
	}
#elif defined(_MSM_DRM_NOTIFY_H_)
	ts->drm_notif.notifier_call = nvt_drm_notifier_callback;
	ret = msm_drm_register_client(&ts->drm_notif);
	if(ret) {
		NVT_ERR("register drm_notifier failed. ret=%d\n", ret);
		goto err_register_suspend_resume_failed;
	}
#elif defined(CONFIG_FB)
	ts->fb_notif.notifier_call = nvt_fb_notifier_callback;
	ret = fb_register_client(&ts->fb_notif);
	if(ret) {
		NVT_ERR("register fb_notifier failed. ret=%d\n", ret);
		goto err_register_suspend_resume_failed;
	}
#elif defined(CONFIG_HAS_EARLYSUSPEND)
	ts->early_suspend.level = EARLY_SUSPEND_LEVEL_BLANK_SCREEN + 1;
	ts->early_suspend.suspend = nvt_ts_early_suspend;
	ts->early_suspend.resume = nvt_ts_late_resume;
	ret = register_early_suspend(&ts->early_suspend);
	if(ret) {
		NVT_ERR("register early suspend failed. ret=%d\n", ret);
		goto err_register_suspend_resume_failed;
	}
#endif
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) */
#if IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
	if (active_panel) {
		cookie = panel_event_notifier_register(PANEL_EVENT_NOTIFICATION_PRIMARY,
				PANEL_EVENT_NOTIFIER_CLIENT_PRIMARY_TOUCH, active_panel,
				&nvt_panel_notifier_callback, ts);
	}

	if (!cookie) {
		pr_err("Failed to register for panel events\n");
		goto err_register_suspend_resume_failed;
	}

	notifier_cookie = cookie;
#endif
#endif

	NVT_LOG("end\n");

support_mcu_only_touch:
	//---set device node---
#if NVT_TOUCH_PROC
	ret = nvt_flash_proc_init();
	if (ret != 0) {
		NVT_ERR("nvt flash proc init failed. ret=%d\n", ret);
		goto err_flash_proc_init_failed;
	}
#endif

#if NVT_TOUCH_EXT_PROC
	ret = nvt_extra_proc_init();
	if (ret != 0) {
		NVT_ERR("nvt extra proc init failed. ret=%d\n", ret);
		goto err_extra_proc_init_failed;
	}
#endif

#if NVT_TOUCH_MP
	ret = nvt_mp_proc_init();
	if (ret != 0) {
		NVT_ERR("nvt mp proc init failed. ret=%d\n", ret);
		goto err_mp_proc_init_failed;
	}
#endif

	if (meta_touch_create_sysfs()) {
		NVT_ERR("meta_touch_create_sysfs failed\n");
	}

	/* Initialize touch offload sysfs */
	ret = nvt_touch_offload_sysfs_init(ts);
	if (ret != 0) {
		NVT_ERR("nvt touch offload sysfs init failed. ret=%d\n", ret);
		/* Non-fatal, continue without touch offload */
	}

	/* Initialize touch inject sysfs */
	ret = nvt_touch_inject_sysfs_init(ts);
	if (ret != 0) {
		NVT_ERR("nvt touch inject sysfs init failed. ret=%d\n", ret);
		/* Non-fatal, continue without touch inject */
	}

	if (ts->support_mcu_only_touch) {
		nvt_gpio_deconfig(ts);
	} else {
		nvt_health_start(ts);
	}
	return 0;

err_register_suspend_resume_failed:
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#if defined(CONFIG_DRM_PANEL)
	if (active_panel) {
		if (drm_panel_notifier_unregister(active_panel, &ts->drm_panel_notif))
			NVT_ERR("Error occurred while unregistering drm_panel_notifier.\n");
	}
#elif defined(_MSM_DRM_NOTIFY_H_)
	if (msm_drm_unregister_client(&ts->drm_notif))
		NVT_ERR("Error occurred while unregistering drm_notifier.\n");
#elif defined(CONFIG_FB)
	if (fb_unregister_client(&ts->fb_notif))
		NVT_ERR("Error occurred while unregistering fb_notifier.\n");
#elif defined(CONFIG_HAS_EARLYSUSPEND)
	unregister_early_suspend(&ts->early_suspend);
#endif
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) */
#if IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
	if (active_panel && notifier_cookie)
		panel_event_notifier_unregister(notifier_cookie);
#endif
#endif
#if NVT_TOUCH_ESD_PROTECT
	if (nvt_esd_check_wq) {
		cancel_delayed_work_sync(&nvt_esd_check_work);
		destroy_workqueue(nvt_esd_check_wq);
		nvt_esd_check_wq = NULL;
	}
err_create_nvt_esd_check_wq_failed:
#endif
	device_init_wakeup(&ts->input_dev->dev, 0);
	free_irq(client->irq, ts);
err_int_request_failed:
	input_unregister_device(ts->input_dev);
	ts->input_dev = NULL;
err_input_register_device_failed:
	if (ts->input_dev) {
		input_free_device(ts->input_dev);
		ts->input_dev = NULL;
	}
err_input_dev_alloc_failed:
#if NVT_TOUCH_MP
	nvt_mp_proc_deinit();
err_mp_proc_init_failed:
#endif
#if NVT_TOUCH_EXT_PROC
	nvt_extra_proc_deinit();
err_extra_proc_init_failed:
#endif
#if NVT_TOUCH_PROC
	nvt_flash_proc_deinit();
err_flash_proc_init_failed:
#endif
#if (BOOT_UPDATE_FIRMWARE && !BOOT_UPDATE_FIRMWARE_SYNC)
	if (nvt_fwu_wq) {
		cancel_delayed_work_sync(&ts->nvt_fwu_work);
		destroy_workqueue(nvt_fwu_wq);
		nvt_fwu_wq = NULL;
	}
err_create_nvt_fwu_wq_failed:
#endif
err_chipvertrim_failed:
	nvt_gpio_deconfig(ts);
	mutex_destroy(&ts->xbuf_lock);
	mutex_destroy(&ts->lock);
err_check_functionality_failed:
err_gpio_config_failed:
	i2c_set_clientdata(client, NULL);
	if (ts->xbuf) {
		kfree(ts->xbuf);
		ts->xbuf = NULL;
	}
err_pinctrl_init_failed:
err_malloc_xbuf:
	if (ts) {
		kfree(ts);
		ts = NULL;
	}
	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen driver release function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0))
static void nvt_ts_remove(struct i2c_client *client)
#else
static int32_t nvt_ts_remove(struct i2c_client *client)
#endif
{
	NVT_LOG("Removing driver...\n");

	atomic_set(&ts->driver_removing, 1);
	nvt_health_deinit(ts);

	/* Remove touch offload sysfs */
	nvt_touch_offload_sysfs_deinit(ts);

	/* Remove touch inject sysfs */
	nvt_touch_inject_sysfs_deinit(ts);

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#if defined(CONFIG_DRM_PANEL)
	if (active_panel) {
		if (drm_panel_notifier_unregister(active_panel, &ts->drm_panel_notif))
			NVT_ERR("Error occurred while unregistering drm_panel_notifier.\n");
	}
#elif defined(_MSM_DRM_NOTIFY_H_)
	if (msm_drm_unregister_client(&ts->drm_notif))
		NVT_ERR("Error occurred while unregistering drm_notifier.\n");
#elif defined(CONFIG_FB)
	if (fb_unregister_client(&ts->fb_notif))
		NVT_ERR("Error occurred while unregistering fb_notifier.\n");
#elif defined(CONFIG_HAS_EARLYSUSPEND)
	unregister_early_suspend(&ts->early_suspend);
#endif
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) */
#if IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
	if (active_panel && notifier_cookie) {
		/*
		 * Set removing flag BEFORE unregister so any in-flight
		 * callback sees it and bails out immediately.
		 */
		atomic_set(&ts->driver_removing, 1);
		panel_event_notifier_unregister(notifier_cookie);
		notifier_cookie = NULL;
		/*
		 * The panel_event_notifier module can invoke the
		 * callback after unregister returns (it releases
		 * its lock before calling the handler).  Wait for
		 * any in-flight callback to complete before we
		 * destroy the mutex and free ts_data.
		 */
		msleep(200);
	}
#endif
#endif

	meta_touch_remove_sysfs();

#if NVT_TOUCH_MP
	nvt_mp_proc_deinit();
#endif
#if NVT_TOUCH_EXT_PROC
	nvt_extra_proc_deinit();
#endif
#if NVT_TOUCH_PROC
	nvt_flash_proc_deinit();
#endif

#if NVT_TOUCH_ESD_PROTECT
	if (nvt_esd_check_wq) {
		cancel_delayed_work_sync(&nvt_esd_check_work);
		nvt_esd_check_enable(false);
		destroy_workqueue(nvt_esd_check_wq);
		nvt_esd_check_wq = NULL;
	}
#endif

#if (BOOT_UPDATE_FIRMWARE && !BOOT_UPDATE_FIRMWARE_SYNC)
	if (nvt_fwu_wq) {
		cancel_delayed_work_sync(&ts->nvt_fwu_work);
		destroy_workqueue(nvt_fwu_wq);
		nvt_fwu_wq = NULL;
	}
#endif

	if (ts->support_mcu_only_touch)
		goto support_mcu_only_touch;

	device_init_wakeup(&ts->input_dev->dev, 0);
	disable_irq_wake(client->irq);

	nvt_irq_enable(false);
	free_irq(client->irq, ts);

	mutex_destroy(&ts->xbuf_lock);
	mutex_destroy(&ts->lock);

	nvt_gpio_deconfig(ts);

	if (ts->input_dev) {
		input_unregister_device(ts->input_dev);
		ts->input_dev = NULL;
	}

support_mcu_only_touch:
	i2c_set_clientdata(client, NULL);

	if (ts->xbuf) {
		kfree(ts->xbuf);
		ts->xbuf = NULL;
	}

	if (ts) {
		kfree(ts);
		ts = NULL;
	}

#if !(LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0))
	return 0;
#endif
}

static void nvt_ts_shutdown(struct i2c_client *client)
{
	if (ts == NULL) {
		NVT_ERR("nvt_ts_shutdown return because ts is NULL.\n");
		return;
	}
	NVT_LOG("Shutdown driver...\n");
	nvt_health_deinit(ts);

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#if defined(CONFIG_DRM_PANEL)
	if (active_panel) {
		if (drm_panel_notifier_unregister(active_panel, &ts->drm_panel_notif))
			NVT_ERR("Error occurred while unregistering drm_panel_notifier.\n");
	}
#elif defined(_MSM_DRM_NOTIFY_H_)
	if (msm_drm_unregister_client(&ts->drm_notif))
		NVT_ERR("Error occurred while unregistering drm_notifier.\n");
#elif defined(CONFIG_FB)
	if (fb_unregister_client(&ts->fb_notif))
		NVT_ERR("Error occurred while unregistering fb_notifier.\n");
#elif defined(CONFIG_HAS_EARLYSUSPEND)
	unregister_early_suspend(&ts->early_suspend);
#endif
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) */
#if IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
	if (active_panel && notifier_cookie)
		panel_event_notifier_unregister(notifier_cookie);
#endif
#endif

#if NVT_TOUCH_MP
	nvt_mp_proc_deinit();
#endif
#if NVT_TOUCH_EXT_PROC
	nvt_extra_proc_deinit();
#endif
#if NVT_TOUCH_PROC
	nvt_flash_proc_deinit();
#endif

#if NVT_TOUCH_ESD_PROTECT
	if (nvt_esd_check_wq) {
		cancel_delayed_work_sync(&nvt_esd_check_work);
		nvt_esd_check_enable(false);
		destroy_workqueue(nvt_esd_check_wq);
		nvt_esd_check_wq = NULL;
	}
#endif /* #if NVT_TOUCH_ESD_PROTECT */

#if (BOOT_UPDATE_FIRMWARE && !BOOT_UPDATE_FIRMWARE_SYNC)
	if (nvt_fwu_wq) {
		cancel_delayed_work_sync(&ts->nvt_fwu_work);
		destroy_workqueue(nvt_fwu_wq);
		nvt_fwu_wq = NULL;
	}
#endif

	if (ts->support_mcu_only_touch)
		return;

	nvt_irq_enable(false);
	nvt_pinctrl_select_release(ts);

	disable_irq_wake(client->irq);
	device_init_wakeup(&ts->input_dev->dev, 0);
}

/*******************************************************
Description:
	Novatek touchscreen driver suspend function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t nvt_ts_suspend(struct device *dev)
{
#if !REMAIN_ACTIVE_ON_SLEEP
	uint8_t buf[4] = {0};
#endif
#if MT_PROTOCOL_B
	uint32_t i = 0;
#endif

	NVT_LOG("start\n");

	nvt_ts_lock(ts);

	if (ts->touch_offload != NVT_TOUCH_OFFLOAD_DISABLED) {
		NVT_LOG("Touch is not owned by SOC, skip suspend\n");
		nvt_ts_unlock(ts);
		return 0;
	}

	if (!ts->bTouchIsAwake) {
		NVT_LOG("Touch is already suspend\n");
		nvt_ts_unlock(ts);
		return 0;
	}

#if !WAKEUP_GESTURE
	nvt_irq_disable_locked();
#endif
	nvt_pinctrl_select_suspend(ts);

#if NVT_TOUCH_ESD_PROTECT
	NVT_LOG("cancel delayed work sync\n");
	cancel_delayed_work_sync(&nvt_esd_check_work);
	nvt_esd_check_enable(false);
#endif /* #if NVT_TOUCH_ESD_PROTECT */

	ts->bTouchIsAwake = false;
	nvt_health_event(ts, NVT_HEV_SUSPEND);

	/* Clear palm state to prevent stale palm-on across suspend/resume */
	if (ts->is_palm) {
		ts->is_palm = false;
		input_report_key(ts->input_dev, KEY_SLEEP, 0);
		input_sync(ts->input_dev);
	}

#if WAKEUP_GESTURE
	//---write command to enter "wakeup gesture mode"---
	buf[0] = EVENT_MAP_HOST_CMD;
	buf[1] = 0x13;
	CTP_I2C_WRITE(ts->client, I2C_FW_Address, buf, 2);

	enable_irq_wake(ts->client->irq);

	NVT_LOG("Enabled touch wakeup gesture\n");

#else // WAKEUP_GESTURE
#if !REMAIN_ACTIVE_ON_SLEEP
	//---write command to enter "deep sleep mode"---
	buf[0] = EVENT_MAP_HOST_CMD;
	buf[1] = 0x11;
	CTP_I2C_WRITE(ts->client, I2C_FW_Address, buf, 2);
#endif // !REMAIN_ACTIVE_ON_SLEEP
#endif // WAKEUP_GESTURE

	nvt_ts_unlock(ts);

	/* release all touches */
#if MT_PROTOCOL_B
	for (i = 0; i < ts->max_touch_num; i++) {
		input_mt_slot(ts->input_dev, i);
		input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0);
		input_report_abs(ts->input_dev, ABS_MT_PRESSURE, 0);
		input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, 0);
	}
#endif
	input_report_key(ts->input_dev, BTN_TOUCH, 0);
#if !MT_PROTOCOL_B
	input_mt_sync(ts->input_dev);
#endif
	input_sync(ts->input_dev);

	msleep(50);

	NVT_LOG("end\n");

	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen driver resume function.

	Leaving SOC-owned AOD/1 Hz (doze/idle), or any resume with
	force_rebaseline set, recalibrates the FW instead of resetting
	it. The UNBLANK (OFF->ON) path sets force_rebaseline because
	nvt_ts_suspend() sends nothing to the IC, so its baseline
	after display OFF is stale. A failed recalibration write falls
	back to a hardware reset; the existing firmware-ready check
	can still trigger a bootloader reset.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t __nvt_ts_resume(struct device *dev, bool force_rebaseline)
{
	s32 ret = 0;
	bool recalibrated = false;

	nvt_ts_lock(ts);

	if (ts->touch_offload != NVT_TOUCH_OFFLOAD_DISABLED) {
		NVT_LOG("Touch is not owned by SOC, skip resume\n");
		nvt_ts_unlock(ts);
		return 0;
	}

	if (ts->doze_mode || ts->idle_mode)
		goto resume_lp;

	if (ts->bTouchIsAwake && !ts->idle_mode && ts->irq_enabled) {
		NVT_LOG("Touch is already resume\n");
		nvt_ts_unlock(ts);
		return 0;
	}

resume_lp:
	NVT_LOG("start\n");

	nvt_pinctrl_select_active(ts);

	if (force_rebaseline || ts->doze_mode || ts->idle_mode)
		recalibrated = nvt_tp_recalibrate() == 0;

#if NVT_TOUCH_SUPPORT_HW_RST
	if (!recalibrated && gpio_is_valid(ts->reset_gpio)) {
		if (force_rebaseline || ts->doze_mode || ts->idle_mode) {
			nvt_health_event(ts, NVT_HEV_RESET);
			gpio_set_value(ts->reset_gpio, 0);
			usleep_range(2000, 2100);
			if (gpio_get_value(ts->reset_gpio)) {
				NVT_ERR("TP_EN GPIO LOW check failed\n");
				ret = -EIO;
			}
		}

		gpio_set_value(ts->reset_gpio, 1);
		if (!gpio_get_value(ts->reset_gpio)) {
			NVT_ERR("TP_EN GPIO HIGH check failed\n");
			ret = -EIO;
		}
	}
#endif

	// need to uncomment the following code for NT36672, NT36772 IC due to no boot-load when RESX/TP_RESX
	//nvt_bootloader_reset();
	if (ret || nvt_check_fw_reset_state(RESET_STATE_REK)) {
		NVT_ERR("Reset failed or FW not ready; try bootloader reset\n");
		nvt_bootloader_reset();
		ret = nvt_check_fw_reset_state(RESET_STATE_REK) ? -EIO : 0;
	}

#if !WAKEUP_GESTURE
	if (ret)
		nvt_irq_disable_locked();
	else
		nvt_irq_enable(true);
#endif

#if NVT_TOUCH_ESD_PROTECT
	nvt_esd_check_enable(false);
	queue_delayed_work(nvt_esd_check_wq, &nvt_esd_check_work,
			msecs_to_jiffies(NVT_TOUCH_ESD_CHECK_PERIOD));
#endif /* #if NVT_TOUCH_ESD_PROTECT */

	ts->doze_mode = false;
	ts->idle_mode = false;
	if (ret) {
		ts->bTouchIsAwake = false;
		goto resume_done;
	}

	ts->bTouchIsAwake = true;

resume_done:
	nvt_health_event(ts, ret ? NVT_HEV_RESUME_FAIL : NVT_HEV_RESUME_OK);
	/* Clear palm state on resume */
	ts->is_palm = false;

	nvt_ts_unlock(ts);

	if (ret)
		nvt_release_all_touches();

	NVT_LOG("end\n");

	return ret;
}

static int32_t nvt_ts_resume(struct device *dev)
{
	return __nvt_ts_resume(dev, false);
}


#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#if defined(CONFIG_DRM_PANEL)
static int nvt_drm_panel_notifier_callback(struct notifier_block *self, unsigned long event, void *data)
{
	struct drm_panel_notifier *evdata = data;
	int *blank;
	struct nvt_ts_data *ts =
		container_of(self, struct nvt_ts_data, drm_panel_notif);

	if (!evdata)
		return 0;

	if (!(event == DRM_PANEL_EARLY_EVENT_BLANK ||
		event == DRM_PANEL_EVENT_BLANK)) {
		//NVT_LOG("event(%lu) not need to process\n", event);
		return 0;
	}

	if (evdata->data && ts) {
		blank = evdata->data;
		if (event == DRM_PANEL_EARLY_EVENT_BLANK) {
			if (*blank == DRM_PANEL_BLANK_POWERDOWN) {
				NVT_LOG("event=%lu, *blank=%d\n", event, *blank);
				nvt_ts_suspend(&ts->client->dev);
			} else if (*blank == DRM_PANEL_BLANK_LP) {
				ts->idle_mode = true;
			}
		} else if (event == DRM_PANEL_EVENT_BLANK) {
			if (*blank == DRM_PANEL_BLANK_UNBLANK) {
				NVT_LOG("event=%lu, *blank=%d\n", event, *blank);
				nvt_ts_resume(&ts->client->dev);
				if(ts->idle_mode) {
					ts->idle_mode = false;
				}
			}
		}
	}

	return 0;
}
#elif defined(_MSM_DRM_NOTIFY_H_)
static int nvt_drm_notifier_callback(struct notifier_block *self, unsigned long event, void *data)
{
	struct msm_drm_notifier *evdata = data;
	int *blank;
	struct nvt_ts_data *ts =
		container_of(self, struct nvt_ts_data, drm_notif);

	if (!evdata || (evdata->id != 0))
		return 0;

	if (evdata->data && ts) {
		blank = evdata->data;
		if (event == MSM_DRM_EARLY_EVENT_BLANK) {
			if (*blank == MSM_DRM_BLANK_POWERDOWN) {
				NVT_LOG("event=%lu, *blank=%d\n", event, *blank);
				nvt_ts_suspend(&ts->client->dev);
			}
		} else if (event == MSM_DRM_EVENT_BLANK) {
			if (*blank == MSM_DRM_BLANK_UNBLANK) {
				NVT_LOG("event=%lu, *blank=%d\n", event, *blank);
				nvt_ts_resume(&ts->client->dev);
			}
		}
	}

	return 0;
}
#elif defined(CONFIG_FB)
static int nvt_fb_notifier_callback(struct notifier_block *self, unsigned long event, void *data)
{
	struct fb_event *evdata = data;
	int *blank;
	struct nvt_ts_data *ts =
		container_of(self, struct nvt_ts_data, fb_notif);

	if (evdata && evdata->data && event == FB_EARLY_EVENT_BLANK) {
		blank = evdata->data;
		if (*blank == FB_BLANK_POWERDOWN) {
			NVT_LOG("event=%lu, *blank=%d\n", event, *blank);
			nvt_ts_suspend(&ts->client->dev);
		} else if (*blank == FB_BLANK_VSYNC_SUSPEND) {
			ts->idle_mode = true;
		}
	} else if (evdata && evdata->data && event == FB_EVENT_BLANK) {
		blank = evdata->data;
		if (*blank == FB_BLANK_UNBLANK) {
			NVT_LOG("event=%lu, *blank=%d\n", event, *blank);
			nvt_ts_resume(&ts->client->dev);
			if(ts->idle_mode) {
				ts->idle_mode = false;
			}
		}
	}

	return 0;
}
#elif defined(CONFIG_HAS_EARLYSUSPEND)
/*******************************************************
Description:
	Novatek touchscreen driver early suspend function.

return:
	n.a.
*******************************************************/
static void nvt_ts_early_suspend(struct early_suspend *h)
{
	nvt_ts_suspend(ts->client, PMSG_SUSPEND);
}

/*******************************************************
Description:
	Novatek touchscreen driver late resume function.

return:
	n.a.
*******************************************************/
static void nvt_ts_late_resume(struct early_suspend *h)
{
	nvt_ts_resume(ts->client);
}
#endif
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) */
#if IS_ENABLED(CONFIG_QCOM_PANEL_EVENT_NOTIFIER)
static void nvt_panel_notifier_callback(enum panel_event_notifier_tag tag,
		struct panel_event_notification *notification, void *client_data)
{
	struct nvt_ts_data *ts = client_data;
	bool touch_suspended;

	if (!ts || !notification) {
		pr_err("Invalid notification or ts data\n");
		return;
	}

	/*
	 * Guard against use-after-free: the panel_event_notifier module
	 * can invoke this callback after panel_event_notifier_unregister()
	 * returns because it releases its internal lock before calling
	 * the handler.  Use the driver_removing flag set in nvt_ts_remove()
	 * rather than checking ts->client which may be NULL during normal
	 * I2C client removal.
	 */
	if (atomic_read(&ts->driver_removing)) {
		NVT_ERR("Panel callback during driver removal, ignoring\n");
		return;
	}

	NVT_LOG("Notification type:%d, early_trigger:%d",
			notification->notif_type,
			notification->notif_data.early_trigger);

	switch (notification->notif_type) {
		case DRM_PANEL_EVENT_UNBLANK:
			if (notification->notif_data.early_trigger) {
				NVT_LOG("resume notification pre commit\n");
			} else {
				/* fps 0: the 1 Hz value from AOD no longer applies. */
				nvt_health_panel_event(ts, NVT_HEALTH_PANEL_ON, 0);
				if (__nvt_ts_resume(&ts->client->dev, true) < 0)
					NVT_ERR("Failed to resume touch after UNBLANK\n");
			}
			break;

		case DRM_PANEL_EVENT_BLANK:
			if (notification->notif_data.early_trigger) {
				/* see the UNBLANK case - resetting the IC here was also
				 * pointless: nvt_ts_suspend() immediately follows and
				 * is what puts the IC into its sleep/gesture state.
				 */
				nvt_ts_lock(ts);
				ts->doze_mode = false;
				ts->idle_mode = false;
				nvt_ts_unlock(ts);
				nvt_health_panel_event(ts, NVT_HEALTH_PANEL_OFF, -1);
				nvt_ts_suspend(&ts->client->dev);
			} else {
				NVT_LOG("suspend notification post commit\n");
			}
			break;

		case DRM_PANEL_EVENT_BLANK_LP:
			if (notification->notif_data.early_trigger) {
				NVT_LOG("LP notification pre commit\n");
			} else {
				NVT_LOG("received committed LP event\n");
				nvt_health_panel_event(ts, NVT_HEALTH_PANEL_LP, -1);
				nvt_ts_lock(ts);
				touch_suspended = !ts->irq_enabled;
				nvt_ts_unlock(ts);
				if (touch_suspended &&
				    nvt_ts_resume(&ts->client->dev) < 0)
					NVT_ERR("Failed to resume touch for AOD\n");
				nvt_ts_lock(ts);
				ts->doze_mode = true;
				nvt_ts_unlock(ts);
			}
			break;

		case DRM_PANEL_EVENT_FPS_CHANGE:
			NVT_LOG("Received fps change old fps:%d new fps:%d\n",
					notification->notif_data.old_fps,
					notification->notif_data.new_fps);
			if (notification->notif_data.early_trigger)
				break;
			nvt_health_event(ts, NVT_HEV_FPS_CHANGE);
			atomic_set(&ts->health.last_fps_change,
				   (notification->notif_data.old_fps << 16) |
				   (notification->notif_data.new_fps & 0xffff));
			nvt_health_panel_event(ts,
				notification->notif_data.new_fps == 1 ?
				NVT_HEALTH_PANEL_LP : NVT_HEALTH_PANEL_ON,
				notification->notif_data.new_fps);
			if (notification->notif_data.old_fps == 1 &&
			    notification->notif_data.new_fps == 60) {
				if (nvt_ts_resume(&ts->client->dev) < 0)
					NVT_ERR("Touch resume failed after 1-to-60\n");
			} else {
				nvt_ts_lock(ts);
				ts->idle_mode = (notification->notif_data.new_fps == 1);
				nvt_ts_unlock(ts);
			}
			break;
		default:
			NVT_LOG("notification serviced :%d\n",
					notification->notif_type);
			break;
	}
}
#endif
#endif
static const struct i2c_device_id nvt_ts_id[] = {
	{ NVT_I2C_NAME, 0 },
	{ }
};

static struct of_device_id nvt_match_table[] = {
	{ .compatible = "novatek,NVT-ts",},
	{ },
};

static int nvt_ts_pm_suspend(struct device *dev)
{
	reinit_completion(&ts->dev_pm_resume_completion);
	WRITE_ONCE(ts->dev_pm_suspended, true);
	return 0;
}

static int nvt_ts_pm_resume(struct device *dev)
{
	WRITE_ONCE(ts->dev_pm_suspended, false);
	complete_all(&ts->dev_pm_resume_completion);
	return 0;
}

static const struct dev_pm_ops nvt_ts_dev_pm_ops = {
	.suspend = nvt_ts_pm_suspend,
	.resume = nvt_ts_pm_resume,
};

static struct i2c_driver nvt_i2c_driver = {
	.probe		= nvt_ts_probe,
	.remove		= nvt_ts_remove,
	.shutdown	= nvt_ts_shutdown,
	.id_table	= nvt_ts_id,
	.driver = {
		.name	= NVT_I2C_NAME,
		.owner	= THIS_MODULE,
		.of_match_table = nvt_match_table,
		.pm	= &nvt_ts_dev_pm_ops,
	},
};

/*******************************************************
Description:
	Driver Install function.

return:
	Executive Outcomes. 0---succeed. not 0---failed.
********************************************************/
static int32_t __init nvt_driver_init(void)
{
	int32_t ret = 0;

	NVT_LOG("start\n");

	/*
	 * Initialize GLink callbacks before adding i2c driver.
	 * This ensures the callbacks are ready before glink_interface
	 * module probes, avoiding race condition where glink_interface
	 * returns -EPROBE_DEFER if callbacks are not registered.
	 */
	nvt_touch_offload_glink_init();

	//---add i2c driver---
	ret = i2c_add_driver(&nvt_i2c_driver);
	if (ret) {
		NVT_ERR("failed to add i2c driver");
		goto err_driver;
	}

	NVT_LOG("finished\n");

err_driver:
	return ret;
}

/*******************************************************
Description:
	Driver uninstall function.

return:
	n.a.
********************************************************/
static void __exit nvt_driver_exit(void)
{
	i2c_del_driver(&nvt_i2c_driver);
}

#if defined(CONFIG_DRM_PANEL)
late_initcall(nvt_driver_init);
#else
module_init(nvt_driver_init);
#endif
module_exit(nvt_driver_exit);

MODULE_DESCRIPTION("Novatek Touchscreen Driver");
MODULE_LICENSE("GPL");
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);
#endif
