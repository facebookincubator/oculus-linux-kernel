// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 */

#define pr_fmt(fmt)	"[drm:%s:%d] " fmt, __func__, __LINE__
#include <linux/kobject.h>
#include <linux/workqueue.h>
#include "sde_dbg.h"
#include "sde_connector.h"
#include "sde_encoder.h"
#include "dsi_display.h"

/*
 * Total time spent in suspend: CLOCK_BOOTTIME - CLOCK_MONOTONIC. The two reads are not
 * atomic, so MONOTONIC advancing between them can push the result below zero.
 * ktime_mono_to_any() would read the offset atomically but is not in the GKI symbol list.
 */
static s64 _sde_telemetry_suspend_ms(void)
{
	s64 boot_ns = ktime_get_boottime_ns();

	return max_t(s64, 0, div_s64(boot_ns - ktime_get_ns(), NSEC_PER_MSEC));
}

/*
 * The display and panel stamps are written only when their stage runs, and the panel is
 * powered on only on a full power-up (e.g. after SSR), not on DOZE/ON mode switches.
 * Clearing them after each record keeps the next record from repeating stale values;
 * a zero tells the HAL that the stage did not run.
 */
static void _sde_telemetry_clear_display(struct dsi_display *display)
{
	if (display) {
		display->enable_send_ns = 0;
		display->enable_reply_ns = 0;
		display->post_enable_send_ns = 0;
		display->post_enable_reply_ns = 0;
		if (display->panel) {
			display->panel->power_on_start_ns = 0;
			display->panel->power_on_end_ns = 0;
			display->panel->power_on_rc = 0;
		}
	}
}

/*
 * Sends the collected data to the displayhandoffhal_service.
 * The record is broadcast on the connector as a uevent.
 */
static void _sde_connector_telemetry_send(struct drm_connector *connector)
{
	struct sde_connector *c_conn;
	struct sde_telemetry_record *rec;
	struct dsi_display *display;
	char activation_val[160];
	char verify_val[96];
	char panel_val[160];
	char *envp[] = { activation_val, verify_val, panel_val, NULL };
	u32 seq;

	c_conn = to_sde_connector(connector);
	if (atomic_read(&c_conn->telemetry.telemetry_enabled) == SDE_TELEMETRY_DISABLE)
		return;
	rec = &c_conn->telemetry_packet;
	if (c_conn->telemetry.suspend_ms >= 0) {
		s64 suspended_ms = _sde_telemetry_suspend_ms() - c_conn->telemetry.suspend_ms;
		c_conn->telemetry.suspend_ms = -1;
		/* the timer and the record timestamps do not advance in suspend */
		if (suspended_ms > SDE_TELEMETRY_SUSPEND_THRESHOLD_MS &&
				(!rec->activation_ok || !rec->verify_ok || !rec->verify_tx_ok)) {
			sde_connector_telemetry_reset(connector);
			return;
		}
	}
	/* stops the verification timer */
	atomic_set(&c_conn->telemetry.verification_tx, SDE_TELEMETRY_VERIFICATION_IDLE);
	mutex_lock(&c_conn->lock);
	seq = ++c_conn->telemetry.activation_seq;
	/* collect display and panel metrics */
	display = _sde_connector_get_display(c_conn);
	if (display && display->panel) {
		rec->panel_start_ns = display->panel->power_on_start_ns;
		rec->panel_end_ns = display->panel->power_on_end_ns;
		rec->panel_ok = (display->panel->power_on_rc == 0);
		rec->enable_send_ns = display->enable_send_ns;
		rec->enable_reply_ns = display->enable_reply_ns;
		rec->post_enable_send_ns = display->post_enable_send_ns;
		rec->post_enable_reply_ns = display->post_enable_reply_ns;
	}
	_sde_telemetry_clear_display(display);

	/* prepares the message */
	scnprintf(activation_val, sizeof(activation_val),
			"DISPLAY_ACTIVATION=%u,%d,%lld,%lld,%lld,%d,%d,%d",
			seq, connector->base.id, rec->request_on_ns, rec->start_ns, rec->start_ns2,
			rec->activation_ok, (int)rec->cur_fps, (int)rec->fps);

	scnprintf(verify_val, sizeof(verify_val), "DISPLAY_ACTIVATION_VERIFY=%lld,%lld,%d,%lld,%d",
			rec->verify_start_ns, rec->verify_end_ns, rec->verify_ok,
			rec->verify_tx_ns, rec->verify_tx_ok);

	scnprintf(panel_val, sizeof(panel_val), "DISPLAY_ACTIVATION_PANEL=%lld,%lld,%lld,%lld,%lld,%lld,%d",
			rec->panel_start_ns, rec->panel_end_ns,
			rec->enable_send_ns, rec->enable_reply_ns,
			rec->post_enable_send_ns, rec->post_enable_reply_ns,
			rec->panel_ok);
	mutex_unlock(&c_conn->lock);
	/* sending */
	kobject_uevent_env(&c_conn->sysfs_dev->kobj, KOBJ_CHANGE, envp);

	/* cleanup */
	mutex_lock(&c_conn->lock);
	c_conn->telemetry.start_verification = SDE_TELEMETRY_VERIFICATION_DISABLE;
	memset(rec, 0, sizeof(struct sde_telemetry_record));
	mutex_unlock(&c_conn->lock);
}

void sde_connector_telemetry_reset(struct drm_connector *connector)
{
	struct sde_connector *c_conn = to_sde_connector(connector);

	/* stops the verification timer */
	atomic_set(&c_conn->telemetry.verification_tx, SDE_TELEMETRY_VERIFICATION_IDLE);
	c_conn->telemetry.suspend_ms = -1;
	_sde_telemetry_clear_display(_sde_connector_get_display(c_conn));
	mutex_lock(&c_conn->lock);
	c_conn->telemetry.start_verification = SDE_TELEMETRY_VERIFICATION_DISABLE;
	memset(&c_conn->telemetry_packet, 0, sizeof(struct sde_telemetry_record));
	mutex_unlock(&c_conn->lock);
}

/*
 * The timer starts when the display is successfully activated
 * and stops when the first frame is displayed or on error
 */
static void _sde_start_verification_timer(struct sde_connector *c_conn)
{
	int state = atomic_xchg(&c_conn->telemetry.verification_tx, SDE_TELEMETRY_VERIFICATION_ACTIVE);
	if (state == SDE_TELEMETRY_VERIFICATION_IDLE) {
		c_conn->telemetry.suspend_ms = _sde_telemetry_suspend_ms();
		mod_delayed_work(system_wq, &c_conn->telemetry.verification_tx_work,
			msecs_to_jiffies(SDE_TELEMETRY_VERIFICATION_TX_TIMEOUT_MS));
	}
}

void sde_connector_telemetry_arm_activation(struct sde_connector *c_conn)
{
	bool activation_done = false;
	if (atomic_read(&c_conn->telemetry.telemetry_enabled) == SDE_TELEMETRY_DISABLE)
		return;
	c_conn->telemetry_packet.start_ns2 = ktime_get_ns();
	if (c_conn->lp_mode == SDE_MODE_DPMS_ON && c_conn->telemetry_packet.request_on_ns == 0) {
		u32 fps = 0;
		struct dsi_display *display = _sde_connector_get_display(c_conn);
		if (display && display->panel && display->panel->cur_mode) {
			fps = display->panel->cur_mode->timing.refresh_rate;
		}
		SDE_DEBUG("arm_activation: start_verification=%d; fps = %d\n",
						c_conn->telemetry.start_verification, fps);

		mutex_lock(&c_conn->lock);
		/* Allow handling the SLEEP->WAKE sequence in DOZE mode */
		if (fps != 1) {
			c_conn->telemetry.start_verification =
				SDE_TELEMETRY_VERIFICATION_ENABLE_S1|SDE_TELEMETRY_VERIFICATION_ENABLE_S2;
		} else {
			c_conn->telemetry.start_verification |= SDE_TELEMETRY_VERIFICATION_ENABLE_S2;
		}
		activation_done = (c_conn->telemetry.start_verification == SDE_TELEMETRY_VERIFICATION_ENABLED);
		mutex_unlock(&c_conn->lock);
	} else {
		mutex_lock(&c_conn->lock);
		if (c_conn->telemetry.start_verification & SDE_TELEMETRY_VERIFICATION_ENABLE_S1) {
			/* check is request_on_ns valid */
			int64_t latency = c_conn->telemetry_packet.start_ns - c_conn->telemetry_packet.request_on_ns;
			if (latency > SDE_TELEMETRY_REQUEST_ON_MAX_LATENCY_MS*1000000) {
				c_conn->telemetry_packet.request_on_ns = 0;
				c_conn->telemetry.start_verification = SDE_TELEMETRY_VERIFICATION_DISABLE;
			}
		}
		c_conn->telemetry.start_verification |= SDE_TELEMETRY_VERIFICATION_ENABLE_S2;
		activation_done = (c_conn->telemetry.start_verification == SDE_TELEMETRY_VERIFICATION_ENABLED);
		mutex_unlock(&c_conn->lock);
	}
	if (activation_done) {
		c_conn->telemetry_packet.activation_ok = true;
		_sde_start_verification_timer(c_conn);
	}
}

/*
 * Timer callback. Fill verify_tx_xx on error condition.
 */
static void _sde_connector_verification_emit(struct work_struct *work)
{
	struct sde_connector *c_conn = container_of(to_delayed_work(work),
			struct sde_connector, telemetry.verification_tx_work);
	int state = atomic_xchg(&c_conn->telemetry.verification_tx, SDE_TELEMETRY_VERIFICATION_IDLE);
	if (state == SDE_TELEMETRY_VERIFICATION_IDLE)
		return;
	/* the FW sends no VSYNC once vblank is deregistered, so the frame's scan start stands in */
	if (c_conn->telemetry_packet.scan_start_ns && c_conn->encoder &&
			!to_sde_encoder_virt(c_conn->encoder)->vblank_enabled) {
		c_conn->telemetry_packet.verify_tx_ns = c_conn->telemetry_packet.scan_start_ns;
		c_conn->telemetry_packet.verify_tx_ok = true;
		if (c_conn->telemetry_packet.verify_ok == false) {
			c_conn->telemetry_packet.verify_start_ns = c_conn->telemetry_packet.scan_start_ns;
			c_conn->telemetry_packet.verify_end_ns = c_conn->telemetry_packet.scan_start_ns;
			c_conn->telemetry_packet.verify_ok = true;
		}
	}
	_sde_connector_telemetry_send(&c_conn->base);
}

void sde_connector_telemetry_init(struct sde_connector *c_conn)
{
	atomic_set(&c_conn->telemetry.telemetry_enabled, SDE_TELEMETRY_ENABLE);
	atomic_set(&c_conn->telemetry.verification_tx, SDE_TELEMETRY_VERIFICATION_IDLE);
	c_conn->telemetry.suspend_ms = -1;
	INIT_DELAYED_WORK(&c_conn->telemetry.verification_tx_work, _sde_connector_verification_emit);
}

void sde_connector_telemetry_deinit(struct sde_connector *c_conn)
{
	atomic_set(&c_conn->telemetry.telemetry_enabled, SDE_TELEMETRY_DISABLE);
	atomic_set(&c_conn->telemetry.verification_tx, SDE_TELEMETRY_VERIFICATION_IDLE);
	cancel_delayed_work_sync(&c_conn->telemetry.verification_tx_work);
}

void sde_connector_report_tx_done(struct drm_connector *connector)
{
	int state;
	struct sde_connector *c_conn;

	if (!connector)
		return;
	c_conn = to_sde_connector(connector);
	state = atomic_read(&c_conn->telemetry.verification_tx);
	if (state == SDE_TELEMETRY_VERIFICATION_IDLE)
		return;
	c_conn->telemetry_packet.verify_tx_ns = ktime_get_ns();
	if (state == SDE_TELEMETRY_VERIFICATION_ACTIVE)
		return;
	c_conn->telemetry_packet.verify_tx_ok = true;
	_sde_connector_telemetry_send(connector);
}

void sde_connector_report_scan_start(struct drm_connector *connector)
{
	struct sde_connector *c_conn;

	if (!connector)
		return;
	c_conn = to_sde_connector(connector);
	if (atomic_read(&c_conn->telemetry.verification_tx) == SDE_TELEMETRY_VERIFICATION_ACTIVE)
		c_conn->telemetry_packet.scan_start_ns = ktime_get_ns();
}

void sde_connector_report_on(struct drm_connector *connector, s64 request_on_ns, u32 cur_fps, u32 fps, int rc)
{
	struct sde_connector *c_conn;
	struct sde_telemetry_record *rec;

	if (!connector)
		return;
	c_conn = to_sde_connector(connector);
	if (atomic_read(&c_conn->telemetry.telemetry_enabled) == SDE_TELEMETRY_DISABLE)
		return;
	rec = &c_conn->telemetry_packet;
	rec->request_on_ns = request_on_ns;
	rec->cur_fps = cur_fps;
	rec->fps = fps;
	if (rc) {
		/* error condition */
		_sde_connector_telemetry_send(connector);
	} else {
		bool activation_done;
		mutex_lock(&c_conn->lock);
		c_conn->telemetry.start_verification |= SDE_TELEMETRY_VERIFICATION_ENABLE_S1;
		activation_done = (c_conn->telemetry.start_verification == SDE_TELEMETRY_VERIFICATION_ENABLED);
		mutex_unlock(&c_conn->lock);
		if (activation_done) {
			rec->activation_ok = true;
			_sde_start_verification_timer(c_conn);
		}
	}
}

void sde_connector_report_verification(struct drm_connector *connector, s64 wait_start_ns,
		s64 wait_end_ns, bool wait_ok)
{
	struct sde_connector *c_conn;
	struct sde_telemetry_record *rec;
	if (!connector)
		return;
	c_conn = to_sde_connector(connector);
	mutex_lock(&c_conn->lock);
	if (c_conn->telemetry.start_verification != SDE_TELEMETRY_VERIFICATION_ENABLED) {
		mutex_unlock(&c_conn->lock);
		return;
	}
	c_conn->telemetry.start_verification = SDE_TELEMETRY_VERIFICATION_DISABLE;
	mutex_unlock(&c_conn->lock);
	rec = &c_conn->telemetry_packet;
	rec->verify_start_ns = wait_start_ns;
	rec->verify_end_ns = wait_end_ns;
	rec->verify_ok = wait_ok;
	if (wait_ok) {
		/* starts vsync check */
		atomic_set(&c_conn->telemetry.verification_tx, SDE_TELEMETRY_VERIFICATION_TX_ACTIVE);
	}
	if (!wait_ok) {
		/* error condition */
		_sde_connector_telemetry_send(connector);
	}
}
