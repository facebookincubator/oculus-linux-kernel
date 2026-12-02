/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2017-2019, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _CAM_SENSOR_DEV_H_
#define _CAM_SENSOR_DEV_H_

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/module.h>
#include <linux/irqreturn.h>
#include <linux/iommu.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-subdev.h>
#include <cam_cci_dev.h>
#include <cam_sensor_cmn_header.h>
#include <cam_subdev.h>
#include <cam_sensor_io.h>
#include "cam_debug_util.h"
#include "cam_context.h"

#define NUM_MASTERS 2
#define NUM_QUEUES 2
#define CAM_DNN_FEATURE_ENABLE 1

#undef CDBG
#ifdef CAM_SENSOR_DEBUG
#define CDBG(fmt, args...) pr_err(fmt, ##args)
#else
#define CDBG(fmt, args...) pr_debug(fmt, ##args)
#endif

#define SENSOR_DRIVER_I2C "i2c_camera"
#define CAMX_SENSOR_DEV_NAME "cam-sensor-driver"

enum cam_sensor_state_t {
	CAM_SENSOR_INIT,
	CAM_SENSOR_ACQUIRE,
	CAM_SENSOR_CONFIG,
	CAM_SENSOR_START,
};

/**
 * struct sensor_intf_params
 * @device_hdl: Device Handle
 * @session_hdl: Session Handle
 * @link_hdl: Link Handle
 * @ops: KMD operations
 * @crm_cb: Callback API pointers
 */
struct sensor_intf_params {
	int32_t device_hdl;
	int32_t session_hdl;
	int32_t link_hdl;
	struct cam_req_mgr_kmd_ops ops;
	struct cam_req_mgr_crm_cb *crm_cb;
};

#if IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE)
/**
 * enum cam_sensor_temp_format - encoding of the raw temperature register
 *
 * @CAM_SENSOR_TEMP_FMT_UNSIGNED:   plain unsigned value ("unsigned")
 * @CAM_SENSOR_TEMP_FMT_SIGN2COMPL: two's complement, sign-extended from the
 *                                  meta,temp-data-type width ("sign2compl")
 *
 * Selected per sensor by meta,temp-reg-format. Sensors differ in how they encode
 * sub-zero readings, and guessing wrong turns a cold die into a hot one, so
 * the encoding is stated explicitly rather than inferred.
 */
enum cam_sensor_temp_format {
	CAM_SENSOR_TEMP_FMT_UNSIGNED = 0,
	CAM_SENSOR_TEMP_FMT_SIGN2COMPL,
};

/**
 * struct cam_sensor_thermal - kernel-side sensor die-temperature reader
 *
 * Polls the image sensor's temperature register over CCI while the sensor is
 * streaming and stores the value (millidegrees C). The cam-sensor thermal-zone
 * provider, a platform driver hosted in the same module (camera.ko), returns
 * that value from its get_temp callback, so the die temperature reaches the
 * thermal HAL with no userspace involvement.
 *
 * @poll_work:       periodic worker performing the CCI read and storing it
 * @enabled:         feature provisioned for this sensor (meta,temp-reg-addr in DT)
 * @reg_addr:        temperature value register (meta,temp-reg-addr)
 * @reg_data_type:   width of @reg_addr (meta,temp-reg-data-type); defaults to
 *                   @data_type, for sensors whose value register is wider
 *                   than the status and enable registers
 * @en_reg:          measurement-enable register (meta,temp-en-reg), read only
 *                   - the CamX stream-on/stream-off settings own writing it
 * @en_mask:         bits in @en_reg that mean "measuring" (meta,temp-en-mask)
 * @have_en_reg:     enable register provisioned, so it can be verified
 * @addr_type:       register address width (meta,temp-addr-type)
 * @data_type:       default register data width (meta,temp-data-type),
 *                   used for the status and enable registers
 * @poll_ms:         poll interval in ms (meta,temp-poll-ms)
 * @scale_num:       conversion numerator (meta,temp-scale-num)
 * @scale_den:       conversion denominator (meta,temp-scale-den)
 * @offset_mdeg:     conversion offset in millidegrees (meta,temp-offset-mdeg)
 * @format:          encoding of the raw value (meta,temp-reg-format)
 *
 * Conversion: mdegC = raw * scale_num / scale_den + offset_mdeg
 *
 * IMX681 exposes the die temperature as a single value register on the
 * sensor's own slave, in two's complement. Starting and stopping the conversion is owned by the
 * CamX stream-on/stream-off settings, not by this driver; @en_reg is read
 * once per stream start to confirm it actually happened.
 */
struct cam_sensor_thermal {
	struct delayed_work           poll_work;
	bool                          enabled;
	uint32_t                      reg_addr;
	enum camera_sensor_i2c_type   reg_data_type;
	uint32_t                      en_reg;
	uint32_t                      en_mask;
	bool                          have_en_reg;
	enum camera_sensor_i2c_type   addr_type;
	enum camera_sensor_i2c_type   data_type;
	uint32_t                      poll_ms;
	int32_t                       scale_num;
	int32_t                       scale_den;
	int32_t                       offset_mdeg;
	enum cam_sensor_temp_format   format;
};
#endif /* IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE) */

/**
 * struct cam_sensor_ctrl_t: Camera control structure
 * @device_name: Sensor device name
 * @pdev: Platform device
 * @cam_sensor_mutex: Sensor mutex
 * @sensordata: Sensor board Information
 * @cci_i2c_master: I2C structure
 * @io_master_info: Information about the communication master
 * @sensor_state: Sensor states
 * @is_probe_succeed: Probe succeeded or not
 * @id: Cell Index
 * @of_node: Of node ptr
 * @v4l2_dev_str: V4L2 device structure
 * @sensor_probe_addr_type: Sensor probe address type
 * @sensor_probe_data_type: Sensor probe data type
 * @i2c_data: Sensor I2C register settings
 * @sensor_info: Sensor query cap structure
 * @bridge_intf: Bridge interface structure
 * @streamon_count: Count to hold the number of times stream on called
 * @streamoff_count: Count to hold the number of times stream off called
 * @bob_reg_index: Hold to BoB regulator index
 * @bob_pwm_switch: Boolean flag to switch into PWM mode for BoB regulator
 * @last_flush_req: Last request to flush
 * @pipeline_delay: Sensor pipeline delay
 * @read_buf_list: Sensor register read cmd buffer handle list
 * @read_buf_lock: Sensor register read cmd buffer mutex
 */
struct cam_sensor_ctrl_t {
	char device_name[CAM_CTX_DEV_NAME_MAX_LENGTH];
	struct platform_device *pdev;
	struct cam_hw_soc_info soc_info;
	struct mutex cam_sensor_mutex;
	struct cam_sensor_board_info *sensordata;
	enum cci_i2c_master_t cci_i2c_master;
	enum cci_device_num cci_num;
	struct camera_io_master io_master_info;
	enum cam_sensor_state_t sensor_state;
	uint8_t is_probe_succeed;
	uint32_t id;
	struct device_node *of_node;
	struct cam_subdev v4l2_dev_str;
	uint8_t sensor_probe_addr_type;
	uint8_t sensor_probe_data_type;
	struct i2c_data_settings i2c_data;
	struct  cam_sensor_query_cap sensor_info;
	struct sensor_intf_params bridge_intf;
	uint32_t streamon_count;
	uint32_t streamoff_count;
	int bob_reg_index;
	bool bob_pwm_switch;
	uint32_t last_flush_req;
	uint16_t pipeline_delay;
	uint32_t probe_sensor_slave_addr;
	struct list_head               read_buf_list;
	struct mutex                   read_buf_lock;
#if IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE)
	struct cam_sensor_thermal      thermal;
#endif
};

/**
 * @brief : API to register SENSOR hw to platform framework.
 * @return struct platform_device pointer on on success, or ERR_PTR() on error.
 */
int cam_sensor_driver_init(void);

/**
 * @brief : API to remove SENSOR Hw from platform framework.
 */
void cam_sensor_driver_exit(void);
#if IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE)
/**
 * @brief : register the cam-sensor thermal-zone provider platform driver
 *          (compatible "meta,cam-sensor-thermal"), hosted inside camera.ko.
 */
int cam_sensor_thermal_driver_init(void);

/**
 * @brief : unregister the cam-sensor thermal-zone provider platform driver.
 */
void cam_sensor_thermal_driver_exit(void);
#endif

#endif /* _CAM_SENSOR_DEV_H_ */
