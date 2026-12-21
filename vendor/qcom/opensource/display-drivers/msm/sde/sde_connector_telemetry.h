/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 */

#ifndef _SDE_CONNECTOR_TELEMETRY_H_
#define _SDE_CONNECTOR_TELEMETRY_H_

#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/workqueue.h>

struct drm_connector;
struct sde_connector;

/**
 * enum sde_telemetry - Constant related to display telemetry
 */
enum sde_telemetry {
	SDE_TELEMETRY_DISABLE = 0,
	SDE_TELEMETRY_ENABLE = 1,
	SDE_TELEMETRY_VERIFICATION_IDLE = 0,
	SDE_TELEMETRY_VERIFICATION_ACTIVE = 1,
	SDE_TELEMETRY_VERIFICATION_TX_ACTIVE = 2,
	SDE_TELEMETRY_VERIFICATION_DISABLE = 0,
	SDE_TELEMETRY_VERIFICATION_ENABLE_S1 = 1,
	SDE_TELEMETRY_VERIFICATION_ENABLE_S2 = 2,
	SDE_TELEMETRY_VERIFICATION_ENABLED = 3,
	/* max wait from commit-done for the vsync event before the record is emitted anyway */
	SDE_TELEMETRY_VERIFICATION_TX_TIMEOUT_MS = 2000,
	/* request_on_ns older than this at the LP change belongs to an earlier power-on */
	SDE_TELEMETRY_REQUEST_ON_MAX_LATENCY_MS = 1000,
	/* suspend time during verification above which a failed record is dropped */
	SDE_TELEMETRY_SUSPEND_THRESHOLD_MS = 100
};

/**
 * struct sde_telemetry_record - one display telemetry record
 * All timestamps are CLOCK_MONOTONIC ns; 0 means that phase did not run.
 * Built and emitted at commit-done.
 */
struct sde_telemetry_record {
	s64 request_on_ns;
	s64 start_ns;
	s64 start_ns2;
	s64 verify_start_ns;
	s64 verify_end_ns;
	s64 verify_tx_ns;
	s64 scan_start_ns;
	uint32_t cur_fps;
	uint32_t fps;
	s64 panel_start_ns;
	s64 panel_end_ns;
	s64 enable_send_ns;
	s64 enable_reply_ns;
	s64 post_enable_send_ns;
	s64 post_enable_reply_ns;
	bool panel_ok;
	bool activation_ok;
	bool verify_ok;
	bool verify_tx_ok;
};

/**
 * struct sde_telemetry_state - per-connector telemetry control state
 * @telemetry_enabled: Flag - enabling/disabling telemetry
 * @activation_seq: Counter of display telemetry records published on this connector.
 * @start_verification: Allow starting of verification phase after display activation.
 * @verification_tx: 0 idle, 1 active; guards a single emit between the first VSYNC and the timeout.
 * @verification_tx_work: emits telemetry_packet on timeout
 * @suspend_ms: total suspend time in ms when the verification timer started; -1 when not running
 */
struct sde_telemetry_state {
	atomic_t telemetry_enabled;
	u32 activation_seq;
	u32 start_verification;
	atomic_t verification_tx;
	struct delayed_work verification_tx_work;
	s64 suspend_ms;
};

/**
 * sde_connector_telemetry_init - enable telemetry on a newly created connector
 * @c_conn: Pointer to sde connector
 */
void sde_connector_telemetry_init(struct sde_connector *c_conn);

/**
 * sde_connector_telemetry_deinit - disable telemetry and cancel a pending emit
 * @c_conn: Pointer to sde connector
 */
void sde_connector_telemetry_deinit(struct sde_connector *c_conn);

/**
 * sde_connector_telemetry_arm_activation - mark the activation phase on an LP mode change
 * @c_conn: Pointer to sde connector
 */
void sde_connector_telemetry_arm_activation(struct sde_connector *c_conn);

/**
 * sde_connector_telemetry_reset - stop the verification timer and drop the pending record
 * @connector: Pointer to drm connector object
 *
 * Nothing is emitted and activation_seq is not advanced.
 */
void sde_connector_telemetry_reset(struct drm_connector *connector);

/**
 * sde_connector_report_on - fill request_on_ns
 * @connector: Pointer to drm connector object
 * @cur_fps: Current frame rate
 * @fps: Requested frame rate
 * @request_on_ns: CLOCK_MONOTONIC ns at which the dsi receive the power-on request
 * @rc: error condition. rc = 0 means success
 *
 * Called on power-on event
 */
void sde_connector_report_on(struct drm_connector *connector, s64 request_on_ns,
		 uint32_t cur_fps, uint32_t fps, int rc);

/**
 * sde_connector_report_verification - emit a record if this connector has one pending
 * @connector: Pointer to drm connector object
 * @wait_start_ns: CLOCK_MONOTONIC ns at which the commit-done wait began
 * @wait_end_ns: CLOCK_MONOTONIC ns at which the commit-done wait returned
 * @wait_ok: whether the commit-done wait succeeded
 *
 * No-op unless a power-on was armed on the commit path.
 */
void sde_connector_report_verification(struct drm_connector *connector, s64 wait_start_ns,
		s64 wait_end_ns, bool wait_ok);

/**
 * sde_connector_report_tx_done - fill verify_tx(vsync first frame) on the pending record and emit it
 * @connector: Pointer to drm connector object
 *
 * No-op when verification_tx == SDE_VERIFICATION_TX_IDLE
 */
void sde_connector_report_tx_done(struct drm_connector *connector);

/**
 * sde_connector_report_scan_start - stamp FRAME_SCAN_START on the pending record
 * @connector: Pointer to drm connector object
 *
 * No-op unless verification_tx == SDE_TELEMETRY_VERIFICATION_ACTIVE
 */
void sde_connector_report_scan_start(struct drm_connector *connector);

#endif /* _SDE_CONNECTOR_TELEMETRY_H_ */
