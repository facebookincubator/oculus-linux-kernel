// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2019, 2021 The Linux Foundation. All rights reserved.
 * Copyright (c) 2025 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/string.h>
#include <linux/types.h>
#include <linux/slab.h>

#include "cam_common_util.h"
#include "cam_debug_util.h"

int cam_common_util_get_string_index(const char **strings,
	uint32_t num_strings, const char *matching_string, uint32_t *index)
{
	int i;

	for (i = 0; i < num_strings; i++) {
		if (strnstr(strings[i], matching_string, strlen(strings[i]))) {
			CAM_DBG(CAM_UTIL, "matched %s : %d\n",
				matching_string, i);
			*index = i;
			return 0;
		}
	}

	return -EINVAL;
}

uint32_t cam_common_util_remove_duplicate_arr(int32_t *arr, uint32_t num)
{
	int i, j;
	uint32_t wr_idx = 1;

	if (!arr) {
		CAM_ERR(CAM_UTIL, "Null input array");
		return 0;
	}

	for (i = 1; i < num; i++) {
		for (j = 0; j < wr_idx ; j++) {
			if (arr[i] == arr[j])
				break;
		}
		if (j == wr_idx)
			arr[wr_idx++] = arr[i];
	}

	return wr_idx;
}

void cam_common_util_thread_switch_delay_detect(
	const char *token, ktime_t scheduled_time, uint32_t threshold)
{
	uint64_t                         diff;
	ktime_t                          cur_time;
	struct timespec64                cur_ts;
	struct timespec64                scheduled_ts;

	cur_time = ktime_get();
	diff = ktime_ms_delta(cur_time, scheduled_time);

	if (diff > threshold) {
		scheduled_ts  = ktime_to_timespec64(scheduled_time);
		cur_ts = ktime_to_timespec64(cur_time);
		CAM_WARN_RATE_LIMIT_CUSTOM(CAM_UTIL, 1, 1,
			"%s delay detected %lld:%06ld cur %lld:%06ld diff %llu: threshold %d",
			token, scheduled_ts.tv_sec,
			scheduled_ts.tv_nsec/NSEC_PER_USEC,
			cur_ts.tv_sec, cur_ts.tv_nsec/NSEC_PER_USEC,
			diff, threshold);
	}

}

int cam_common_mem_kdup(void **dst,
	void *src, size_t size)
{
	gfp_t flag = GFP_KERNEL;

	if (!src || !dst || !size) {
		CAM_ERR(CAM_UTIL, "Invalid params src: %pK dst: %pK size: %zu",
			src, dst, size);
		return -EINVAL;
	}

	if (!in_task())
		flag = GFP_ATOMIC;

	*dst = kvzalloc(size, flag);
	if (!*dst) {
		CAM_ERR(CAM_UTIL, "Failed to allocate memory with size: %zu", size);
		return -ENOMEM;
	}

	memcpy(*dst, src, size);
	CAM_DBG(CAM_UTIL, "Allocate and copy memory with size: %zu", size);

	return 0;
}
EXPORT_SYMBOL(cam_common_mem_kdup);

void cam_common_mem_free(void *memory)
{
	kvfree(memory);
}
EXPORT_SYMBOL(cam_common_mem_free);
