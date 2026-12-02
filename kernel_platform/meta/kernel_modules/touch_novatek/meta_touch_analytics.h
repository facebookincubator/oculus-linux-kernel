//  Copyright (c) Meta Platforms, Inc. and affiliates.

#ifndef __META_TOUCH_ANALYTICS_H__
#define __META_TOUCH_ANALYTICS_H__

#include <linux/types.h>

struct touch_analytics_soc {
	int32_t touch_soc;
	int32_t touch_palm;
	int32_t i2c_failures;
	int32_t touch_isr;
	int32_t touch_reset;
};

// Sysfs methods for collection support
int meta_touch_create_sysfs(void);
int meta_touch_remove_sysfs(void);

// Functions used for SOC live tracking
void soc_analytics_increment_touch(void);
void soc_analytics_increment_palm(void);
void soc_analytics_increment_i2c_failure(void);
void soc_analytics_increment_interrupt(void);
void soc_analytics_increment_reset(void);

// Function used by sysfs to get latest analytics for reporting
void gather_analytics(struct touch_analytics_soc *soc_metrics);

#endif // __META_TOUCH_ANALYTICS_H__
