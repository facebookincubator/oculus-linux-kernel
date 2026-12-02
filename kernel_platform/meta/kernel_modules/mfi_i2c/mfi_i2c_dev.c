// SPDX-License-Identifier: GPL+
/*
 * Copyright (c) 2019 The Linux Foundation. All rights reserved.
 */


#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "mfi_i2c_common.h"
#include "mfi_i2c_dev.h"

struct mfi_dev_priv {
	struct device *mfi_dev;
	dev_t dev_type;
	int dev_dynamic_major;
	struct class *dev_class;
	bool dev_opened;
};
static struct mfi_dev_priv *mfi_dev_priv_data;

/*
 * Called when a process tries to open a dev file
 */
static int mfi_dev_open(struct inode *inode, struct file *filp)
{
	if (mfi_dev_priv_data->dev_opened) {
		pr_err("device busy");
		return -EBUSY;
	}
	mfi_dev_priv_data->dev_opened = true;

	if (!try_module_get(THIS_MODULE)) {
		pr_err("module has been removed");
		return -ENODEV;
	}

	if (!inode || !filp) {
		pr_err("%s: invalid parameters\n", __func__);
		return -EINVAL;
	}

	return 0;
}

/*
 * Called when a process closes the device file
 */
static int mfi_dev_release(struct inode *inode, struct file *filp)
{
	module_put(THIS_MODULE);

	if (!inode || !filp) {
		pr_err("%s: invalid parameters\n", __func__);
		return -EINVAL;
	}

	mfi_dev_priv_data->dev_opened = false;

	return 0;
}

static int get_cert_serno(u8 __user *cert_serno)
{
	int ret;
	u8 cert_serno_val[32];

	ret = mfi_read(DEV_CERT_SERNO, &cert_serno_val, sizeof(cert_serno_val));
	if (ret < 0)
		return ret;

	ret = copy_to_user(cert_serno, &cert_serno_val, sizeof(cert_serno_val));
	if (ret < 0) {
		pr_err("Failed to copy %ul bytes to user space", ret);
		return -EFAULT;
	}

	return 0;
}

static int get_cert(struct acc_cert __user *acc_cert)
{
	int ret;
	u8 cert_len[2];
	struct acc_cert acc_cert_val;

	// Get the length of the cert
	ret = mfi_read(ACC_CERT_DATA_LEN, &cert_len, sizeof(cert_len));
	if (ret < 0)
		return ret;

	acc_cert_val.len = cert_len[0] << 8 | cert_len[1];

	// Get the data of the cert
	ret = mfi_read(ACC_CERT_DATA1, &acc_cert_val.cert, acc_cert_val.len);
	if (ret < 0)
		return ret;

	ret = copy_to_user(acc_cert, &acc_cert_val, sizeof(acc_cert_val));
	if (ret < 0) {
		pr_err("Failed to copy %ul bytes to user space", ret);
		return -EFAULT;
	}

	return 0;
}

static int start_chl(const u8 __user *chl_data)
{
	int ret;
	u8 chl_data_val[32];
	uint8_t chl_status_ctrl;

	ret = copy_from_user(&chl_data_val, chl_data, sizeof(chl_data_val));
	if (ret < 0) {
		pr_err("Failed to copy %ul bytes from user space", ret);
		return -EFAULT;
	}

	// Set the challenge data
	ret = mfi_write(CHL_DATA, &chl_data_val, sizeof(chl_data_val));
	if (ret < 0) {
		pr_err("Failed to set the challenge data: %d\n", ret);
		return ret;
	}

	// Start a new challenge request process
	chl_status_ctrl = 0x01;
	ret = mfi_write(AUTH_CTL_STAT, &chl_status_ctrl, sizeof(chl_status_ctrl));
	if (ret < 0) {
		pr_err("Failed to start a new challenge request process: %d\n", ret);
		return ret;
	}

	return 0;
}

static int get_chl_resp(struct chl_resp __user *chl_resp)
{
	int ret, retry = 0;
	struct chl_resp chl_resp_val;
	uint8_t chl_status, err_code;

	do {
		++retry;

		// Check if challenge response has been generated
		ret = mfi_read(AUTH_CTL_STAT, &chl_status, sizeof(chl_status));
		if (ret < 0) {
			pr_err("Failed to read challenge status: %d\n", ret);
			goto auth_error;
		}

		if (chl_status & CHL_RESP_READY) {
			// response ready, and pick it up
			chl_resp_val.result = 0;
			ret = mfi_read(CHL_RESP_DATA, &chl_resp_val.resp, sizeof(chl_resp_val.resp));
			if (ret < 0) {
				pr_err("Failed to read challenge response data: %d\n", ret);
				goto auth_error;
			}
		} else if (chl_status & CHL_RESP_GEN_ERR) {
			// Failed to generate the response
			// Read the error code and clear it off from the register
			ret = mfi_read(ERR_CODE, &err_code, sizeof(err_code));
			if (ret < 0) {
				pr_err("Failed to read auth error code: %d\n", ret);
				goto auth_error;
			}

			chl_resp_val.result = -2;
		} else {
			// Challenge response generation is still in progress
			if (retry == MAX_CHALLENGE_RETRIES) {
				pr_warn("After %d retries, challenge response still has not been generated", retry);
				chl_resp_val.result = -1;
			} else {
				// wait and retry
				udelay(WAIT_CP_ACK_US);
			}
		}
	} while (retry < MAX_CHALLENGE_RETRIES);

	ret = copy_to_user(chl_resp, &chl_resp_val, sizeof(chl_resp_val));
	if (ret < 0)
		goto comm_error;

	return 0;

auth_error:
	pr_err("Error happened when reading the challenge response");
	return ret;

comm_error:
	pr_err("Failed to copy %ul bytes to user space", ret);
	return -EIO;

}

/*
 * Called when a process execute the predefined IOCTL command
 */
static long mfi_dev_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case GET_CERT_SERNO:
		return get_cert_serno((u8 *)arg);
	case GET_CERT:
		return get_cert((struct acc_cert *)arg);
	case START_CHL:
		return start_chl((u8 *)arg);
	case GET_CHL_RESP:
		return get_chl_resp((struct chl_resp *)arg);
	default:
		pr_err("Unrecognized IOCTL %u\n", cmd);
		return -EINVAL;
	}

	return 0;
}

static const struct file_operations mfi_dev_fops = {
	.owner = THIS_MODULE,
	.read = NULL,
	.write = NULL,
	.open = mfi_dev_open,
	.release = mfi_dev_release,
	.unlocked_ioctl = mfi_dev_ioctl,
	.compat_ioctl = compat_ptr_ioctl
};

/*
 * Called when the pysical MFi device is attached (probed), and it will
 * create and initialize the corresponding /dev file
 */
int mfi_dev_init(struct device *dev)
{
	int ret;

	mfi_dev_priv_data = kzalloc(sizeof(struct mfi_dev_priv), GFP_KERNEL);
	if (mfi_dev_priv_data == NULL) {
		ret = -ENOMEM;
		dev_err(dev, "Failed to allocate memory to manage MFi /dev files");
		goto error;
	}

	mfi_dev_priv_data->dev_opened = false;

	mfi_dev_priv_data->dev_dynamic_major =
		register_chrdev(MFI_DEV_MAJOR, MFI_DEV_NAME, &mfi_dev_fops);

	if (mfi_dev_priv_data->dev_dynamic_major < 0) {
		ret = mfi_dev_priv_data->dev_dynamic_major;
		dev_err(dev, "register_chrdev error\n");
		goto error;
	}

	mfi_dev_priv_data->dev_class = class_create(MFI_DEV_NAME);
	if (IS_ERR(mfi_dev_priv_data->dev_class)) {
		ret = PTR_ERR(mfi_dev_priv_data->dev_class);
		dev_err(dev, "class_create error (%d)\n", ret);
		goto error;
	}

	mfi_dev_priv_data->dev_type = MKDEV(mfi_dev_priv_data->dev_dynamic_major, MFI_DEV_MINOR);
	mfi_dev_priv_data->mfi_dev = device_create(mfi_dev_priv_data->dev_class,
			dev,
			mfi_dev_priv_data->dev_type,
			NULL,
			MFI_DEV_NAME);
	if (IS_ERR(mfi_dev_priv_data->mfi_dev)) {
		ret = PTR_ERR(mfi_dev_priv_data->mfi_dev);
		dev_err(dev, "device_create error (%d)\n", ret);
		goto error;
	}

	return 0;

error:
	mfi_dev_remove();
	return ret;
}

/*
 * Called when MFi device is detached or when error happens
 * so to release the resources
 */
void mfi_dev_remove(void)
{
	if (mfi_dev_priv_data == NULL)
		return;

	if (mfi_dev_priv_data->mfi_dev)
		device_destroy(mfi_dev_priv_data->dev_class, mfi_dev_priv_data->dev_type);

	if (mfi_dev_priv_data->dev_class)
		class_destroy(mfi_dev_priv_data->dev_class);

	if (mfi_dev_priv_data->dev_dynamic_major >= 0)
		unregister_chrdev(mfi_dev_priv_data->dev_dynamic_major, MFI_DEV_NAME);

	kfree(mfi_dev_priv_data);
}

