// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/thermal.h>
#include <linux/platform_device.h>
#include <cam_sensor_cmn_header.h>
#include "cam_sensor_core.h"
#include <media/cam_sensor.h>
#include "cam_sensor_util.h"
#include "cam_soc_util.h"
#include "cam_trace.h"
#include "cam_common_util.h"
#include "cam_packet_util.h"
#include "cam_debug_util.h"

#if CAM_SYSFS_DEBUG_ENABLE
static uint32_t g_fcam_chipid;

uint32_t cam_get_fcam_chipid(void)
{
	return g_fcam_chipid;
}
static uint32_t g_rcam_chipid;

uint32_t cam_get_rcam_chipid(void)
{
	return g_rcam_chipid;
}
#endif

#if IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE)
#define CAM_SENSOR_THERMAL_DEFAULT_POLL_MS 1000

/*
 * Delay before the first read of a streaming session. The conversion
 * completes about 2 ms after the measurement circuit is enabled, so a short
 * delay is enough; waiting a whole poll interval would leave the zone at its
 * idle value for the entire duration of any capture shorter than that.
 */
#define CAM_SENSOR_THERMAL_FIRST_POLL_MS 10
/*
 * Number of cameras this driver can hold a temperature value for, indexed by
 * qcom,cam-sensor cell-index. Also bounds the indices the zone provider
 * probes for. Solvang declares three cam-sensor nodes (cell-index 0..2). A
 * sensor whose cell-index is not below this logs an error at init and does
 * not publish; every accessor range-checks the index as well.
 */
#define CAM_SENSOR_THERMAL_MAX_ZONES 3

/*
 * Last temperature value read from each camera. The poll worker stores it;
 * the cam-sensor thermal-zone provider further down this file returns it from
 * its thermal get_temp callback. Both live in camera.ko, so no exported
 * symbol or cross-module dependency is needed, and the module stays GKI-safe.
 */
static int  g_cam_sensor_temp_mdeg[CAM_SENSOR_THERMAL_MAX_ZONES];
static bool g_cam_sensor_temp_valid[CAM_SENSOR_THERMAL_MAX_ZONES];
static DEFINE_SPINLOCK(g_cam_sensor_temp_lock);

/*
 * Raw value the sensor returns when it is powered but not producing a
 * conversion, seen in some sensor modes. Taken at face value it is +127 C,
 * past every trip in the ladder, so it must not reach the thermal zone.
 */
#define CAM_SENSOR_TEMP_RAW_INVALID 0x7F

/* Power-on value of the temperature_reg_enable gate: 0 off, 1 on. */
#define CAM_SENSOR_TEMP_ENABLE_DEFAULT 1

/*
 * Master gate behind the temperature_reg_enable sysfs.
 *
 * This gate only controls whether this driver reads the sensor. It does NOT
 * switch the sensor's measurement circuit on: that is owned by the CamX
 * stream-on/stream-off register settings in the sensor XML, and provisioning
 * it there is a separate change from this one. Setting this to 1 on a build
 * whose sensor XML does not enable the circuit will not produce readings -
 * cam_sensor_thermal_start() detects that via meta,temp-en-reg and leaves the
 * feature idle rather than polling a sensor that is not converting.
 */
static uint32_t g_cam_temperature_reg_enable = CAM_SENSOR_TEMP_ENABLE_DEFAULT;

void cam_set_temperature_reg_enable(uint32_t enable)
{
	g_cam_temperature_reg_enable = enable ? 1 : 0;
}

uint32_t cam_get_temperature_reg_enable(void)
{
	return g_cam_temperature_reg_enable;
}

/*
 * Returns 0 and the stored temperature value, or -ENODATA when there is none.
 * Callers turn that into the idle reading rather than a stale one: the
 * thermal zone reports CAM_SENSOR_THERMAL_IDLE_TEMP_MDEG and the sysfs files
 * report 0, so nothing keeps serving the temperature from a previous
 * streaming session.
 */
static int cam_sensor_temp_value_get(uint32_t idx, int *temp_mdeg)
{
	unsigned long flags;
	int rc = -ENODATA;

	if (idx >= CAM_SENSOR_THERMAL_MAX_ZONES)
		return -EINVAL;

	/*
	 * Honour the gate here rather than relying on the poll worker to
	 * invalidate: the worker only runs every poll_ms, so between clearing
	 * temperature_reg_enable and the next tick a reader would otherwise
	 * still see the last sample.
	 */
	if (!g_cam_temperature_reg_enable)
		return -ENODATA;

	spin_lock_irqsave(&g_cam_sensor_temp_lock, flags);
	if (g_cam_sensor_temp_valid[idx]) {
		*temp_mdeg = g_cam_sensor_temp_mdeg[idx];
		rc = 0;
	}
	spin_unlock_irqrestore(&g_cam_sensor_temp_lock, flags);

	return rc;
}

static void cam_sensor_temp_value_set(uint32_t idx, int mdeg)
{
	unsigned long flags;

	if (idx >= CAM_SENSOR_THERMAL_MAX_ZONES)
		return;

	spin_lock_irqsave(&g_cam_sensor_temp_lock, flags);
	g_cam_sensor_temp_mdeg[idx]  = mdeg;
	g_cam_sensor_temp_valid[idx] = true;
	spin_unlock_irqrestore(&g_cam_sensor_temp_lock, flags);
}

static void cam_sensor_temp_value_clear(uint32_t idx)
{
	unsigned long flags;

	if (idx >= CAM_SENSOR_THERMAL_MAX_ZONES)
		return;

	spin_lock_irqsave(&g_cam_sensor_temp_lock, flags);
	g_cam_sensor_temp_valid[idx] = false;
	spin_unlock_irqrestore(&g_cam_sensor_temp_lock, flags);
}

/*
 * Whole degrees C for one camera, or 0 when there is no fresh value. Signed,
 * because a die below freezing is a normal reading and clamping it to 0 would
 * report a cold camera as 0 C. Backs the temperature_reg_data<n> sysfs files;
 * the same values are available in millidegrees from the rgb-cam<n> zones.
 */
int32_t cam_get_temperature_reg_data(uint32_t idx)
{
	int mdeg;

	if (cam_sensor_temp_value_get(idx, &mdeg))
		return 0;

	return (int32_t)(mdeg / 1000);
}

/*
 * Is the sensor's own measurement circuit switched on? Checked once per
 * stream start, never per poll. The register is owned by the CamX
 * stream-on/stream-off settings; this driver only reads it to decide whether
 * polling is worth starting. Returns true when the feature is not
 * provisioned with meta,temp-en-reg, i.e. nothing to verify.
 */
static bool cam_sensor_thermal_hw_enabled(struct cam_sensor_ctrl_t *s_ctrl)
{
	struct cam_sensor_thermal *th = &s_ctrl->thermal;
	uint32_t val = 0;
	int rc;

	if (!th->have_en_reg)
		return true;

	rc = camera_io_dev_read(&s_ctrl->io_master_info, th->en_reg, &val,
		th->addr_type, th->data_type);
	if (rc < 0) {
		/*
		 * Could not confirm either way. Assume it is on and let
		 * temperature_reg_enable be the deciding vote, rather than
		 * silently withholding a feature userspace asked for.
		 */
		CAM_WARN(CAM_SENSOR,
			"Sensor[%u] could not read the temperature enable register, assuming the measurement hardware is on (rc=%d)",
			s_ctrl->soc_info.index, rc);
		return true;
	}

	return (val & th->en_mask) != 0;
}

/*
 * Periodic worker: read the temperature register over CCI while streaming,
 * convert to millidegrees, and store it for the thermal zone. Holds
 * cam_sensor_mutex across the transaction. Reschedules itself only while the
 * sensor is streaming.
 */
static void cam_sensor_thermal_poll_work(struct work_struct *work)
{
	struct cam_sensor_thermal *th =
		container_of(to_delayed_work(work),
			struct cam_sensor_thermal, poll_work);
	struct cam_sensor_ctrl_t *s_ctrl =
		container_of(th, struct cam_sensor_ctrl_t, thermal);
	uint32_t raw = 0;
	int rc;

	mutex_lock(&s_ctrl->cam_sensor_mutex);

	/*
	 * Only read while streaming; otherwise stop polling entirely. Drop the
	 * value on the way out: cam_sensor_thermal_stop covers CAM_STOP_DEV,
	 * but shutdown and the error-recovery paths move the sensor out of
	 * CAM_SENSOR_START without going through it, and a zone left serving
	 * the last sample reports a hot camera forever after close.
	 */
	if (s_ctrl->sensor_state != CAM_SENSOR_START) {
		cam_sensor_temp_value_clear(s_ctrl->soc_info.index);
		goto unlock;
	}

	/*
	 * Gate cleared while streaming: drop the value and stop rescheduling,
	 * so nothing of this feature is left running. It restarts at the next
	 * stream-on if the gate is set again.
	 */
	if (!g_cam_temperature_reg_enable) {
		cam_sensor_temp_value_clear(s_ctrl->soc_info.index);
		goto unlock;
	}

	rc = camera_io_dev_read(&s_ctrl->io_master_info, th->reg_addr, &raw,
		th->addr_type, th->reg_data_type);

	if (rc < 0) {
		CAM_WARN_RATE_LIMIT_CUSTOM(CAM_SENSOR, 30, 1,
			"Sensor[%u] temp read failed rc=%d",
			s_ctrl->soc_info.index, rc);
	} else if (raw == CAM_SENSOR_TEMP_RAW_INVALID) {
		cam_sensor_temp_value_clear(s_ctrl->soc_info.index);
		CAM_WARN_RATE_LIMIT_CUSTOM(CAM_SENSOR, 30, 1,
			"Sensor[%u] temp raw=0x%x is the no-conversion value, discarding",
			s_ctrl->soc_info.index, raw);
	} else {
		int32_t val = (int32_t)raw;
		int mdeg;

		/*
		 * Sign-extend from the register width given by
		 * meta,temp-reg-data-type, so a 1- or 2-byte two's complement
		 * value both work. IMX681 reports one byte, where 0xFF is
		 * -1 C: without this a sub-zero die reads as ~255 C and trips
		 * every thermal threshold.
		 */
		if (th->format == CAM_SENSOR_TEMP_FMT_SIGN2COMPL) {
			uint32_t bits = (uint32_t)th->reg_data_type * 8;

			if (bits < 32 && (raw & (1U << (bits - 1))))
				val = (int32_t)(raw | ~((1U << bits) - 1));
		}

		mdeg = (int)div_s64((s64)val * th->scale_num,
			th->scale_den) + th->offset_mdeg;

		CAM_DBG(CAM_SENSOR, "Sensor[%u] temp raw=0x%x -> %d mdegC",
			s_ctrl->soc_info.index, raw, mdeg);
		cam_sensor_temp_value_set(s_ctrl->soc_info.index, mdeg);
	}

	schedule_delayed_work(&th->poll_work, msecs_to_jiffies(th->poll_ms));

unlock:
	mutex_unlock(&s_ctrl->cam_sensor_mutex);
}

void cam_sensor_thermal_init(struct cam_sensor_ctrl_t *s_ctrl)
{
	struct cam_sensor_thermal *th = &s_ctrl->thermal;
	struct device_node *of_node = s_ctrl->of_node;
	const char *fmt;
	uint32_t val;

	memset(th, 0, sizeof(*th));

	if (!of_node ||
		of_property_read_u32(of_node, "meta,temp-reg-addr",
			&th->reg_addr)) {
		/* Feature not provisioned for this sensor. */
		return;
	}

	th->addr_type = CAMERA_SENSOR_I2C_TYPE_WORD;
	if (!of_property_read_u32(of_node, "meta,temp-addr-type", &val))
		th->addr_type = val;

	th->data_type = CAMERA_SENSOR_I2C_TYPE_BYTE;
	if (!of_property_read_u32(of_node, "meta,temp-data-type", &val))
		th->data_type = val;

	/* The value register may be wider than the status/enable registers. */
	th->reg_data_type = th->data_type;
	if (!of_property_read_u32(of_node, "meta,temp-reg-data-type", &val))
		th->reg_data_type = val;

	th->poll_ms = CAM_SENSOR_THERMAL_DEFAULT_POLL_MS;
	if (!of_property_read_u32(of_node, "meta,temp-poll-ms", &val) && val)
		th->poll_ms = val;

	/* Default conversion treats the raw value as whole degrees Celsius. */
	th->scale_num = 1000;
	th->scale_den = 1;
	th->offset_mdeg = 0;
	if (!of_property_read_u32(of_node, "meta,temp-scale-num", &val))
		th->scale_num = (int32_t)val;
	if (!of_property_read_u32(of_node, "meta,temp-scale-den", &val) && val)
		th->scale_den = (int32_t)val;
	if (!of_property_read_u32(of_node, "meta,temp-offset-mdeg", &val))
		th->offset_mdeg = (int32_t)val;

	th->format = CAM_SENSOR_TEMP_FMT_UNSIGNED;
	if (!of_property_read_string(of_node, "meta,temp-reg-format", &fmt)) {
		if (!strcmp(fmt, "sign2compl"))
			th->format = CAM_SENSOR_TEMP_FMT_SIGN2COMPL;
		else if (strcmp(fmt, "unsigned"))
			CAM_WARN(CAM_SENSOR,
				"Sensor[%u] unknown meta,temp-reg-format \"%s\", treating the value as unsigned",
				s_ctrl->soc_info.index, fmt);
	}

	if (!of_property_read_u32(of_node, "meta,temp-en-reg", &th->en_reg)) {
		th->have_en_reg = true;
		th->en_mask = 0xFFFFFFFF;
		if (!of_property_read_u32(of_node, "meta,temp-en-mask", &val) &&
			val)
			th->en_mask = val;
	}

	/*
	 * soc_info.index is the sensor's DT cell-index and the key this poller
	 * stores under. A zone only sees these samples if its cell-index
	 * matches; anything past the last slot is silently dropped, so say so here
	 * rather than leaving a zone stuck on its default with no explanation.
	 */
	if (s_ctrl->soc_info.index >= CAM_SENSOR_THERMAL_MAX_ZONES) {
		CAM_ERR(CAM_SENSOR,
			"Sensor[%u] cell-index out of range (max %d), thermal publish disabled",
			s_ctrl->soc_info.index,
			CAM_SENSOR_THERMAL_MAX_ZONES - 1);
		return;
	}

	INIT_DELAYED_WORK(&th->poll_work, cam_sensor_thermal_poll_work);
	th->enabled = true;

	CAM_INFO(CAM_SENSOR,
		"Sensor[%u] thermal publish enabled reg=0x%x poll=%ums (zone cell-index must be %u)",
		s_ctrl->soc_info.index, th->reg_addr, th->poll_ms,
		s_ctrl->soc_info.index);
}

void cam_sensor_thermal_start(struct cam_sensor_ctrl_t *s_ctrl)
{
	struct cam_sensor_thermal *th = &s_ctrl->thermal;

	if (!th->enabled)
		return;

	/*
	 * With the gate clear nothing of this feature runs at all: no worker,
	 * no CCI traffic, no messages. It is re-evaluated at the next
	 * stream-on, so setting the gate takes effect from the next camera
	 * open rather than mid-session.
	 */
	if (!g_cam_temperature_reg_enable) {
		CAM_INFO(CAM_SENSOR,
			"Sensor[%u] die-temperature reading will not start: it is disabled in sysfs (temperature_reg_enable is 0)",
			s_ctrl->soc_info.index);
		return;
	}

	if (!cam_sensor_thermal_hw_enabled(s_ctrl)) {
		CAM_INFO(CAM_SENSOR,
			"Sensor[%u] die-temperature reading will not start: the temperature measurement hardware is off on the camera sensor die. It is switched on by the CamX stream-on settings, not by this driver",
			s_ctrl->soc_info.index);
		return;
	}

	CAM_INFO(CAM_SENSOR,
		"Sensor[%u] die-temperature reading started, every %ums",
		s_ctrl->soc_info.index, th->poll_ms);

	schedule_delayed_work(&th->poll_work,
		msecs_to_jiffies(CAM_SENSOR_THERMAL_FIRST_POLL_MS));
}

void cam_sensor_thermal_stop(struct cam_sensor_ctrl_t *s_ctrl)
{
	struct cam_sensor_thermal *th = &s_ctrl->thermal;

	if (!th->enabled)
		return;

	/*
	 * Async cancel: safe to call under cam_sensor_mutex. Any worker that
	 * is already waiting on the mutex will re-check sensor_state (set away
	 * from CAM_SENSOR_START by the caller) and self-terminate.
	 */
	cancel_delayed_work(&th->poll_work);

	/* No fresh readings while stopped; thermal zone falls back to default. */
	cam_sensor_temp_value_clear(s_ctrl->soc_info.index);
}

void cam_sensor_thermal_deinit(struct cam_sensor_ctrl_t *s_ctrl)
{
	struct cam_sensor_thermal *th = &s_ctrl->thermal;

	if (!th->enabled)
		return;

	/* Must not hold cam_sensor_mutex here (waits for the worker). */
	cancel_delayed_work_sync(&th->poll_work);
	th->enabled = false;

	/*
	 * Cancelling can win the race against a pending worker, so the worker's
	 * own clearing path may never run. Drop the value here as well, or
	 * a zone keeps serving the last sample after the sensor is unbound.
	 */
	cam_sensor_temp_value_clear(s_ctrl->soc_info.index);
}

/* ---------------------------------------------------------------------------
 * cam-sensor thermal-zone provider (compatible "meta,cam-sensor-thermal")
 *
 * A single platform driver, hosted inside camera.ko, binds the one
 * cam_sensor_therm DT node and registers a thermal zone per camera. The node
 * declares #thermal-sensor-cells = <1>, so each zone selects its camera in the
 * phandle itself - thermal-sensors = <&cam_sensor_therm N> - and N is the
 * cell-index of the qcom,cam-sensor node whose samples it reports. That is the
 * only place the index appears, so there is nothing to keep in sync.
 *
 * get_temp() reads the in-module value stored by the poll worker above, so no
 * exported symbol or cross-module dependency is needed. Zones are registered
 * at probe (boot, from DT), independent of the image-sensor probe or stream;
 * the value falls back to the idle sentinel when the sensor is not streaming.
 * ------------------------------------------------------------------------- */

/*
 * Reported when the sensor is not streaming. This is a contract, not a
 * tuneable: a thermal zone cannot report "no data" - get_temp must return a
 * number - so consumers distinguish idle from a live reading by testing for
 * exactly 0. 0 C is impossible for a powered die. Wrist reports 0 the same
 * way. Deliberately not DT-overridable: a plausible-looking
 * value would silently break every consumer relying on that test.
 */
#define CAM_SENSOR_THERMAL_IDLE_TEMP_MDEG 0

/* Per-zone private data; the cell-index is all get_temp() needs. */
struct cam_sensor_thermal_zone {
	u32 cell_index;
};

static int cam_sensor_thermal_zone_get_temp(
	struct thermal_zone_device *tz, int *temp)
{
	struct cam_sensor_thermal_zone *tz_dev = thermal_zone_device_priv(tz);
	int val;

	if (cam_sensor_temp_value_get(tz_dev->cell_index, &val) == 0)
		*temp = val;
	else
		*temp = CAM_SENSOR_THERMAL_IDLE_TEMP_MDEG;

	return 0;
}

static const struct thermal_zone_device_ops cam_sensor_thermal_zone_ops = {
	.get_temp = cam_sensor_thermal_zone_get_temp,
};

static int cam_sensor_thermal_zone_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cam_sensor_thermal_zone *tz_devs;
	u32 idx;
	int registered = 0;

	/*
	 * How many zones exist is decided by the device tree, not by this
	 * loop. The loop only walks every index this driver can support and
	 * asks the thermal core whether a zone claims it:
	 * devm_thermal_of_zone_register() searches /thermal-zones for an entry
	 * whose thermal-sensors phandle points here with that cell, and
	 * returns -ENODEV when none does. So a board that declares two
	 * rgb-cam<n> zones gets exactly two, whatever this bound is; -ENODEV
	 * is a valid configuration that thermal_of.c does not treat as an
	 * error. One array covers every possible index, so an unused one costs
	 * no separate allocation, and each zone keeps a pointer to its entry
	 * for the life of the device.
	 */
	tz_devs = devm_kcalloc(dev, CAM_SENSOR_THERMAL_MAX_ZONES,
			sizeof(*tz_devs), GFP_KERNEL);
	if (!tz_devs)
		return -ENOMEM;

	for (idx = 0; idx < CAM_SENSOR_THERMAL_MAX_ZONES; idx++) {
		struct thermal_zone_device *tzd;

		tz_devs[idx].cell_index = idx;

		tzd = devm_thermal_of_zone_register(dev, idx, &tz_devs[idx],
				&cam_sensor_thermal_zone_ops);
		if (IS_ERR(tzd)) {
			int rc = PTR_ERR(tzd);

			if (rc == -ENODEV) {
				CAM_DBG(CAM_SENSOR,
					"%pOFn: no thermal zone for cell-index %u",
					dev->of_node, idx);
				continue;
			}

			CAM_ERR(CAM_SENSOR,
				"%pOFn: thermal zone register failed for cell-index %u rc=%d",
				dev->of_node, idx, rc);
			return rc;
		}

		/* Must match the "Sensor[%u]" index logged by the poller. */
		CAM_INFO(CAM_SENSOR,
			"%pOFn: thermal zone ready, reads Sensor[%u] temperature, idle=%dmdeg",
			dev->of_node, idx, CAM_SENSOR_THERMAL_IDLE_TEMP_MDEG);
		registered++;
	}

	if (!registered)
		CAM_WARN(CAM_SENSOR,
			"%pOFn: no thermal zones reference this provider",
			dev->of_node);

	return 0;
}

static const struct of_device_id cam_sensor_thermal_zone_dt_match[] = {
	{ .compatible = "meta,cam-sensor-thermal" },
	{ }
};
MODULE_DEVICE_TABLE(of, cam_sensor_thermal_zone_dt_match);

static struct platform_driver cam_sensor_thermal_zone_driver = {
	.probe  = cam_sensor_thermal_zone_probe,
	.driver = {
		.name           = "cam_sensor_thermal",
		.of_match_table = cam_sensor_thermal_zone_dt_match,
	},
};

int cam_sensor_thermal_driver_init(void)
{
	return platform_driver_register(&cam_sensor_thermal_zone_driver);
}

void cam_sensor_thermal_driver_exit(void)
{
	platform_driver_unregister(&cam_sensor_thermal_zone_driver);
}
#endif /* IS_ENABLED(CONFIG_META_CAMERA_SENSOR_TEMPERATURE) */

static int cam_sensor_update_req_mgr(
	struct cam_sensor_ctrl_t *s_ctrl,
	struct cam_packet *csl_packet)
{
	int rc = 0;
	struct cam_req_mgr_add_request add_req;

	memset(&add_req, 0, sizeof(add_req));
	add_req.link_hdl = s_ctrl->bridge_intf.link_hdl;
	add_req.req_id = csl_packet->header.request_id;
	CAM_DBG(CAM_SENSOR, " Rxed Req Id: %llu",
		csl_packet->header.request_id);
	add_req.dev_hdl = s_ctrl->bridge_intf.device_hdl;
	if (s_ctrl->bridge_intf.crm_cb &&
		s_ctrl->bridge_intf.crm_cb->add_req) {
		rc = s_ctrl->bridge_intf.crm_cb->add_req(&add_req);
		if (rc) {
			CAM_ERR(CAM_SENSOR,
				"Adding request: %llu failed with request manager rc: %d",
				csl_packet->header.request_id, rc);
			return rc;
		}
	}

	CAM_DBG(CAM_SENSOR, "Successfully add req: %llu to req mgr",
			add_req.req_id);
	return rc;
}

static void cam_sensor_release_stream_rsc(
	struct cam_sensor_ctrl_t *s_ctrl)
{
	struct i2c_settings_array *i2c_set = NULL;
	int rc;

	i2c_set = &(s_ctrl->i2c_data.streamoff_settings);
	if (i2c_set->is_settings_valid == 1) {
		i2c_set->is_settings_valid = -1;
		rc = delete_request(i2c_set);
		if (rc < 0)
			CAM_ERR(CAM_SENSOR,
				"failed while deleting Streamoff settings");
	}

	i2c_set = &(s_ctrl->i2c_data.streamon_settings);
	if (i2c_set->is_settings_valid == 1) {
		i2c_set->is_settings_valid = -1;
		rc = delete_request(i2c_set);
		if (rc < 0)
			CAM_ERR(CAM_SENSOR,
				"failed while deleting Streamon settings");
	}
}

static void cam_sensor_release_per_frame_resource(
	struct cam_sensor_ctrl_t *s_ctrl)
{
	struct i2c_settings_array *i2c_set = NULL;
	int i, rc;

	if (s_ctrl->i2c_data.per_frame != NULL) {
		for (i = 0; i < MAX_PER_FRAME_ARRAY; i++) {
			i2c_set = &(s_ctrl->i2c_data.per_frame[i]);
			if (i2c_set->is_settings_valid == 1) {
				i2c_set->is_settings_valid = -1;
				rc = delete_request(i2c_set);
				if (rc < 0)
					CAM_ERR(CAM_SENSOR,
						"delete request: %lld rc: %d",
						i2c_set->request_id, rc);
			}
		}
	}

	if (s_ctrl->i2c_data.frame_skip != NULL) {
		for (i = 0; i < MAX_PER_FRAME_ARRAY; i++) {
			i2c_set = &(s_ctrl->i2c_data.frame_skip[i]);
			if (i2c_set->is_settings_valid == 1) {
				i2c_set->is_settings_valid = -1;
				rc = delete_request(i2c_set);
				if (rc < 0)
					CAM_ERR(CAM_SENSOR,
						"delete request: %lld rc: %d",
						i2c_set->request_id, rc);
			}
		}
	}
}

static int32_t cam_sensor_i2c_pkt_parse(struct cam_sensor_ctrl_t *s_ctrl,
	void *arg)
{
	int32_t rc = 0;
	uintptr_t generic_ptr;
	struct cam_control *ioctl_ctrl = NULL;
	struct cam_packet *csl_packet = NULL;
	struct cam_cmd_buf_desc *cmd_desc = NULL;
	struct cam_buf_io_cfg *io_cfg = NULL;
	struct i2c_settings_array *i2c_reg_settings = NULL;
	size_t len_of_buff = 0;
	size_t remain_len = 0;
	uint32_t *offset = NULL;
	struct cam_config_dev_cmd config;
	struct i2c_data_settings *i2c_data = NULL;
	bool is_sensor_read = false;

	ioctl_ctrl = (struct cam_control *)arg;

	if (ioctl_ctrl->handle_type != CAM_HANDLE_USER_POINTER) {
		CAM_ERR(CAM_SENSOR, "Invalid Handle Type");
		return -EINVAL;
	}

	if (copy_from_user(&config,
		u64_to_user_ptr(ioctl_ctrl->handle),
		sizeof(config)))
		return -EFAULT;

	rc = cam_mem_get_cpu_buf(
		config.packet_handle,
		&generic_ptr,
		&len_of_buff);
	if (rc < 0) {
		CAM_ERR(CAM_SENSOR, "Failed in getting the packet: %d", rc);
		return rc;
	}

	remain_len = len_of_buff;
	if ((sizeof(struct cam_packet) > len_of_buff) ||
		((size_t)config.offset >= len_of_buff -
		sizeof(struct cam_packet))) {
		CAM_ERR(CAM_SENSOR,
			"Inval cam_packet strut size: %zu, len_of_buff: %zu",
			 sizeof(struct cam_packet), len_of_buff);
		rc = -EINVAL;
		goto end;
	}

	remain_len -= (size_t)config.offset;
	csl_packet = (struct cam_packet *)(generic_ptr +
		(uint32_t)config.offset);

	if (cam_packet_util_validate_packet(csl_packet,
		remain_len)) {
		CAM_ERR(CAM_SENSOR, "Invalid packet params");
		rc = -EINVAL;
		goto end;
	}

	if ((csl_packet->header.op_code & 0xFFFFFF) !=
		CAM_SENSOR_PACKET_OPCODE_SENSOR_INITIAL_CONFIG &&
		csl_packet->header.request_id <= s_ctrl->last_flush_req
		&& s_ctrl->last_flush_req != 0) {
		CAM_ERR(CAM_SENSOR,
			"reject request %lld, last request to flush %u",
			csl_packet->header.request_id, s_ctrl->last_flush_req);
		rc = -EINVAL;
		goto end;
	}

	if (csl_packet->header.request_id > s_ctrl->last_flush_req)
		s_ctrl->last_flush_req = 0;

	i2c_data = &(s_ctrl->i2c_data);
	CAM_DBG(CAM_SENSOR, "Header OpCode: %d", csl_packet->header.op_code);
	switch (csl_packet->header.op_code & 0xFFFFFF) {
	case CAM_SENSOR_PACKET_OPCODE_SENSOR_INITIAL_CONFIG: {
		i2c_reg_settings = &i2c_data->init_settings;
		i2c_reg_settings->request_id = 0;
		i2c_reg_settings->is_settings_valid = 1;
		break;
	}
	case CAM_SENSOR_PACKET_OPCODE_SENSOR_CONFIG: {
		i2c_reg_settings = &i2c_data->config_settings;
		i2c_reg_settings->request_id = 0;
		i2c_reg_settings->is_settings_valid = 1;
		break;
	}
	case CAM_SENSOR_PACKET_OPCODE_SENSOR_STREAMON: {
		if (s_ctrl->streamon_count > 0)
			goto end;

		s_ctrl->streamon_count = s_ctrl->streamon_count + 1;
		i2c_reg_settings = &i2c_data->streamon_settings;
		i2c_reg_settings->request_id = 0;
		i2c_reg_settings->is_settings_valid = 1;
		break;
	}
	case CAM_SENSOR_PACKET_OPCODE_SENSOR_STREAMOFF: {
		if (s_ctrl->streamoff_count > 0)
			goto end;

		s_ctrl->streamoff_count = s_ctrl->streamoff_count + 1;
		i2c_reg_settings = &i2c_data->streamoff_settings;
		i2c_reg_settings->request_id = 0;
		i2c_reg_settings->is_settings_valid = 1;
		break;
	}
	case CAM_SENSOR_PACKET_OPCODE_SENSOR_READ: {
		i2c_reg_settings = &(i2c_data->read_settings);
		i2c_reg_settings->request_id = 0;
		i2c_reg_settings->is_settings_valid = 1;

		CAM_DBG(CAM_SENSOR, "number of IO configs: %d:",
			csl_packet->num_io_configs);
		if (csl_packet->num_io_configs == 0) {
			CAM_ERR(CAM_SENSOR, "No I/O configs to process");
			goto end;
		}

		io_cfg = (struct cam_buf_io_cfg *) ((uint8_t *)
			&csl_packet->payload_flex +
			csl_packet->io_configs_offset);

		if (io_cfg == NULL) {
			CAM_ERR(CAM_SENSOR, "I/O config is invalid(NULL)");
			goto end;
		}

		is_sensor_read = true;
		break;
	}
	case CAM_SENSOR_PACKET_OPCODE_SENSOR_UPDATE: {
		if ((s_ctrl->sensor_state == CAM_SENSOR_INIT) ||
			(s_ctrl->sensor_state == CAM_SENSOR_ACQUIRE)) {
			CAM_WARN(CAM_SENSOR,
				"Rxed Update packets without linking");
			goto end;
		}

		i2c_reg_settings =
			&i2c_data->per_frame[csl_packet->header.request_id %
				MAX_PER_FRAME_ARRAY];
		CAM_DBG(CAM_SENSOR, "Received Packet: %lld req: %lld",
			csl_packet->header.request_id % MAX_PER_FRAME_ARRAY,
			csl_packet->header.request_id);
		if (i2c_reg_settings->is_settings_valid == 1) {
			CAM_ERR(CAM_SENSOR,
				"Already some pkt in offset req : %lld",
				csl_packet->header.request_id);
			/*
			 * Update req mgr even in case of failure.
			 * This will help not to wait indefinitely
			 * and freeze. If this log is triggered then
			 * fix it.
			 */
			rc = cam_sensor_update_req_mgr(s_ctrl, csl_packet);
			if (rc)
				CAM_ERR(CAM_SENSOR,
					"Failed in adding request to req_mgr");
			goto end;
		}
		break;
	}
	case CAM_SENSOR_PACKET_OPCODE_SENSOR_FRAME_SKIP_UPDATE: {
		if ((s_ctrl->sensor_state == CAM_SENSOR_INIT) ||
			(s_ctrl->sensor_state == CAM_SENSOR_ACQUIRE)) {
			CAM_WARN(CAM_SENSOR,
				"Rxed Update packets without linking");
			goto end;
		}

		i2c_reg_settings =
			&i2c_data->frame_skip[csl_packet->header.request_id %
				MAX_PER_FRAME_ARRAY];
		CAM_DBG(CAM_SENSOR, "Received not ready packet: %lld req: %lld",
			csl_packet->header.request_id % MAX_PER_FRAME_ARRAY,
			csl_packet->header.request_id);
		break;
	}
	case CAM_SENSOR_PACKET_OPCODE_SENSOR_NOP: {
		if ((s_ctrl->sensor_state == CAM_SENSOR_INIT) ||
			(s_ctrl->sensor_state == CAM_SENSOR_ACQUIRE)) {
			CAM_WARN(CAM_SENSOR,
				"Rxed NOP packets without linking");
			goto end;
		}

		i2c_reg_settings =
			&i2c_data->per_frame[csl_packet->header.request_id %
				MAX_PER_FRAME_ARRAY];
		i2c_reg_settings->request_id = csl_packet->header.request_id;
		i2c_reg_settings->is_settings_valid = 1;

		rc = cam_sensor_update_req_mgr(s_ctrl, csl_packet);
		if (rc)
			CAM_ERR(CAM_SENSOR,
				"Failed in adding request to req_mgr");
		goto end;
	}
	default:
		CAM_ERR(CAM_SENSOR, "Invalid Packet Header");
		rc = -EINVAL;
		goto end;
	}

	offset = (uint32_t *)&csl_packet->payload_flex;
	offset += csl_packet->cmd_buf_offset / 4;
	cmd_desc = (struct cam_cmd_buf_desc *)(offset);

	rc = cam_sensor_i2c_command_parser(&s_ctrl->io_master_info,
			i2c_reg_settings, cmd_desc, 1, io_cfg);
	if (rc < 0) {
		CAM_ERR(CAM_SENSOR, "Fail parsing I2C Pkt: %d", rc);
		goto end;
	}

	if ((is_sensor_read) && (io_cfg != NULL)) {
		mutex_lock(&(s_ctrl->read_buf_lock));
		rc = cam_sensor_util_add_read_buf_to_list(&(s_ctrl->read_buf_list),
			io_cfg->mem_handle[0]);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Add read buf to list failed rc:%d", rc);
			mutex_unlock(&(s_ctrl->read_buf_lock));
			goto end;
		}
		mutex_unlock(&(s_ctrl->read_buf_lock));
	}

	if ((csl_packet->header.op_code & 0xFFFFFF) ==
		CAM_SENSOR_PACKET_OPCODE_SENSOR_UPDATE) {
		i2c_reg_settings->request_id =
			csl_packet->header.request_id;
		rc = cam_sensor_update_req_mgr(s_ctrl, csl_packet);
		if (rc) {
			CAM_ERR(CAM_SENSOR,
				"Failed in adding request to req_mgr");
			goto end;
		}
	}

	if ((csl_packet->header.op_code & 0xFFFFFF) ==
		CAM_SENSOR_PACKET_OPCODE_SENSOR_FRAME_SKIP_UPDATE) {
		i2c_reg_settings->request_id =
			csl_packet->header.request_id;
	}

end:
	cam_mem_put_cpu_buf(config.packet_handle);
	return rc;
}

static int32_t cam_sensor_i2c_modes_util(
	struct camera_io_master *io_master_info,
	struct i2c_settings_list *i2c_list)
{
	int32_t rc = 0;
	uint32_t i, size;

	if (i2c_list->op_code == CAM_SENSOR_I2C_WRITE_RANDOM) {
		rc = camera_io_dev_write(io_master_info,
			&(i2c_list->i2c_settings));
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed to random write I2C settings: %d",
				rc);
			return rc;
		}
	} else if (i2c_list->op_code == CAM_SENSOR_I2C_WRITE_SEQ) {
		rc = camera_io_dev_write_continuous(
			io_master_info,
			&(i2c_list->i2c_settings),
			0);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed to seq write I2C settings: %d",
				rc);
			return rc;
		}
	} else if (i2c_list->op_code == CAM_SENSOR_I2C_WRITE_BURST) {
		rc = camera_io_dev_write_continuous(
			io_master_info,
			&(i2c_list->i2c_settings),
			1);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed to burst write I2C settings: %d",
				rc);
			return rc;
		}
	} else if (i2c_list->op_code == CAM_SENSOR_I2C_POLL) {
		size = i2c_list->i2c_settings.size;
		for (i = 0; i < size; i++) {
			rc = camera_io_dev_poll(
			io_master_info,
			i2c_list->i2c_settings.reg_setting[i].reg_addr,
			i2c_list->i2c_settings.reg_setting[i].reg_data,
			i2c_list->i2c_settings.reg_setting[i].data_mask,
			i2c_list->i2c_settings.addr_type,
			i2c_list->i2c_settings.data_type,
			i2c_list->i2c_settings.reg_setting[i].delay);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"i2c poll apply setting Fail: %d", rc);
				return rc;
			}
		}
	}

	return rc;
}

int32_t cam_sensor_update_i2c_info(struct cam_cmd_i2c_info *i2c_info,
	struct cam_sensor_ctrl_t *s_ctrl)
{
	int32_t rc = 0;
	struct cam_sensor_cci_client   *cci_client = NULL;

	if (s_ctrl->io_master_info.master_type == CCI_MASTER) {
		cci_client = s_ctrl->io_master_info.cci_client;
		if (!cci_client) {
			CAM_ERR(CAM_SENSOR, "failed: cci_client %pK",
				cci_client);
			return -EINVAL;
		}
		cci_client->cci_i2c_master = s_ctrl->cci_i2c_master;
		cci_client->sid = i2c_info->slave_addr >> 1;
		cci_client->retries = 3;
		cci_client->id_map = 0;
		cci_client->i2c_freq_mode = i2c_info->i2c_freq_mode;
		CAM_DBG(CAM_SENSOR, " Master: %d sid: %d freq_mode: %d",
			cci_client->cci_i2c_master, i2c_info->slave_addr,
			i2c_info->i2c_freq_mode);
	}

	s_ctrl->sensordata->slave_info.sensor_slave_addr =
		i2c_info->slave_addr;
	return rc;
}

int32_t cam_sensor_update_slave_info(struct cam_cmd_probe *probe_info,
	struct cam_sensor_ctrl_t *s_ctrl)
{
	int32_t rc = 0;

	s_ctrl->sensordata->slave_info.sensor_id_reg_addr =
		probe_info->reg_addr;
	s_ctrl->sensordata->slave_info.sensor_id =
		probe_info->expected_data;
	s_ctrl->sensordata->slave_info.sensor_id_mask =
		probe_info->data_mask;
	/*
         * Userspace passes the first 8 bit pipeline delay
         * and last 8 bit slave address in reserved field.
         */
	s_ctrl->pipeline_delay =
		(probe_info->reserved >> 8) & 0xFF;

	s_ctrl->sensor_probe_addr_type =  probe_info->addr_type;
	s_ctrl->sensor_probe_data_type =  probe_info->data_type;
	s_ctrl->probe_sensor_slave_addr = ( probe_info->reserved & 0xFF );
	CAM_DBG(CAM_SENSOR,
		"Sensor Addr: 0x%x sensor_id: 0x%x sensor_mask: 0x%x sensor_pipeline_delay:0x%x probe_sensor_slave_addr:0x%x",
		s_ctrl->sensordata->slave_info.sensor_id_reg_addr,
		s_ctrl->sensordata->slave_info.sensor_id,
		s_ctrl->sensordata->slave_info.sensor_id_mask,
		s_ctrl->pipeline_delay,
                s_ctrl->probe_sensor_slave_addr);
	return rc;
}

int32_t cam_handle_cmd_buffers_for_probe(void *cmd_buf,
	struct cam_sensor_ctrl_t *s_ctrl,
	int32_t cmd_buf_num,
	uint32_t cmd_buf_length, size_t remain_len,
	struct cam_cmd_buf_desc *cmd_desc)
{
	int32_t rc = 0;

	switch (cmd_buf_num) {
	case 0: {
		struct cam_cmd_i2c_info *i2c_info = NULL;
		struct cam_cmd_probe *probe_info;

		if (remain_len <
			(sizeof(struct cam_cmd_i2c_info) +
			sizeof(struct cam_cmd_probe))) {
			CAM_ERR(CAM_SENSOR,
				"not enough buffer for cam_cmd_i2c_info");
			return -EINVAL;
		}
		i2c_info = (struct cam_cmd_i2c_info *)cmd_buf;
		rc = cam_sensor_update_i2c_info(i2c_info, s_ctrl);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Failed in Updating the i2c Info");
			return rc;
		}
		probe_info = (struct cam_cmd_probe *)
			(cmd_buf + sizeof(struct cam_cmd_i2c_info));
		rc = cam_sensor_update_slave_info(probe_info, s_ctrl);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Updating the slave Info");
			return rc;
		}
		cmd_buf = probe_info;
	}
		break;
	case 1: {
		rc = cam_sensor_update_power_settings(cmd_buf,
			cmd_buf_length, &s_ctrl->sensordata->power_info,
			remain_len);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed in updating power settings");
			return rc;
		}
	}
		break;

	case 2: {
		struct i2c_settings_array *i2c_reg_settings = NULL;
		struct i2c_data_settings *i2c_data = NULL;
		struct cam_buf_io_cfg *io_cfg = NULL;

		CAM_DBG(CAM_SENSOR, "reg_bank unlock settings");
		i2c_data = &(s_ctrl->i2c_data);
		i2c_reg_settings = &i2c_data->reg_bank_unlock_settings;
		i2c_reg_settings->request_id = 0;
		rc = cam_sensor_i2c_command_parser(&s_ctrl->io_master_info,
				i2c_reg_settings, cmd_desc, 1, io_cfg);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed in updating reg_bank unlock settings");
			return rc;
		}
	}
		break;
	case 3: {
		struct i2c_settings_array *i2c_reg_settings = NULL;
		struct i2c_data_settings *i2c_data = NULL;
		struct cam_buf_io_cfg *io_cfg = NULL;

		CAM_DBG(CAM_SENSOR, "reg_bank lock settings");
		i2c_data = &(s_ctrl->i2c_data);
		i2c_reg_settings = &i2c_data->reg_bank_lock_settings;
		i2c_reg_settings->request_id = 0;
		rc = cam_sensor_i2c_command_parser(&s_ctrl->io_master_info,
				i2c_reg_settings, cmd_desc, 1, io_cfg);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed in updating reg_bank lock settings");
			return rc;
		}
	}
		break;

	default:
		CAM_ERR(CAM_SENSOR, "Invalid command buffer");
		break;
	}
	return rc;
}

int32_t cam_handle_mem_ptr(uint64_t handle, struct cam_sensor_ctrl_t *s_ctrl)
{
	int rc = 0, i;
	uint32_t *cmd_buf;
	void *ptr;
	size_t len;
	struct cam_packet *pkt = NULL;
	struct cam_cmd_buf_desc *cmd_desc = NULL;
	uintptr_t cmd_buf1 = 0;
	uintptr_t packet = 0;
	size_t    remain_len = 0;

	rc = cam_mem_get_cpu_buf(handle,
		&packet, &len);
	if (rc < 0) {
		CAM_ERR(CAM_SENSOR, "Failed to get the command Buffer");
		return -EINVAL;
	}

	pkt = (struct cam_packet *)packet;
	if (pkt == NULL) {
		CAM_ERR(CAM_SENSOR, "packet pos is invalid");
		rc = -EINVAL;
		goto end;
	}

	if ((len < sizeof(struct cam_packet)) ||
		(pkt->cmd_buf_offset >= (len - sizeof(struct cam_packet)))) {
		CAM_ERR(CAM_SENSOR, "Not enough buf provided");
		rc = -EINVAL;
		goto end;
	}

	cmd_desc = (struct cam_cmd_buf_desc *)
		((uint32_t *)&pkt->payload_flex + pkt->cmd_buf_offset/4);
	if (cmd_desc == NULL) {
		CAM_ERR(CAM_SENSOR, "command descriptor pos is invalid");
		rc = -EINVAL;
		goto end;
	}

	for (i = 0; i < pkt->num_cmd_buf; i++) {
		rc = cam_packet_util_validate_cmd_desc(&cmd_desc[i]);
		if (rc)
			return rc;

		if (!(cmd_desc[i].length))
			continue;
		rc = cam_mem_get_cpu_buf(cmd_desc[i].mem_handle,
			&cmd_buf1, &len);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed to parse the command Buffer Header");
			goto end;
		}
		if (cmd_desc[i].offset >= len) {
			CAM_ERR(CAM_SENSOR,
				"offset past length of buffer");
			cam_mem_put_cpu_buf(cmd_desc[i].mem_handle);
			rc = -EINVAL;
			goto end;
		}
		remain_len = len - cmd_desc[i].offset;
		if (cmd_desc[i].length > remain_len) {
			CAM_ERR(CAM_SENSOR,
				"Not enough buffer provided for cmd");
			cam_mem_put_cpu_buf(cmd_desc[i].mem_handle);
			rc = -EINVAL;
			goto end;
		}
		cmd_buf = (uint32_t *)cmd_buf1;
		cmd_buf += cmd_desc[i].offset/4;
		ptr = (void *) cmd_buf;

		rc = cam_handle_cmd_buffers_for_probe(ptr, s_ctrl,
			i, cmd_desc[i].length, remain_len, &cmd_desc[i]);

		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Failed to parse the command Buffer Header");
			cam_mem_put_cpu_buf(cmd_desc[i].mem_handle);
			goto end;
		}
		cam_mem_put_cpu_buf(cmd_desc[i].mem_handle);
	}

end:
	cam_mem_put_cpu_buf(handle);
	return rc;
}

void cam_sensor_query_cap(struct cam_sensor_ctrl_t *s_ctrl,
	struct  cam_sensor_query_cap *query_cap)
{
	query_cap->pos_roll = s_ctrl->sensordata->pos_roll;
	query_cap->pos_pitch = s_ctrl->sensordata->pos_pitch;
	query_cap->pos_yaw = s_ctrl->sensordata->pos_yaw;
	query_cap->secure_camera = 0;
	query_cap->actuator_slot_id =
		s_ctrl->sensordata->subdev_id[SUB_MODULE_ACTUATOR];
	query_cap->csiphy_slot_id =
		s_ctrl->sensordata->subdev_id[SUB_MODULE_CSIPHY];
	query_cap->eeprom_slot_id =
		s_ctrl->sensordata->subdev_id[SUB_MODULE_EEPROM];
	query_cap->flash_slot_id =
		s_ctrl->sensordata->subdev_id[SUB_MODULE_LED_FLASH];
	query_cap->ois_slot_id =
		s_ctrl->sensordata->subdev_id[SUB_MODULE_OIS];
	query_cap->slot_info =
		s_ctrl->soc_info.index;
}

static uint16_t cam_sensor_id_by_mask(struct cam_sensor_ctrl_t *s_ctrl,
	uint32_t chipid)
{
	uint16_t sensor_id = (uint16_t)(chipid & 0xFFFF);
	int16_t sensor_id_mask = s_ctrl->sensordata->slave_info.sensor_id_mask;

	if (!sensor_id_mask)
		sensor_id_mask = ~sensor_id_mask;

	sensor_id &= sensor_id_mask;
	sensor_id_mask &= -sensor_id_mask;
	sensor_id_mask -= 1;
	while (sensor_id_mask) {
		sensor_id_mask >>= 1;
		sensor_id >>= 1;
	}
	return sensor_id;
}

void cam_sensor_shutdown(struct cam_sensor_ctrl_t *s_ctrl)
{
	struct cam_sensor_power_ctrl_t *power_info =
		&s_ctrl->sensordata->power_info;
	int rc = 0;

	if ((s_ctrl->sensor_state == CAM_SENSOR_INIT) &&
		(s_ctrl->is_probe_succeed == 0))
		return;

	cam_sensor_release_stream_rsc(s_ctrl);
	cam_sensor_release_per_frame_resource(s_ctrl);

	if (s_ctrl->sensor_state != CAM_SENSOR_INIT)
		cam_sensor_power_down(s_ctrl);

	if (s_ctrl->bridge_intf.device_hdl != -1) {
		rc = cam_destroy_device_hdl(s_ctrl->bridge_intf.device_hdl);
		if (rc < 0)
			CAM_ERR(CAM_SENSOR,
				"dhdl already destroyed: rc = %d", rc);
	}

	s_ctrl->bridge_intf.device_hdl = -1;
	s_ctrl->bridge_intf.link_hdl = -1;
	s_ctrl->bridge_intf.session_hdl = -1;
	kfree(power_info->power_setting);
	kfree(power_info->power_down_setting);
	power_info->power_setting = NULL;
	power_info->power_down_setting = NULL;
	power_info->power_setting_size = 0;
	power_info->power_down_setting_size = 0;
	s_ctrl->streamon_count = 0;
	s_ctrl->streamoff_count = 0;
	s_ctrl->is_probe_succeed = 0;
	s_ctrl->last_flush_req = 0;
	s_ctrl->sensor_state = CAM_SENSOR_INIT;
}

int cam_sensor_match_id(struct cam_sensor_ctrl_t *s_ctrl)
{
	int rc = 0;
	uint32_t chipid = 0;
	struct cam_camera_slave_info *slave_info;

	slave_info = &(s_ctrl->sensordata->slave_info);

	if (!slave_info) {
		CAM_ERR(CAM_SENSOR, " failed: %pK",
			 slave_info);
		return -EINVAL;
	}

	if (s_ctrl->io_master_info.master_type == I2C_MASTER) {
		if (s_ctrl->probe_sensor_slave_addr != 0) {
			CAM_DBG(CAM_SENSOR, " read id: 0x%x -> 0x%x",
					s_ctrl->io_master_info.client->addr,
					s_ctrl->probe_sensor_slave_addr);
			s_ctrl->io_master_info.client->addr = s_ctrl->probe_sensor_slave_addr;
		}
	} else if (s_ctrl->io_master_info.master_type == CCI_MASTER) {
		if (s_ctrl->probe_sensor_slave_addr != 0) {
			CAM_DBG(CAM_SENSOR, "read id: 0x%x -> 0x%x",
					s_ctrl->io_master_info.cci_client->sid << 1,
					s_ctrl->probe_sensor_slave_addr);
			s_ctrl->io_master_info.cci_client->sid =
				s_ctrl->probe_sensor_slave_addr >> 1;
		}
	}

	rc = camera_io_dev_read(
		&(s_ctrl->io_master_info),
		slave_info->sensor_id_reg_addr,
		&chipid,
		s_ctrl->sensor_probe_addr_type,
		s_ctrl->sensor_probe_data_type);

	CAM_DBG(CAM_SENSOR, "read id: 0x%x expected id 0x%x:",
		chipid, slave_info->sensor_id);

	if (cam_sensor_id_by_mask(s_ctrl, chipid) != slave_info->sensor_id) {
		CAM_WARN(CAM_SENSOR, "read id: 0x%x expected id 0x%x:",
				chipid, slave_info->sensor_id);
		return -ENODEV;
	}
	return rc;
}

#if CAM_SYSFS_DEBUG_ENABLE
static int cam_sensor_cci_handle(struct cam_sensor_ctrl_t *s_ctrl,
				struct cam_control *cmd)
{
	int rc = 0;
	struct i2c_rdwr_header header;

	if (cmd->handle == 0) {
		CAM_ERR(CAM_SENSOR, "%s: Null handle\n", __func__);
		return -EFAULT;
	}

	rc = copy_from_user(&header,
		u64_to_user_ptr(cmd->handle),
		sizeof(struct i2c_rdwr_header));
	if (rc < 0) {
		CAM_ERR(CAM_SENSOR, "Failed Copying from user");
		return -EFAULT;
	}

	if (header.op_code == MSM_CCI_I2C_READ) {
		struct cam_cmd_read    data_read;

		if (cmd->size !=
			(sizeof(struct i2c_rdwr_header) +
			sizeof(struct cam_cmd_read))) {
			CAM_ERR(CAM_SENSOR,
				"%s: Invalid size %u, only support 1 read\n",
				__func__, cmd->size);
			return -EFAULT;
		}

		rc = copy_from_user(&data_read,
			u64_to_user_ptr(cmd->handle+sizeof(header)),
			sizeof(struct cam_cmd_read));
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Failed Copying from user");
			return -EFAULT;
		}

		rc = camera_io_dev_read(
			&(s_ctrl->io_master_info),
			data_read.reg_data,
			&data_read.reg_data,
			header.addr_type,
			header.data_type);
		if (rc != 0) {
			CAM_ERR(CAM_SENSOR, "Failed to read all");
			return -EFAULT;
		}

		rc = copy_to_user(u64_to_user_ptr(cmd->handle+sizeof(header)),
			&data_read, sizeof(struct cam_cmd_read));
		if (rc < 0)
			CAM_ERR(CAM_SENSOR, "Failed Copy to User");

	} else if (header.op_code == MSM_CCI_I2C_WRITE) {
		struct i2c_random_wr_payload wr;
		struct cam_sensor_i2c_reg_setting i2c_reg_settings = {0};
		struct cam_sensor_i2c_reg_array i2c_reg_array = {0};

		if (cmd->size !=
			(sizeof(struct i2c_rdwr_header) +
			sizeof(struct i2c_random_wr_payload))) {
			CAM_ERR(CAM_SENSOR,
				"%s: Invalid size %u, only support 1 write\n",
				__func__, cmd->size);
			return -EFAULT;
		}
		rc = copy_from_user(&wr,
			u64_to_user_ptr(cmd->handle+sizeof(header)),
			sizeof(struct i2c_random_wr_payload));
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Failed Copying from user");
			return -EFAULT;
		}

		i2c_reg_array.reg_addr = wr.reg_addr;
		i2c_reg_array.reg_data = wr.reg_data;

		i2c_reg_settings.addr_type = header.addr_type;
		i2c_reg_settings.data_type = header.data_type;
		i2c_reg_settings.reg_setting = &i2c_reg_array;
		i2c_reg_settings.size = 1; // only supports 1 write

		rc = camera_io_dev_write(&(s_ctrl->io_master_info), &i2c_reg_settings);
		if (rc < 0)
			CAM_ERR(CAM_SENSOR, "Failed to camera_io_dev_write");

	} else {
		rc = -EFAULT;
	}

	return rc;
}
#endif

int32_t cam_sensor_driver_cmd(struct cam_sensor_ctrl_t *s_ctrl,
	void *arg)
{
	int rc = 0, pkt_opcode = 0;
	struct cam_control *cmd = (struct cam_control *)arg;
	struct cam_sensor_power_ctrl_t *power_info = NULL;
	if (!s_ctrl || !arg) {
		CAM_ERR(CAM_SENSOR, "s_ctrl is NULL");
		return -EINVAL;
	}

	power_info = &s_ctrl->sensordata->power_info;

	if (cmd->op_code != CAM_SENSOR_PROBE_CMD) {
		if (cmd->handle_type != CAM_HANDLE_USER_POINTER) {
			CAM_ERR(CAM_SENSOR, "Invalid handle type: %d",
				cmd->handle_type);
			return -EINVAL;
		}
	}

	mutex_lock(&(s_ctrl->cam_sensor_mutex));
	switch (cmd->op_code) {
	case CAM_SENSOR_PROBE_CMD: {
		if (s_ctrl->is_probe_succeed == 1) {
			CAM_ERR(CAM_SENSOR,
				"Already Sensor Probed in the slot");
			break;
		}

		if (cmd->handle_type ==
			CAM_HANDLE_MEM_HANDLE) {
			rc = cam_handle_mem_ptr(cmd->handle, s_ctrl);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR, "Get Buffer Handle Failed");
				goto release_mutex;
			}
		} else {
			CAM_ERR(CAM_SENSOR, "Invalid Command Type: %d",
				 cmd->handle_type);
			rc = -EINVAL;
			goto release_mutex;
		}

		/* Parse and fill vreg params for powerup settings */
		rc = msm_camera_fill_vreg_params(
			&s_ctrl->soc_info,
			s_ctrl->sensordata->power_info.power_setting,
			s_ctrl->sensordata->power_info.power_setting_size);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Fail in filling vreg params for PUP rc %d",
				 rc);
			goto free_power_settings;
		}

		/* Parse and fill vreg params for powerdown settings*/
		rc = msm_camera_fill_vreg_params(
			&s_ctrl->soc_info,
			s_ctrl->sensordata->power_info.power_down_setting,
			s_ctrl->sensordata->power_info.power_down_setting_size);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR,
				"Fail in filling vreg params for PDOWN rc %d",
				 rc);
			goto free_power_settings;
		}

		/* Power up and probe sensor */
		rc = cam_sensor_power_up(s_ctrl);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "power up failed");
			goto free_power_settings;
		}
		if (s_ctrl->i2c_data.reg_bank_unlock_settings.is_settings_valid) {
			rc = cam_sensor_apply_settings(s_ctrl, 0,
				CAM_SENSOR_PACKET_OPCODE_SENSOR_REG_BANK_UNLOCK);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR, "REG_bank unlock failed");
				cam_sensor_power_down(s_ctrl);
				goto free_power_settings;
			}
			rc = delete_request(&(s_ctrl->i2c_data.reg_bank_unlock_settings));
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"failed while deleting REG_bank unlock settings");
				cam_sensor_power_down(s_ctrl);
				goto free_power_settings;
			}
		}
		/* Match sensor ID */
		rc = cam_sensor_match_id(s_ctrl);
		if (rc < 0) {
			cam_sensor_power_down(s_ctrl);

		#if CAM_SYSFS_DEBUG_ENABLE
			if (s_ctrl->soc_info.index == 0 && s_ctrl->cci_i2c_master == 0)  //solvang rear camera
				g_rcam_chipid = 0;
			else if (s_ctrl->soc_info.index == 0 && s_ctrl->cci_i2c_master == 1)  //redacted_a front camera
				g_fcam_chipid = 0;
			else if (s_ctrl->soc_info.index == 1 && s_ctrl->cci_i2c_master == 1)  //solvang front camera
				g_fcam_chipid = 0;
		#endif

			msleep(20);
			goto free_power_settings;
		}

		CAM_INFO(CAM_SENSOR,
			"Probe success,slot:%d,slave_addr:0x%x,sensor_id:0x%x",
			s_ctrl->soc_info.index,
			s_ctrl->sensordata->slave_info.sensor_slave_addr,
			s_ctrl->sensordata->slave_info.sensor_id);

		#if CAM_SYSFS_DEBUG_ENABLE
			if (s_ctrl->soc_info.index == 0 && s_ctrl->cci_i2c_master == 0)  //solvang rear camera
				g_rcam_chipid = s_ctrl->sensordata->slave_info.sensor_id;
			else if (s_ctrl->soc_info.index == 0 && s_ctrl->cci_i2c_master == 1)  //redacted_a front camera
				g_fcam_chipid = s_ctrl->sensordata->slave_info.sensor_id;
			else if (s_ctrl->soc_info.index == 1 && s_ctrl->cci_i2c_master == 1)  //solvang front camera
				g_fcam_chipid = s_ctrl->sensordata->slave_info.sensor_id;
		#endif

		if (s_ctrl->i2c_data.reg_bank_lock_settings.is_settings_valid) {
			rc = cam_sensor_apply_settings(s_ctrl, 0,
				CAM_SENSOR_PACKET_OPCODE_SENSOR_REG_BANK_LOCK);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR, "REG_bank lock failed");
				cam_sensor_power_down(s_ctrl);
				goto free_power_settings;
			}
			rc = delete_request(&(s_ctrl->i2c_data.reg_bank_lock_settings));
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"failed while deleting REG_bank lock settings");
				cam_sensor_power_down(s_ctrl);
				goto free_power_settings;
			}
		}

		rc = cam_sensor_power_down(s_ctrl);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "fail in Sensor Power Down");
			goto free_power_settings;
		}
		/*
		 * Set probe succeeded flag to 1 so that no other camera shall
		 * probed on this slot
		 */
		s_ctrl->is_probe_succeed = 1;
		s_ctrl->sensor_state = CAM_SENSOR_INIT;
	}
		break;
	case CAM_ACQUIRE_DEV: {
		struct cam_sensor_acquire_dev sensor_acq_dev;
		struct cam_create_dev_hdl bridge_params;

		if ((s_ctrl->is_probe_succeed == 0) ||
			(s_ctrl->sensor_state != CAM_SENSOR_INIT)) {
			CAM_WARN(CAM_SENSOR,
				"Not in right state to aquire %d",
				s_ctrl->sensor_state);
			rc = -EINVAL;
			goto release_mutex;
		}

		if (s_ctrl->bridge_intf.device_hdl != -1) {
			CAM_ERR(CAM_SENSOR, "Device is already acquired");
			rc = -EINVAL;
			goto release_mutex;
		}
		rc = copy_from_user(&sensor_acq_dev,
			u64_to_user_ptr(cmd->handle),
			sizeof(sensor_acq_dev));
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Failed Copying from user");
			goto release_mutex;
		}

		bridge_params.session_hdl = sensor_acq_dev.session_handle;
		bridge_params.ops = &s_ctrl->bridge_intf.ops;
		bridge_params.v4l2_sub_dev_flag = 0;
		bridge_params.media_entity_flag = 0;
		bridge_params.priv = s_ctrl;
		bridge_params.dev_id = CAM_SENSOR;

		sensor_acq_dev.device_handle =
			cam_create_device_hdl(&bridge_params);
		if (sensor_acq_dev.device_handle <= 0) {
			rc = -EFAULT;
			CAM_ERR(CAM_SENSOR, "Can not create device handle");
			goto release_mutex;
		}
		s_ctrl->bridge_intf.device_hdl = sensor_acq_dev.device_handle;
		s_ctrl->bridge_intf.session_hdl = sensor_acq_dev.session_handle;

		CAM_DBG(CAM_SENSOR, "Device Handle: %d",
			sensor_acq_dev.device_handle);
		if (copy_to_user(u64_to_user_ptr(cmd->handle),
			&sensor_acq_dev,
			sizeof(struct cam_sensor_acquire_dev))) {
			CAM_ERR(CAM_SENSOR, "Failed Copy to User");
			rc = -EFAULT;
			goto release_mutex;
		}

		rc = cam_sensor_power_up(s_ctrl);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Sensor Power up failed");
			goto release_mutex;
		}

		s_ctrl->sensor_state = CAM_SENSOR_ACQUIRE;
		s_ctrl->last_flush_req = 0;
		CAM_INFO(CAM_SENSOR,
			"CAM_ACQUIRE_DEV Success, sensor_id:0x%x,sensor_slave_addr:0x%x",
			s_ctrl->sensordata->slave_info.sensor_id,
			s_ctrl->sensordata->slave_info.sensor_slave_addr);
	}
		break;
	case CAM_RELEASE_DEV: {
		if ((s_ctrl->sensor_state == CAM_SENSOR_INIT) ||
			(s_ctrl->sensor_state == CAM_SENSOR_START)) {
			rc = -EINVAL;
			CAM_WARN(CAM_SENSOR,
			"Not in right state to release : %d",
			s_ctrl->sensor_state);
			goto release_mutex;
		}

		if (s_ctrl->bridge_intf.link_hdl != -1) {
			CAM_ERR(CAM_SENSOR,
				"Device [%d] still active on link 0x%x",
				s_ctrl->sensor_state,
				s_ctrl->bridge_intf.link_hdl);
			rc = -EAGAIN;
			goto release_mutex;
		}

		rc = cam_sensor_power_down(s_ctrl);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Sensor Power Down failed");
			goto release_mutex;
		}

		cam_sensor_release_per_frame_resource(s_ctrl);
		cam_sensor_release_stream_rsc(s_ctrl);
		if (s_ctrl->bridge_intf.device_hdl == -1) {
			CAM_ERR(CAM_SENSOR,
				"Invalid Handles: link hdl: %d device hdl: %d",
				s_ctrl->bridge_intf.device_hdl,
				s_ctrl->bridge_intf.link_hdl);
			rc = -EINVAL;
			goto release_mutex;
		}
		rc = cam_destroy_device_hdl(s_ctrl->bridge_intf.device_hdl);
		if (rc < 0)
			CAM_ERR(CAM_SENSOR,
				"failed in destroying the device hdl");
		s_ctrl->bridge_intf.device_hdl = -1;
		s_ctrl->bridge_intf.link_hdl = -1;
		s_ctrl->bridge_intf.session_hdl = -1;

		s_ctrl->sensor_state = CAM_SENSOR_INIT;
		CAM_INFO(CAM_SENSOR,
			"CAM_RELEASE_DEV Success, sensor_id:0x%x,sensor_slave_addr:0x%x",
			s_ctrl->sensordata->slave_info.sensor_id,
			s_ctrl->sensordata->slave_info.sensor_slave_addr);
		s_ctrl->streamon_count = 0;
		s_ctrl->streamoff_count = 0;
		s_ctrl->last_flush_req = 0;
	}
		break;
	case CAM_QUERY_CAP: {
		struct  cam_sensor_query_cap sensor_cap;

		cam_sensor_query_cap(s_ctrl, &sensor_cap);
		if (copy_to_user(u64_to_user_ptr(cmd->handle),
			&sensor_cap, sizeof(struct  cam_sensor_query_cap))) {
			CAM_ERR(CAM_SENSOR, "Failed Copy to User");
			rc = -EFAULT;
			goto release_mutex;
		}
		break;
	}
	case CAM_START_DEV: {
		struct cam_req_mgr_timer_notify timer;
		if ((s_ctrl->sensor_state == CAM_SENSOR_INIT) ||
			(s_ctrl->sensor_state == CAM_SENSOR_START)) {
			rc = -EINVAL;
			CAM_WARN(CAM_SENSOR,
			"Not in right state to start : %d",
			s_ctrl->sensor_state);
			goto release_mutex;
		}

		if (s_ctrl->i2c_data.streamon_settings.is_settings_valid &&
			(s_ctrl->i2c_data.streamon_settings.request_id == 0)) {
			rc = cam_sensor_apply_settings(s_ctrl, 0,
				CAM_SENSOR_PACKET_OPCODE_SENSOR_STREAMON);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"cannot apply streamon settings");
				goto release_mutex;
			}
		}
		s_ctrl->sensor_state = CAM_SENSOR_START;

		cam_sensor_thermal_start(s_ctrl);

		if (s_ctrl->bridge_intf.crm_cb &&
			s_ctrl->bridge_intf.crm_cb->notify_timer) {
			timer.link_hdl = s_ctrl->bridge_intf.link_hdl;
			timer.dev_hdl = s_ctrl->bridge_intf.device_hdl;
			timer.state = true;
			rc = s_ctrl->bridge_intf.crm_cb->notify_timer(&timer);
			if (rc) {
				CAM_ERR(CAM_SENSOR,
					"Enable CRM SOF freeze timer failed rc: %d",
					rc);
				goto release_mutex;
			}
		}

		CAM_INFO(CAM_SENSOR,
			"CAM_START_DEV Success, sensor_id:0x%x,sensor_slave_addr:0x%x",
			s_ctrl->sensordata->slave_info.sensor_id,
			s_ctrl->sensordata->slave_info.sensor_slave_addr);
	}
		break;
	case CAM_STOP_DEV: {
		if (s_ctrl->sensor_state != CAM_SENSOR_START) {
			rc = -EINVAL;
			CAM_WARN(CAM_SENSOR,
			"Not in right state to stop : %d",
			s_ctrl->sensor_state);
			goto release_mutex;
		}

		if (s_ctrl->i2c_data.streamoff_settings.is_settings_valid &&
			(s_ctrl->i2c_data.streamoff_settings.request_id == 0)) {
			rc = cam_sensor_apply_settings(s_ctrl, 0,
				CAM_SENSOR_PACKET_OPCODE_SENSOR_STREAMOFF);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
				"cannot apply streamoff settings");
			}
		}

		cam_sensor_release_per_frame_resource(s_ctrl);
		s_ctrl->last_flush_req = 0;
		s_ctrl->sensor_state = CAM_SENSOR_ACQUIRE;

		cam_sensor_thermal_stop(s_ctrl);

		CAM_INFO(CAM_SENSOR,
			"CAM_STOP_DEV Success, sensor_id:0x%x,sensor_slave_addr:0x%x",
			s_ctrl->sensordata->slave_info.sensor_id,
			s_ctrl->sensordata->slave_info.sensor_slave_addr);
	}
		break;
	case CAM_CONFIG_DEV: {
		rc = cam_sensor_i2c_pkt_parse(s_ctrl, arg);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Failed i2c pkt parse: %d", rc);
			goto release_mutex;
		}
		if (s_ctrl->i2c_data.init_settings.is_settings_valid &&
			(s_ctrl->i2c_data.init_settings.request_id == 0)) {

			pkt_opcode =
				CAM_SENSOR_PACKET_OPCODE_SENSOR_INITIAL_CONFIG;
			rc = cam_sensor_apply_settings(s_ctrl, 0,
				pkt_opcode);

			if ((rc == -EAGAIN) &&
			(s_ctrl->io_master_info.master_type == CCI_MASTER)) {
				/* If CCI hardware is resetting we need to wait
				 * for sometime before reapply
				 */
				CAM_WARN(CAM_SENSOR,
					"Reapplying the Init settings due to cci hw reset");
				usleep_range(1000, 1010);
				rc = cam_sensor_apply_settings(s_ctrl, 0,
					pkt_opcode);
			}
			s_ctrl->i2c_data.init_settings.request_id = -1;

			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"cannot apply init settings rc= %d",
					rc);
				delete_request(&s_ctrl->i2c_data.init_settings);
				goto release_mutex;
			}
			rc = delete_request(&s_ctrl->i2c_data.init_settings);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"Fail in deleting the Init settings");
				goto release_mutex;
			}
		}

		if (s_ctrl->i2c_data.config_settings.is_settings_valid &&
			(s_ctrl->i2c_data.config_settings.request_id == 0)) {
			rc = cam_sensor_apply_settings(s_ctrl, 0,
				CAM_SENSOR_PACKET_OPCODE_SENSOR_CONFIG);

			s_ctrl->i2c_data.config_settings.request_id = -1;

			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"cannot apply config settings");
				delete_request(
					&s_ctrl->i2c_data.config_settings);
				goto release_mutex;
			}
			rc = delete_request(&s_ctrl->i2c_data.config_settings);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"Fail in deleting the config settings");
				goto release_mutex;
			}
			s_ctrl->sensor_state = CAM_SENSOR_CONFIG;
		}

		if (s_ctrl->i2c_data.read_settings.is_settings_valid) {
			rc = cam_sensor_i2c_read_data(
				&s_ctrl->i2c_data.read_settings,
				&s_ctrl->io_master_info);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR, "cannot read data: %d", rc);
				delete_request(&s_ctrl->i2c_data.read_settings);
				goto release_mutex;
			}
			rc = delete_request(
				&s_ctrl->i2c_data.read_settings);
			if (rc < 0) {
				CAM_ERR(CAM_SENSOR,
					"Fail in deleting the read settings");
				goto release_mutex;
			}
		}
	}
		break;
#if CAM_SYSFS_DEBUG_ENABLE
  case CAM_SENSOR_CCI_CMD: {
		if ((s_ctrl->is_probe_succeed == 0) ||
			(s_ctrl->sensor_state != CAM_SENSOR_ACQUIRE)) {
			CAM_WARN(CAM_SENSOR,
				"Not in right state to aquire %s state: %d",
				s_ctrl->device_name, s_ctrl->sensor_state);
			rc = -EINVAL;
			goto release_mutex;
		}

		rc = cam_sensor_cci_handle(s_ctrl, cmd);
		if (rc < 0) {
			CAM_ERR(CAM_SENSOR, "Failed cci handle");
			goto release_mutex;
		}
	}
		break;
#endif
	default:
		CAM_ERR(CAM_SENSOR, "Invalid Opcode: %d", cmd->op_code);
		rc = -EINVAL;
		goto release_mutex;
	}

release_mutex:
	mutex_unlock(&(s_ctrl->cam_sensor_mutex));
	mutex_lock(&(s_ctrl->read_buf_lock));
	cam_sensor_util_release_read_buf(&(s_ctrl->read_buf_list));
	mutex_unlock(&(s_ctrl->read_buf_lock));
	return rc;

free_power_settings:
	kfree(power_info->power_setting);
	kfree(power_info->power_down_setting);
	power_info->power_setting = NULL;
	power_info->power_down_setting = NULL;
	power_info->power_down_setting_size = 0;
	power_info->power_setting_size = 0;
	mutex_unlock(&(s_ctrl->cam_sensor_mutex));
	return rc;
}

int cam_sensor_publish_dev_info(struct cam_req_mgr_device_info *info)
{
	int rc = 0;
	struct cam_sensor_ctrl_t *s_ctrl = NULL;

	if (!info)
		return -EINVAL;

	s_ctrl = (struct cam_sensor_ctrl_t *)
		cam_get_device_priv(info->dev_hdl);

	if (!s_ctrl) {
		CAM_ERR(CAM_SENSOR, "Device data is NULL");
		return -EINVAL;
	}

	info->dev_id = CAM_REQ_MGR_DEVICE_SENSOR;
	strscpy(info->name, CAM_SENSOR_NAME, sizeof(info->name));
	if (s_ctrl->pipeline_delay >= 1 && s_ctrl->pipeline_delay <= 3)
		info->p_delay = s_ctrl->pipeline_delay;
	else
		info->p_delay = 2;
	info->trigger = CAM_TRIGGER_POINT_SOF;

	return rc;
}

int cam_sensor_establish_link(struct cam_req_mgr_core_dev_link_setup *link)
{
	struct cam_sensor_ctrl_t *s_ctrl = NULL;

	if (!link)
		return -EINVAL;

	s_ctrl = (struct cam_sensor_ctrl_t *)
		cam_get_device_priv(link->dev_hdl);
	if (!s_ctrl) {
		CAM_ERR(CAM_SENSOR, "Device data is NULL");
		return -EINVAL;
	}

	mutex_lock(&s_ctrl->cam_sensor_mutex);
	if (link->link_enable) {
		s_ctrl->bridge_intf.link_hdl = link->link_hdl;
		s_ctrl->bridge_intf.crm_cb = link->crm_cb;
	} else {
		s_ctrl->bridge_intf.link_hdl = -1;
		s_ctrl->bridge_intf.crm_cb = NULL;
	}
	mutex_unlock(&s_ctrl->cam_sensor_mutex);

	return 0;
}

int cam_sensor_power(struct v4l2_subdev *sd, int on)
{
	struct cam_sensor_ctrl_t *s_ctrl = v4l2_get_subdevdata(sd);

	mutex_lock(&(s_ctrl->cam_sensor_mutex));
	if (!on && s_ctrl->sensor_state == CAM_SENSOR_START) {
		cam_sensor_power_down(s_ctrl);
		s_ctrl->sensor_state = CAM_SENSOR_ACQUIRE;
	}
	mutex_unlock(&(s_ctrl->cam_sensor_mutex));

	return 0;
}

int cam_sensor_power_up(struct cam_sensor_ctrl_t *s_ctrl)
{
	int rc;
	struct cam_sensor_power_ctrl_t *power_info;
	struct cam_camera_slave_info *slave_info;
	struct cam_hw_soc_info *soc_info =
		&s_ctrl->soc_info;

	if (!s_ctrl) {
		CAM_ERR(CAM_SENSOR, "failed: %pK", s_ctrl);
		return -EINVAL;
	}

	power_info = &s_ctrl->sensordata->power_info;
	slave_info = &(s_ctrl->sensordata->slave_info);

	if (!power_info || !slave_info) {
		CAM_ERR(CAM_SENSOR, "failed: %pK %pK", power_info, slave_info);
		return -EINVAL;
	}

	if (s_ctrl->bob_pwm_switch) {
		rc = cam_sensor_bob_pwm_mode_switch(soc_info,
			s_ctrl->bob_reg_index, true);
		if (rc) {
			CAM_WARN(CAM_SENSOR,
			"BoB PWM setup failed rc: %d", rc);
			rc = 0;
		}
	}

	rc = cam_sensor_core_power_up(power_info, soc_info);
	if (rc < 0) {
		CAM_ERR(CAM_SENSOR, "power up the core is failed:%d", rc);
		return rc;
	}

	rc = camera_io_init(&(s_ctrl->io_master_info));
	if (rc < 0) {
		CAM_ERR(CAM_SENSOR, "cci_init failed: rc: %d", rc);
		goto cci_failure;
	}

	return rc;
cci_failure:
	if (cam_sensor_util_power_down(power_info, soc_info))
		CAM_ERR(CAM_SENSOR, "power down failure");

	return rc;

}

int cam_sensor_power_down(struct cam_sensor_ctrl_t *s_ctrl)
{
	struct cam_sensor_power_ctrl_t *power_info;
	struct cam_hw_soc_info *soc_info;
	int rc = 0;

	if (!s_ctrl) {
		CAM_ERR(CAM_SENSOR, "failed: s_ctrl %pK", s_ctrl);
		return -EINVAL;
	}

	power_info = &s_ctrl->sensordata->power_info;
	soc_info = &s_ctrl->soc_info;

	if (!power_info) {
		CAM_ERR(CAM_SENSOR, "failed: power_info %pK", power_info);
		return -EINVAL;
	}
	rc = cam_sensor_util_power_down(power_info, soc_info);
	if (rc < 0) {
		CAM_ERR(CAM_SENSOR, "power down the core is failed:%d", rc);
		return rc;
	}

	if (s_ctrl->bob_pwm_switch) {
		rc = cam_sensor_bob_pwm_mode_switch(soc_info,
			s_ctrl->bob_reg_index, false);
		if (rc) {
			CAM_WARN(CAM_SENSOR,
				"BoB PWM setup failed rc: %d", rc);
			rc = 0;
		}
	}

	camera_io_release(&(s_ctrl->io_master_info));

	return rc;
}

int cam_sensor_apply_settings(struct cam_sensor_ctrl_t *s_ctrl,
	uint64_t req_id, enum cam_sensor_packet_opcodes opcode)
{
	int rc = 0, offset, i;
	uint64_t top = 0, del_req_id = 0;
	struct i2c_settings_array *i2c_set = NULL;
	struct i2c_settings_list *i2c_list;

	if (req_id == 0) {
		switch (opcode) {
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_STREAMON: {
			i2c_set = &s_ctrl->i2c_data.streamon_settings;
			break;
		}
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_INITIAL_CONFIG: {
			i2c_set = &s_ctrl->i2c_data.init_settings;
			break;
		}
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_CONFIG: {
			i2c_set = &s_ctrl->i2c_data.config_settings;
			break;
		}
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_STREAMOFF: {
			i2c_set = &s_ctrl->i2c_data.streamoff_settings;
			break;
		}
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_REG_BANK_UNLOCK: {
			i2c_set = &s_ctrl->i2c_data.reg_bank_unlock_settings;
			break;
		}
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_REG_BANK_LOCK: {
			i2c_set = &s_ctrl->i2c_data.reg_bank_lock_settings;
			break;
		}
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_UPDATE:
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_FRAME_SKIP_UPDATE:
		case CAM_SENSOR_PACKET_OPCODE_SENSOR_PROBE:
		default:
			return 0;
		}
		if (i2c_set->is_settings_valid == 1) {
			list_for_each_entry(i2c_list,
				&(i2c_set->list_head), list) {
				rc = cam_sensor_i2c_modes_util(
					&(s_ctrl->io_master_info),
					i2c_list);
				if (rc < 0) {
					CAM_ERR(CAM_SENSOR,
						"Failed to apply settings: %d",
						rc);
					return rc;
				}
			}
		}
	} else if (req_id > 0) {
		offset = req_id % MAX_PER_FRAME_ARRAY;

		if (opcode == CAM_SENSOR_PACKET_OPCODE_SENSOR_FRAME_SKIP_UPDATE)
			i2c_set = s_ctrl->i2c_data.frame_skip;
		else
			i2c_set = s_ctrl->i2c_data.per_frame;

		if (i2c_set[offset].is_settings_valid == 1 &&
			i2c_set[offset].request_id == req_id) {
			list_for_each_entry(i2c_list,
				&(i2c_set[offset].list_head), list) {
				rc = cam_sensor_i2c_modes_util(
					&(s_ctrl->io_master_info),
					i2c_list);
				if (rc < 0) {
					CAM_ERR(CAM_SENSOR,
						"Failed to apply settings: %d",
						rc);
					return rc;
				}
			}
			CAM_DBG(CAM_SENSOR, "applied req_id: %llu", req_id);
		} else {
			CAM_DBG(CAM_SENSOR,
				"Invalid/NOP request to apply: %lld", req_id);
		}

		/* Change the logic dynamically */
		for (i = 0; i < MAX_PER_FRAME_ARRAY; i++) {
			if ((req_id >=
				i2c_set[i].request_id) &&
				(top <
				i2c_set[i].request_id) &&
				(i2c_set[i].is_settings_valid
					== 1)) {
				del_req_id = top;
				top = i2c_set[i].request_id;
			}
		}

		if (top < req_id) {
			if ((((top % MAX_PER_FRAME_ARRAY) - (req_id %
				MAX_PER_FRAME_ARRAY)) >= BATCH_SIZE_MAX) ||
				(((top % MAX_PER_FRAME_ARRAY) - (req_id %
				MAX_PER_FRAME_ARRAY)) <= -BATCH_SIZE_MAX))
				del_req_id = req_id;
		}

		if (!del_req_id)
			return rc;

		CAM_DBG(CAM_SENSOR, "top: %llu, del_req_id:%llu",
			top, del_req_id);

		for (i = 0; i < MAX_PER_FRAME_ARRAY; i++) {
			if ((del_req_id >
				 i2c_set[i].request_id) && (
				 i2c_set[i].is_settings_valid
					== 1)) {
				i2c_set[i].request_id = 0;
				rc = delete_request(
					&(i2c_set[i]));
				if (rc < 0)
					CAM_ERR(CAM_SENSOR,
						"Delete request Fail:%lld rc:%d",
						del_req_id, rc);
			}
		}
	}

	return rc;
}

int32_t cam_sensor_apply_request(struct cam_req_mgr_apply_request *apply)
{
	int32_t rc = 0;
	struct cam_sensor_ctrl_t *s_ctrl = NULL;
	enum cam_sensor_packet_opcodes opcode =
		CAM_SENSOR_PACKET_OPCODE_SENSOR_UPDATE;

	if (!apply)
		return -EINVAL;

	s_ctrl = (struct cam_sensor_ctrl_t *)
		cam_get_device_priv(apply->dev_hdl);
	if (!s_ctrl) {
		CAM_ERR(CAM_SENSOR, "Device data is NULL");
		return -EINVAL;
	}

	CAM_DBG(CAM_REQ, " Sensor[%d] update req id: %lld",
		s_ctrl->soc_info.index, apply->request_id);
	trace_cam_apply_req("Sensor", apply->request_id);
	mutex_lock(&(s_ctrl->cam_sensor_mutex));
	rc = cam_sensor_apply_settings(s_ctrl, apply->request_id,
		opcode);
	mutex_unlock(&(s_ctrl->cam_sensor_mutex));
	return rc;
}

int32_t cam_sensor_notify_frame_skip(struct cam_req_mgr_apply_request *apply)
{
	int32_t rc = 0;
	struct cam_sensor_ctrl_t *s_ctrl = NULL;
	enum cam_sensor_packet_opcodes opcode =
		CAM_SENSOR_PACKET_OPCODE_SENSOR_FRAME_SKIP_UPDATE;

	if (!apply)
		return -EINVAL;

	s_ctrl = (struct cam_sensor_ctrl_t *)
		cam_get_device_priv(apply->dev_hdl);
	if (!s_ctrl) {
		CAM_ERR(CAM_SENSOR, "Device data is NULL");
		return -EINVAL;
	}

	CAM_DBG(CAM_REQ, " Sensor[%d] handle frame skip for req id: %lld",
		s_ctrl->soc_info.index, apply->request_id);
	trace_cam_notify_frame_skip("Sensor", apply->request_id);
	mutex_lock(&(s_ctrl->cam_sensor_mutex));
	rc = cam_sensor_apply_settings(s_ctrl, apply->request_id,
		opcode);
	mutex_unlock(&(s_ctrl->cam_sensor_mutex));
	return rc;
}

int32_t cam_sensor_flush_request(struct cam_req_mgr_flush_request *flush_req)
{
	int32_t rc = 0, i;
	uint32_t cancel_req_id_found = 0;
	struct cam_sensor_ctrl_t *s_ctrl = NULL;
	struct i2c_settings_array *i2c_set = NULL;

	if (!flush_req)
		return -EINVAL;

	s_ctrl = (struct cam_sensor_ctrl_t *)
		cam_get_device_priv(flush_req->dev_hdl);
	if (!s_ctrl) {
		CAM_ERR(CAM_SENSOR, "Device data is NULL");
		return -EINVAL;
	}

	mutex_lock(&(s_ctrl->cam_sensor_mutex));
	if ((s_ctrl->sensor_state != CAM_SENSOR_START) &&
		(s_ctrl->sensor_state != CAM_SENSOR_CONFIG)) {
		mutex_unlock(&(s_ctrl->cam_sensor_mutex));
		return rc;
	}

	if (s_ctrl->i2c_data.per_frame == NULL) {
		CAM_ERR(CAM_SENSOR, "i2c frame data is NULL");
		mutex_unlock(&(s_ctrl->cam_sensor_mutex));
		return -EINVAL;
	}

	if (s_ctrl->i2c_data.frame_skip == NULL) {
		CAM_ERR(CAM_SENSOR, "i2c not ready data is NULL");
		mutex_unlock(&(s_ctrl->cam_sensor_mutex));
		return -EINVAL;
	}

	if (flush_req->type == CAM_REQ_MGR_FLUSH_TYPE_ALL) {
		s_ctrl->last_flush_req = flush_req->req_id;
		CAM_DBG(CAM_SENSOR, "last reqest to flush is %lld",
			flush_req->req_id);
	}

	for (i = 0; i < MAX_PER_FRAME_ARRAY; i++) {
		i2c_set = &(s_ctrl->i2c_data.per_frame[i]);

		if ((flush_req->type == CAM_REQ_MGR_FLUSH_TYPE_CANCEL_REQ)
				&& (i2c_set->request_id != flush_req->req_id))
			continue;

		if (i2c_set->is_settings_valid == 1) {
			rc = delete_request(i2c_set);
			if (rc < 0)
				CAM_ERR(CAM_SENSOR,
					"delete request: %lld rc: %d",
					i2c_set->request_id, rc);

			if (flush_req->type ==
				CAM_REQ_MGR_FLUSH_TYPE_CANCEL_REQ) {
				cancel_req_id_found = 1;
				break;
			}
		}
	}

	for (i = 0; i < MAX_PER_FRAME_ARRAY; i++) {
		i2c_set = &(s_ctrl->i2c_data.frame_skip[i]);

		if ((flush_req->type == CAM_REQ_MGR_FLUSH_TYPE_CANCEL_REQ)
				&& (i2c_set->request_id != flush_req->req_id))
			continue;

		if (i2c_set->is_settings_valid == 1) {
			rc = delete_request(i2c_set);
			if (rc < 0)
				CAM_ERR(CAM_SENSOR,
					"delete request for not ready packet: %lld rc: %d",
					i2c_set->request_id, rc);

			if (flush_req->type ==
				CAM_REQ_MGR_FLUSH_TYPE_CANCEL_REQ) {
				cancel_req_id_found = 1;
				break;
			}
		}
	}

	if (flush_req->type == CAM_REQ_MGR_FLUSH_TYPE_CANCEL_REQ &&
		!cancel_req_id_found)
		CAM_DBG(CAM_SENSOR,
			"Flush request id:%lld not found in the pending list",
			flush_req->req_id);
	mutex_unlock(&(s_ctrl->cam_sensor_mutex));
	return rc;
}
