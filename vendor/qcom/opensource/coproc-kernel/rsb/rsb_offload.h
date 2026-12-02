/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _RSB_OFFLOAD_H_
#define _RSB_OFFLOAD_H_

#include <linux/device.h>

#define RSB_OFFLOAD_EXIT        0  // RSB is not in offload state.
#define RSB_OFFLOAD_ENTER       1  // Offload is active and acknowledged
#define RSB_OFFLOAD_IN_PROGRESS 2  // Offload command sent, waiting for ACK

typedef int (*ots_sensor_egpio_offload_cb_t)(bool enable);

void rsb_register_offload_cb(ots_sensor_egpio_offload_cb_t cb);
bool rsb_is_offloaded(void);

#endif // _RSB_OFFLOAD_H_
