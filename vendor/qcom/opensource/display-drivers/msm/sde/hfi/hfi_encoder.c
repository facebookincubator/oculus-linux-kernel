// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#define pr_fmt(fmt)	"[drm:%s:%d] " fmt, __func__, __LINE__

#include "hfi_encoder.h"
#include "hfi_connector.h"
#include "hfi_props.h"
#include "sde_crtc.h"
#include "sde_encoder_phys.h"
#include "hfi_crtc.h"
#include "hfi_kms.h"
#include "sde_kms.h"
#include "sde_connector.h"
#include "hfi_dbg.h"
#include <drm/drm_edid.h>

#include <linux/sched/clock.h>

static ktime_t hfi_enc_unpack_frame_event(void *payload, u32 *idx, struct sde_encoder_virt *sde_enc)
{
	u32 read = 0;
	u32 fps;
	u64 ts_high, ts_low;
	ktime_t ts = 0;
	u32 *data = payload;
	struct hfi_encoder *hfi_enc;
	struct drm_encoder *drm_enc;

	if (!payload) {
		return 0;
	}

	hfi_enc = to_hfi_encoder(sde_enc);
	if (!hfi_enc)
		return -EINVAL;

	drm_enc = &sde_enc->base;
	fps = sde_encoder_get_fps(drm_enc);

	ts_low =  data[read++];
	ts_high =  data[read++];
	atomic_set(&hfi_enc->hfi_frame_done_cnt, (u32) data[read++]);

	if (idx)
		*idx = data[read++];

	ts = (ts_high << 32);
	ts =  ts | (ts_low);

	/* convert into qtimer hw ticks & adjust */
	ts = (ts * 192) / (10 * 1000);
	ts = sde_encoder_event_timestamp_adjust(DRMID(drm_enc), fps, ts);

	SDE_EVT32(DRMID(drm_enc), atomic_read(&hfi_enc->hfi_commit_cnt),
			atomic_read(&hfi_enc->hfi_frame_done_cnt), ts);

	return ts;
}

static ktime_t hfi_enc_unpack_vsync_event(void *payload, u32 *idx, struct sde_encoder_virt *sde_enc)
{
	u32 read = 0;
	u32 fps;
	u64 ts_high, ts_low;
	ktime_t ts = 0;
	u32 *data = payload;
	u32 hw_vsync_count;
	struct hfi_encoder *hfi_enc;
	struct drm_encoder *drm_enc;

	if (!payload) {
		SDE_ERROR("No payload specified\n");
		return 0;
	}

	hfi_enc = to_hfi_encoder(sde_enc);
	if (!hfi_enc)
		return -EINVAL;

	drm_enc = &sde_enc->base;
	fps = sde_encoder_get_fps(drm_enc);

	ts_low =  data[read++];
	ts_high =  data[read++];

	hw_vsync_count = data[read++];
	if (idx)
		*idx = data[read++];

	ts = (ts_high << 32);
	ts =  ts | (ts_low);

	/* convert into qtimer hw ticks & adjust */
	ts = (ts * 192) / (10 * 1000);
	ts = sde_encoder_event_timestamp_adjust(DRMID(drm_enc), fps, ts);

	atomic_inc_return(&hfi_enc->hfi_vsync_cnt);
	hfi_enc->vblank_ts = ts;

	SDE_EVT32(DRMID(drm_enc), atomic_read(&hfi_enc->hfi_vsync_cnt), ts);

	return ts;
}

static void hfi_encoder_frame_event_callback(struct sde_encoder_virt *sde_enc,
		void *payload, u32 event)
{
	struct sde_kms *sde_kms = sde_encoder_get_kms(&sde_enc->base);
	struct hfi_encoder *hfi_enc = to_hfi_encoder(sde_enc);
	ktime_t ts = 0;
	unsigned long lock_flags;
	int new_cnt = -1;

	if (!sde_kms || !hfi_enc) {
		SDE_ERROR("invalid param: sde_kms %pK\n", sde_kms);
		return;
	}

	if (!sde_enc->cur_master) {
		SDE_ERROR("invalid param: sde_enc\n");
		return;
	}

	ts = hfi_enc_unpack_frame_event(payload, NULL, sde_enc);

	spin_lock_irqsave(&sde_enc->enc_spinlock, lock_flags);
	if (event & SDE_ENCODER_FRAME_EVENT_DONE || sde_encoder_in_clone_mode(&sde_enc->base))
		new_cnt = atomic_add_unless(&sde_enc->pending_commit_cnt, -1, 0);
	if ((event & SDE_ENCODER_FRAME_EVENT_SIGNAL_RETIRE_FENCE) && sde_enc->cur_master)
		atomic_add_unless(&sde_enc->cur_master->pending_retire_fence_cnt, -1, 0);
	if ((event & SDE_ENCODER_FRAME_EVENT_SIGNAL_RELEASE_FENCE) && sde_enc->cur_master)
		atomic_add_unless(&sde_enc->cur_master->pending_release_fence_cnt, -1, 0);
	spin_unlock_irqrestore(&sde_enc->enc_spinlock, lock_flags);

	SDE_EVT32(event, atomic_read(&sde_enc->pending_commit_cnt),
		&sde_enc->cur_master->pending_retire_fence_cnt,
		&sde_enc->cur_master->pending_release_fence_cnt);

	sde_enc->crtc_frame_event_cb_data.connector = sde_enc->cur_master->connector;

	if (sde_enc->crtc_frame_event_cb)
		sde_enc->crtc_frame_event_cb(&sde_enc->crtc_frame_event_cb_data, event, ts);

	/* if vsync is not enabled by client, increment local vsync counter on scan-start */
	if (!sde_enc->crtc_vblank_cb) {
		atomic_inc_return(&hfi_enc->hfi_vsync_cnt);
		hfi_enc->vblank_ts = ts;
		SDE_EVT32(atomic_read(&hfi_enc->hfi_vsync_cnt), ts);
	}

	wake_up_all(&hfi_enc->pending_kickoff_wq);
}

static void hfi_encoder_vblank_callback(struct hfi_encoder *hfi_enc, void *payload)
{
	struct sde_encoder_virt *sde_enc;
	ktime_t ts = 0;

	if (!hfi_enc || !payload)
		return;

	sde_enc = hfi_enc->sde_base;

	ts = hfi_enc_unpack_vsync_event(payload, NULL, sde_enc);

	if (sde_enc->crtc_vblank_cb)
		sde_enc->crtc_vblank_cb(sde_enc->crtc_vblank_cb_data, ts);
}

static void hfi_encoder_power_event_callback(struct hfi_encoder *hfi_enc, void *payload)
{
	struct sde_encoder_virt *sde_enc;
	struct hfi_display_power_event_data *payload_data;
	enum hfi_display_power_mode power_state;
	void (*power_event_cb)(void *, u32 event);
	struct sde_kms_frame_event_cb_data cb_data;

	if (!hfi_enc || !payload)
		return;

	/* Parse payload and only notify when entering idle power collapse. */
	payload_data = (struct hfi_display_power_event_data *)payload;
	power_state = payload_data->power_state;

	SDE_INFO("QIPL: hfi_encoder_power_event_callback power_state:%d\n", power_state);
	sde_enc = hfi_enc->sde_base;
	if (!sde_enc)
		return;

	/*
	 * Take power_event_lock to safely snapshot the callback pointer and
	 * its associated data. This prevents a race with
	 * sde_encoder_register_display_power_event_callback() which may clear
	 * crtc_power_event_cb (disable path) concurrently, causing a NULL
	 * dereference or use-after-free mem abort.
	 */
	mutex_lock(&sde_enc->power_event_lock);
	power_event_cb = sde_enc->crtc_power_event_cb;
	cb_data = sde_enc->crtc_power_event_cb_data;
	mutex_unlock(&sde_enc->power_event_lock);

	if (power_event_cb) {
		if (power_state == HFI_MODE_DPMS_OFF) {
			power_event_cb(&cb_data, SDE_POWER_EVENT_PRE_DISABLE);
			power_event_cb(&cb_data, SDE_POWER_EVENT_POST_DISABLE);
		} else if (power_state == HFI_MODE_DPMS_ON) {
			power_event_cb(&cb_data, SDE_POWER_EVENT_POST_ENABLE);
		}
	}
}

static void hfi_encoder_hw_recovery_callback(struct sde_encoder_virt *sde_enc, void *payload)
{
	struct drm_encoder *drm_enc;
	struct drm_connector *conn;
	bool recovery_events;

	if (!sde_enc)
		return;

	recovery_events = sde_encoder_recovery_events_enabled(&sde_enc->base);

	if (recovery_events) {
		drm_enc = &sde_enc->base;
		conn = sde_encoder_get_connector(drm_enc->dev, drm_enc);

		if (!conn) {
			SDE_ERROR("invalid connector\n");
			return;
		}

		sde_connector_event_notify(conn, DRM_EVENT_SDE_HW_RECOVERY,
				sizeof(uint8_t), SDE_RECOVERY_HARD_RESET);
	}
}

static int sde_encoder_update_pending_kickoff_cnt(struct sde_encoder_virt *sde_enc)
{
	struct sde_encoder_phys *phys_enc;

	if (!sde_enc || !sde_enc->cur_master) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	phys_enc = sde_enc->cur_master;
	atomic_add_unless(&phys_enc->pending_kickoff_cnt, -1, 0);

	return 0;
}

static int sde_encoder_update_pending_release_fence_cnt(struct sde_encoder_virt *sde_enc)
{
	struct sde_encoder_phys *phys_enc;

	if (!sde_enc || !sde_enc->cur_master) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	phys_enc = sde_enc->cur_master;
	atomic_inc(&phys_enc->pending_release_fence_cnt);

	return 0;
}

static void hfi_encoder_panel_dead_callback(struct sde_encoder_virt *sde_enc, void *payload)
{
	struct drm_connector *conn;
	struct drm_encoder *drm_enc;
	struct sde_connector *sde_conn;

	if (!sde_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	drm_enc = &sde_enc->base;
	conn = sde_encoder_get_connector(drm_enc->dev, drm_enc);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return;
	}

	sde_conn = to_sde_connector(conn);
	if (!sde_conn || !sde_conn->display) {
		SDE_ERROR("invalid sde_connector or display\n");
		return;
	}

	hfi_connector_report_panel_dead(sde_conn, false);
}

static void hfi_enc_hfi_prop_handler(u32 obj_id, u32 cmd_id,
		void *payload, u32 size, struct hfi_prop_listener *listener)
{
	struct hfi_encoder *hfi_enc;
	struct sde_encoder_virt *sde_enc;
	struct drm_connector *conn;
	struct drm_encoder *drm_enc;
	u32 event = 0;
	bool recovery_events;
	u32 *data = payload;

	if (!listener) {
		SDE_ERROR("invalid listener from FW for cmd_id %x obj_id %x size %d\n",
			cmd_id, obj_id, size);
		return;
	}

	hfi_enc = container_of(listener,
			struct hfi_encoder, hfi_cb_obj);
	if (!hfi_enc) {
		SDE_ERROR("invalid hfi encoder hfi_enc %pK\n", hfi_enc);
		return;
	}
	sde_enc = hfi_enc->sde_base;

	switch (cmd_id) {
	case HFI_COMMAND_DISPLAY_EVENT_FRAME_SCAN_START:
		if (sde_encoder_is_wb_display(&sde_enc->base) &&
			!sde_encoder_in_clone_mode(&sde_enc->base))
			break;
		drm_enc = &sde_enc->base;
		sde_connector_report_scan_start(sde_encoder_get_connector(drm_enc->dev, drm_enc));
		event = SDE_ENCODER_FRAME_EVENT_SIGNAL_RETIRE_FENCE |
			SDE_ENCODER_FRAME_EVENT_DONE;
		if (!hfi_enc->hw_events_state[MSM_ENC_TX_COMPLETE].state)
			event |= SDE_ENCODER_FRAME_EVENT_SIGNAL_RELEASE_FENCE;
		else
			sde_encoder_update_pending_release_fence_cnt(hfi_enc->sde_base);

		sde_encoder_update_pending_kickoff_cnt(hfi_enc->sde_base);
		hfi_encoder_frame_event_callback(hfi_enc->sde_base,
				payload, event);
		break;
	case HFI_COMMAND_DISPLAY_EVENT_FRAME_SCAN_COMPLETE:
		event = SDE_ENCODER_FRAME_EVENT_SIGNAL_RELEASE_FENCE;
		if (sde_encoder_is_wb_display(&sde_enc->base)) {
			event |= SDE_ENCODER_FRAME_EVENT_DONE |
				SDE_ENCODER_FRAME_EVENT_SIGNAL_RETIRE_FENCE;
			sde_encoder_update_pending_kickoff_cnt(hfi_enc->sde_base);
		}

		hfi_encoder_frame_event_callback(hfi_enc->sde_base,
				payload, event);
		break;
	case HFI_COMMAND_DISPLAY_EVENT_FRAME_CAPTURE_COMPLETE:
		event = SDE_ENCODER_FRAME_EVENT_SIGNAL_RETIRE_FENCE |
			SDE_ENCODER_FRAME_EVENT_CWB_DONE;
		sde_encoder_update_pending_kickoff_cnt(hfi_enc->sde_base);
		hfi_encoder_frame_event_callback(hfi_enc->sde_base,
				payload, event);
		break;
	case HFI_COMMAND_DISPLAY_EVENT_VSYNC:
		hfi_encoder_vblank_callback(hfi_enc, payload);
		/* VSYNC is not a guarantee that the frame is on-screen — it is the trigger that starts
			the process of the frame becoming visible. But its most proximate.
			The sequence is SCAN START->SCAN_COMPLETE->VSYNC */
		drm_enc = &sde_enc->base;
		conn = sde_encoder_get_connector(drm_enc->dev, drm_enc);
		sde_connector_report_tx_done(conn);
		break;
	case HFI_COMMAND_DISPLAY_EVENT_HW_RECOVERY:
		hfi_encoder_hw_recovery_callback(sde_enc, payload);
		break;
	case HFI_COMMAND_DISPLAY_EVENT_PANEL_DEAD:
		hfi_encoder_panel_dead_callback(sde_enc, payload);
		break;
	case HFI_COMMAND_DEBUG_PANIC_EVENT:
		recovery_events = sde_encoder_recovery_events_enabled(&sde_enc->base);

		drm_enc = &sde_enc->base;
		conn = sde_encoder_get_connector(drm_enc->dev, drm_enc);
		if (!conn) {
			SDE_ERROR("invalid connector\n");
			return;
		}

		if (sde_conn_get_display_obj_id(conn) != (u32) data[0]) {
			SDE_ERROR("invalid display id\n");
			return;
		}

		if (recovery_events) {
			SDE_DBG_DUMP(SDE_DBG_BUILT_IN_ALL);
			sde_connector_event_notify(conn, DRM_EVENT_SDE_HW_RECOVERY,
				sizeof(uint8_t), SDE_RECOVERY_CAPTURE);
		} else {
			event = (u32) data[1];
			if (HFI_DEBUG_EVENT_UNDERRUN & event) {
				SDE_DBG_CTRL("stop_ftrace");
				SDE_DBG_CTRL("panic_underrun");
			} else {
				SDE_DBG_DUMP(0x0, "panic");
			}
		}
		break;
	case HFI_COMMAND_DISPLAY_EVENT_POWER:
		hfi_encoder_power_event_callback(hfi_enc, payload);
		break;
	case HFI_COMMAND_DISPLAY_EVENT_REGISTER:
	case HFI_COMMAND_DISPLAY_EVENT_DEREGISTER:
		break;
	default:
		SDE_ERROR("invalid hfi command 0x%x\n", cmd_id);
	}
}

static int _hfi_enc_hw_event_set_buff(struct sde_encoder_virt *enc, u32 payload,
		bool enable, bool defer_to_commit)
{
	struct drm_connector *conn;
	struct hfi_encoder *hfi_enc = to_hfi_encoder(enc);
	struct hfi_kms *hfi_kms = to_hfi_kms(sde_encoder_get_kms(&enc->base));
	struct hfi_cmdbuf_t *cmd_buf;
	u32 cmd, display_id = 0;
	int ret = 0;

	if (!hfi_enc || !hfi_kms) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	conn = sde_encoder_get_connector(enc->base.dev, &enc->base);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	display_id = sde_conn_get_display_obj_id(conn);
	if (defer_to_commit) {
		cmd_buf = hfi_kms_get_cmd_buf(hfi_kms, display_id, HFI_CMDBUF_TYPE_ATOMIC_COMMIT);
	} else {
		cmd_buf = hfi_adapter_get_cmd_buf(&hfi_kms->hfi_client,
				display_id, HFI_CMDBUF_TYPE_DISPLAY_INFO_BLOCKING);
	}

	if (!cmd_buf) {
		SDE_ERROR("enc:%d failed to get cmd buf in events enable:%d for display:%d\n",
				enc->base.base.id, enable, display_id);
		return -EINVAL;
	}

	cmd = enable ? HFI_COMMAND_DISPLAY_EVENT_REGISTER : HFI_COMMAND_DISPLAY_EVENT_DEREGISTER;
	ret = hfi_adapter_add_get_property(&hfi_kms->hfi_client, cmd_buf, cmd, display_id,
			HFI_PAYLOAD_TYPE_U32, &payload, sizeof(payload), &hfi_enc->hfi_cb_obj,
			HFI_HOST_FLAGS_NON_DISCARDABLE);
	if (ret) {
		SDE_ERROR("failed to update event: 0x%x\n", payload);
		return ret;
	}

	SDE_DEBUG("sending events enable:%d for display:%d\n", enable, display_id);
	if (!defer_to_commit) {
		ret = hfi_adapter_set_cmd_buf(&hfi_kms->hfi_client, cmd_buf);
		SDE_EVT32(enc->base.base.id, display_id, cmd, ret, SDE_EVTLOG_FUNC_CASE1);
		if (ret) {
			SDE_ERROR("failed to send event register command\n");
			return ret;
		}
	}

	return 0;
}

static int _hfi_enc_register_hw_event(struct sde_encoder_virt *enc,
		u32 event, bool enable, bool defer_to_commit)
{
	int ret = 0;

	switch (event) {
	case MSM_ENC_COMMIT_DONE:
		ret = _hfi_enc_hw_event_set_buff(enc, HFI_EVENT_FRAME_SCAN_START,
			enable, defer_to_commit);
		break;
	case MSM_ENC_TX_COMPLETE:
		ret = _hfi_enc_hw_event_set_buff(enc, HFI_EVENT_FRAME_SCAN_COMPLETE,
			enable, defer_to_commit);
		break;
	case MSM_ENC_CAPTURE_COMPLETE:
		ret = _hfi_enc_hw_event_set_buff(enc, HFI_EVENT_FRAME_CAPTURE_COMPLETE,
			enable, defer_to_commit);
		break;
	case MSM_ENC_VBLANK:
		ret = _hfi_enc_hw_event_set_buff(enc, HFI_EVENT_VSYNC,
				enable, defer_to_commit);
		break;
	case MSM_ENC_HW_RECOVERY:
		_hfi_enc_hw_event_set_buff(enc, HFI_EVENT_HW_RECOVERY,
				enable, defer_to_commit);
		break;
	case MSM_ENC_DISPLAY_POWER:
		_hfi_enc_hw_event_set_buff(enc, HFI_EVENT_DISPLAY_POWER,
				enable, defer_to_commit);
		break;
	case MSM_ENC_PANEL_DEAD:
		_hfi_enc_hw_event_set_buff(enc, HFI_EVENT_PANEL_DEAD,
				enable, defer_to_commit);
		break;
	default:
		SDE_ERROR("invalid sde event %d\n", event);
		return -EINVAL;
	}

	return ret;
}

static int hfi_enc_register_pwr_event(struct sde_encoder_virt *enc, bool enable)
{
	int ret = 0;

	ret = _hfi_enc_register_hw_event(enc, MSM_ENC_DISPLAY_POWER, enable, false);
	if (ret)
		SDE_ERROR("failed to register for idle-pc power event\n");

	return ret;
}

static int hfi_enc_set_panic_events(struct sde_encoder_virt *enc, bool enable)
{
	struct hfi_encoder *hfi_enc = to_hfi_encoder(enc);
	struct hfi_kms *hfi_kms = to_hfi_kms(sde_encoder_get_kms(&enc->base));
	struct sde_encoder_virt *sde_enc = hfi_enc->sde_base;
	struct hfi_cmdbuf_t *cmd_buf;
	struct drm_connector *conn;
	struct drm_encoder *drm_enc;
	u32 payload[3];
	u32 disp_id;
	int ret;

	if (!enc || !hfi_enc || !hfi_kms) {
		SDE_ERROR("invalid params\n");
		return -EINVAL;
	}

	drm_enc = &sde_enc->base;
	if (!sde_encoder_is_primary_display(drm_enc))
		return 0;

	cmd_buf = hfi_adapter_get_cmd_buf(&hfi_kms->hfi_client,
		MSM_DRV_HFI_ID, HFI_CMDBUF_TYPE_GET_DEBUG_DATA);
	if (!cmd_buf) {
		SDE_ERROR("failed to get hfi command buffer\n");
		return -EINVAL;
	}

	conn = sde_encoder_get_connector(drm_enc->dev, drm_enc);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	disp_id = sde_conn_get_display_obj_id(conn);

	payload[0] = disp_id;
	payload[1] = (HFI_DEBUG_EVENT_UNDERRUN | HFI_DEBUG_EVENT_HW_RESET |
				HFI_DEBUG_EVENT_PP_TIMEOUT);
	if (enable)
		payload[2] = HFI_TRUE;
	else
		payload[2] = HFI_FALSE;

	ret = hfi_adapter_add_get_property(&hfi_kms->hfi_client, cmd_buf,
			HFI_COMMAND_DEBUG_PANIC_SUBSCRIBE,
			MSM_DRV_HFI_ID, HFI_PAYLOAD_TYPE_U32_ARRAY, &payload,
			sizeof(payload), &hfi_enc->hfi_cb_obj, HFI_HOST_FLAGS_NONE);
	if (ret) {
		SDE_ERROR("panic subscribe command failed\n");
		return ret;
	}

	SDE_EVT32(drm_enc->base.id, MSM_DRV_HFI_ID, HFI_COMMAND_DEBUG_PANIC_SUBSCRIBE, ret);
	ret = hfi_adapter_set_cmd_buf(&hfi_kms->hfi_client, cmd_buf);
	if (ret) {
		SDE_ERROR("failed to send panic subscribe command\n");
		return ret;
	}

	return ret;
}

void hfi_enc_wake_pending_waiters(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct hfi_encoder *hfi_enc;

	if (!drm_enc)
		return;

	sde_enc = to_sde_encoder_virt(drm_enc);
	hfi_enc = to_hfi_encoder(sde_enc);
	if (!hfi_enc)
		return;

	SDE_EVT32(DRMID(drm_enc));
	wake_up_all(&hfi_enc->pending_kickoff_wq);
}

static int hfi_encoder_helper_wait_for_event(struct hfi_encoder *hfi_enc,
		struct sde_encoder_wait_info *info, u32 event)
{
	int rc = 0;
	s64 timeout_ms = info->timeout_ms;
	s64 wait_time_jiffies = msecs_to_jiffies(timeout_ms);
	ktime_t cur_ktime;
	ktime_t exp_ktime = ktime_add_ms(ktime_get(), timeout_ms);
	u32 curr_atomic_cnt = atomic_read(info->atomic_cnt);
	bool ssr_bail = false;
	struct hfi_kms *hfi_kms;
	struct sde_kms *sde_kms;
	struct sde_encoder_virt *sde_enc = hfi_enc->sde_base;

	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	hfi_kms = to_hfi_kms(sde_kms);
	if (!hfi_kms) {
		SDE_ERROR("failed to get hfi_kms\n");
		return -EINVAL;
	}

	do {
		/* wake on SSR too, else the check below costs a full timeout first */
		rc = wait_event_timeout(*(info->wq),
				atomic_read(info->atomic_cnt) == info->count_check ||
				atomic_read(&hfi_kms->ssr_in_progress),
				wait_time_jiffies);
		cur_ktime = ktime_get();

		SDE_EVT32(rc, ktime_to_ms(cur_ktime), timeout_ms, event,
				atomic_read(info->atomic_cnt), info->count_check);

		/* Make an early exit if the condition is already satisfied */
		if ((atomic_read(info->atomic_cnt) <= info->count_check) &&
			(info->count_check < curr_atomic_cnt)) {
			rc = true;
			break;
		}
		if (atomic_read(&hfi_kms->ssr_in_progress)) {
			SDE_ERROR("ssr in progress, return timeout\n");
			/* the SSR wakeup is not the frame landing; report failure */
			rc = 0;
			ssr_bail = true;
			break;
		}
	} while ((atomic_read(info->atomic_cnt) != info->count_check) &&
				(rc == 0) &&
				(ktime_compare_safe(exp_ktime, cur_ktime) > 0));

	/*
	 * A frame event that never arrives is the earliest sign the DCP has gone
	 * quiet - these start failing seconds into a wedge, long before the next
	 * blocking command exposes it. Bailing out because an SSR is already
	 * running says nothing about the DCP, so it is not reported.
	 */
	if (!ssr_bail)
		hfi_adapter_note_event_result(&hfi_kms->hfi_client, rc == 0);

	return rc;
}

static void sde_encoder_set_atomic_cnt(struct sde_encoder_wait_info *wait_info,
		struct sde_encoder_virt *sde_enc, struct sde_encoder_phys *phys_enc)
{
	if (sde_encoder_is_wb_display(&sde_enc->base))
		wait_info->atomic_cnt = &sde_enc->pending_commit_cnt;
	else
		wait_info->atomic_cnt = &phys_enc->pending_release_fence_cnt;
}

static int _hfi_enc_wait_for_commit_done(struct hfi_encoder *hfi_enc)
{
	int ret;
	struct sde_encoder_wait_info wait_info = {0};
	struct sde_encoder_virt *sde_enc;
	u32 event;
	int entry_cnt;
	struct drm_encoder *drm_enc;

	sde_enc = hfi_enc->sde_base;

	wait_info.wq = &hfi_enc->pending_kickoff_wq;
	wait_info.atomic_cnt = &sde_enc->pending_commit_cnt;

	/* wait for this commit only; an absolute wait never recovers from a bias */
	entry_cnt = atomic_read(&sde_enc->pending_commit_cnt);
	wait_info.count_check = entry_cnt > 0 ? entry_cnt - 1 : 0;

	drm_enc = &sde_enc->base;
	wait_info.timeout_ms =
			sde_encoder_helper_get_kickoff_timeout_ms(drm_enc);

	ret = hfi_encoder_helper_wait_for_event(hfi_enc, &wait_info, HFI_EVENT_FRAME_SCAN_START);
	if (ret <= 0) {
		event = SDE_ENCODER_FRAME_EVENT_ERROR |
			SDE_ENCODER_FRAME_EVENT_SIGNAL_RETIRE_FENCE |
			SDE_ENCODER_FRAME_EVENT_SIGNAL_RELEASE_FENCE;

		hfi_encoder_frame_event_callback(hfi_enc->sde_base, NULL, event);
	}
	return ret;
}

static int _hfi_enc_wait_for_tx_complete(struct hfi_encoder *hfi_enc)
{
	int ret;
	struct sde_encoder_wait_info wait_info = {0};
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys_enc;
	enum hfi_display_event_id event;
	struct drm_encoder *drm_enc;
	sde_enc = hfi_enc->sde_base;
	phys_enc = sde_enc->cur_master;

	if (!phys_enc)
		return 1;

	if (sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_VIDEO_MODE))
		return 1;

	drm_enc = &sde_enc->base;

	wait_info.wq = &hfi_enc->pending_kickoff_wq;
	sde_encoder_set_atomic_cnt(&wait_info, sde_enc, phys_enc);
	wait_info.timeout_ms = sde_encoder_helper_get_kickoff_timeout_ms(drm_enc);

	event = sde_encoder_in_clone_mode(&sde_enc->base) ? HFI_EVENT_FRAME_CAPTURE_COMPLETE :
				HFI_EVENT_FRAME_SCAN_COMPLETE;
	ret = hfi_encoder_helper_wait_for_event(hfi_enc, &wait_info, event);

	return ret;
}

static int hfi_enc_wait_for_event(struct sde_encoder_virt *enc, u32 event)
{
	int (*fn_wait)(struct hfi_encoder *hfi_enc) = NULL;
	int ret = 0;
	struct hfi_encoder *hfi_enc = to_hfi_encoder(enc);

	switch (event) {
	case MSM_ENC_COMMIT_DONE:
		fn_wait = _hfi_enc_wait_for_commit_done;
		break;
	case MSM_ENC_TX_COMPLETE:
		fn_wait = _hfi_enc_wait_for_tx_complete;
		break;
	default:
		SDE_ERROR("unknown wait event %d\n", event);
		return -EINVAL;
	}

	if (fn_wait)
		ret = fn_wait(hfi_enc);

	return ret;
}

static int hfi_enc_enable_hw_event(struct sde_encoder_virt *enc, u32 event, bool enable)
{
	int ret = 0;
	struct hfi_encoder *hfi_enc = to_hfi_encoder(enc);

	if (!hfi_enc || event >= MSM_ENC_EVENT_MAX)
		return -EINVAL;

	if (event == MSM_ENC_VBLANK || event == MSM_ENC_COMMIT_DONE ||
			event == MSM_ENC_HW_RECOVERY || event == MSM_ENC_TX_COMPLETE ||
			event == MSM_ENC_CAPTURE_COMPLETE) {
		ret = _hfi_enc_register_hw_event(enc, event, enable, false);
		if (ret) {
			SDE_ERROR("failed to send event register ret:%d\n", ret);
			return ret;
		}

		hfi_enc->hw_events_state[event].state = enable;
		hfi_enc->hw_events_state[event].pending = false;
	} else if (hfi_enc->hw_events_state[event].state != enable) {
		hfi_enc->hw_events_state[event].state = enable;
		hfi_enc->hw_events_state[event].pending = true;
	}

	return ret;
}

static int hfi_enc_register_panel_dead_event(struct sde_encoder_virt *enc, bool enable)
{
	int ret = 0;
	struct hfi_encoder *hfi_enc = to_hfi_encoder(enc);

	if (!hfi_enc)
		return -EINVAL;

	ret = _hfi_enc_register_hw_event(enc, MSM_ENC_PANEL_DEAD, enable, false);
	if (ret)
		SDE_ERROR("failed to register panel dead event ret:%d\n", ret);

	return ret;
}

static int hfi_enc_kickoff(struct sde_encoder_virt *enc, bool cfg_changed)
{
	int ret;
	u32 display_id;
	struct hfi_encoder *hfi_enc;
	struct hfi_cmdbuf_t *cmd_buf;
	struct drm_connector *conn;
	struct sde_kms *sde_kms;
	struct hfi_kms *hfi_kms;
	u32 scan_id_prop[3] = {0,};
	u32 num_props = 1;
	u64 cur_timestamp_hw, local_clock_ts;

	if (!enc)
		return -EINVAL;

	sde_kms = sde_encoder_get_kms(&enc->base);
	hfi_kms = to_hfi_kms(sde_kms);
	if (!hfi_kms) {
		SDE_ERROR("failed to get hfi_kms\n");
		return -EINVAL;
	}

	hfi_enc = to_hfi_encoder(enc);
	conn = sde_encoder_get_connector(enc->base.dev, &enc->base);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	display_id = sde_conn_get_display_obj_id(conn);
	cmd_buf = hfi_kms_get_cmd_buf(hfi_kms, display_id, HFI_CMDBUF_TYPE_ATOMIC_COMMIT);
	if (!cmd_buf) {
		SDE_ERROR("failed to find command buf for display_id:%d\n", display_id);
		return -EINVAL;
	}

	scan_id_prop[0] = num_props;
	scan_id_prop[1] = HFI_PROPERTY_DISPLAY_SCAN_SEQUENCE_ID;
	scan_id_prop[2] = atomic_inc_return(&hfi_enc->hfi_commit_cnt);

	ret = hfi_adapter_add_set_property(cmd_buf->ctx,
			cmd_buf,
			HFI_COMMAND_DISPLAY_SET_PROPERTY,
			display_id,
			HFI_PAYLOAD_TYPE_U32_ARRAY,
			&scan_id_prop,
			sizeof(scan_id_prop),
			HFI_HOST_FLAGS_NON_DISCARDABLE);
	if (ret) {
		SDE_ERROR("failed to send scan id hfi property\n");
		return ret;
	}

	/* convert from arch_timer ticks to qtimer hw ticks (192MHz) and adjust to microseconds */
	cur_timestamp_hw = DIV_ROUND_UP(arch_timer_read_counter() * 1000 * 10, 192);
	local_clock_ts = local_clock();

	SDE_EVT32(atomic_read(&hfi_enc->hfi_commit_cnt), cur_timestamp_hw >> 32, cur_timestamp_hw,
			local_clock_ts >> 32, local_clock_ts);

	return ret;
}

static int _hfi_enc_send_display_ctrl_cmd(struct sde_encoder_virt *enc, bool enable)
{
	struct hfi_kms *hfi_kms;
	struct hfi_encoder *hfi_enc;
	struct sde_kms *kms = NULL;
	struct drm_connector *conn;
	struct sde_connector *sde_conn;
	struct hfi_connector *hfi_conn;
	struct hfi_cmdbuf_t *cmd_buf;
	u32 display_id, hfi_cmd;
	int ret = 0;
	u32 flags = 0;

	if (!enc)
		return -EINVAL;

	hfi_enc = to_hfi_encoder(enc);
	kms = sde_encoder_get_kms(&enc->base);
	if (!kms) {
		SDE_ERROR("failed to get sde_kms\n");
		return -EINVAL;
	}

	hfi_kms = to_hfi_kms(kms);

	conn = sde_encoder_get_connector(enc->base.dev, &enc->base);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	sde_conn = to_sde_connector(conn);
	hfi_conn = sde_conn->hfi_conn;
	display_id = sde_conn_get_display_obj_id(conn);
	cmd_buf = hfi_kms_get_cmd_buf(hfi_kms, display_id, HFI_CMDBUF_TYPE_ATOMIC_COMMIT);
	if (!cmd_buf) {
		SDE_ERROR("failed to get valid command buffer\n");
		return -EINVAL;
	}

	hfi_cmd = enable ? HFI_COMMAND_DISPLAY_ENABLE : HFI_COMMAND_DISPLAY_DISABLE;
	flags = HFI_HOST_FLAGS_NON_DISCARDABLE;
	if (sde_conn->reproj_conn)
		ret = hfi_conn_send_lsr_display_ctrl_cmd(hfi_kms, hfi_conn, cmd_buf,
				&flags, enable);

	ret = hfi_adapter_add_set_property(&hfi_kms->hfi_client, cmd_buf, hfi_cmd, display_id,
			HFI_PAYLOAD_TYPE_NONE, NULL, 0, flags);

	return ret;
}

#if IS_ENABLED(CONFIG_QTI_HFI_CORE) && IS_ENABLED(CONFIG_QTI_HW_FENCE)
bool sde_encoder_check_hfi_hw_fence_support(struct sde_encoder_virt *enc)
{
	struct sde_kms *sde_kms;
	struct hfi_kms *hfi_kms;
	struct sde_mdss_cfg *catalog;
	struct hfi_hwfence_data *hfi_hw_fence_data;

	if (!enc) {
		SDE_ERROR("invalid encoder\n");
		return false;
	}

	/* Get the KMS structure from the encoder */
	sde_kms = sde_encoder_get_kms(&enc->base);
	if (!sde_kms) {
		SDE_ERROR("failed to get sde_kms\n");
		return false;
	}

	/* Fetch the catalog struct from KMS */
	catalog = sde_kms->catalog;
	if (!catalog) {
		SDE_ERROR("catalog is NULL\n");
		return false;
	}

	/* Get hfi_kms and check hw_fence_handle */
	hfi_kms = to_hfi_kms(sde_kms);
	if (!hfi_kms) {
		SDE_ERROR("failed to get hfi_kms\n");
		return false;
	}

	hfi_hw_fence_data = hfi_kms->hfi_hw_fence_data;
	if (!hfi_hw_fence_data || !hfi_hw_fence_data->hw_fence_handle) {
		SDE_DEBUG("hfi hw_fence_handle is NULL\n");
		return false;
	}

	/* Check for lsr_hw_fence_rev and soccp_ph */
	if ((catalog->hw_fence_rev || catalog->lsr_hw_fence_rev) && catalog->soccp_ph) {
		SDE_DEBUG("DCP HW Fence support available. lsr_hw_fence_rev=0x%x, soccp_ph=%u\n",
			 catalog->lsr_hw_fence_rev, catalog->soccp_ph);
		return true;
	}

	return false;
}
#endif

int hfi_set_power_vote(bool enable)
{
	int ret = -EINVAL;

#if IS_ENABLED(CONFIG_QTI_HW_FENCE)
	ret = synx_enable_resources(SYNX_CLIENT_HW_FENCE_DCP0_CTX0, SYNX_RESOURCE_SOCCP, enable);
	if (ret)
		SDE_ERROR("failed to %s hfi hw fence resources\n", enable ? "enable" : "disable");
#endif

	return ret;
}

/*
 * _hfi_enc_send_idle_timer_ctrl - control the DCP's autonomous idle timer.
 *
 * The DCP runs an internal idle timer (dcp_idle_timer_restore/restart in fw).
 * On idle-exit it can race the panel scan-start IRQ and wedge the commit, which
 * the DCP reports as "dcp-err: Timed out waiting for scan-start" and the host
 * sees as MSM_ENC_COMMIT_DONE / FRAME_SCAN_START timeouts. Sending
 * HFI_BLOCK_TIMER prevents the DCP idle timer from expiring. @ctrl is one of
 * enum hfi_display_idle_timer_control. Sent as an immediate (blocking) U32
 * SET-property, modeled on _hfi_enc_hw_event_set_buff().
 */
static int _hfi_enc_send_idle_timer_ctrl(struct sde_encoder_virt *enc,
		enum hfi_display_idle_timer_control ctrl)
{
	struct drm_connector *conn;
	struct hfi_encoder *hfi_enc = to_hfi_encoder(enc);
	struct hfi_kms *hfi_kms = to_hfi_kms(sde_encoder_get_kms(&enc->base));
	struct hfi_cmdbuf_t *cmd_buf;
	u32 payload = ctrl;
	u32 display_id = 0;
	int ret = 0;

	if (!hfi_enc || !hfi_kms) {
		SDE_ERROR("invalid hfi enc/kms\n");
		return -EINVAL;
	}

	conn = sde_encoder_get_connector(enc->base.dev, &enc->base);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	display_id = sde_conn_get_display_obj_id(conn);
	cmd_buf = hfi_adapter_get_cmd_buf(&hfi_kms->hfi_client, display_id,
			HFI_CMDBUF_TYPE_DISPLAY_INFO_BLOCKING);
	if (!cmd_buf) {
		SDE_ERROR("enc:%d failed to get cmd buf for idle timer ctrl, display:%d\n",
				enc->base.base.id, display_id);
		return -EINVAL;
	}

	ret = hfi_adapter_add_set_property(&hfi_kms->hfi_client, cmd_buf,
			HFI_COMMAND_DISPLAY_IDLE_TIMER_CONTROL, display_id,
			HFI_PAYLOAD_TYPE_U32, &payload, sizeof(payload),
			HFI_HOST_FLAGS_NON_DISCARDABLE);
	if (ret) {
		SDE_ERROR("failed to add idle timer ctrl prop:%d\n", ctrl);
		return ret;
	}

	ret = hfi_adapter_set_cmd_buf(&hfi_kms->hfi_client, cmd_buf);
	SDE_EVT32(enc->base.base.id, display_id,
			HFI_COMMAND_DISPLAY_IDLE_TIMER_CONTROL, ctrl, ret,
			SDE_EVTLOG_FUNC_CASE1);
	if (ret) {
		SDE_ERROR("failed to send idle timer ctrl command\n");
		return ret;
	}

	SDE_DEBUG("sent idle timer ctrl:%d for display:%d\n", ctrl, display_id);
	return 0;
}

static int hfi_enc_encoder_enable(struct sde_encoder_virt *enc)
{
	int ret;

	if (!enc) {
		SDE_ERROR("invalid params\n");
		return -EINVAL;
	}

	ret = hfi_enc_set_panic_events(enc, true);
	if (ret) {
		SDE_ERROR("failed to send debug-init command\n");
		return ret;
	}

	/* Skip commit done events for clone mode encoders */
	if (!sde_encoder_in_clone_mode(&enc->base)) {
		ret = hfi_enc_enable_hw_event(enc, MSM_ENC_COMMIT_DONE, true);
		if (ret) {
			SDE_ERROR("failed to send commit wait command\n");
			return ret;
		}
	}

	/*
	 * Block the DCP's autonomous idle timer for command-mode panels to avoid
	 * the idle-exit vs scan-start race that wedges mdp_commit (see
	 * _hfi_enc_send_idle_timer_ctrl). Best-effort: log and continue on error.
	 */
	if (sde_encoder_check_curr_mode(&enc->base, MSM_DISPLAY_CMD_MODE) &&
			!sde_encoder_in_clone_mode(&enc->base) &&
			!sde_encoder_is_wb_display(&enc->base)) {
		ret = _hfi_enc_send_idle_timer_ctrl(enc, HFI_BLOCK_TIMER);
		if (ret)
			SDE_ERROR("failed to block DCP idle timer\n");
	}

	if ((sde_encoder_check_curr_mode(&enc->base, MSM_DISPLAY_CMD_MODE)) ||
			sde_encoder_is_wb_display(&enc->base)) {
		if (sde_encoder_in_clone_mode(&enc->base)) {
			/* For CWB: Register for frame capture complete */
			ret = hfi_enc_enable_hw_event(enc, MSM_ENC_CAPTURE_COMPLETE, true);
			if (ret) {
				SDE_ERROR("failed to send capture complete command\n");
				return ret;
			}
		} else {
			/* For regular WB: Register for TX complete */
			ret = hfi_enc_enable_hw_event(enc, MSM_ENC_TX_COMPLETE, true);
			if (ret) {
				SDE_ERROR("failed to send tx complete command\n");
				return ret;
			}
		}
	}

	if (sde_encoder_is_wb_display(&enc->base) &&
			!sde_encoder_in_clone_mode(&enc->base)) {
		ret = _hfi_enc_send_display_ctrl_cmd(enc, true);
		if (ret) {
			SDE_ERROR("failed to send display enable cmd\n");
			return ret;
		}
	}

	if (sde_encoder_check_hfi_hw_fence_support(enc)) {
		ret = hfi_set_power_vote(true);
		if (ret) {
			SDE_ERROR("failed to enable hfi hw fence resources\n");
			return ret;
		}
	}

	return 0;
}

static int _hfi_enc_send_wb_detach_output_layer(struct sde_encoder_virt *enc)
{
	struct hfi_kms *hfi_kms;
	struct drm_connector *conn;
	struct hfi_cmdbuf_t *cmd_buf;
	struct sde_connector *sde_conn;
	struct hfi_connector *hfi_conn;
	u32 display_id, wb_id;
	int ret = 0;

	if (!enc)
		return -EINVAL;

	hfi_kms = to_hfi_kms(sde_encoder_get_kms(&enc->base));
	if (!hfi_kms) {
		SDE_ERROR("failed to get hfi_kms\n");
		return -EINVAL;
	}

	conn = sde_encoder_get_connector(enc->base.dev, &enc->base);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	sde_conn = to_sde_connector(conn);
	hfi_conn = sde_conn->hfi_conn;
	if (!hfi_conn) {
		SDE_ERROR("failed to get hfi connector\n");
		return -EINVAL;
	}

	wb_id = sde_conn->conn_id;
	display_id = sde_conn_get_display_obj_id(conn);

	cmd_buf = hfi_kms_get_cmd_buf(hfi_kms, display_id, HFI_CMDBUF_TYPE_ATOMIC_COMMIT);
	if (!cmd_buf) {
		SDE_ERROR("failed to get valid command buffer\n");
		return -EINVAL;
	}

	mutex_lock(&hfi_conn->hfi_lock);
	hfi_util_u32_prop_helper_reset(hfi_conn->base_props);

	/* Add the detach output layer property */
	hfi_util_u32_prop_helper_add_prop(hfi_conn->base_props,
		HFI_PROPERTY_DISPLAY_DETACH_OUTPUT_LAYER,
		HFI_VAL_U32, &wb_id, sizeof(u32));

	if (!hfi_util_u32_prop_helper_prop_count(hfi_conn->base_props)) {
		mutex_unlock(&hfi_conn->hfi_lock);
		return 0;
	}

	ret = hfi_adapter_add_set_property(cmd_buf->ctx,
		cmd_buf,
		HFI_COMMAND_DISPLAY_SET_PROPERTY,
		display_id,
		HFI_PAYLOAD_TYPE_U32_ARRAY,
		hfi_util_u32_prop_helper_get_payload_addr(hfi_conn->base_props),
		hfi_util_u32_prop_helper_get_size(hfi_conn->base_props),
		HFI_HOST_FLAGS_NON_DISCARDABLE);
	if (ret)
		SDE_ERROR("failed to send HFI_PROPERTY_DISPLAY_DETACH_OUTPUT_LAYER\n");

	mutex_unlock(&hfi_conn->hfi_lock);
	return ret;
}

static int hfi_enc_encoder_disable(struct sde_encoder_virt *enc)
{
	int ret;

	if (!enc) {
		SDE_ERROR("invalid params\n");
		return -EINVAL;
	}

	/* Skip commit done events for clone mode encoders - mirror of enable */
	if (!sde_encoder_in_clone_mode(&enc->base)) {
		ret = hfi_enc_enable_hw_event(enc, MSM_ENC_COMMIT_DONE, false);
		if (ret) {
			SDE_ERROR("failed to send commit wait command\n");
			return ret;
		}
	}

	ret = hfi_enc_set_panic_events(enc, false);
	if (ret) {
		SDE_ERROR("failed to send debug-init command\n");
		return ret;
	}

	if ((sde_encoder_check_curr_mode(&enc->base, MSM_DISPLAY_CMD_MODE)) ||
		sde_encoder_is_wb_display(&enc->base)) {
		/* Disable exactly what we enabled in the enable path */
		if (sde_encoder_in_clone_mode(&enc->base)) {
			/* For CWB: Disable frame capture complete */
			ret = hfi_enc_enable_hw_event(enc, MSM_ENC_CAPTURE_COMPLETE, false);
			if (ret) {
				SDE_ERROR("failed to send capture complete command\n");
				return ret;
			}
		} else {
			/* For regular WB: Disable TX complete */
			ret = hfi_enc_enable_hw_event(enc, MSM_ENC_TX_COMPLETE, false);
			if (ret) {
				SDE_ERROR("failed to send tx complete command\n");
				return ret;
			}
		}
	}

	if (sde_encoder_is_wb_display(&enc->base)) {

		/* Send detach output layer command for wb display */
		ret = _hfi_enc_send_wb_detach_output_layer(enc);
		if (ret) {
			SDE_ERROR("failed to send wb detach output layer command\n");
			return ret;
		}

		/* Skip display control commands for clone mode encoders - mirror of enable */
		if (!sde_encoder_in_clone_mode(&enc->base)) {
			ret = _hfi_enc_send_display_ctrl_cmd(enc, false);
			if (ret) {
				SDE_ERROR("failed to send display disable cmd\n");
				return ret;
			}
		}
	}

	if (sde_encoder_check_hfi_hw_fence_support(enc)) {
		ret = hfi_set_power_vote(false);
		if (ret) {
			SDE_ERROR("failed to disable hfi hw fence resources\n");
			return ret;
		}
	}
	return 0;
}

static int _hfi_enc_fill_hfi_mode(struct hfi_display_mode_info *hfi_mode,
		struct drm_display_mode *mode)
{
	int ret = 0;
	u64 mode_clock;

	if (!mode || !hfi_mode)
		return -EINVAL;

	mode_clock = mode->clock * 1000; /* mode clock is in kHz */
	hfi_mode->size = sizeof(struct hfi_display_mode_info);
	hfi_mode->h_skew = mode->hskew;
	hfi_mode->h_active = mode->hdisplay;
	hfi_mode->h_back_porch = mode->htotal - mode->hsync_end;
	hfi_mode->h_sync_width = mode->hsync_end - mode->hsync_start;
	hfi_mode->h_front_porch = mode->hsync_start - mode->hdisplay;
	hfi_mode->h_sync_polarity = (mode->flags & DRM_MODE_FLAG_NHSYNC) ? 1 : 0;
	hfi_mode->v_active = mode->vdisplay;
	hfi_mode->v_back_porch = mode->vtotal - mode->vsync_end;
	hfi_mode->v_sync_width = mode->vsync_end - mode->vsync_start;
	hfi_mode->v_front_porch = mode->vsync_start - mode->vdisplay;
	hfi_mode->v_sync_polarity = (mode->flags & DRM_MODE_FLAG_NVSYNC) ? 1 : 0;
	hfi_mode->refresh_rate = drm_mode_vrefresh(mode);
	hfi_mode->clk_rate_hz_lo = HFI_VAL_L32(mode_clock);
	hfi_mode->clk_rate_hz_hi = HFI_VAL_H32(mode_clock);
	hfi_mode->flags_lo = 0; /* need to have generic flags defined */

	return ret;
}

static int hfi_encoder_mode_set(struct sde_encoder_virt *enc, struct drm_display_mode *mode,
		struct drm_display_mode *adj_mode)
{
	struct drm_connector *conn;
	struct hfi_encoder *hfi_enc;
	struct sde_kms *kms = NULL;
	struct hfi_kms *hfi_kms;
	struct hfi_cmdbuf_t *cmd_buf;
	struct hfi_display_mode_info hfi_mode;
	u32 display_id = 0;
	int ret = 0;

	if (!enc) {
		SDE_ERROR("invalid params\n");
		return -EINVAL;
	}

	if (!sde_encoder_is_wb_display(&enc->base))
		return ret;

	/* Skip mode set for clone mode encoders */
	if (sde_encoder_in_clone_mode(&enc->base)) {
		SDE_DEBUG("encoder in clone mode, skipping mode set\n");
		return 0;
	}

	hfi_enc = to_hfi_encoder(enc);
	kms = sde_encoder_get_kms(&enc->base);
	if (!kms) {
		SDE_ERROR("failed to get sde_kms\n");
		return -EINVAL;
	}

	hfi_kms = to_hfi_kms(kms);

	if (!hfi_kms) {
		SDE_ERROR("invalid dcp kms obj\n");
		return -EINVAL;
	}

	ret = _hfi_enc_fill_hfi_mode(&hfi_mode, adj_mode);
	if (ret) {
		SDE_ERROR("failed to populate hfi mode\n");
		return ret;
	}

	conn = sde_encoder_get_connector(enc->base.dev, &enc->base);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	// Set current mode as preferred mode.
	drm_set_preferred_mode(conn, adj_mode->hdisplay, adj_mode->vdisplay);

	ret = hfi_conn_send_panel_init(conn);
	if (ret) {
		SDE_ERROR("failed to send panel init commands :%d\n", ret);
		return ret;
	}

	display_id = sde_conn_get_display_obj_id(conn);
	cmd_buf = hfi_kms_get_cmd_buf(hfi_kms, display_id, HFI_CMDBUF_TYPE_ATOMIC_COMMIT);
	if (!cmd_buf) {
		SDE_ERROR("failed to get valid command buffer\n");
		return -EINVAL;
	}

	ret = hfi_adapter_add_set_property(&hfi_kms->hfi_client, cmd_buf,
			HFI_COMMAND_DISPLAY_SET_MODE, display_id,
			HFI_PAYLOAD_TYPE_U32_ARRAY, &hfi_mode, sizeof(hfi_mode),
			HFI_HOST_FLAGS_NON_DISCARDABLE);
	if (ret) {
		SDE_ERROR("failed to trigger modeset hfi\n");
		return ret;
	}

	return ret;
}

#if IS_ENABLED(CONFIG_DEBUG_FS)
static int hfi_enc_debugfs_dump_status(struct sde_encoder_virt *sde_enc, struct seq_file *s)
{
	struct hfi_encoder *hfi_enc;
	struct sde_encoder_phys *phys;

	if (!s || !s->private || !sde_enc || (sde_enc != s->private))
		return -EINVAL;

	/* Skip status dump for clone mode encoders */
	if (sde_encoder_in_clone_mode(&sde_enc->base)) {
		seq_puts(s, "encoder in clone mode - status not applicable\n");
		return 0;
	}

	hfi_enc = to_hfi_encoder(sde_enc);
	if (!hfi_enc)
		return -EINVAL;

	phys = sde_enc->phys_encs[0];
	if (!phys)
		return -EINVAL;

	seq_printf(s, "intf:%d    vsync:%8d     underrun:%8d    ",
		phys->intf_idx - INTF_0,  atomic_read(&hfi_enc->hfi_frame_done_cnt), 0);

	switch (phys->intf_mode) {
	case INTF_MODE_VIDEO:
		seq_puts(s, "mode: video\n");
		break;
	case INTF_MODE_CMD:
		seq_puts(s, "mode: command\n");
		break;
	case INTF_MODE_WB_BLOCK:
		seq_puts(s, "mode: wb block\n");
		break;
	case INTF_MODE_WB_LINE:
		seq_puts(s, "mode: wb line\n");
		break;
	case INTF_MODE_NONE:
		seq_puts(s, "mode: none\n");
		break;
	default:
		seq_puts(s, "mode: ???\n");
		break;
	}

	return 0;
}

static int hfi_enc_debugfs_misr_setup(struct sde_encoder_virt *enc)
{
	int rc = 0;
	struct hfi_cmdbuf_t *cmd_buf = NULL;
	struct drm_crtc *crtc;
	struct drm_encoder *drm_enc;
	struct msm_drm_private *priv;
	struct sde_kms *sde_kms;
	struct hfi_kms *hfi_kms;
	struct drm_encoder *drm_encoder;
	struct drm_connector *drm_connector;
	struct misr_setup_data misr_data;
	u32 disp_id;

	if (!enc) {
		SDE_ERROR("Invalid encoder\n");
		return -EINVAL;
	}

	/* Skip MISR setup for clone mode encoders */
	if (sde_encoder_in_clone_mode(&enc->base)) {
		SDE_DEBUG("encoder in clone mode, skipping MISR setup\n");
		return 0;
	}

	crtc = enc->crtc;
	if (!crtc)
		SDE_ERROR("failed to get crtc\n");

	drm_enc = &enc->base;
	priv = drm_enc->dev->dev_private;
	sde_kms = to_sde_kms(priv->kms);
	hfi_kms = to_hfi_kms(sde_kms);
	if (!hfi_kms) {
		SDE_ERROR("failed to get hfi_kms\n");
		return -EINVAL;
	}

	/* Find connector to get disp_id */
	drm_encoder = &enc->base;
	drm_connector = sde_encoder_get_connector(drm_encoder->dev, drm_encoder);
	if (!drm_connector) {
		SDE_ERROR("failed to get connector\n");
		return -EINVAL;
	}

	disp_id = sde_conn_get_display_obj_id(drm_connector);
	if (disp_id == U32_MAX) {
		SDE_ERROR("invalid display id\n");
		return -EINVAL;
	}

	cmd_buf = hfi_adapter_get_cmd_buf(&hfi_kms->hfi_client,
			MSM_DRV_HFI_ID, HFI_CMDBUF_TYPE_GET_DEBUG_DATA);
	if (!cmd_buf) {
		SDE_ERROR("failed to get valid command buffer\n");
		return -EINVAL;
	}

	misr_data.display_id = disp_id;
	misr_data.enable = atomic_read(&enc->misr_enable);
	misr_data.frame_count = enc->misr_frame_count;
	misr_data.module_type = HFI_DEBUG_MISR_INTF;

	rc = hfi_adapter_add_set_property(&hfi_kms->hfi_client, cmd_buf,
			HFI_COMMAND_DEBUG_MISR_SETUP, disp_id, HFI_PAYLOAD_TYPE_U32_ARRAY,
			&misr_data, sizeof(misr_data), HFI_HOST_FLAGS_NONE);
	if (rc) {
		SDE_ERROR("failed to add property\n");
		return rc;
	}

	SDE_DEBUG("%s misr_setup: sending cmd buf\n", __func__);
	rc = hfi_adapter_set_cmd_buf(&hfi_kms->hfi_client, cmd_buf);
	SDE_EVT32(drm_enc->base.id, disp_id, HFI_COMMAND_DEBUG_MISR_SETUP, rc,
			SDE_EVTLOG_FUNC_CASE1);
	if (rc) {
		SDE_ERROR("failed to send misr_setup command\n");
		return rc;
	}

	return rc;
}

void hfi_enc_misr_read_hfi_prop_handler(u32 obj_uid, u32 CMD_ID, void *payload, u32 size,
			struct hfi_prop_listener *hfi_listener)
{
	struct hfi_encoder *hfi_enc = container_of(hfi_listener,
		struct hfi_encoder, misr_read_listener);
	struct misr_read_data_ret *misr_data;
	struct sde_misr_values *misr_read_values;
	u32 max_count = 0;
	u32 module_type = 0;
	u32 *misr_values;

	if (!hfi_enc) {
		SDE_ERROR("invalid object or listener from fw\n");
		return;
	}

	/* Parse MISR values */
	if (!payload || !size) {
		SDE_ERROR("invalid payload received from FW\n");
		return;
	}

	SDE_DEBUG("about to read misr values from %s\n", __func__);

	misr_read_values = &hfi_enc->sde_base->misr_vals;
	misr_data = (struct misr_read_data_ret *)payload;

	max_count = misr_data->num_misr;
	module_type = misr_data->module_type;
	SDE_DEBUG("module_type:%d, Max_count:%d\n", module_type, max_count);
	misr_values = (u32 *)(payload + sizeof(u32) * 2);

	memset(&misr_read_values->misr_values, 0, sizeof(u32) * MAX_MISR_MODULES);

	for (int i = 0; i < max_count; i++)
		misr_read_values->misr_values[i] = misr_values[i];

	misr_read_values->count = max_count;

}

static int hfi_enc_debugfs_misr_read(struct sde_encoder_virt *enc)
{
	int rc = 0;
	struct hfi_cmdbuf_t *cmd_buf = NULL;
	struct drm_crtc *crtc;
	struct drm_encoder *drm_encoder;
	struct drm_connector *drm_connector;
	struct hfi_encoder *hfi_enc;
	struct hfi_kms *hfi_kms;
	struct misr_read_data misr_read;
	u32 disp_id;

	if (!enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	/* Skip MISR read for clone mode encoders */
	if (sde_encoder_in_clone_mode(&enc->base)) {
		SDE_DEBUG("encoder in clone mode, skipping MISR read\n");
		return 0;
	}

	crtc = enc->crtc;
	if (!crtc) {
		SDE_ERROR("failed to get crtc\n");
		//return -EINVAL;
	}

	hfi_enc = to_hfi_encoder(enc);
	if (!hfi_enc)
		return -EINVAL;

	hfi_kms = to_hfi_kms(sde_encoder_get_kms(&enc->base));
	if (!hfi_kms) {
		SDE_ERROR("failed to get hfi_kms\n");
		return -EINVAL;
	}

	/* Find connector to get disp_id */
	drm_encoder = &enc->base;
	drm_connector = sde_encoder_get_connector(drm_encoder->dev, drm_encoder);
	if (!drm_connector) {
		SDE_ERROR("failed to get connector\n");
		return -EINVAL;
	}

	disp_id = sde_conn_get_display_obj_id(drm_connector);
	if (disp_id == U32_MAX) {
		SDE_ERROR("invalid display id\n");
		return -EINVAL;
	}

	cmd_buf = hfi_adapter_get_cmd_buf(&hfi_kms->hfi_client,
			MSM_DRV_HFI_ID, HFI_CMDBUF_TYPE_GET_DEBUG_DATA);
	if (!cmd_buf) {
		SDE_ERROR("failed to get valid command buffer\n");
		return -EINVAL;
	}

	misr_read.display_id = disp_id;
	misr_read.module_type = HFI_DEBUG_MISR_INTF;

	/* Listener init */
	hfi_enc->misr_read_listener.hfi_prop_handler = &hfi_enc_misr_read_hfi_prop_handler;

	rc = hfi_adapter_add_get_property(&hfi_kms->hfi_client, cmd_buf,
			HFI_COMMAND_DEBUG_MISR_READ, disp_id,
			HFI_PAYLOAD_TYPE_U32_ARRAY, &misr_read, sizeof(misr_read),
			&hfi_enc->misr_read_listener, (HFI_HOST_FLAGS_RESPONSE_REQUIRED |
			HFI_HOST_FLAGS_NON_DISCARDABLE));

	SDE_EVT32(drm_encoder->base.id, disp_id, HFI_COMMAND_DEBUG_MISR_READ,
			SDE_EVTLOG_FUNC_CASE1);
	rc = hfi_adapter_set_cmd_buf_blocking(&hfi_kms->hfi_client, cmd_buf);
	SDE_EVT32(drm_encoder->base.id, disp_id, HFI_COMMAND_DEBUG_MISR_READ, rc,
			SDE_EVTLOG_FUNC_CASE2);

	return rc;
}

static int hfi_enc_early_wakeup_call(struct sde_encoder_virt *enc)
{
	struct drm_connector *conn;
	struct hfi_encoder *hfi_enc;
	struct sde_kms *sde_kms;
	struct hfi_kms *hfi_kms;
	struct hfi_cmdbuf_t *cmd_buf;
	u32 disp_id, payload = 0;
	int ret = 0;

	if (!enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	hfi_enc = to_hfi_encoder(enc);
	sde_kms = sde_encoder_get_kms(&enc->base);
	hfi_kms = to_hfi_kms(sde_kms);
	if (!hfi_kms) {
		SDE_ERROR("failed to get hfi_kms\n");
		return -EINVAL;
	}

	conn = sde_encoder_get_connector(enc->base.dev, &enc->base);
	if (!conn) {
		SDE_ERROR("invalid connector\n");
		return -EINVAL;
	}

	disp_id = sde_conn_get_display_obj_id(conn);
	cmd_buf = hfi_adapter_get_cmd_buf(&hfi_kms->hfi_client, MSM_DRV_HFI_ID,
			HFI_CMDBUF_TYPE_DISPLAY_INFO_BLOCKING);
	if (!cmd_buf) {
		SDE_ERROR("failed to get a valid command buffer\n");
		return -EINVAL;
	}

	payload = HFI_WAKEUP;

	ret = hfi_adapter_add_set_property(&hfi_kms->hfi_client, cmd_buf,
			HFI_COMMAND_DISPLAY_IDLE_TIMER_CONTROL, disp_id, HFI_PAYLOAD_TYPE_U32,
			&payload, sizeof(payload), HFI_HOST_FLAGS_NON_DISCARDABLE);
	if (ret) {
		SDE_ERROR("failed to add early wakeup hint\n");
		return ret;
	}

	ret = hfi_adapter_set_cmd_buf(&hfi_kms->hfi_client, cmd_buf);
	if (ret)
		SDE_ERROR("failed to send early wakeup command\n");

	return ret;
}

u32 hfi_enc_get_vblank_count(struct sde_encoder_virt *enc)
{
	int cnt = 0;
	struct hfi_encoder *hfi_enc;

	if (!enc)
		return cnt;

	/* Vblank count not applicable for clone mode encoders */
	if (sde_encoder_in_clone_mode(&enc->base)) {
		SDE_DEBUG("encoder in clone mode, vblank count not applicable\n");
		return 0;
	}

	hfi_enc = to_hfi_encoder(enc);
	cnt = atomic_read(&hfi_enc->hfi_vsync_cnt);

	return cnt;
}

ktime_t hfi_enc_get_vblank_timestamp(struct sde_encoder_virt *enc)
{
	ktime_t ts = 0;
	struct hfi_encoder *hfi_enc;

	if (!enc)
		return ts;

	/* Vblank timestamp not applicable for clone mode encoders */
	if (sde_encoder_in_clone_mode(&enc->base)) {
		SDE_DEBUG("encoder in clone mode, vblank timestamp not applicable\n");
		return 0;
	}

	hfi_enc = to_hfi_encoder(enc);
	ts = hfi_enc->vblank_ts;

	return ts;
}

#else
static int hfi_enc_debugfs_dump_status(struct sde_encoder_virt *sde_enc, struct seq_file *s)
{
	return 0;
}

static int hfi_enc_debugfs_misr_setup(struct sde_encoder_virt *enc)
{
	return 0;
}

static int hfi_enc_debugfs_misr_read(struct sde_encoder_virt *enc)
{
	return 0;
}

u32 hfi_enc_get_vblank_count(struct sde_encoder_virt *enc)
{
	return 0;
}

ktime_t hfi_enc_get_vblank_timestamp(struct sde_encoder_virt *enc)
{
	return 0;
}
#endif /* CONFIG_DEBUG_FS */

static void _hfi_encoder_setup_ops(struct sde_encoder_virt *sde_enc)
{
	sde_enc->hal_ops.kickoff[MSM_DISP_OP_HFI] = hfi_enc_kickoff;
	sde_enc->hal_ops.encoder_enable[MSM_DISP_OP_HFI] = hfi_enc_encoder_enable;
	sde_enc->hal_ops.encoder_disable[MSM_DISP_OP_HFI] = hfi_enc_encoder_disable;
	sde_enc->hal_ops.mode_set[MSM_DISP_OP_HFI] = hfi_encoder_mode_set;
	sde_enc->hal_ops.wait_for_event[MSM_DISP_OP_HFI] = hfi_enc_wait_for_event;
	sde_enc->hal_ops.enable_hw_event[MSM_DISP_OP_HFI] = hfi_enc_enable_hw_event;
	sde_enc->hal_ops.debugfs_misr_setup[MSM_DISP_OP_HFI] = hfi_enc_debugfs_misr_setup;
	sde_enc->hal_ops.debugfs_misr_read[MSM_DISP_OP_HFI] = hfi_enc_debugfs_misr_read;
	sde_enc->hal_ops.debugfs_dump_status[MSM_DISP_OP_HFI] = hfi_enc_debugfs_dump_status;
	sde_enc->hal_ops.get_vblank_count[MSM_DISP_OP_HFI] = hfi_enc_get_vblank_count;
	sde_enc->hal_ops.get_vblank_timestamp[MSM_DISP_OP_HFI] = hfi_enc_get_vblank_timestamp;
	sde_enc->hal_ops.register_power_event_notify[MSM_DISP_OP_HFI] = hfi_enc_register_pwr_event;
	sde_enc->hal_ops.early_wakeup_call[MSM_DISP_OP_HFI] = hfi_enc_early_wakeup_call;
	sde_enc->hal_ops.register_panel_dead_event_notify[MSM_DISP_OP_HFI] =
								hfi_enc_register_panel_dead_event;
}

int hfi_encoder_init(struct drm_device *dev, struct sde_encoder_virt *sde_enc)
{
	struct hfi_encoder *hfi_enc;

	hfi_enc = kvzalloc(sizeof(*hfi_enc), GFP_KERNEL);
	if (!hfi_enc) {
		SDE_ERROR("failed to allocate memory for hfi encoder\n");
		return -ENOMEM;
	}

	_hfi_encoder_setup_ops(sde_enc);
	hfi_enc->hfi_cb_obj.hfi_prop_handler = hfi_enc_hfi_prop_handler;
	init_waitqueue_head(&hfi_enc->pending_kickoff_wq);

	sde_enc->hfi_encoder = hfi_enc;
	hfi_enc->sde_base = sde_enc;

	return 0;
}
