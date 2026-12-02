// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#define pr_fmt(msg) "smc_interface_client:" msg

#include <linux/cdev.h>
#include <linux/module.h>
#include "smc_client_driver.h"

#define SMC_INF "smc_interface_client"

static  struct cdev      smc_client_cdev;
static  struct class     *smc_client_class;
struct  device           *dev_ret;
static  dev_t            smc_client;

/*for client driver */
struct smc_notif_info *smc_handle_smc;
struct smc_notif_info *smc_handle_bt;
struct smc_notif_info *smc_handle_wlan;
struct smc_notif_info *smc_handle_time_sync;

// Help message for the SMC interface client driver
static char help_message[] =
    "\n"
    "SMC Interface Client Driver\n"
    "===========================\n"
    "\n"
    "Purpose:\n"
    "  The smc_interface_client driver is designed to test the functionality of the smc_client_driver.\n"
    "\n"
    "Usage:\n"
    "  Write the following values to the device node (/dev/smc_interface_client) to perform specific action:\n"
    "\n"
    "  0: Enable BT_UWB\n"
    "  1: Disable BT_UWB\n"
    "  2: Enable WLAN\n"
    "  3: Disable WLAN\n"
    "  4: Init Time Sync\n"
    "  5: Get SMC state\n"
    "  6: Get SMC Version\n"
    "  7: recover SMC client call\n"
    "\n"
    "Example:\n"
    "  To enable BT_UWB, use the following command:\n"
    "    echo 0 > /dev/smc_interface_client\n"
    "\n"
    "  To get this help message, use the following command:\n"
    "    cat /dev/smc_interface_client\n"
    "\n";

static ssize_t smc_client_char_read(struct file *f, char __user *buf, size_t count, loff_t *off) {
    return simple_read_from_buffer(buf, count, off, help_message, strlen(help_message));
}

static ssize_t smc_client_char_write(struct file *f, const char __user *buf,
        size_t count, loff_t *off)
{
    unsigned char cmnd;
    pr_debug("%s, Entry\n", __func__);

    if (copy_from_user(&cmnd, buf, sizeof(unsigned char)))
        return -EFAULT;

    pr_debug("%s: command arg = %c\n", __func__, cmnd);

    switch (cmnd) {
    case '0':
        pr_debug("%s, received command ('%c') to enable BT_UWB\n", __func__, cmnd);
        if (smc_enable_subsys(SUBSYS_BT_UWB))
            pr_err(" Failed to enable BT_UWB\n");
        break;
    case '1':
        pr_debug("%s, received command ('%c') to disable BT_UWB\n", __func__, cmnd);
        if (smc_disable_subsys(SUBSYS_BT_UWB))
            pr_err(" Failed to disable BT_UWB\n");
        break;
    case '2':
        pr_debug("%s, received command ('%c') to enable WLAN\n", __func__, cmnd);
        if (smc_enable_subsys(SUBSYS_WLAN))
            pr_err(" Failed to enable WLAN\n");
        break;
    case '3':
        pr_debug("%s, received command ('%c') to disable WLAN\n", __func__, cmnd);
        if (smc_disable_subsys(SUBSYS_WLAN))
            pr_err(" Failed to disable WLAN\n");
        break;
    case '4':
        pr_debug("%s, received command ('%c') to init time sync\n", __func__, cmnd);
        smc_time_sync();
        break;
    case 'r':
        pr_err("%s: unsupported command ('%c')-SMC reset disabled\n", __func__, cmnd);
        break;
    case '5':
        pr_debug("%s, received command ('%c') to get SMC state\n", __func__, cmnd);
        {
            int ret = get_smc_state();
            if (ret == 1)
                pr_err("smc state:running ret= %d\n", ret);
            else
                pr_err("smc state:offline ret= %d\n", ret);
        }
        break;
    case '6':
        pr_err("%s, received command ('%c') to get SMC version info\n", __func__, cmnd);
        {
            SmcVersionInfo_t version;
            int ret = get_smc_version_info(&version);
            if (ret == 0) {
                pr_info("HW Version: %u.%u\n", version.hw_otp_info.hw.major, version.hw_otp_info.hw.minor);
                pr_info("OTP Version: %u.%u\n", version.hw_otp_info.otp.high, version.hw_otp_info.otp.low);
                pr_info("feature Config: %u\n", version.hw_otp_info.feature_config);
                pr_info("SMC FW: %s\n", version.fw_versions.smc_fw);
                pr_info("Rampatch: %s\n", version.fw_versions.smc_rampatch);
                pr_info("BT/UWB: %s\n", version.fw_versions.bt_uwb);
                pr_info("LAN: %s\n", version.fw_versions.wlan);
            } else {
                pr_err("Failed to get SMC version info: %d\n", ret);
            }
        }
        break;

    case '7':
        pr_debug("%s, received command ('%c') to reset SMC subsystem\n", __func__, cmnd);
        if (smc_recovery_api_for_client())
            pr_err(" Failed to reset SMC subsystem\n");
        break;

    default:
        pr_err("%s, Invalid Option - '%c', ", __func__, cmnd);
        pr_cont("pls check output of 'cat /dev/smc_interface_client' for valid options\n");
        break;
    }

    *off += count;
    return count;
}

/**
 *smc_state_event_cb(): callback function is called by smc_client_driver
 */
static int smc_state_event_cb(struct notifier_block *this,
        unsigned long event, void *data)
{
    pr_debug("%s, Entry\n", __func__);

    switch (event) {
    case QCOM_SMC_BEFORE_POWERUP:
        pr_debug("%s, SMC about to start (prepare stage)\n", __func__);
        break;
    case QCOM_SMC_AFTER_POWERUP:
        pr_debug("%s, SMC is running (start stage)\n", __func__);
        break;
    case QCOM_SMC_RAM_DUMP:
        pr_debug("%s, SMC RAM dump available\n", __func__);
        break;
    case QCOM_SMC_BEFORE_SHUTDOWN:
        pr_debug("%s, SMC crashed or shutting down (stop stage)\n", __func__);
        break;
    case QCOM_SMC_AFTER_SHUTDOWN:
        pr_debug("%s, SMC is down (unprepare stage)\n", __func__);
        break;
    default:
        pr_debug("%s, Invalid event : %lu\n", __func__, event);
        break;
    }
    return NOTIFY_DONE;
}

/**
 *qcc_bt_uwb_event_cb(): callback function is called by smc_client_driver
 */
static int qcc_bt_uwb_event_cb(struct notifier_block *this,
        unsigned long event, void *data)
{
    pr_debug("%s, Entry\n", __func__);

    switch (event) {
    case ENABLE_SUBSYS:
        pr_debug("%s, ENABLE_SUBSYS \n", __func__);
        break;
    case DISABLE_SUBSYS:
        pr_debug("%s, DISABLE_SUBSYS \n", __func__);
        break;
    case POWER_UP_SUCCESS:
        pr_debug("%s, POWER_UP_SUCCESS \n", __func__);
        break;
    case POWER_UP_FAIL:
        pr_debug("%s, POWER_UP_FAIL \n", __func__);
        break;
    case POWER_DOWN_SUCCESS:
        pr_debug("%s, POWER_DOWN_SUCCESS \n", __func__);
        break;
    case POWER_DOWN_FAIL:
        pr_debug("%s, POWER_DOWN_FAIL \n", __func__);
        break;
    case SSR_DUMP_BEGIN:
        pr_debug("%s, SSR_DUMP_BEGIN  \n", __func__);
        break;
    case SSR_DUMP_COMPLETED:
        pr_debug("%s, SSR_DUMP_COMPLETED \n", __func__);
        break;
    case SSR_DUMP_FAILED:
        pr_debug("%s, SSR_DUMP_FAILED \n", __func__);
        break;
    default:
        pr_err("%s, Invalid event : %lu\n", __func__, event);
        break;
    }
    return NOTIFY_DONE;
}

/**
 *qcc_wlan_event_cb(): callback function is called by smc_client_driver
 */
static int qcc_wlan_event_cb(struct notifier_block *this,
        unsigned long event, void *data)
{
    pr_debug("%s, Entry\n", __func__);

    switch (event) {
    case ENABLE_SUBSYS:
        pr_debug("%s, ENABLE_SUBSYS \n", __func__);
        break;
    case DISABLE_SUBSYS:
        pr_debug("%s, DISABLE_SUBSYS \n", __func__);
        break;
    case POWER_UP_SUCCESS:
        pr_debug("%s, POWER_UP_SUCCESS \n", __func__);
        break;
    case POWER_UP_FAIL:
        pr_debug("%s, POWER_UP_FAIL \n", __func__);
        break;
    case POWER_DOWN_SUCCESS:
        pr_debug("%s, POWER_DOWN_SUCCESS \n", __func__);
        break;
    case POWER_DOWN_FAIL:
        pr_debug("%s, POWER_DOWN_FAIL \n", __func__);
        break;
    case SSR_DUMP_BEGIN:
        pr_debug("%s, SSR_DUMP_BEGIN  \n", __func__);
        break;
    case SSR_DUMP_COMPLETED:
        pr_debug("%s, SSR_DUMP_COMPLETED \n", __func__);
        break;
    case SSR_DUMP_FAILED:
        pr_debug("%s, SSR_DUMP_FAILED \n", __func__);
        break;
    default:
        pr_err("%s, Invalid event : %lu\n", __func__, event);
        break;
    }
    return NOTIFY_DONE;
}

/**
 *smc_time_sync_event_cb(): callback function is called by smc_interface driver
 */
static int smc_time_sync_event_cb(struct notifier_block *this,
        unsigned long event, void *data)
{
    pr_err("%s, Entry\n", __func__);

    switch (event) {
    case TIME_SYNC_INIT:
        pr_err("%s, TIME_SYNC_INIT \n", __func__);
        break;
    case TIME_SYNC_COMPLETE:
        pr_err("%s, TIME_SYNC_COMPLETE \n", __func__);
        break;
    case TIME_SYNC_FAIL:
        pr_err("%s, TIME_SYNC_FAIL \n", __func__);
        break;
    default:
        pr_err("%s, received invalid time sync event \n", __func__);
        break;
    }
    return NOTIFY_DONE;
}

static struct notifier_block smc_state_event_nb = {
    .notifier_call = smc_state_event_cb,
    .priority = 0,
};

static struct notifier_block qcc_bt_uwb_event_nb = {
    .notifier_call = qcc_bt_uwb_event_cb,
    .priority = 0,
};

static struct notifier_block qcc_wlan_event_nb = {
    .notifier_call = qcc_wlan_event_cb,
    .priority = 0,
};

static struct notifier_block smc_time_sync_event_nb = {
    .notifier_call = smc_time_sync_event_cb,
    .priority = 0,
};

static const struct file_operations fops = {
    .owner          = THIS_MODULE,
    .open           = NULL /*smc_client_char_open*/,
    .read           = smc_client_char_read,
    .write          = smc_client_char_write,
    .release        = NULL /*smc_client_char_close*/,
    .unlocked_ioctl = NULL /*smc_client_char_ioctl*/,
};

static int __init init_smc_interface_client_driver(void)
{
    int ret = 0;
    pr_debug("%s : Entry\n", __func__);

    ret = alloc_chrdev_region(&smc_client, 0, 1, SMC_INF);
    if (ret  < 0) {
        pr_err("%s : failed with error %d\n", __func__, ret);
        return ret;
    }
    cdev_init(&smc_client_cdev, &fops);
    ret = cdev_add(&smc_client_cdev, smc_client, 1);
    if (ret < 0) {
        unregister_chrdev_region(smc_client, 1);
        pr_err("device registration failed\n");
        return ret;
    }
    smc_client_class = class_create(SMC_INF);
    if (IS_ERR_OR_NULL(smc_client_class)) {
        cdev_del(&smc_client_cdev);
        unregister_chrdev_region(smc_client, 1);
        pr_err("class creation failed\n");
        return PTR_ERR(smc_client_class);
    }
    dev_ret = device_create(smc_client_class, NULL, smc_client, NULL, SMC_INF);
    if (IS_ERR_OR_NULL(dev_ret)) {
        class_destroy(smc_client_class);
        cdev_del(&smc_client_cdev);
        unregister_chrdev_region(smc_client, 1);
        pr_err("device create failed\n");
        return PTR_ERR(dev_ret);
    }

    /*register for events from smc_client_driver */
    smc_handle_smc = smc_register_for_smc_event(SMC_STATE_EVENT, &smc_state_event_nb);
    smc_handle_bt = smc_register_for_smc_event(QCC_BT_UWB_EVENT, &qcc_bt_uwb_event_nb);
    smc_handle_wlan = smc_register_for_smc_event(QCC_WLAN_EVENT, &qcc_wlan_event_nb);
    smc_handle_time_sync = smc_register_for_smc_event(SMC_TIME_SYNC_EVENT, &smc_time_sync_event_nb);

    pr_debug("%s : Exit\n", __func__);
    return 0;
}

static void __exit exit_smc_interface_client_driver(void) {

    /*unregister for events from smc_client_driver */
    smc_unregister_for_smc_event(smc_handle_smc, &smc_state_event_nb);
    smc_unregister_for_smc_event(smc_handle_bt, &qcc_bt_uwb_event_nb);
    smc_unregister_for_smc_event(smc_handle_wlan, &qcc_wlan_event_nb);
    smc_unregister_for_smc_event(smc_handle_time_sync, &smc_time_sync_event_nb);

    device_destroy(smc_client_class, smc_client);
    class_destroy(smc_client_class);
    cdev_del(&smc_client_cdev);
    unregister_chrdev_region(smc_client, 1);

}

module_init(init_smc_interface_client_driver);
module_exit(exit_smc_interface_client_driver);
MODULE_LICENSE("GPL v2");
