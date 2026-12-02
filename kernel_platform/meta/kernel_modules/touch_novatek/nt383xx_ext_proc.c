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

#include <linux/proc_fs.h>
#include <linux/seq_file.h>

#include "nt383xx.h"

#if NVT_TOUCH_EXT_PROC
#define NVT_FW_VERSION "nvt_fw_version"
#ifdef PROC_FS_FW_DOWNLOAD
#define NVT_FWDL_FILE "nvt_fw_dwnld"
#endif /* PROC_FS_FW_DOWNLOAD */
#define NVT_BASELINE "nvt_baseline"
#define NVT_RAW "nvt_raw"
#define NVT_DIFF "nvt_diff"
#define NVT_ENABLE "nvt_enable"
#define NVT_PALM_STATUS "nvt_palm_status"

#define BUS_TRANSFER_LENGTH  64

#define NORMAL_MODE 0x00
#define TEST_MODE_2 0x22

#define XDATA_SECTOR_SIZE   256

static uint8_t xdata_tmp[2048] = {0};
static int32_t xdata[2048] = {0};

static struct proc_dir_entry *NVT_proc_fw_version_entry;
#ifdef PROC_FS_FW_DOWNLOAD
static struct proc_dir_entry *NVT_proc_fw_dwnld_entry;
#endif /* PROC_FS_FW_DOWNLOAD */
static struct proc_dir_entry *NVT_proc_baseline_entry;
static struct proc_dir_entry *NVT_proc_raw_entry;
static struct proc_dir_entry *NVT_proc_diff_entry;
static struct proc_dir_entry *NVT_proc_enable_entry;
static struct proc_dir_entry *NVT_proc_palm_status_entry;

/*******************************************************
Description:
	Novatek touchscreen change mode function.

return:
	n.a.
*******************************************************/
void nvt_change_mode(uint8_t mode)
{
	uint8_t buf[8] = {0};

	//---set xdata index to EVENT BUF ADDR---
	nvt_set_page(I2C_FW_Address, ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HOST_CMD);

	//---set mode---
	buf[0] = EVENT_MAP_HOST_CMD;
	buf[1] = mode;
	CTP_I2C_WRITE(ts->client, I2C_FW_Address, buf, 2);

	if (mode == NORMAL_MODE) {
		usleep_range(20000, 20000);
		buf[0] = EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE;
		buf[1] = HANDSHAKING_HOST_READY;
		CTP_I2C_WRITE(ts->client, I2C_FW_Address, buf, 2);
		usleep_range(20000, 20000);
	}
}

/*******************************************************
Description:
	Novatek touchscreen get firmware pipe function.

return:
	Executive outcomes. 0---pipe 0. 1---pipe 1.
*******************************************************/
uint8_t nvt_get_fw_pipe(void)
{
	uint8_t buf[8]= {0};

	//---set xdata index to EVENT BUF ADDR---
	nvt_set_page(I2C_FW_Address, ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE);

	//---read fw status---
	buf[0] = EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE;
	buf[1] = 0x00;
	CTP_I2C_READ(ts->client, I2C_FW_Address, buf, 2);

	//NVT_LOG("FW pipe=%d, buf[1]=0x%02X\n", (buf[1]&0x01), buf[1]);

	return (buf[1] & 0x01);
}

/*******************************************************
Description:
	Novatek touchscreen read meta data function.

return:
	n.a.
*******************************************************/
void nvt_read_mdata(uint32_t xdata_addr, uint32_t xdata_btn_addr)
{
	int32_t i = 0;
	uint8_t buf[BUS_TRANSFER_LENGTH + 1] = {0};
	int32_t data_len = 0;
	int32_t loop_cnt = 0;
	int32_t residual_len = 0;

	//---set read data length---
	data_len = ts->x_num * ts->y_num * 2;
	loop_cnt = data_len / BUS_TRANSFER_LENGTH;
	residual_len = data_len % BUS_TRANSFER_LENGTH;

	//printk("data_len=%d, loop_cnt=%d, residual_len=%d\n", data_len, loop_cnt, residual_len);

	//read xdata : step 1
	for (i = 0; i < loop_cnt; i++) {
		//---change xdata index---
		nvt_set_page(I2C_FW_Address, (xdata_addr + i * BUS_TRANSFER_LENGTH));
		//---read data---
		buf[0] = ((xdata_addr + i * BUS_TRANSFER_LENGTH) & 0xFF);
		CTP_I2C_READ(ts->client, I2C_FW_Address, buf, BUS_TRANSFER_LENGTH + 1);
		memcpy((xdata_tmp + i * BUS_TRANSFER_LENGTH), (buf + 1), BUS_TRANSFER_LENGTH);
		//printk("addr=0x%05X\n", (xdata_addr + i * BUS_TRANSFER_LENGTH));
	}

	//read residual xdata : step2
	if (residual_len != 0) {
		//---change xdata index---
		nvt_set_page(I2C_FW_Address, (xdata_addr + loop_cnt * BUS_TRANSFER_LENGTH));
		//---read data---
		buf[0] = ((xdata_addr + loop_cnt * BUS_TRANSFER_LENGTH) & 0xFF);
		CTP_I2C_READ(ts->client, I2C_FW_Address, buf, residual_len + 1);
		memcpy((xdata_tmp + loop_cnt * BUS_TRANSFER_LENGTH), (buf + 1), residual_len);
		//printk("addr=0x%05X\n", (xdata_addr + loop_cnt * BUS_TRANSFER_LENGTH));
	}

	//---2bytes-to-1data---
	for (i = 0; i < (data_len / 2); i++) {
		xdata[i] = (int16_t)(xdata_tmp[i * 2] + 256 * xdata_tmp[i * 2 + 1]);
	}

#if TOUCH_KEY_NUM > 0
	//read button xdata : step3
	//---change xdata index---
	nvt_set_page(I2C_FW_Address, xdata_btn_addr);

	//---read data---
	buf[0] = (xdata_btn_addr & 0xFF);
	CTP_I2C_READ(ts->client, I2C_FW_Address, buf, (TOUCH_KEY_NUM * 2 + 1));

	//---2bytes-to-1data---
	for (i = 0; i < TOUCH_KEY_NUM; i++) {
		xdata[ts->x_num * ts->y_num + i] = (int16_t)(buf[1 + i * 2] + 256 * buf[1 + i * 2 + 1]);
	}
#endif

	//---set xdata index to EVENT BUF ADDR---
	nvt_set_page(I2C_FW_Address, ts->mmap->EVENT_BUF_ADDR);
}

/*******************************************************
Description:
	Novatek touchscreen get meta data function.

return:
	n.a.
*******************************************************/
void nvt_get_mdata(int32_t *buf, uint8_t *m_x_num, uint8_t *m_y_num)
{
	*m_x_num = ts->x_num;
	*m_y_num = ts->y_num;
	memcpy(buf, xdata, ((ts->x_num * ts->y_num + TOUCH_KEY_NUM) * sizeof(int32_t)));
}

/*******************************************************
Description:
	Novatek touchscreen firmware version show function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t c_fw_version_show(struct seq_file *m, void *v)
{
	seq_printf(m, "fw_ver=%d, x_num=%d, y_num=%d, button_num=%d\n", ts->fw_ver, ts->x_num, ts->y_num, ts->max_button_num);
	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen xdata sequence print show
	function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t c_show(struct seq_file *m, void *v)
{
	int32_t i = 0;
	int32_t j = 0;

	for (i = 0; i < ts->y_num; i++) {
		for (j = 0; j < ts->x_num; j++) {
			seq_printf(m, "%6d,", xdata[i * ts->x_num + j]);
		}
		seq_puts(m, "\n");
	}

#if TOUCH_KEY_NUM > 0
	for (i = 0; i < TOUCH_KEY_NUM; i++) {
		seq_printf(m, "%6d,", xdata[ts->x_num * ts->y_num + i]);
	}
	seq_puts(m, "\n");
#endif

	seq_printf(m, "\n\n");
	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen xdata sequence print start
	function.

return:
	Executive outcomes. 1---call next function.
	NULL---not call next function and sequence loop
	stop.
*******************************************************/
static void *c_start(struct seq_file *m, loff_t *pos)
{
	return *pos < 1 ? (void *)1 : NULL;
}

/*******************************************************
Description:
	Novatek touchscreen xdata sequence print next
	function.

return:
	Executive outcomes. NULL---no next and call sequence
	stop function.
*******************************************************/
static void *c_next(struct seq_file *m, void *v, loff_t *pos)
{
	++*pos;
	return NULL;
}

/*******************************************************
Description:
	Novatek touchscreen xdata sequence print stop
	function.

return:
	n.a.
*******************************************************/
static void c_stop(struct seq_file *m, void *v)
{
	return;
}

const struct seq_operations nvt_fw_version_seq_ops = {
	.start  = c_start,
	.next   = c_next,
	.stop   = c_stop,
	.show   = c_fw_version_show
};

const struct seq_operations nvt_seq_ops = {
	.start  = c_start,
	.next   = c_next,
	.stop   = c_stop,
	.show   = c_show
};

/*******************************************************
Description:
	Novatek touchscreen /proc/nvt_fw_version open
	function.

return:
	n.a.
*******************************************************/
static int32_t nvt_fw_version_open(struct inode *inode, struct file *file)
{
	if (mutex_lock_interruptible(&ts->lock)) {
		return -ERESTARTSYS;
	}

	NVT_LOG("++\n");

#if NVT_TOUCH_ESD_PROTECT
	nvt_esd_check_enable(false);
#endif /* #if NVT_TOUCH_ESD_PROTECT */

	if (nvt_get_fw_info()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	mutex_unlock(&ts->lock);

	NVT_LOG("--\n");

	return seq_open(file, &nvt_fw_version_seq_ops);
}

#ifdef HAVE_PROC_OPS
static const struct proc_ops nvt_fw_version_fops = {
	.proc_open = nvt_fw_version_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = seq_release,
};
#else
static const struct file_operations nvt_fw_version_fops = {
	.owner = THIS_MODULE,
	.open = nvt_fw_version_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = seq_release,
};
#endif

#ifdef PROC_FS_FW_DOWNLOAD
/*******************************************************
Description:
	Novatek touchscreen /proc/nvt_fw_dwnld write
	function.

return:
	-errno if failed.
	the requested count of data if succeed.
*******************************************************/
static ssize_t nvt_fwdl_file_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	extern int Update_Firmware_From_File(const char *fw_name);
	ssize_t ret = 0;
	if(!(ret = Update_Firmware_From_File(UPDATE_FIRMWARE_PATH_EXTERNAL))) {
		NVT_LOG("FW update successfully\n");
		ret = count;
	} else {
		NVT_ERR("FW update failed: Failed to program the device\n");
	}
	return ret;
}

#ifdef HAVE_PROC_OPS
static const struct proc_ops nvt_fwdl_file_fops = {
	.proc_write = nvt_fwdl_file_write,
};
#else
static const struct proc_ops nvt_fwdl_file_fops = {
	.owner = THIS_MODULE,
	.write = nvt_fwdl_file_write,
};
#endif
#endif /* PROC_FS_FW_DOWNLOAD */

/*******************************************************
Description:
	Novatek touchscreen /proc/nvt_baseline open function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t nvt_baseline_open(struct inode *inode, struct file *file)
{
	if (mutex_lock_interruptible(&ts->lock)) {
		return -ERESTARTSYS;
	}

	NVT_LOG("++\n");

#if NVT_TOUCH_ESD_PROTECT
	nvt_esd_check_enable(false);
#endif /* #if NVT_TOUCH_ESD_PROTECT */

	if (nvt_clear_fw_status()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	nvt_change_mode(TEST_MODE_2);

	if (nvt_check_fw_status()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	if (nvt_get_fw_info()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	nvt_read_mdata(ts->mmap->BASELINE_ADDR, ts->mmap->BASELINE_BTN_ADDR);

	nvt_change_mode(NORMAL_MODE);

	mutex_unlock(&ts->lock);

	NVT_LOG("--\n");

	return seq_open(file, &nvt_seq_ops);
}

#ifdef HAVE_PROC_OPS
static const struct proc_ops nvt_baseline_fops = {
	.proc_open = nvt_baseline_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = seq_release,
};
#else
static const struct file_operations nvt_baseline_fops = {
	.owner = THIS_MODULE,
	.open = nvt_baseline_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = seq_release,
};
#endif

/*******************************************************
Description:
	Novatek touchscreen /proc/nvt_raw open function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t nvt_raw_open(struct inode *inode, struct file *file)
{
	if (mutex_lock_interruptible(&ts->lock)) {
		return -ERESTARTSYS;
	}

	NVT_LOG("++\n");

#if NVT_TOUCH_ESD_PROTECT
	nvt_esd_check_enable(false);
#endif /* #if NVT_TOUCH_ESD_PROTECT */

	if (nvt_clear_fw_status()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	nvt_change_mode(TEST_MODE_2);

	if (nvt_check_fw_status()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	if (nvt_get_fw_info()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	if (nvt_get_fw_pipe() == 0)
		nvt_read_mdata(ts->mmap->RAW_PIPE0_ADDR, ts->mmap->RAW_BTN_PIPE0_ADDR);
	else
		nvt_read_mdata(ts->mmap->RAW_PIPE1_ADDR, ts->mmap->RAW_BTN_PIPE1_ADDR);

	nvt_change_mode(NORMAL_MODE);

	mutex_unlock(&ts->lock);

	NVT_LOG("--\n");

	return seq_open(file, &nvt_seq_ops);
}

#ifdef HAVE_PROC_OPS
static const struct proc_ops nvt_raw_fops = {
	.proc_open = nvt_raw_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = seq_release,
};
#else
static const struct file_operations nvt_raw_fops = {
	.owner = THIS_MODULE,
	.open = nvt_raw_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = seq_release,
};
#endif

/*******************************************************
Description:
	Novatek touchscreen /proc/nvt_diff open function.

return:
	Executive outcomes. 0---succeed. negative---failed.
*******************************************************/
static int32_t nvt_diff_open(struct inode *inode, struct file *file)
{
	if (mutex_lock_interruptible(&ts->lock)) {
		return -ERESTARTSYS;
	}

	NVT_LOG("++\n");

#if NVT_TOUCH_ESD_PROTECT
	nvt_esd_check_enable(false);
#endif /* #if NVT_TOUCH_ESD_PROTECT */

	if (nvt_clear_fw_status()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	nvt_change_mode(TEST_MODE_2);

	if (nvt_check_fw_status()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	if (nvt_get_fw_info()) {
		mutex_unlock(&ts->lock);
		return -EAGAIN;
	}

	if (nvt_get_fw_pipe() == 0)
		nvt_read_mdata(ts->mmap->DIFF_PIPE0_ADDR, ts->mmap->DIFF_BTN_PIPE0_ADDR);
	else
		nvt_read_mdata(ts->mmap->DIFF_PIPE1_ADDR, ts->mmap->DIFF_BTN_PIPE1_ADDR);

	nvt_change_mode(NORMAL_MODE);

	mutex_unlock(&ts->lock);

	NVT_LOG("--\n");

	return seq_open(file, &nvt_seq_ops);
}

#ifdef HAVE_PROC_OPS
static const struct proc_ops nvt_diff_fops = {
	.proc_open = nvt_diff_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = seq_release,
};
#else
static const struct file_operations nvt_diff_fops = {
	.owner = THIS_MODULE,
	.open = nvt_diff_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = seq_release,
};
#endif

/*******************************************************
Description:
		Novatek touchscreen /proc/nvt_enable show function.

return:
		Executive outcomes. 0---succeed.
*******************************************************/
static int32_t nvt_enable_show(struct seq_file *m, void *v) {
  seq_printf(m, "%d\n", ts->irq_enabled);
  return 0;
}

const struct seq_operations nvt_enable_seq_ops = {
	.start = c_start, .next = c_next, .stop = c_stop, .show = nvt_enable_show};

/*******************************************************
Description:
		Novatek touchscreen /proc/nvt_enable open function.

return:
	Executive outcomes. 0---succeed. negative---failed.
*******************************************************/
static int32_t nvt_enable_open(struct inode *inode, struct file *file) {
  return seq_open(file, &nvt_enable_seq_ops);
}

/*******************************************************
Description:
		Novatek touchscreen /proc/nvt_enable write function.

return:
		Executive outcomes. count---succeed. negative---failed.
*******************************************************/
static ssize_t nvt_enable_write(struct file *file, const char __user *buffer,
		size_t count, loff_t *pos) {
	char buf[8] = {0};
	int enable_val;
	int ret;

	if (count > sizeof(buf) - 1) {
		NVT_ERR("Input too long\n");
		return -EINVAL;
	}

	if (copy_from_user(buf, buffer, count)) {
		NVT_ERR("copy_from_user failed\n");
		return -EFAULT;
	}

	buf[count] = '\0';
	ret = kstrtoint(buf, 10, &enable_val);
	if (ret) {
		NVT_ERR("Invalid input: %s\n", buf);
		return -EINVAL;
	}

	if (enable_val != 0 && enable_val != 1) {
		NVT_ERR("Invalid value: %d. Must be 0 or 1\n", enable_val);
		return -EINVAL;
	}

	if (mutex_lock_interruptible(&ts->lock)) {
		return -ERESTARTSYS;
  }

	NVT_LOG("Setting interrupt to %s\n", enable_val ? "enabled" : "disabled");
	nvt_irq_enable(enable_val ? true : false);
	if (enable_val)  {
		nvt_bootloader_reset();
	} else {
		nvt_deep_sleep();
	}

	mutex_unlock(&ts->lock);

	return count;
}

#ifdef HAVE_PROC_OPS
static const struct proc_ops nvt_enable_fops = {
	.proc_open = nvt_enable_open,
	.proc_read = seq_read,
	.proc_write = nvt_enable_write,
	.proc_lseek = seq_lseek,
	.proc_release = seq_release,
};
#else
static const struct file_operations nvt_enable_fops = {
	.owner = THIS_MODULE,
	.open = nvt_enable_open,
	.read = seq_read,
	.write = nvt_enable_write,
	.llseek = seq_lseek,
	.release = seq_release,
};
#endif

/*******************************************************
Description:
	Novatek touchscreen palm status show function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t nvt_palm_status_show(struct seq_file *m, void *v)
{
	seq_printf(m, "palm_status: %d\n", ts->is_palm ? 1 : 0);
	return 0;
}

static int32_t nvt_palm_status_open(struct inode *inode, struct file *file)
{
	return single_open(file, nvt_palm_status_show, NULL);
}

#ifdef HAVE_PROC_OPS
static const struct proc_ops nvt_palm_status_fops = {
	.proc_open = nvt_palm_status_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = seq_release,
};
#else
static const struct file_operations nvt_palm_status_fops = {
	.owner = THIS_MODULE,
	.open = nvt_palm_status_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = seq_release,
};
#endif

/*******************************************************
Description:
	Novatek touchscreen extra function proc. file node
	initial function.

return:
	Executive outcomes. 0---succeed. -12---failed.
*******************************************************/
int32_t nvt_extra_proc_init(void)
{
	NVT_proc_fw_version_entry = proc_create(NVT_FW_VERSION, 0444, NULL,&nvt_fw_version_fops);
	if (NVT_proc_fw_version_entry == NULL) {
		NVT_ERR("create proc/%s Failed!\n", NVT_FW_VERSION);
		return -ENOMEM;
	} else {
		NVT_LOG("create proc/%s Succeeded!\n", NVT_FW_VERSION);
	}
#ifdef PROC_FS_FW_DOWNLOAD
	NVT_proc_fw_dwnld_entry = proc_create(NVT_FWDL_FILE, 0222, NULL,&nvt_fwdl_file_fops);
	if (NVT_proc_fw_dwnld_entry == NULL) {
		NVT_ERR("create proc/%s Failed!\n", NVT_FWDL_FILE);
		return -ENOMEM;
	} else {
		NVT_LOG("create proc/%s Succeeded!\n", NVT_FWDL_FILE);
	}
#endif /* PROC_FS_FW_DOWNLOAD */
	NVT_proc_baseline_entry = proc_create(NVT_BASELINE, 0444, NULL,&nvt_baseline_fops);
	if (NVT_proc_baseline_entry == NULL) {
		NVT_ERR("create proc/%s Failed!\n", NVT_BASELINE);
		return -ENOMEM;
	} else {
		NVT_LOG("create proc/%s Succeeded!\n", NVT_BASELINE);
	}

	NVT_proc_raw_entry = proc_create(NVT_RAW, 0444, NULL,&nvt_raw_fops);
	if (NVT_proc_raw_entry == NULL) {
		NVT_ERR("create proc/%s Failed!\n", NVT_RAW);
		return -ENOMEM;
	} else {
		NVT_LOG("create proc/%s Succeeded!\n", NVT_RAW);
	}

	NVT_proc_diff_entry = proc_create(NVT_DIFF, 0444, NULL,&nvt_diff_fops);
	if (NVT_proc_diff_entry == NULL) {
		NVT_ERR("create proc/%s Failed!\n", NVT_DIFF);
		return -ENOMEM;
	} else {
		NVT_LOG("create proc/%s Succeeded!\n", NVT_DIFF);
	}

	NVT_proc_enable_entry = proc_create(NVT_ENABLE, 0644, NULL,&nvt_enable_fops);
	if (NVT_proc_enable_entry == NULL) {
		NVT_ERR("create proc/%s Failed!\n", NVT_ENABLE);
		return -ENOMEM;
	} else {
		NVT_LOG("create proc/%s Succeeded!\n", NVT_ENABLE);
	}

	NVT_proc_palm_status_entry = proc_create(NVT_PALM_STATUS, 0444, NULL, &nvt_palm_status_fops);
	if (NVT_proc_palm_status_entry == NULL) {
		NVT_ERR("create proc/%s Failed!\n", NVT_PALM_STATUS);
		return -ENOMEM;
	} else {
		NVT_LOG("create proc/%s Succeeded!\n", NVT_PALM_STATUS);
	}

	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen extra function proc. file node
	deinitial function.

return:
	n.a.
*******************************************************/
void nvt_extra_proc_deinit(void)
{
	if (NVT_proc_fw_version_entry != NULL) {
		remove_proc_entry(NVT_FW_VERSION, NULL);
		NVT_proc_fw_version_entry = NULL;
		NVT_LOG("Removed /proc/%s\n", NVT_FW_VERSION);
	}
#ifdef PROC_FS_FW_DOWNLOAD
	if (NVT_proc_fw_dwnld_entry != NULL) {
		remove_proc_entry(NVT_FWDL_FILE, NULL);
		NVT_proc_fw_dwnld_entry = NULL;
		NVT_LOG("Removed /proc/%s\n", NVT_FWDL_FILE);
	}
#endif /* PROC_FS_FW_DOWNLOAD */
	if (NVT_proc_baseline_entry != NULL) {
		remove_proc_entry(NVT_BASELINE, NULL);
		NVT_proc_baseline_entry = NULL;
		NVT_LOG("Removed /proc/%s\n", NVT_BASELINE);
	}

	if (NVT_proc_raw_entry != NULL) {
		remove_proc_entry(NVT_RAW, NULL);
		NVT_proc_raw_entry = NULL;
		NVT_LOG("Removed /proc/%s\n", NVT_RAW);
	}

	if (NVT_proc_diff_entry != NULL) {
		remove_proc_entry(NVT_DIFF, NULL);
		NVT_proc_diff_entry = NULL;
		NVT_LOG("Removed /proc/%s\n", NVT_DIFF);
	}

	if (NVT_proc_palm_status_entry != NULL) {
		remove_proc_entry(NVT_PALM_STATUS, NULL);
		NVT_proc_palm_status_entry = NULL;
		NVT_LOG("Removed /proc/%s\n", NVT_PALM_STATUS);
	}
}
#endif
