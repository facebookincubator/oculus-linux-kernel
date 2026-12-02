/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2016, The Linux Foundation. All rights reserved.
 */

#ifndef __PIXART_OTS_H_
#define __PIXART_OTS_H_

#include <linux/i2c.h>

#define PAT9401_DEV_NAME	"pixart_pat9401"
#define MAX_BUF_SIZE         20
#define RESET_DELAY_US       1000
#define DELAY_BETWEEN_REG_US 10000

/* Voltage ranges based on sensor spec */
#define VDD_VTG_MIN_UV        1700000
#define VDD_VTG_MAX_UV        1900000
#define VLD_VTG_MIN_UV        3000000
#define VLD_VTG_MAX_UV        3600000

/* Active load votes per datasheet nominal run currents */
#define VDD_ACTIVE_LOAD_UA 500 /* 0.5 mA for VDD */
#define VLD_ACTIVE_LOAD_UA 100 /* 0.1 mA for VLD */

/* power down mode: votes set to 1µA for VDD & 0µA for VLD to allow LDO to enter retention */
#define VDD_SLEEP_LOAD_UA 1
#define VLD_SLEEP_LOAD_UA 0

/* Register addresses */
#define PIXART_PAT9401_PRODUCT_ID1_REG	      0x00
#define PIXART_PAT9401_PRODUCT_ID2_REG        0x01
#define PIXART_PAT9401_MOTION_STATUS_REG      0x02
#define PIXART_PAT9401_DELTA_X_LO_REG         0x03
#define PIXART_PAT9401_DELTA_X_HI_REG         0x04
#define PIXART_PAT9401_CONFIG_REG             0x08
#define PIXART_PAT9401_WRITE_PROTECT_REG      0x09
#define PIXART_PAT9401_SET_CPI_RES_X_LO_REG   0x0A
#define PIXART_PAT9401_SET_CPI_RES_X_HI_REG   0x0C
#define PIXART_PAT9401_SELECT_BANK_REG        0x7F
#define PIXART_PAT9401_CONFIG_SLEEP3_REG      0x6F
#define PIXART_PAT9401_CONFIG_MOTION_INTERVAL 0x33
#define PIXART_PAT9401_PD_CONFIG_REG          0x0D

/*Register configuration data */
#define PIXART_PAT9401_SENSOR_ID              0x31
#define PIXART_PAT9401_CONFIG_SLEEP3          0x37
#define PIXART_PAT9401_RESET                  0x01
#define PIXART_PAT9401_BANK0                  0x00
#define PIXART_PAT9401_DISABLE_WRITE_PROTECT  0x5A
#define PIXART_PAT9401_ENABLE_WRITE_PROTECT   0x00
#define PIXART_PAT9401_VALID_MOTION_DATA      0x80
#define PIXART_PAT9401_MOTION_INETRVAL_DATA   0x01
#define PIXART_PAT9401_MOTION_THERSOLD_DATA   0x00
#define PIXART_PAT9401_DELTA_X_LO_DATA        0x0F
#define PIXART_PAT9401_DELTA_X_HI_DATA        0x00
#define PIXART_PAT9401_SLEEP1_SAMPLING_FREQ   0x77
#define PIXART_PAT9401_SLEEP2_SAMPLING_FREQ   0x10
#define PIXART_PAT9401_SLEEP3_SAMPLING_FREQ   0x30
#define PIXART_PAT9401_PD_CONFIG_ENABLE_DATA  0xC9
#define PIXART_PAT9401_PD_CONFIG_DISABLE_DATA 0x49

/* Export functions */
bool ots_sensor_init(struct i2c_client *);
void ots_sensor_enter_power_down(struct i2c_client *client);
#endif /*__PIXART_OTS_H_*/
