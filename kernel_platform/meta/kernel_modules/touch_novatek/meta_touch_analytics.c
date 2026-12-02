// Copyright (c) Meta Platforms, Inc. and affiliates.

#include <linux/types.h>
#include <linux/string.h>
#include <linux/stddef.h>
#include <linux/wait.h>

#include "meta_touch_analytics.h"

// Actual struct for live accumulation
static struct touch_analytics_soc soc_metrics;

/*
 * Copy SOC analytics
 * Note: This resets the analytics count
 */
void gather_analytics(struct touch_analytics_soc *soc_report) {
	// Copy and reset SOC analytics
	if (soc_report != NULL) {
		memcpy(soc_report, &soc_metrics, sizeof(soc_metrics));
		memset((void *)&soc_metrics, 0, sizeof(soc_metrics));
	}
}

void soc_analytics_increment_touch(void) {
	soc_metrics.touch_soc++;
}

void soc_analytics_increment_palm(void) {
	soc_metrics.touch_palm++;
}

void soc_analytics_increment_i2c_failure(void) {
    soc_metrics.i2c_failures++;
}

void soc_analytics_increment_interrupt(void) {
    soc_metrics.touch_isr++;
}

void soc_analytics_increment_reset(void) {
    soc_metrics.touch_reset++;
}
