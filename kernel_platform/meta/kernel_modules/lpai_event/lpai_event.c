// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Meta Platforms, Inc. and affiliates.
//
// Kernel module that listens for lpass (ADSP) SSR events and forwards them to
// userspace as uevents. LPAI (lpai_am / lpai_wm) runs as sub-devices of the
// ADSP, so lpass SSR going down/up corresponds to LPAI going down/up.
// DisplayHandoffService reads these uevents to manage the display MCU state.

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/notifier.h>
#if IS_ENABLED(CONFIG_QCOM_RPROC_COMMON)
#include <linux/remoteproc/qcom_rproc.h>
#else
#error "CONFIG_QCOM_RPROC_COMMON is not defined! DDK build cannot see kernel config."
#endif

#include "lpai_event.h"

static struct cdev   lpai_event_cdev;
static struct class *lpai_event_class;
static dev_t         lpai_event_devno;
static struct device *lpai_event_device;
static void          *lpass_ssr_handle;

static const struct file_operations lpai_event_fops = {
	.owner = THIS_MODULE,
};

static int lpass_ssr_notif_handler(struct notifier_block *this,
				   unsigned long event, void *data)
{
	char event_string[32];
	char *envp[2] = { event_string, NULL };

	switch (event) {
	case QCOM_SSR_BEFORE_SHUTDOWN:
		snprintf(event_string, ARRAY_SIZE(event_string),
			 "LPASS_EVENT=BEFORE_SHUTDOWN");
		kobject_uevent_env(&lpai_event_device->kobj, KOBJ_CHANGE, envp);
		pr_info("lpai_event: sent LPASS_EVENT=BEFORE_SHUTDOWN\n");
		break;
	case QCOM_SSR_AFTER_POWERUP:
		snprintf(event_string, ARRAY_SIZE(event_string),
			 "LPASS_EVENT=AFTER_POWERUP");
		kobject_uevent_env(&lpai_event_device->kobj, KOBJ_CHANGE, envp);
		pr_info("lpai_event: sent LPASS_EVENT=AFTER_POWERUP\n");
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block lpass_ssr_nb = {
	.notifier_call = lpass_ssr_notif_handler,
};

static int __init lpai_event_init(void)
{
	int ret;

	pr_info("lpai_event: module init starting\n");

	ret = alloc_chrdev_region(&lpai_event_devno, 0, 1, LPAI_EVENT_DEV_NAME);
	if (ret < 0) {
		pr_err("lpai_event: alloc_chrdev_region failed: %d\n", ret);
		return ret;
	}

	cdev_init(&lpai_event_cdev, &lpai_event_fops);
	ret = cdev_add(&lpai_event_cdev, lpai_event_devno, 1);
	if (ret < 0) {
		pr_err("lpai_event: cdev_add failed: %d\n", ret);
		goto err_region;
	}

	lpai_event_class = class_create(LPAI_EVENT_DEV_NAME);
	if (IS_ERR(lpai_event_class)) {
		ret = PTR_ERR(lpai_event_class);
		pr_err("lpai_event: class_create failed: %d\n", ret);
		goto err_cdev;
	}

	lpai_event_device = device_create(lpai_event_class, NULL,
					  lpai_event_devno, NULL,
					  LPAI_EVENT_DEV_NAME);
	if (IS_ERR(lpai_event_device)) {
		ret = PTR_ERR(lpai_event_device);
		pr_err("lpai_event: device_create failed: %d\n", ret);
		goto err_class;
	}

	lpass_ssr_handle = qcom_register_ssr_notifier(LPASS_SSR_NAME,
						      &lpass_ssr_nb);

	if (IS_ERR_OR_NULL(lpass_ssr_handle)) {
		ret = IS_ERR(lpass_ssr_handle) ? PTR_ERR(lpass_ssr_handle)
						: -ENODEV;
		pr_err("lpai_event: qcom_register_ssr_notifier failed: %d (handle was %s)\n",
		       ret, lpass_ssr_handle ? "ERR_PTR" : "NULL");
		goto err_device;
	}

	pr_info("lpai_event: registered lpass SSR notifier for LPAI up/down events\n");
	return 0;

err_device:
	device_destroy(lpai_event_class, lpai_event_devno);
err_class:
	class_destroy(lpai_event_class);
err_cdev:
	cdev_del(&lpai_event_cdev);
err_region:
	unregister_chrdev_region(lpai_event_devno, 1);
	return ret;
}

static void __exit lpai_event_exit(void)
{
	if (!IS_ERR_OR_NULL(lpass_ssr_handle))
		qcom_unregister_ssr_notifier(lpass_ssr_handle, &lpass_ssr_nb);
	device_destroy(lpai_event_class, lpai_event_devno);
	class_destroy(lpai_event_class);
	cdev_del(&lpai_event_cdev);
	unregister_chrdev_region(lpai_event_devno, 1);
	pr_info("lpai_event: module removed\n");
}

module_init(lpai_event_init);
module_exit(lpai_event_exit);

MODULE_SOFTDEP("pre: qcom_q6v5_pas");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("LPAI event notifier — forwards lpass SSR up/down to userspace via uevents");
