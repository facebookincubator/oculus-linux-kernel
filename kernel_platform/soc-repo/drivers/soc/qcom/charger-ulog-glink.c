// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 */
#define pr_fmt(fmt)	"CHARGER_ULOG: %s: " fmt, __func__

#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/ipc_logging.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/rpmsg.h>
#include <linux/slab.h>
#include <linux/power_supply.h>
#include <linux/soc/qcom/qti_pmic_glink.h>

#define MSG_OWNER_CHG_ULOG		32778
#define MSG_TYPE_REQ_RESP		1
#define GET_CHG_ULOG_REQ		0x18
#define SET_CHG_ULOG_PROP_REQ		0x19
#define GET_CHG_INIT_ULOG_REQ		0x23

#define LOG_CATEGORY_INIT		(1ULL << 32)
#define LOG_MIN_TIME_MS			500
#define LOG_DEFAULT_TIME_MS		1000

#define MAX_ULOG_SIZE			8192
#define NUM_LOG_PAGES			10
#define NUM_INIT_LOG_PAGES		8

struct set_ulog_prop_req_msg {
	struct pmic_glink_hdr		hdr;
	u64				log_category;
	u32				log_level;
};

struct get_ulog_req_msg {
	struct pmic_glink_hdr		hdr;
	u32				log_size;
};

struct get_ulog_resp_msg {
	struct pmic_glink_hdr		hdr;
	u8				buf[MAX_ULOG_SIZE];
};

struct chg_ulog_glink_dev {
	struct device			*dev;
	struct pmic_glink_client	*client;
	struct dentry			*debugfs_dir;
	void				*ipc_log;
	void				*ipc_init_log;
	struct mutex			lock;
	struct completion		ack;
	struct delayed_work		ulog_work;
	u8				ulog_buf[MAX_ULOG_SIZE];
	u64				log_category;
	u32				log_level;
	u32				log_time_ms;
	bool				log_enable;
	bool				init_log_enable;
	struct notifier_block		psy_nb;
	struct power_supply		*usb_psy;
	bool				charger_online;
};

#define WAIT_TIME_MS			1000
static int chg_ulog_write(struct chg_ulog_glink_dev *cd, void *data,
				size_t len)
{
	int rc;

	mutex_lock(&cd->lock);
	reinit_completion(&cd->ack);
	rc = pmic_glink_write(cd->client, data, len);
	if (!rc) {
		rc = wait_for_completion_timeout(&cd->ack,
					msecs_to_jiffies(WAIT_TIME_MS));
		if (!rc) {
			pr_err("Error, timed out sending message\n");
			mutex_unlock(&cd->lock);
			return -ETIMEDOUT;
		}

		rc = 0;
	}
	mutex_unlock(&cd->lock);

	return rc;
}

static int chg_ulog_request(struct chg_ulog_glink_dev *cd, bool init)
{
	struct get_ulog_req_msg req_msg = { { 0 } };

	req_msg.hdr.owner = MSG_OWNER_CHG_ULOG;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = init ? GET_CHG_INIT_ULOG_REQ : GET_CHG_ULOG_REQ;
	req_msg.log_size = MAX_ULOG_SIZE;

	return chg_ulog_write(cd, &req_msg, sizeof(req_msg));
}

static int chg_ulog_set_log_type(struct chg_ulog_glink_dev *cd, u64 category,
				u32 level)
{
	struct set_ulog_prop_req_msg req_msg = { { 0 } };
	int rc;

	req_msg.hdr.owner = MSG_OWNER_CHG_ULOG;
	req_msg.hdr.type = MSG_TYPE_REQ_RESP;
	req_msg.hdr.opcode = SET_CHG_ULOG_PROP_REQ;
	req_msg.log_category = category;
	req_msg.log_level = level;

	rc = chg_ulog_write(cd, &req_msg, sizeof(req_msg));
	if (!rc)
		pr_debug("Set log category %llu log level %u\n", category,
			level);

	return rc;
}

static void chg_ulog_work(struct work_struct *work)
{
	struct chg_ulog_glink_dev *cd = container_of(work,
					struct chg_ulog_glink_dev,
					ulog_work.work);
	int rc;

	rc = chg_ulog_request(cd, cd->init_log_enable);
	if (rc)
		pr_err("Error requesting ulog, rc=%d\n", rc);
	else if (cd->log_enable || cd->init_log_enable)
		schedule_delayed_work(&cd->ulog_work,
					msecs_to_jiffies(cd->log_time_ms));
}

static void ulog_store(struct chg_ulog_glink_dev *cd, void *ipc_ctxt,
			size_t len)
{
	char *buf = cd->ulog_buf, *token = NULL;

	if (buf[0] == '\0') {
		pr_debug("buffer is NULL\n");
		if (cd->init_log_enable)
			cd->init_log_enable = false;
		return;
	}

	buf[len - 1] = '\0';
	if (len >= MAX_MSG_SIZE) {
		do {
			token = strsep((char **)&buf, "\n");
			if (token)
				ipc_log_string(ipc_ctxt, "%s", token);
		} while (token);
	} else {
		ipc_log_string(ipc_ctxt, "%s", buf);
	}
}

static void handle_ulog_message(struct chg_ulog_glink_dev *cd,
				struct get_ulog_resp_msg *resp_msg,
				size_t len)
{
	void *ipc_ctxt;

	if (len != sizeof(*resp_msg)) {
		pr_err("Expected data length: %zu, received: %zu\n",
				sizeof(*resp_msg), len);
		return;
	}

	memcpy(cd->ulog_buf, resp_msg->buf, sizeof(cd->ulog_buf));
	ipc_ctxt = (resp_msg->hdr.opcode == GET_CHG_INIT_ULOG_REQ)
			? cd->ipc_init_log : cd->ipc_log;

	ulog_store(cd, ipc_ctxt, len - sizeof(resp_msg->hdr));
}

static int chg_ulog_callback(void *priv, void *data, size_t len)
{
	struct pmic_glink_hdr *hdr = data;
	struct chg_ulog_glink_dev *cd = priv;

	pr_debug("owner: %u type: %u opcode: %#x len: %zu\n", hdr->owner,
		hdr->type, hdr->opcode, len);

	switch (hdr->opcode) {
	case SET_CHG_ULOG_PROP_REQ:
		complete(&cd->ack);
		break;
	case GET_CHG_ULOG_REQ:
	case GET_CHG_INIT_ULOG_REQ:
		handle_ulog_message(cd, data, len);
		complete(&cd->ack);
		break;
	default:
		pr_err("Unknown opcode %u\n", hdr->opcode);
		break;
	}

	return 0;
}

static int ulog_cat_get(void *data, u64 *val)
{
	struct chg_ulog_glink_dev *cd = data;

	*val = cd->log_category;

	return 0;
}

static int ulog_cat_set(void *data, u64 val)
{
	int rc;
	struct chg_ulog_glink_dev *cd = data;

	if (cd->log_enable) {
		pr_err("Disable ulog before changing log category\n");
		return -EINVAL;
	}

	if (val == cd->log_category)
		return 0;

	rc = chg_ulog_set_log_type(cd, val, cd->log_level);
	if (rc)
		pr_err("Couldn't set log_category rc=%d\n", rc);
	else
		cd->log_category = val;

	return rc;
}
DEFINE_DEBUGFS_ATTRIBUTE(ulog_cat_fops, ulog_cat_get, ulog_cat_set,
			"%llu\n");

static int ulog_level_get(void *data, u64 *val)
{
	struct chg_ulog_glink_dev *cd = data;

	*val = cd->log_level;

	return 0;
}

static int ulog_level_set(void *data, u64 val)
{
	int rc;
	struct chg_ulog_glink_dev *cd = data;
	u32 level = val;

	if (cd->log_enable) {
		pr_err("Disable ulog before changing log level\n");
		return -EINVAL;
	}

	if (level == cd->log_level)
		return 0;

	rc = chg_ulog_set_log_type(cd, cd->log_category, level);
	if (rc)
		pr_err("Couldn't set log_level rc=%d\n", rc);
	else
		cd->log_level = level;

	return rc;
}
DEFINE_DEBUGFS_ATTRIBUTE(ulog_level_fops, ulog_level_get, ulog_level_set,
			"%llu\n");

static int ulog_en_get(void *data, u64 *val)
{
	struct chg_ulog_glink_dev *cd = data;

	*val = cd->log_enable;

	return 0;
}

static int ulog_en_set(void *data, u64 val)
{
	struct chg_ulog_glink_dev *cd = data;
	bool en = val;

	if (en == cd->log_enable)
		return 0;

	if (cd->log_category == LOG_CATEGORY_INIT)
		cd->init_log_enable = en;
	else
		cd->log_enable = en;

	if (en)
		schedule_delayed_work(&cd->ulog_work,
					msecs_to_jiffies(cd->log_time_ms));
	else
		cancel_delayed_work_sync(&cd->ulog_work);

	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(ulog_en_fops, ulog_en_get, ulog_en_set, "%llu\n");

static int ulog_time_get(void *data, u64 *val)
{
	struct chg_ulog_glink_dev *cd = data;

	*val = cd->log_time_ms;

	return 0;
}

static int ulog_time_set(void *data, u64 val)
{
	struct chg_ulog_glink_dev *cd = data;

	if (val == cd->log_time_ms)
		return 0;

	if (val < LOG_MIN_TIME_MS)
		return -EINVAL;

	cd->log_time_ms = val;

	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(ulog_time_fops, ulog_time_get, ulog_time_set,
			"%llu\n");

/* sysfs interface for bugreport collection */
static struct chg_ulog_glink_dev *sysfs_cd;
static struct kobject *charger_ulog_kobj;

static ssize_t category_show(struct kobject *kobj,
			     struct kobj_attribute *attr, char *buf)
{
	union power_supply_propval val;
	const char *type_str;
	int rc;

	if (!sysfs_cd || !sysfs_cd->usb_psy)
		return scnprintf(buf, PAGE_SIZE, "unknown\n");

	rc = power_supply_get_property(sysfs_cd->usb_psy,
				       POWER_SUPPLY_PROP_USB_TYPE, &val);
	if (rc)
		return scnprintf(buf, PAGE_SIZE, "unknown\n");

	switch (val.intval) {
	case POWER_SUPPLY_USB_TYPE_SDP:
		type_str = "SDP";
		break;
	case POWER_SUPPLY_USB_TYPE_DCP:
		type_str = "DCP";
		break;
	case POWER_SUPPLY_USB_TYPE_CDP:
		type_str = "CDP";
		break;
	case POWER_SUPPLY_USB_TYPE_PD:
		type_str = "PD";
		break;
	case POWER_SUPPLY_USB_TYPE_ACA:
		type_str = "ACA";
		break;
	default:
		type_str = "other";
		break;
	}

	return scnprintf(buf, PAGE_SIZE, "%s\n", type_str);
}
static struct kobj_attribute category_attr = __ATTR_RO(category);

static ssize_t level_show(struct kobject *kobj,
			  struct kobj_attribute *attr, char *buf)
{
	struct power_supply *batt_psy;
	union power_supply_propval val;
	int rc;

	batt_psy = power_supply_get_by_name("battery");
	if (!batt_psy)
		return scnprintf(buf, PAGE_SIZE, "-1\n");

	rc = power_supply_get_property(batt_psy, POWER_SUPPLY_PROP_CAPACITY,
				       &val);
	power_supply_put(batt_psy);

	if (rc)
		return scnprintf(buf, PAGE_SIZE, "-1\n");

	return scnprintf(buf, PAGE_SIZE, "%d\n", val.intval);
}
static struct kobj_attribute level_attr = __ATTR_RO(level);

static ssize_t enable_show(struct kobject *kobj,
			   struct kobj_attribute *attr, char *buf)
{
	struct power_supply *usb_psy;
	union power_supply_propval val;
	int rc, online = 0;

	if (!sysfs_cd)
		return -ENODEV;

	usb_psy = power_supply_get_by_name("usb");
	if (usb_psy) {
		rc = power_supply_get_property(usb_psy, POWER_SUPPLY_PROP_ONLINE, &val);
		power_supply_put(usb_psy);
		if (!rc)
			online = val.intval;
	}

	return scnprintf(buf, PAGE_SIZE, "%d\n", online);
}
static struct kobj_attribute enable_attr = __ATTR_RO(enable);

static ssize_t time_ms_show(struct kobject *kobj,
			    struct kobj_attribute *attr, char *buf)
{
	struct power_supply *batt_psy;
	union power_supply_propval val;
	int rc, time_to_full = -1;

	if (!sysfs_cd)
		return -ENODEV;
	batt_psy = power_supply_get_by_name("battery");
	if (batt_psy) {
		rc = power_supply_get_property(batt_psy,
					       POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
					       &val);
		power_supply_put(batt_psy);
		if (!rc)
			time_to_full = val.intval;
	}

	return scnprintf(buf, PAGE_SIZE, "%d\n", time_to_full);
}
static struct kobj_attribute time_ms_attr = __ATTR_RO(time_ms);

static ssize_t logs_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct chg_ulog_glink_dev *cd = sysfs_cd;
	int rc, bytes;

	if (!cd || !cd->ipc_log)
		return -ENODEV;

	rc = chg_ulog_request(cd, false);
	if (rc)
		return rc;

	bytes = ipc_log_extract(cd->ipc_log, buf, PAGE_SIZE - 1);
	if (bytes > 0)
		buf[bytes] = '\0';
	return bytes > 0 ? bytes : 0;
}

static struct kobj_attribute logs_attr = __ATTR_RO(logs);

static ssize_t init_logs_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct chg_ulog_glink_dev *cd = sysfs_cd;
	int rc, bytes;

	if (!cd || !cd->ipc_init_log)
		return -ENODEV;

	rc = chg_ulog_request(cd, true);
	if (rc)
		return rc;
	bytes = ipc_log_extract(cd->ipc_init_log, buf, PAGE_SIZE - 1);
	if (bytes > 0)
		buf[bytes] = '\0';
	return bytes > 0 ? bytes : 0;
}
static struct kobj_attribute init_logs_attr = __ATTR_RO(init_logs);

static struct attribute *chg_ulog_sysfs_attrs[] = {
	&category_attr.attr,
	&level_attr.attr,
	&enable_attr.attr,
	&time_ms_attr.attr,
	&logs_attr.attr,
	&init_logs_attr.attr,
	NULL,
};

static struct attribute_group chg_ulog_sysfs_group = {
	.attrs = chg_ulog_sysfs_attrs,
};

/*
 * PSY notifier — charger online/offline events
 */
static int chg_ulog_psy_notifier(struct notifier_block *nb, unsigned long event,
				 void *data)
{
	struct chg_ulog_glink_dev *cd =
		container_of(nb, struct chg_ulog_glink_dev, psy_nb);
	struct power_supply *psy = data;
	union power_supply_propval val;
	bool online;
	int rc;

	pr_debug("charger_ulog_glink: psy_notifier enter\n");
	if (event != PSY_EVENT_PROP_CHANGED)
		return NOTIFY_OK;

	if (!psy || psy->desc->type != POWER_SUPPLY_TYPE_USB)
		return NOTIFY_OK;

	rc = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	if (rc) {
		pr_err("Failed to get ONLINE property, rc=%d\n", rc);
		return NOTIFY_OK;
	}

	online = (val.intval != 0);
	if (online == cd->charger_online)
		return NOTIFY_OK;

	mutex_lock(&cd->lock);
	if (!cd->usb_psy)
		cd->usb_psy = power_supply_get_by_name("usb");
	cd->charger_online = online;

	if (online) {
		cd->log_enable = true;
		pr_debug("Charger connected, enabling ulog collection\n");
		schedule_delayed_work(&cd->ulog_work,
				      msecs_to_jiffies(cd->log_time_ms));
	} else {
		cd->log_enable = false;
		pr_debug("Charger disconnected, disabling ulog collection\n");
	}
	mutex_unlock(&cd->lock);

	if (!online)
		cancel_delayed_work_sync(&cd->ulog_work);

	pr_debug("charger_ulog_glink: psy_notifier exit\n");
	return NOTIFY_OK;
}

static int chg_ulog_add_sysfs(struct chg_ulog_glink_dev *cd)
{
	int rc;

	charger_ulog_kobj = kobject_create_and_add("charger_ulog", kernel_kobj);
	if (!charger_ulog_kobj) {
		pr_err("Failed to create charger_ulog kobject\n");
		return -ENOMEM;
	}

	rc = sysfs_create_group(charger_ulog_kobj, &chg_ulog_sysfs_group);
	if (rc) {
		pr_err("Failed to create sysfs group: %d\n", rc);
		kobject_put(charger_ulog_kobj);
		charger_ulog_kobj = NULL;
		return rc;
	}

	sysfs_cd = cd;
	pr_info("Created /sys/kernel/charger_ulog sysfs interface\n");
	return 0;
}

static void chg_ulog_remove_sysfs(void)
{
	if (charger_ulog_kobj) {
		sysfs_remove_group(charger_ulog_kobj, &chg_ulog_sysfs_group);
		kobject_put(charger_ulog_kobj);
		charger_ulog_kobj = NULL;
	}
	sysfs_cd = NULL;
}

static int chg_ulog_add_debugfs(struct chg_ulog_glink_dev *cd)
{
	struct dentry *dir, *file;
	int rc;

	dir = debugfs_create_dir("charger_ulog", NULL);
	if (IS_ERR(dir)) {
		rc = PTR_ERR(dir);
		pr_err("Failed to create charger_ulog debugfs directory: %d\n",
		       rc);
		return rc;
	}

	file = debugfs_create_file_unsafe("category", 0600, dir, cd,
					  &ulog_cat_fops);
	if (IS_ERR(file)) {
		rc = PTR_ERR(file);
		pr_err("Failed to create category %d\n", rc);
		goto out;
	}

	file = debugfs_create_file_unsafe("level", 0600, dir, cd,
					  &ulog_level_fops);
	if (IS_ERR(file)) {
		rc = PTR_ERR(file);
		pr_err("Failed to create level %d\n", rc);
		goto out;
	}

	file = debugfs_create_file_unsafe("enable", 0600, dir, cd,
					  &ulog_en_fops);
	if (IS_ERR(file)) {
		rc = PTR_ERR(file);
		pr_err("Failed to create enable %d\n", rc);
		goto out;
	}

	file = debugfs_create_file_unsafe("time_ms", 0600, dir, cd,
					  &ulog_time_fops);
	if (IS_ERR(file)) {
		rc = PTR_ERR(file);
		pr_err("Failed to create time_ms %d\n", rc);
		goto out;
	}
	cd->debugfs_dir = dir;

	return 0;
out:
	debugfs_remove_recursive(dir);
	return rc;
}

static int chg_ulog_probe(struct platform_device *pdev)
{
	struct chg_ulog_glink_dev *cd;
	struct pmic_glink_client_data client_data = {};
	int rc;

	pr_debug("charger_ulog_glink: probe enter\n");
	cd = devm_kzalloc(&pdev->dev, sizeof(*cd), GFP_KERNEL);
	if (!cd)
		return -ENOMEM;

	mutex_init(&cd->lock);
	init_completion(&cd->ack);
	INIT_DELAYED_WORK(&cd->ulog_work, chg_ulog_work);
	cd->log_time_ms = LOG_DEFAULT_TIME_MS;
	cd->charger_online = false;
	cd->usb_psy = NULL;
	platform_set_drvdata(pdev, cd);

	cd->dev = &pdev->dev;
	client_data.id = MSG_OWNER_CHG_ULOG;
	client_data.name = "chg_ulog";
	client_data.msg_cb = chg_ulog_callback;
	client_data.priv = cd;

	cd->client = pmic_glink_register_client(cd->dev, &client_data);
	if (IS_ERR(cd->client))
		return dev_err_probe(cd->dev, PTR_ERR(cd->client),
				     "Error in registering with pmic_glink\n");

	rc = chg_ulog_add_debugfs(cd);
	if (rc) {
		pmic_glink_unregister_client(cd->client);
		return dev_err_probe(cd->dev, -EINVAL,
				     "Error in creating debugfs\n");
	}

	cd->ipc_log = ipc_log_context_create(NUM_LOG_PAGES, "charger_ulog",
					     0x10000 /* FEATURE_MASK */);
	if (!cd->ipc_log) {
		pmic_glink_unregister_client(cd->client);
		debugfs_remove_recursive(cd->debugfs_dir);
		return dev_err_probe(cd->dev, -ENODEV,
				     "Error in creating charger_ulog\n");
	}

	cd->ipc_init_log = ipc_log_context_create(NUM_INIT_LOG_PAGES,
						  "charger_ulog_init",
						  0x10000 /* FEATURE_MASK */);
	if (!cd->ipc_init_log) {
		pmic_glink_unregister_client(cd->client);
		ipc_log_context_destroy(cd->ipc_log);
		debugfs_remove_recursive(cd->debugfs_dir);
		return dev_err_probe(cd->dev, -ENODEV,
				     "Error in creating charger_ulog_init\n");
	}

	rc = chg_ulog_add_sysfs(cd);
	if (rc)
		pr_warn("Failed to create sysfs interface: %d\n", rc);

	pr_debug("charger_ulog_glink: register notifier\n");
	cd->psy_nb.notifier_call = chg_ulog_psy_notifier;
	rc = power_supply_reg_notifier(&cd->psy_nb);
	if (rc) {
		pr_warn("Failed to register PSY notifier: %d\n", rc);
		cd->psy_nb.notifier_call = NULL;
	}

	pr_debug("charger_ulog_glink: probe exit\n");
	return 0;
}

static void chg_ulog_remove(struct platform_device *pdev)
{
	struct chg_ulog_glink_dev *cd = platform_get_drvdata(pdev);
	int rc;

	if (cd->psy_nb.notifier_call)
		power_supply_unreg_notifier(&cd->psy_nb);
	chg_ulog_remove_sysfs();
	if (cd->usb_psy)
		power_supply_put(cd->usb_psy);

	debugfs_remove_recursive(cd->debugfs_dir);
	cancel_delayed_work_sync(&cd->ulog_work);

	rc = pmic_glink_unregister_client(cd->client);
	if (rc < 0)
		pr_err("Error unregistering from pmic_glink, rc=%d\n", rc);

	ipc_log_context_destroy(cd->ipc_log);
	ipc_log_context_destroy(cd->ipc_init_log);
}

static const struct of_device_id chg_ulog_match_table[] = {
	{ .compatible = "qcom,charger-ulog-glink" },
	{},
};

static struct platform_driver chg_ulog_driver = {
	.driver	= {
		.name = "charger_ulog_glink",
		.of_match_table = chg_ulog_match_table,
	},
	.probe	= chg_ulog_probe,
	.remove	= chg_ulog_remove,
};
module_platform_driver(chg_ulog_driver);

MODULE_DESCRIPTION("QTI charger ulog glink driver");
MODULE_LICENSE("GPL");
