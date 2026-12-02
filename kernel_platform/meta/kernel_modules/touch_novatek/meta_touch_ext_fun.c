//	Copyright (c) Meta Platforms, Inc. and affiliates.
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/errno.h>

#include "meta_touch_analytics.h"

static struct kobject *touch_meta_kobject; 

static ssize_t analytics_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf) {
	struct touch_analytics_soc soc_metrics = {0};

	gather_analytics(&soc_metrics);

	if (soc_metrics.touch_isr == 0 &&
			soc_metrics.touch_soc == 0 &&
			soc_metrics.touch_palm == 0 &&
			soc_metrics.touch_reset == 0 &&
			soc_metrics.i2c_failures == 0) {
		return sprintf(buf, "");
	}

	return sprintf(buf, "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
		soc_metrics.touch_isr,
		0,
		soc_metrics.touch_soc,
		soc_metrics.touch_palm,
		0,
		0,
		0,
		0,
		0,
		0,
		0,
		soc_metrics.touch_reset,
		soc_metrics.i2c_failures,
		0,
		0
	);
}
static struct kobj_attribute dev_attr_analytics = __ATTR_RO(analytics);

static struct attribute *touch_meta_attrs[] = {
	&(dev_attr_analytics.attr),
	NULL
};

static const struct attribute_group touch_meta_attr_group = {
  .attrs    = touch_meta_attrs,
};
__ATTRIBUTE_GROUPS(touch_meta_attr);

int meta_touch_create_sysfs(void) {
	int ret;

  touch_meta_kobject = kobject_create_and_add("touch_meta", kernel_kobj);
	if (!touch_meta_kobject) {
		kobject_put(touch_meta_kobject);
		pr_err("kobject_create failed");
		return -ENOMEM;
	}

	ret = sysfs_create_groups(touch_meta_kobject, touch_meta_attr_groups);
	if (ret) {
		pr_err("sysfs_create_group failed");
		kobject_put(touch_meta_kobject);
		return -ENOMEM;
	}
	return ret;
}

int meta_touch_remove_sysfs(void) {
	sysfs_remove_groups(touch_meta_kobject, touch_meta_attr_groups);
	kobject_put(touch_meta_kobject);
	return 0;
}
