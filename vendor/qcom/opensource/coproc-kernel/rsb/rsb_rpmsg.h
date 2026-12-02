/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 */

#ifndef _RSB_GMI_H
#define _RSB_GMI_H

#include <linux/types.h>
#include <linux/rpmsg.h>

#define RSB_GLINK_INTENT_SIZE 0x14
#define RSB_MSG_SIZE 0x08
#define TIMEOUT_MS 2000

/* RSB GMI opcodes */
enum rsb_gmi_opcode {
	RSB_GMI_START_OFFLOAD = 1,
	RSB_GMI_STOP_OFFLOAD  = 2,
	RSB_GMI_ACK_OFFLOAD   = 3,
};

/* RSB GMI response codes */
enum rsb_gmi_resp {
	RSB_GMI_SUCCESS         = 0,
	RSB_GMI_FAIL            = 1,
	RSB_GMI_CONFIG_INVALID  = 2,
};

/* RPMSG device structure */
struct rsb_rpmsg_dev {
	struct rpmsg_endpoint *channel;
	struct device *dev;
	bool chnl_state;
	void *message;
	size_t message_length;
};

/* Callback operations for RSB channel */
struct rsb_channel_ops {
	void (*glink_channel_state)(bool state);
	void (*rx_msg)(void *data, int len);
};

/* Register callbacks for channel state and message reception */
void rsb_channel_init(void (*fn1)(bool), void (*fn2)(void *, int));

/* Send a message to the remote processor via RPMSG */
int rsb_rpmsg_tx_msg(void *msg, size_t len);

/* Configuration structure for RSB GMI */
struct rsb_gmi_config {
	u8 op_mode;
	u8 res_x_lo;
	u8 res_x_hi;
	u8 sleep1;
	u8 sleep2;
	u8 sleep3;
	u8 motion_interval;
	u8 motion_threshold;
} __packed __aligned(4);

typedef enum {
    QAPI_RSB_CFG_SLEEP_MODE = 0x01,           /**< Sleep mode configuration */
    QAPI_RSB_CFG_SLEEP1_PARAM = 0x02,         /**< Sleep1 parameter configuration */
    QAPI_RSB_CFG_SLEEP2_PARAM = 0x04,         /**< Sleep2 parameter configuration */
    QAPI_RSB_CFG_SLEEP3_PARAM = 0x08,         /**< Sleep3 parameter configuration */
    QAPI_RSB_CFG_MOTION_INT_INTERVAL = 0x10,  /**< Motion interrupt interval configuration */
    QAPI_RSB_CFG_MOTION_INT_THRESHOLD = 0x20, /**< Motion interrupt threshold configuration */
    QAPI_RSB_CFG_X_RESOLUTION = 0x40          /**< X-axis resolution configuration */
} qapi_rsb_cfg_param_t;

/* Start offload message */
struct rsb_gmi_start_data {
	u32 config_param;
	struct rsb_gmi_config config;
	u32 enable_voting;
} __packed __aligned(4);

/* Stop offload message */
struct rsb_gmi_stop_data {
	u32 enable_voting;
} __packed __aligned(4);

/* Acknowledgment message */
struct rsb_gmi_ack_data {
	u32 resp; /* 0 = success, non-zero = failure */
} __packed __aligned(4);

/* Unified message structure */
struct rsb_gmi_msg {
	u32 opcode;
	union {
		struct rsb_gmi_start_data start_data;
		struct rsb_gmi_stop_data stop_data;
		struct rsb_gmi_ack_data ack_data;
	};
} __packed __aligned(4);

#endif /* _RSB_GMI_H */
