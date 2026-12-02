/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2017-2018,2020, The Linux Foundation. All rights reserved.
 */

#ifndef _CAM_SENSOR_CORE_H_
#define _CAM_SENSOR_CORE_H_

#include "cam_sensor_dev.h"

/**
 * @s_ctrl: Sensor ctrl structure
 *
 * This API powers up the camera sensor module
 */
int cam_sensor_power_up(struct cam_sensor_ctrl_t *s_ctrl);

/**
 * @s_ctrl: Sensor ctrl structure
 *
 * This API powers down the camera sensor module
 */
int cam_sensor_power_down(struct cam_sensor_ctrl_t *s_ctrl);

/**
 * @sd: V4L2 subdevice
 * @on: Turn off/on flag
 *
 * This API powers down the sensor module
 */
int cam_sensor_power(struct v4l2_subdev *sd, int on);

/**
 * @s_ctrl: Sensor ctrl structure
 * @req_id: Request id
 * @opcode: opcode for settings
 *
 * This API applies the req_id settings to sensor
 */
int cam_sensor_apply_settings(struct cam_sensor_ctrl_t *s_ctrl, uint64_t req_id,
	enum cam_sensor_packet_opcodes opcode);

/**
 * @apply: Req mgr structure for applying request
 *
 * This API applies the request that is mentioned
 */
int cam_sensor_apply_request(struct cam_req_mgr_apply_request *apply);

/**
 * @apply: Req mgr structure for notifying frame skip
 *
 * This API notifies a frame is skipped
 */
int cam_sensor_notify_frame_skip(struct cam_req_mgr_apply_request *apply);

/**
 * @flush: Req mgr structure for flushing request
 *
 * This API flushes the request that is mentioned
 */
int cam_sensor_flush_request(struct cam_req_mgr_flush_request *flush);

/**
 * @info: Sub device info to req mgr
 *
 * Publish the subdevice info
 */
int cam_sensor_publish_dev_info(struct cam_req_mgr_device_info *info);

/**
 * @link: Link setup info
 *
 * This API establishes link with sensor subdevice with req mgr
 */
int cam_sensor_establish_link(struct cam_req_mgr_core_dev_link_setup *link);

/**
 * @s_ctrl: Sensor ctrl structure
 * @arg:    Camera control command argument
 *
 * This API handles the camera control argument reached to sensor
 */
int32_t cam_sensor_driver_cmd(struct cam_sensor_ctrl_t *s_ctrl, void *arg);

/**
 * @s_ctrl: Sensor ctrl structure
 *
 * This API handles the camera sensor close/shutdown
 */
void cam_sensor_shutdown(struct cam_sensor_ctrl_t *s_ctrl);

#if CAM_SYSFS_DEBUG_ENABLE
	uint32_t cam_get_fcam_chipid(void);
	uint32_t cam_get_rcam_chipid(void);
#endif

#if IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE)
/**
 * cam_sensor_thermal_init()
 * @s_ctrl: Sensor ctrl structure
 *
 * Parse the thermal-zone DT properties and initialize the poll worker.
 * No-op (feature disabled for this sensor) when meta,temp-reg-addr is absent.
 */
void cam_sensor_thermal_init(struct cam_sensor_ctrl_t *s_ctrl);

/**
 * cam_sensor_thermal_start()
 * @s_ctrl: Sensor ctrl structure
 *
 * Kick off periodic temperature polling. Call on CAM_START_DEV (streaming).
 * Caller holds cam_sensor_mutex.
 */
void cam_sensor_thermal_start(struct cam_sensor_ctrl_t *s_ctrl);

/**
 * cam_sensor_thermal_stop()
 * @s_ctrl: Sensor ctrl structure
 *
 * Stop rescheduling the poll worker. Call on CAM_STOP_DEV.
 * Caller holds cam_sensor_mutex; does not wait for an in-flight worker.
 */
void cam_sensor_thermal_stop(struct cam_sensor_ctrl_t *s_ctrl);

/**
 * cam_sensor_thermal_deinit()
 * @s_ctrl: Sensor ctrl structure
 *
 * Cancel and flush the poll worker. Call from component unbind.
 * Caller must NOT hold cam_sensor_mutex (waits for the worker to finish).
 */
void cam_sensor_thermal_deinit(struct cam_sensor_ctrl_t *s_ctrl);

int32_t cam_get_temperature_reg_data(uint32_t idx);
void cam_set_temperature_reg_enable(uint32_t enable);
uint32_t cam_get_temperature_reg_enable(void);
#else /* IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE) */
static inline void cam_sensor_thermal_init(struct cam_sensor_ctrl_t *s_ctrl) { }
static inline void cam_sensor_thermal_start(struct cam_sensor_ctrl_t *s_ctrl) { }
static inline void cam_sensor_thermal_stop(struct cam_sensor_ctrl_t *s_ctrl) { }
static inline void cam_sensor_thermal_deinit(struct cam_sensor_ctrl_t *s_ctrl) { }
#endif /* IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE) */

#endif /* _CAM_SENSOR_CORE_H_ */
