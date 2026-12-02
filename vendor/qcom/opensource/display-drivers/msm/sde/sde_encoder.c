/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2014-2021, The Linux Foundation. All rights reserved.
 * Copyright (C) 2013 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 as published by
 * the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#define pr_fmt(fmt)	"[drm:%s:%d] " fmt, __func__, __LINE__
#include <linux/kthread.h>
#include <linux/debugfs.h>
#include <linux/input.h>
#include <linux/seq_file.h>
#include <linux/sde_rsc.h>
#include <linux/version.h>
#if IS_ENABLED(CONFIG_QTI_HW_FENCE)
#if (KERNEL_VERSION(6, 3, 0) <= LINUX_VERSION_CODE)
#include <msm_hw_fence.h>
#else
#include <linux/soc/qcom/msm_hw_fence.h>
#endif
#endif
#include "msm_drv.h"
#include "sde_kms.h"
#include <drm/drm_crtc.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_edid.h>
#include "sde_hwio.h"
#include "sde_hw_catalog.h"
#include "sde_hw_intf.h"
#include "sde_hw_ctl.h"
#include "sde_formats.h"
#include "sde_encoder.h"
#include "sde_encoder_phys.h"
#include "sde_hw_dsc.h"
#include "sde_hw_vdc.h"
#include "sde_crtc.h"
#include "sde_trace.h"
#include "sde_core_irq.h"
#include "sde_hw_top.h"
#include "sde_hw_qdss.h"
#include "sde_encoder_dce.h"
#include "sde_vm.h"
#include "sde_fence.h"
#include "sde_aiqe_common.h"
#include "dsi_display.h"
#include "hfi_encoder.h"
#include "hfi_kms.h"
#include "hfi_defs_common.h"

#define SDE_DEBUG_ENC(e, fmt, ...) SDE_DEBUG("enc%d " fmt,\
		(e) ? (e)->base.base.id : -1, ##__VA_ARGS__)

#define SDE_ERROR_ENC(e, fmt, ...) SDE_ERROR("enc%d " fmt,\
		(e) ? (e)->base.base.id : -1, ##__VA_ARGS__)

#define SDE_DEBUG_PHYS(p, fmt, ...) SDE_DEBUG("enc%d intf%d pp%d " fmt,\
		(p) ? (p)->parent->base.id : -1, \
		(p) ? (p)->intf_idx - INTF_0 : -1, \
		(p) ? ((p)->hw_pp ? (p)->hw_pp->idx - PINGPONG_0 : -1) : -1, \
		##__VA_ARGS__)

#define SDE_ERROR_PHYS(p, fmt, ...) SDE_ERROR("enc%d intf%d pp%d " fmt,\
		(p) ? (p)->parent->base.id : -1, \
		(p) ? (p)->intf_idx - INTF_0 : -1, \
		(p) ? ((p)->hw_pp ? (p)->hw_pp->idx - PINGPONG_0 : -1) : -1, \
		##__VA_ARGS__)

#define SDE_WARN_ENC(e, fmt, ...) SDE_WARN("enc%d " fmt,\
		(e) ? (e)->base.base.id : -1, ##__VA_ARGS__)

#define SEC_TO_MILLI_SEC		1000

#define MISR_BUFF_SIZE			256

#define IDLE_SHORT_TIMEOUT	1

#define IDLE_TIMEOUT_MAX	150
/* DPU min fps 60 in ms + nominal vsync 120 in ms + 1*/
#define IDLE_TIMEOUT_MIN_VRR	26

#define EVT_TIME_OUT_SPLIT 2

#define MAX_FREQ_SEQ_SIZE 5

/* worst case poll time for delay_kickoff to be cleared */
#define DELAY_KICKOFF_POLL_TIMEOUT_US 100000

/* Maximum number of VSYNC wait attempts for RSC state transition */
#define MAX_RSC_WAIT	5

/* Worst case time required for trigger the frame after the EPT wait */
#define EPT_BACKOFF_THRESHOLD	(3 * NSEC_PER_MSEC)

#define MAX_EPT_TIMEOUT_US	(10 * USEC_PER_SEC)
#define BL_HEADS_UP_TIME_US	1500

#define IS_ROI_UPDATED(a, b) (a.x1 != b.x1 || a.x2 != b.x2 || \
			a.y1 != b.y1 || a.y2 != b.y2)

inline enum msm_disp_op sde_encoder_get_disp_op(struct drm_encoder *drm_enc)
{
	struct sde_kms *sde_kms;
	enum msm_disp_op disp_op = MSM_DISP_OP_HWIO;

	if (drm_enc) {
		sde_kms = sde_encoder_get_kms(drm_enc);
		if (sde_kms)
			disp_op = sde_kms_get_disp_op(sde_kms);
	}

	return disp_op;
}

bool sde_encoder_vm_primary_vhm_prepare_helper(struct sde_encoder_virt *sde_enc)
{
	enum sde_crtc_vm_req vm_req = VM_REQ_NONE;
	enum msm_disp_op disp_op;
	struct sde_hw_intf *hw_intf;
	struct sde_hw_ctl *ctl;
	bool enable;

	if (!sde_encoder_is_psr_supported(&sde_enc->base))
		return false;

	vm_req = sde_crtc_get_property(to_sde_crtc_state(sde_enc->crtc->state),
			CRTC_PROP_VM_REQ_STATE);
	if (vm_req == VM_REQ_RELEASE)
		enable = true;
	else if (vm_req == VM_REQ_ACQUIRE)
		enable = false;
	else
		return false;

	hw_intf = sde_enc->cur_master->hw_intf;
	ctl = sde_enc->cur_master->hw_ctl;
	disp_op = sde_encoder_get_disp_op(&sde_enc->base);

	if (hw_intf && hw_intf->ops.enable_infinite_vfp[disp_op])
		hw_intf->ops.enable_infinite_vfp[disp_op](hw_intf, enable);
	if (ctl && ctl->ops.update_bitmask[disp_op])
		ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_INTF,
			hw_intf->idx, true);

	return true;
}

void sde_encoder_vm_primary_vhm_prepare(struct drm_encoder *drm_enc,
		enum sde_crtc_vm_req vm_req)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_kms *sde_kms;
	u64 cmd_bit_mask = 0;
	bool enable;
	int rc;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc || !sde_enc->cur_master) {
		SDE_ERROR("invalid params\n");
		return;
	}

	sde_kms = sde_encoder_get_kms(drm_enc);
	if (sde_in_trusted_vm(sde_kms))
		return;

	if (!(sde_encoder_is_built_in_display(drm_enc) &&
			sde_encoder_is_psr_supported(drm_enc)))
		return;

	enable = (vm_req == VM_REQ_RELEASE) ? true : false;
	if (sde_enc->rc_state != SDE_ENC_RC_STATE_IDLE)
		sde_encoder_vm_primary_vhm_prepare_helper(sde_enc);

	if (sde_enc->cur_master->sde_vrr_cfg.min_sr_state == SDE_MIN_SR_COMPLETE) {
		SDE_EVT32(sde_enc->cur_master->sde_vrr_cfg.min_sr_state);
		return;
	}

	if (enable)
		cmd_bit_mask |= BIT(DSI_CMD_SET_STICKY_STILL_EN);

	rc = sde_connector_update_cmd(sde_enc->cur_master->connector,
			cmd_bit_mask, true);
	if (rc)
		SDE_EVT32(cmd_bit_mask >> 32, cmd_bit_mask, enable, 0xebad);
}

void sde_encoder_uidle_enable(struct drm_encoder *drm_enc, bool enable)
{
	struct sde_encoder_virt *sde_enc;
	int i;
	enum msm_disp_op disp_op;

	sde_enc = to_sde_encoder_virt(drm_enc);
	disp_op = sde_encoder_get_disp_op(drm_enc);
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys && phys->hw_ctl && phys->hw_ctl->ops.uidle_enable[disp_op] &&
				phys->split_role != ENC_ROLE_SLAVE) {
			if (enable)
				SDE_EVT32(DRMID(drm_enc), enable);
			phys->hw_ctl->ops.uidle_enable[disp_op](phys->hw_ctl, enable);
		}
	}
}

u32 sde_encoder_get_programmed_fetch_time(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys;
	bool is_vid;

	sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_enc || !sde_enc->phys_encs[0]) {
		SDE_ERROR("invalid params\n");
		return U32_MAX;
	}

	phys = sde_enc->phys_encs[0];
	is_vid = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_VIDEO_MODE);

	return is_vid ? phys->pf_time_in_us : 0;
}

ktime_t sde_encoder_event_timestamp_adjust(u32 drm_enc_id, u32 event_fps, u64 event_timestamp_hw)
{
	u64 cur_timestamp_hw, hw_diff, hw_diff_ns, event_period_ns;
	ktime_t event_timestamp_sw, cur_time_sw;

	cur_timestamp_hw = arch_timer_read_counter();
	cur_time_sw = ktime_get_ns();

	/* check for counter rollover between the two timestamps [56 bits] */
	if (cur_timestamp_hw < event_timestamp_hw) {
		hw_diff = (0xffffffffffffff - event_timestamp_hw) + cur_timestamp_hw;
		SDE_EVT32(drm_enc_id, event_timestamp_hw >> 32, event_timestamp_hw,
				cur_timestamp_hw >> 32, cur_timestamp_hw, hw_diff,
				event_fps, SDE_EVTLOG_FUNC_CASE1);
	} else {
		hw_diff = cur_timestamp_hw - event_timestamp_hw;
	}

	hw_diff_ns = DIV_ROUND_UP(hw_diff * 1000 * 10, 192); /* 19.2 MHz clock */
	event_period_ns = DIV_ROUND_UP(1000000000, event_fps);

	/* avoid setting timestamp, if diff is more than one empulse */
	if (hw_diff_ns > event_period_ns) {
		event_timestamp_sw = 0;
		SDE_EVT32(drm_enc_id, event_timestamp_hw >> 32, event_timestamp_hw,
				cur_timestamp_hw >> 32, cur_timestamp_hw, ktime_to_us(hw_diff_ns),
				event_fps, SDE_EVTLOG_ERROR);
	} else {
		event_timestamp_sw = ktime_sub_ns(cur_time_sw, hw_diff_ns);
	}

	SDE_DEBUG("event_hw_ts:%llu, cur_hw_ts:%llu, hw_diff_ns:%llu",
			event_timestamp_hw, cur_timestamp_hw, hw_diff_ns);
	SDE_DEBUG("event_sw_ts:%llu, cur_sw_ts:%llu, event_fps:%d\n",
			ktime_to_us(event_timestamp_sw), ktime_to_us(cur_time_sw), event_fps);

	SDE_EVT32_VERBOSE(drm_enc_id, hw_diff >> 32, hw_diff, hw_diff_ns,
			ktime_to_us(event_timestamp_sw), ktime_to_us(cur_time_sw), event_fps,
			SDE_EVTLOG_FUNC_CASE2);

	return event_timestamp_sw;
}

ktime_t sde_encoder_calc_last_vsync_timestamp(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *cur_master;
	u64 vsync_counter;
	struct intf_status intf_status = {0};
	unsigned long features;
	u32 fps;
	bool is_cmd, is_vid;
	enum msm_disp_op disp_op;

	sde_enc = to_sde_encoder_virt(drm_enc);
	cur_master = sde_enc->cur_master;
	fps = sde_encoder_get_fps(drm_enc);
	disp_op = sde_encoder_get_disp_op(drm_enc);
	is_cmd = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE);
	is_vid = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_VIDEO_MODE);

	if (!cur_master || !cur_master->hw_intf || !fps ||
		!cur_master->hw_intf->ops.get_vsync_timestamp[disp_op] || (!is_cmd && !is_vid))
		return 0;

	features = cur_master->hw_intf->cap->features;

	/*
	 * if MDP VSYNC HW timestamp is not supported and if programmable fetch is enabled,
	 * avoid calculation and rely on ktime_get, as the HW vsync timestamp will be updated
	 * at panel vsync and not at MDP VSYNC
	 */
	if (!test_bit(SDE_INTF_MDP_VSYNC_TS, &features) &&
		cur_master->hw_intf->ops.get_status[disp_op]) {
		cur_master->hw_intf->ops.get_status[disp_op](cur_master->hw_intf, &intf_status);
		if (intf_status.is_prog_fetch_en)
			return 0;
	}

	vsync_counter = cur_master->hw_intf->ops.get_vsync_timestamp[disp_op](cur_master->hw_intf,
			is_vid);
	return sde_encoder_event_timestamp_adjust(DRMID(drm_enc), fps, vsync_counter);
}

ktime_t sde_encoder_calc_last_empulse_timestamp(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *cur_master;
	struct msm_mode_info *mode_info;
	u64 em_timestamp_hw;
	u32 empulse_fps;
	bool is_vid;
	enum msm_disp_op disp_op;

	sde_enc = to_sde_encoder_virt(drm_enc);
	cur_master = sde_enc->cur_master;
	mode_info = &sde_enc->mode_info;
	empulse_fps = mode_info->esync_params.emsync_fps;
	is_vid = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_VIDEO_MODE);
	disp_op = sde_encoder_get_disp_op(drm_enc);

	if (!cur_master || !cur_master->hw_intf || !empulse_fps ||
			!cur_master->hw_intf->ops.get_esync_timestamp[disp_op] || !is_vid ||
			!empulse_fps || sde_enc->rc_state == SDE_ENC_RC_STATE_IDLE)
		return 0;

	em_timestamp_hw = cur_master->hw_intf->ops.get_esync_timestamp[disp_op](
			cur_master->hw_intf);
	return sde_encoder_event_timestamp_adjust(DRMID(drm_enc), empulse_fps, em_timestamp_hw);
}

static void _sde_encoder_control_fal10_veto(struct drm_encoder *drm_enc, bool veto)
{
	bool clone_mode;
	struct sde_kms *sde_kms;
	struct sde_encoder_virt *sde_enc;
	enum msm_disp_op disp_op;

	if (!drm_enc)
		return;

	sde_kms = sde_encoder_get_kms(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);
	disp_op = sde_encoder_get_disp_op(drm_enc);

	if (!sde_kms || !sde_kms->hw_uidle ||
		!sde_kms->hw_uidle->ops.uidle_fal10_override[disp_op])
		return;

	if (test_bit(SDE_UIDLE_WB_FAL_STATUS, &sde_kms->catalog->uidle_cfg.features))
		return;

	/*
	 * clone mode is the only scenario where we want to enable software override
	 * of fal10 veto.
	 */
	clone_mode = sde_encoder_in_clone_mode(drm_enc);
	SDE_EVT32(DRMID(drm_enc), clone_mode, veto);

	if (clone_mode && veto) {
		sde_kms->hw_uidle->ops.uidle_fal10_override[disp_op](sde_kms->hw_uidle, veto);
		sde_enc->fal10_veto_override = true;
	} else if (sde_enc->fal10_veto_override && !veto) {
		sde_kms->hw_uidle->ops.uidle_fal10_override[disp_op](sde_kms->hw_uidle, veto);
		sde_enc->fal10_veto_override = false;
	}
}

static void _sde_encoder_pm_qos_add_request(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct msm_drm_private *priv;
	struct sde_kms *sde_kms;
	struct device *cpu_dev;
	struct cpumask *cpu_mask = NULL;
	int cpu = 0;
	u32 cpu_dma_latency;

	priv = drm_enc->dev->dev_private;
	sde_kms = to_sde_kms(priv->kms);

	if (!sde_kms->catalog || !sde_kms->catalog->perf.cpu_mask)
		return;

	cpu_dma_latency = sde_kms->catalog->perf.cpu_dma_latency;
	cpumask_clear(&sde_enc->valid_cpu_mask);

	if (sde_enc->mode_info.frame_rate > DEFAULT_FPS)
		cpu_mask = to_cpumask(&sde_kms->catalog->perf.cpu_mask_perf);
	if (!cpu_mask &&
			sde_encoder_check_curr_mode(drm_enc,
				MSM_DISPLAY_CMD_MODE))
		cpu_mask = to_cpumask(&sde_kms->catalog->perf.cpu_mask);

	if (!cpu_mask)
		return;

	for_each_cpu(cpu, cpu_mask) {
		cpu_dev = get_cpu_device(cpu);
		if (!cpu_dev) {
			SDE_ERROR("%s: failed to get cpu%d device\n", __func__,
					cpu);
			return;
		}
		cpumask_set_cpu(cpu, &sde_enc->valid_cpu_mask);
		dev_pm_qos_add_request(cpu_dev,
				&sde_enc->pm_qos_cpu_req[cpu],
				DEV_PM_QOS_RESUME_LATENCY, cpu_dma_latency);
		SDE_EVT32_VERBOSE(DRMID(drm_enc), cpu_dma_latency, cpu);
	}
}

static void _sde_encoder_pm_qos_remove_request(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct device *cpu_dev;
	int cpu = 0;

	for_each_cpu(cpu, &sde_enc->valid_cpu_mask) {
		cpu_dev = get_cpu_device(cpu);
		if (!cpu_dev) {
			SDE_ERROR("%s: failed to get cpu%d device\n", __func__,
					cpu);
			continue;
		}
		dev_pm_qos_remove_request(&sde_enc->pm_qos_cpu_req[cpu]);
		SDE_EVT32_VERBOSE(DRMID(drm_enc), cpu);
	}
	cpumask_clear(&sde_enc->valid_cpu_mask);
}

static bool _sde_encoder_is_autorefresh_enabled(
		struct sde_encoder_virt *sde_enc)
{
	struct drm_connector *drm_conn;

	if (!sde_enc->cur_master ||
		!(sde_enc->disp_info.capabilities & MSM_DISPLAY_CAP_CMD_MODE))
		return false;

	drm_conn = sde_enc->cur_master->connector;

	if (!drm_conn || !drm_conn->state)
		return false;

	return sde_connector_get_property(drm_conn->state,
			CONNECTOR_PROP_AUTOREFRESH) ? true : false;
}

static bool _sde_encoder_is_autorefresh_status_busy(struct sde_encoder_virt *sde_enc)
{
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(&sde_enc->base);
	if (!sde_enc->cur_master || !sde_enc->cur_master->hw_intf ||
			!sde_enc->cur_master->hw_intf->ops.get_autorefresh_status[disp_op])
		return false;

	return sde_enc->cur_master->hw_intf->ops.get_autorefresh_status[disp_op](
			sde_enc->cur_master->hw_intf);
}

static void sde_configure_qdss(struct sde_encoder_virt *sde_enc,
				struct sde_hw_qdss *hw_qdss,
				struct sde_encoder_phys *phys, bool enable)
{
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(&sde_enc->base);
	if (sde_enc->qdss_status == enable)
		return;

	sde_enc->qdss_status = enable;

	if (phys->hw_mdptop->ops.set_mdp_hw_events[disp_op])
		phys->hw_mdptop->ops.set_mdp_hw_events[disp_op](phys->hw_mdptop,
							sde_enc->qdss_status);
	if (hw_qdss->ops.enable_qdss_events[disp_op])
		hw_qdss->ops.enable_qdss_events[disp_op](hw_qdss, sde_enc->qdss_status);
}

static int _sde_encoder_wait_timeout(int32_t drm_id, int32_t hw_id,
	s64 timeout_ms, struct sde_encoder_wait_info *info)
{
	int rc = 0;
	s64 wait_time_jiffies = msecs_to_jiffies(timeout_ms);
	ktime_t cur_ktime;
	ktime_t exp_ktime = ktime_add_ms(ktime_get(), timeout_ms);
	u32 curr_atomic_cnt = atomic_read(info->atomic_cnt);

	do {
		rc = wait_event_timeout(*(info->wq),
			atomic_read(info->atomic_cnt) == info->count_check,
			wait_time_jiffies);
		cur_ktime = ktime_get();

		SDE_EVT32(drm_id, hw_id, rc, ktime_to_ms(cur_ktime),
			timeout_ms, atomic_read(info->atomic_cnt),
			info->count_check);

		/* Make an early exit if the condition is already satisfied */
		if ((atomic_read(info->atomic_cnt) < info->count_check) &&
				(info->count_check < curr_atomic_cnt)) {
			rc = true;
			break;
		}

	/* If we timed out, counter is valid and time is less, wait again */
	} while ((atomic_read(info->atomic_cnt) != info->count_check) &&
			(rc == 0) &&
			(ktime_compare_safe(exp_ktime, cur_ktime) > 0));

	return rc;
}

int sde_encoder_helper_hw_fence_extended_wait(struct sde_encoder_phys *phys_enc,
	struct sde_hw_ctl *ctl, struct sde_encoder_wait_info *wait_info, int wait_type)
{
	int ret = -ETIMEDOUT;
	s64 standard_kickoff_timeout_ms = wait_info->timeout_ms;
	int timeout_iters = EXTENDED_KICKOFF_TIMEOUT_ITERS;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(phys_enc->parent);

	wait_info->timeout_ms = EXTENDED_KICKOFF_TIMEOUT_MS;

	while (ret == -ETIMEDOUT && timeout_iters--) {
		/* if dma_fence is signaled, avoid extended wait */
		if (sde_crtc_is_fence_signaled(phys_enc->parent->crtc)) {
			/* timed-out waiting and no sw-override support for hw-fences */
			if (!ctl) {
				SDE_ERROR("invalid argument(s)\n");
				break;
			}
			if (!ctl->ops.hw_fence_trigger_sw_override[disp_op]) {
				if (IS_DISP_OP_HWIO(disp_op))
					SDE_ERROR("undefined hw_fence_trigger_sw_override op\n");
				break;
			}

			/*
			 * In case the sw and hw fences were triggered at the same time,
			 * wait the standard kickoff time one more time. Only override if
			 * we timeout again.
			 */
			wait_info->timeout_ms = standard_kickoff_timeout_ms;
			ret = sde_encoder_helper_wait_for_irq(phys_enc, wait_type, wait_info);
			if (ret == -ETIMEDOUT) {
				sde_encoder_helper_hw_fence_sw_override(phys_enc, ctl);

				/*
				 * wait the original timeout time again if we
				 * did sw override due to fence being signaled
				 */
				ret = sde_encoder_helper_wait_for_irq(phys_enc, wait_type,
					wait_info);
			}
			break;
		}
		ret = sde_encoder_helper_wait_for_irq(phys_enc, wait_type, wait_info);
	}

	/* reset the timeout value */
	wait_info->timeout_ms = standard_kickoff_timeout_ms;

	return ret;
}

bool sde_encoder_is_primary_display(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	return sde_enc &&
		(sde_enc->disp_info.display_type ==
		SDE_CONNECTOR_PRIMARY);
}

bool sde_encoder_is_built_in_display(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	return sde_enc &&
		(sde_enc->disp_info.display_type == SDE_CONNECTOR_PRIMARY ||
		sde_enc->disp_info.display_type == SDE_CONNECTOR_SECONDARY);
}

bool sde_encoder_is_dsi_display(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	return sde_enc &&
		(sde_enc->disp_info.intf_type == DRM_MODE_CONNECTOR_DSI);
}

bool sde_encoder_is_edp_display(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	return sde_enc &&
		(sde_enc->disp_info.intf_type == DRM_MODE_CONNECTOR_eDP);
}

int sde_encoder_in_cont_splash(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	return sde_enc && sde_enc->cur_master &&
		sde_enc->cur_master->cont_splash_enabled;
}

bool sde_encoder_smooth_dimming_in_progress(struct drm_encoder *enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(enc);
	struct sde_connector *sde_conn;

	if (!sde_enc || !sde_enc->cur_master || !sde_enc->cur_master->connector)
		return false;

	sde_conn = to_sde_connector(sde_enc->cur_master->connector);

	SDE_EVT32(sde_enc->disp_info.vrr_caps.video_psr_support,
		sde_conn->bl_vrr.bl_increment_in_progress);

	return sde_enc->disp_info.vrr_caps.video_psr_support &&
			sde_conn->bl_vrr.bl_increment_in_progress;
}

bool sde_encoder_is_psr_supported(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	return sde_enc &&
		sde_enc->disp_info.vrr_caps.video_psr_support;
}

void sde_encoder_helper_report_irq_timeout(struct sde_encoder_phys *phys_enc,
		enum sde_intr_idx intr_idx)
{
	SDE_EVT32(DRMID(phys_enc->parent),
			phys_enc->intf_idx - INTF_0,
			phys_enc->hw_pp->idx - PINGPONG_0,
			intr_idx);
	SDE_ERROR_PHYS(phys_enc, "irq %d timeout\n", intr_idx);

	if (phys_enc->parent_ops.handle_frame_done)
		phys_enc->parent_ops.handle_frame_done(
				phys_enc->parent, phys_enc,
				SDE_ENCODER_FRAME_EVENT_ERROR);
}

void sde_encoder_register_events_on_resume(struct drm_encoder *enc)
{
	struct sde_encoder_virt *sde_enc;
	enum msm_disp_op disp_op;

	if (!enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(enc);
	disp_op = sde_encoder_get_disp_op(enc);

	SDE_EVT32(SDE_EVTLOG_FUNC_ENTRY);
	SDE_INFO("event registration on resume\n");
	/* 1. Register power event FIRST */
	if (sde_enc->hal_ops.register_power_event_notify[disp_op])
		sde_enc->hal_ops.register_power_event_notify[disp_op](sde_enc, true);

	/* 2. Register remaining HW events */
	if (sde_enc->hal_ops.enable_hw_event[disp_op]) {
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc, MSM_ENC_VBLANK, true);
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc, MSM_ENC_COMMIT_DONE, true);
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc, MSM_ENC_TX_COMPLETE, true);
	}
}

void sde_encoder_deregister_events_on_suspend(struct drm_encoder *encoder)
{
	struct sde_encoder_virt *sde_enc;
	enum msm_disp_op disp_op;
	struct hfi_encoder *hfi_enc;

	if (!encoder) {
		SDE_ERROR("Invalid encoder\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(encoder);
	disp_op = sde_encoder_get_disp_op(encoder);
	hfi_enc = to_hfi_encoder(sde_enc);

	SDE_INFO("event deregistration on suspend\n");
	SDE_EVT32(SDE_EVTLOG_FUNC_ENTRY);

	// Only proceed for CMD mode encoders
	if (sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_CMD_MODE)) {
		if (sde_enc->hal_ops.enable_hw_event[disp_op]) {

			if(hfi_enc->hw_events_state[MSM_ENC_VBLANK].state)
			sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc, MSM_ENC_VBLANK, false);

			if(hfi_enc->hw_events_state[MSM_ENC_COMMIT_DONE].state)
			sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc, MSM_ENC_COMMIT_DONE, false);

			if(hfi_enc->hw_events_state[MSM_ENC_TX_COMPLETE].state)
			sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc, MSM_ENC_TX_COMPLETE, false);
		}

		if (sde_enc->hal_ops.register_power_event_notify[disp_op]){
			SDE_INFO("QIPL unregister the power_event while suspend");
			sde_enc->hal_ops.register_power_event_notify[disp_op](sde_enc, false);
		}
	}
}

int sde_encoder_set_offload_mode(struct drm_encoder *drm_enc, int enable)
{

	struct sde_encoder_virt *sde_enc;
	enum msm_disp_op disp_op;
	struct sde_kms *sde_kms;
	int ret = 0;

	SDE_INFO("display: offload mode is %d\n", enable);
	SDE_EVT32(enable, __func__, "offload mode");

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_enc) {
		SDE_ERROR("invalid sde encoder\n");
		return -EINVAL;
	}

	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms) {
		SDE_ERROR("sde kms is not available\n");
		return -EINVAL;
	}

	if (!sde_kms->hfi_kms) {
		SDE_ERROR("hfi_kms is not available for trace_event cfg\n");
		return -EOPNOTSUPP;
	}

	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (!sde_enc->hal_ops.enable_hw_event[disp_op]) {
		SDE_ERROR("enable_hw_event not available for disp_op %d\n", disp_op);
		return -EOPNOTSUPP;
	}

 	/* Wait for previous frame submission to complete before changing offload mode */
	ret = sde_encoder_wait_for_event(drm_enc, MSM_ENC_TX_COMPLETE);
	if (ret && ret != -EWOULDBLOCK) {
		SDE_ERROR_ENC(sde_enc, "wait for tx complete failed %d\n", ret);
		SDE_EVT32(DRMID(drm_enc), ret, SDE_EVTLOG_ERROR);
		return ret;
	}

	if (!enable) {
		hfi_kms_send_trace_cfg(sde_kms->hfi_kms, HFI_TRUE);
		sde_enc->hal_ops.register_power_event_notify[disp_op](sde_enc,
			true);
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc,
			MSM_ENC_VBLANK, true);
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc,
			MSM_ENC_COMMIT_DONE, true);
		sde_enc->hal_ops.enable_hw_event[disp_op] (sde_enc,
			MSM_ENC_TX_COMPLETE, true);
		SDE_DEBUG("register HW events for offload\n");
	} else {
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc,
			MSM_ENC_VBLANK, false);
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc,
			MSM_ENC_COMMIT_DONE, false);
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc,
			MSM_ENC_TX_COMPLETE, false);
		sde_enc->hal_ops.register_power_event_notify[disp_op](sde_enc,
			false);
		hfi_kms_send_trace_cfg(sde_kms->hfi_kms, HFI_FALSE);
		SDE_DEBUG("deregister HW events for offload\n");
	}

	return 0;
}

int sde_encoder_helper_wait_for_irq(struct sde_encoder_phys *phys_enc,
		enum sde_intr_idx intr_idx,
		struct sde_encoder_wait_info *wait_info)
{
	struct sde_encoder_irq *irq;
	u32 irq_status;
	int ret, i;

	if (!phys_enc || !phys_enc->hw_pp || !wait_info || intr_idx >= INTR_IDX_MAX) {
		SDE_ERROR("invalid params\n");
		return -EINVAL;
	}
	irq = &phys_enc->irq[intr_idx];

	/* note: do master / slave checking outside */

	/* return EWOULDBLOCK since we know the wait isn't necessary */
	if (phys_enc->enable_state == SDE_ENC_DISABLED) {
		SDE_ERROR_PHYS(phys_enc, "encoder is disabled\n");
		SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
				irq->irq_idx, intr_idx, SDE_EVTLOG_ERROR);
		return -EWOULDBLOCK;
	}

	if (irq->irq_idx < 0) {
		SDE_DEBUG_PHYS(phys_enc, "irq %s hw %d disabled, skip wait\n",
				irq->name, irq->hw_idx);
		SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
				irq->irq_idx);
		return 0;
	}

	SDE_DEBUG_PHYS(phys_enc, "pending_cnt %d\n",
			atomic_read(wait_info->atomic_cnt));
	SDE_EVT32_VERBOSE(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
		irq->irq_idx, phys_enc->hw_pp->idx - PINGPONG_0,
		atomic_read(wait_info->atomic_cnt), SDE_EVTLOG_FUNC_ENTRY);

	/*
	 * Some module X may disable interrupt for longer duration
	 * and it may trigger all interrupts including timer interrupt
	 * when module X again enable the interrupt.
	 * That may cause interrupt wait timeout API in this API.
	 * It is handled by split the wait timer in two halves.
	 */

	for (i = 0; i < EVT_TIME_OUT_SPLIT; i++) {
		ret = _sde_encoder_wait_timeout(DRMID(phys_enc->parent),
				irq->hw_idx,
				(wait_info->timeout_ms/EVT_TIME_OUT_SPLIT),
				wait_info);
		if (ret)
			break;
	}

	if (ret <= 0) {
		irq_status = sde_core_irq_read(phys_enc->sde_kms,
				irq->irq_idx, true);
		if (irq_status) {
			unsigned long flags;
			u32 flush_register;

			flush_register = sde_encoder_helper_get_ctl_flush(phys_enc);
			SDE_EVT32(DRMID(phys_enc->parent), intr_idx,
				irq->hw_idx, irq->irq_idx, phys_enc->hw_pp->idx - PINGPONG_0,
				atomic_read(wait_info->atomic_cnt), SDE_EVTLOG_FUNC_CASE1);
			SDE_DEBUG_PHYS(phys_enc, "done but irq %d not triggered\n", irq->irq_idx);
			local_irq_save(flags);
			irq->cb.func(phys_enc, irq->irq_idx);
			local_irq_restore(flags);
			ret = flush_register ? -ETIMEDOUT : 0;
		} else {
			ret = -ETIMEDOUT;
			SDE_EVT32(DRMID(phys_enc->parent), intr_idx,
				irq->hw_idx, irq->irq_idx,
				phys_enc->hw_pp->idx - PINGPONG_0,
				atomic_read(wait_info->atomic_cnt), irq_status,
				SDE_EVTLOG_ERROR);
		}
	} else {
		ret = 0;
		SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
			irq->irq_idx, phys_enc->hw_pp->idx - PINGPONG_0,
			atomic_read(wait_info->atomic_cnt), SDE_EVTLOG_FUNC_CASE2);
	}

	SDE_EVT32_VERBOSE(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
		irq->irq_idx, ret, phys_enc->hw_pp->idx - PINGPONG_0,
		atomic_read(wait_info->atomic_cnt), SDE_EVTLOG_FUNC_EXIT);

	return ret;
}

int sde_encoder_helper_register_irq(struct sde_encoder_phys *phys_enc,
		enum sde_intr_idx intr_idx)
{
	struct sde_encoder_irq *irq;
	struct msm_drm_private *priv;
	int ret = 0;

	priv = phys_enc->sde_kms->dev->dev_private;
	if (IS_DISP_OP_HFI(priv->disp_op))
		return 0;

	if (!phys_enc || intr_idx >= INTR_IDX_MAX) {
		SDE_ERROR("invalid params\n");
		return -EINVAL;
	}
	irq = &phys_enc->irq[intr_idx];

	if (irq->irq_idx >= 0) {
		SDE_DEBUG_PHYS(phys_enc,
				"skipping already registered irq %s type %d\n",
				irq->name, irq->intr_type);
		return 0;
	}

	irq->irq_idx = sde_core_irq_idx_lookup(phys_enc->sde_kms,
			irq->intr_type, irq->hw_idx);
	if (irq->irq_idx < 0) {
		SDE_ERROR_PHYS(phys_enc,
			"failed to lookup IRQ index for %s type:%d\n",
			irq->name, irq->intr_type);
		return -EINVAL;
	}

	ret = sde_core_irq_register_callback(phys_enc->sde_kms, irq->irq_idx,
			&irq->cb);
	if (ret) {
		SDE_ERROR_PHYS(phys_enc,
			"failed to register IRQ callback for %s\n",
			irq->name);
		irq->irq_idx = -EINVAL;
		return ret;
	}

	ret = sde_core_irq_enable(phys_enc->sde_kms, &irq->irq_idx, 1);
	if (ret) {
		SDE_ERROR_PHYS(phys_enc,
			"enable IRQ for intr:%s failed, irq_idx %d\n",
			irq->name, irq->irq_idx);

		sde_core_irq_unregister_callback(phys_enc->sde_kms,
				irq->irq_idx, &irq->cb);

		SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
				irq->irq_idx, SDE_EVTLOG_ERROR);
		irq->irq_idx = -EINVAL;
		return ret;
	}

	SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx, irq->irq_idx);
	SDE_DEBUG_PHYS(phys_enc, "registered irq %s idx: %d\n",
			irq->name, irq->irq_idx);

	return ret;
}

int sde_encoder_helper_unregister_irq(struct sde_encoder_phys *phys_enc,
		enum sde_intr_idx intr_idx)
{
	struct sde_encoder_irq *irq;
	struct msm_drm_private *priv;
	int ret;

	if (!phys_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	priv = phys_enc->sde_kms->dev->dev_private;
	if (IS_DISP_OP_HFI(priv->disp_op))
		return 0;
	irq = &phys_enc->irq[intr_idx];

	/* silently skip irqs that weren't registered */
	if (irq->irq_idx < 0) {
		SDE_ERROR(
			"extra unregister irq, enc%d intr_idx:0x%x hw_idx:0x%x irq_idx:0x%x\n",
				DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
				irq->irq_idx);
		SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
				irq->irq_idx, SDE_EVTLOG_ERROR);
		return 0;
	}

	ret = sde_core_irq_disable(phys_enc->sde_kms, &irq->irq_idx, 1);
	if (ret)
		SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
				irq->irq_idx, ret, SDE_EVTLOG_ERROR);

	ret = sde_core_irq_unregister_callback(phys_enc->sde_kms, irq->irq_idx,
			&irq->cb);
	if (ret)
		SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx,
				irq->irq_idx, ret, SDE_EVTLOG_ERROR);

	SDE_EVT32(DRMID(phys_enc->parent), intr_idx, irq->hw_idx, irq->irq_idx);
	SDE_DEBUG_PHYS(phys_enc, "unregistered %d\n", irq->irq_idx);

	irq->irq_idx = -EINVAL;

	return 0;
}

void sde_encoder_get_hw_resources(struct drm_encoder *drm_enc,
		struct sde_encoder_hw_resources *hw_res,
		struct drm_connector_state *conn_state)
{
	struct sde_encoder_virt *sde_enc = NULL;
	int ret, i = 0;

	if (!hw_res || !drm_enc || !conn_state || !hw_res->comp_info) {
		SDE_ERROR("rc %d, drm_enc %d, res %d, state %d, comp-info %d\n",
				-EINVAL, !drm_enc, !hw_res, !conn_state,
				hw_res ? !hw_res->comp_info : 0);
		return;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	SDE_DEBUG_ENC(sde_enc, "\n");

	hw_res->display_num_of_h_tiles = sde_enc->display_num_of_h_tiles;
	hw_res->display_type = sde_enc->disp_info.display_type;

	/* Query resources used by phys encs, expected to be without overlap */
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys && phys->ops.get_hw_resources)
			phys->ops.get_hw_resources(phys, hw_res, conn_state);
	}

	/*
	 * NOTE: Do not use sde_encoder_get_mode_info here as this function is
	 * called from atomic_check phase. Use the below API to get mode
	 * information of the temporary conn_state passed
	 */
	ret = sde_connector_state_get_topology(conn_state, &hw_res->topology);
	if (ret)
		SDE_ERROR("failed to get topology ret %d\n", ret);

	ret = sde_connector_state_get_compression_info(conn_state,
			hw_res->comp_info);
	if (ret)
		SDE_ERROR("failed to get compression info ret %d\n", ret);
}

void sde_encoder_destroy(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;
	int i = 0;
	unsigned int num_encs;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	SDE_DEBUG_ENC(sde_enc, "\n");
	num_encs = sde_enc->num_phys_encs;

	mutex_lock(&sde_enc->enc_lock);
	sde_rsc_client_destroy(sde_enc->rsc_client);

	for (i = 0; i < num_encs; i++) {
		struct sde_encoder_phys *phys;

		phys = sde_enc->phys_vid_encs[i];
		if (phys && phys->ops.destroy) {
			phys->ops.destroy(phys);
			--sde_enc->num_phys_encs;
			sde_enc->phys_vid_encs[i] = NULL;
			sde_enc->phys_encs[i] = NULL;
		}

		phys = sde_enc->phys_cmd_encs[i];
		if (phys && phys->ops.destroy) {
			phys->ops.destroy(phys);
			--sde_enc->num_phys_encs;
			sde_enc->phys_cmd_encs[i] = NULL;
			sde_enc->phys_encs[i] = NULL;
		}

		phys = sde_enc->phys_encs[i];
		if (phys && phys->ops.destroy) {
			phys->ops.destroy(phys);
			--sde_enc->num_phys_encs;
			sde_enc->phys_encs[i] = NULL;
		}
	}

	if (sde_enc->num_phys_encs)
		SDE_ERROR_ENC(sde_enc, "expected 0 num_phys_encs not %d\n",
				sde_enc->num_phys_encs);
	sde_enc->num_phys_encs = 0;
	mutex_unlock(&sde_enc->enc_lock);

	drm_encoder_cleanup(drm_enc);
	mutex_destroy(&sde_enc->enc_lock);

	kfree(sde_enc->input_handler);
	sde_enc->input_handler = NULL;

	kfree(sde_enc);
}

void sde_encoder_helper_update_intf_cfg(
		struct sde_encoder_phys *phys_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_hw_intf_cfg_v1 *intf_cfg;
	enum sde_3d_blend_mode mode_3d;
	enum msm_disp_op disp_op;

	if (!phys_enc || !phys_enc->hw_pp) {
		SDE_ERROR("invalid args, encoder %d\n", !phys_enc);
		return;
	}

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	sde_enc = to_sde_encoder_virt(phys_enc->parent);
	intf_cfg = &sde_enc->cur_master->intf_cfg_v1;

	SDE_DEBUG_ENC(sde_enc,
			"intf_cfg updated for %d at idx %d\n",
			phys_enc->intf_idx,
			intf_cfg->intf_count);


	/* setup interface configuration */
	if (intf_cfg->intf_count >= MAX_INTF_PER_CTL_V1) {
		pr_err("invalid inf_count %d\n", intf_cfg->intf_count);
		return;
	}
	intf_cfg->intf[intf_cfg->intf_count++] = phys_enc->intf_idx;
	if (phys_enc == sde_enc->cur_master) {
		if (sde_enc->cur_master->intf_mode == INTF_MODE_CMD)
			intf_cfg->intf_mode_sel = SDE_CTL_MODE_SEL_CMD;
		else
			intf_cfg->intf_mode_sel = SDE_CTL_MODE_SEL_VID;
	}

	/**
	 * configure this interface as master for split display.
	 * With Dual DPU sync enabled, configure DPU_MASTER, DPU_SLAVE
	 * with this intf as master.
	 */
	if (sde_encoder_phys_has_role_master_dpu_master_intf(phys_enc) ||
		sde_encoder_phys_has_role_slave_dpu_master_intf(phys_enc))
		intf_cfg->intf_master = phys_enc->hw_intf->idx;

	/* setup which pp blk will connect to this intf */
	if (phys_enc->hw_intf->ops.bind_pingpong_blk[disp_op])
		phys_enc->hw_intf->ops.bind_pingpong_blk[disp_op](
				phys_enc->hw_intf,
				true,
				phys_enc->hw_pp->idx);


	/*setup merge_3d configuration */
	mode_3d = sde_encoder_helper_get_3d_blend_mode(phys_enc);

	if (mode_3d && phys_enc->hw_pp->merge_3d &&
			intf_cfg->merge_3d_count < MAX_MERGE_3D_PER_CTL_V1)
		intf_cfg->merge_3d[intf_cfg->merge_3d_count++] =
			phys_enc->hw_pp->merge_3d->idx;

	if (phys_enc->hw_pp->ops.setup_3d_mode[disp_op])
		phys_enc->hw_pp->ops.setup_3d_mode[disp_op](phys_enc->hw_pp,
				mode_3d);
}

void sde_encoder_helper_split_config(
		struct sde_encoder_phys *phys_enc,
		enum sde_intf interface)
{
	struct sde_encoder_virt *sde_enc;
	struct split_pipe_cfg *cfg;
	struct sde_hw_mdp *hw_mdptop;
	enum sde_rm_topology_name topology;
	struct msm_display_info *disp_info;
	enum msm_disp_op disp_op;

	if (!phys_enc || !phys_enc->hw_mdptop || !phys_enc->parent) {
		SDE_ERROR("invalid arg(s), encoder %d\n", !phys_enc);
		return;
	}

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	sde_enc = to_sde_encoder_virt(phys_enc->parent);
	hw_mdptop = phys_enc->hw_mdptop;
	disp_info = &sde_enc->disp_info;
	cfg = &phys_enc->hw_intf->cfg;
	memset(cfg, 0, sizeof(*cfg));

	if (disp_info->intf_type != DRM_MODE_CONNECTOR_DSI)
		return;

	if (disp_info->capabilities & MSM_DISPLAY_SPLIT_LINK)
		cfg->split_link_en = true;

	/**
	 * disable split modes since encoder will be operating in as the only
	 * encoder, either for the entire use case in the case of, for example,
	 * single DSI, or for this frame in the case of left/right only partial
	 * update. In Dual DPU sync solo mode, only one encoder will be
	 * operating in master and slave DPU.
	 */
	if (phys_enc->split_role == ENC_ROLE_SOLO || sde_encoder_master_in_solo_mode(phys_enc)) {
		if (hw_mdptop->ops.setup_split_pipe[disp_op])
			hw_mdptop->ops.setup_split_pipe[disp_op](hw_mdptop, cfg);
		if (hw_mdptop->ops.setup_pp_split[disp_op])
			hw_mdptop->ops.setup_pp_split[disp_op](hw_mdptop, cfg);
		return;
	}

	cfg->en = true;
	cfg->mode = phys_enc->intf_mode;
	cfg->intf = interface;

	if (cfg->en && phys_enc->ops.needs_single_flush &&
			phys_enc->ops.needs_single_flush(phys_enc))
		cfg->split_flush_en = true;

	topology = sde_connector_get_topology_name(phys_enc->connector);
	if (topology == SDE_RM_TOPOLOGY_PPSPLIT)
		cfg->pp_split_slave = cfg->intf;
	else
		cfg->pp_split_slave = INTF_MAX;

	if (sde_encoder_phys_has_role_master_dpu_master_intf(phys_enc) ||
		sde_encoder_phys_has_role_slave_dpu_master_intf(phys_enc)) {
		SDE_DEBUG_ENC(sde_enc, "enable %d\n", cfg->en);

		if (hw_mdptop->ops.setup_split_pipe[disp_op])
			hw_mdptop->ops.setup_split_pipe[disp_op](hw_mdptop, cfg);
	} else if (sde_enc->hw_pp[0]) {
		/*
		 * slave encoder
		 * - determine split index from master index,
		 *   assume master is first pp
		 */
		cfg->pp_split_index = sde_enc->hw_pp[0]->idx - PINGPONG_0;
		SDE_DEBUG_ENC(sde_enc, "master using pp%d\n",
				cfg->pp_split_index);

		if (hw_mdptop->ops.setup_pp_split[disp_op])
			hw_mdptop->ops.setup_pp_split[disp_op](hw_mdptop, cfg);
	}
}

bool sde_encoder_is_self_refresh_completed(struct sde_encoder_virt *sde_enc)
{
	if (!sde_enc || !sde_enc->cur_master)
		return false;

	return sde_enc->cur_master->sde_vrr_cfg.min_sr_state == SDE_MIN_SR_COMPLETE;
}

bool sde_encoder_in_clone_mode(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	int i = 0;

	if (!drm_enc)
		return false;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc)
		return false;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys && phys->in_clone_mode)
			return true;
	}

	return false;
}

bool sde_encoder_is_cwb_disabling(struct drm_encoder *drm_enc,
	struct drm_crtc *crtc)
{
	struct sde_encoder_virt *sde_enc;
	int i;

	if (!drm_enc)
		return false;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (sde_enc->disp_info.intf_type != DRM_MODE_CONNECTOR_VIRTUAL ||
			sde_enc->crtc != crtc)
		return false;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (sde_encoder_phys_is_cwb_disabling(phys, crtc))
			return true;
	}

	return false;
}

void sde_encoder_set_clone_mode(struct drm_encoder *drm_enc,
	 struct drm_crtc_state *crtc_state)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_crtc_state *sde_crtc_state;
	int i = 0;

	if (!drm_enc || !crtc_state) {
		SDE_DEBUG("invalid params\n");
		return;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);
	sde_crtc_state = to_sde_crtc_state(crtc_state);

	if ((sde_enc->disp_info.intf_type != DRM_MODE_CONNECTOR_VIRTUAL) ||
		(!(sde_crtc_state->cwb_enc_mask & drm_encoder_mask(drm_enc))))
		return;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys) {
			phys->in_clone_mode = true;
			SDE_DEBUG("enc:%d phys state:%d\n", DRMID(drm_enc), phys->enable_state);
		}
	}

	sde_crtc_state->cached_cwb_enc_mask = sde_crtc_state->cwb_enc_mask;
	sde_crtc_state->cwb_enc_mask = 0;
}

static int _sde_encoder_atomic_check_phys_enc(struct sde_encoder_virt *sde_enc,
	struct drm_crtc_state *crtc_state,
	struct drm_connector_state *conn_state)
{
	const struct drm_display_mode *mode;
	struct drm_display_mode *adj_mode;
	int i = 0;
	int ret = 0;

	mode = &crtc_state->mode;
	adj_mode = &crtc_state->adjusted_mode;

	/* perform atomic check on the first physical encoder (master) */
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys && phys->ops.atomic_check)
			ret = phys->ops.atomic_check(phys, crtc_state,
					conn_state);
		else if (phys && phys->ops.mode_fixup)
			if (!phys->ops.mode_fixup(phys, mode, adj_mode))
				ret = -EINVAL;

		if (ret) {
			SDE_ERROR_ENC(sde_enc,
					"mode unsupported, phys idx %d\n", i);
			break;
		}
	}

	return ret;
}

static int _sde_encoder_atomic_check_pu_roi(struct sde_encoder_virt *sde_enc,
	struct drm_crtc_state *crtc_state, struct drm_connector_state *conn_state,
	struct sde_connector_state *sde_conn_state, struct sde_crtc_state *sde_crtc_state)
{
	struct drm_display_mode *mode = &crtc_state->adjusted_mode;
	int ret = 0;

	if (crtc_state->mode_changed || crtc_state->active_changed) {
		struct sde_rect mode_roi, roi;
		u32 width, height;

		sde_crtc_get_resolution(crtc_state->crtc, crtc_state, mode, &width, &height);
		mode_roi.x = 0;
		mode_roi.y = 0;
		mode_roi.w = width;
		mode_roi.h = height;

		if (sde_conn_state->rois.num_rects) {
			sde_kms_rect_merge_rectangles(&sde_conn_state->rois, &roi);
			if (!sde_kms_rect_is_equal(&mode_roi, &roi)) {
				SDE_ERROR_ENC(sde_enc,
					"roi (%d,%d,%d,%d) on connector invalid during modeset\n",
					roi.x, roi.y, roi.w, roi.h);
				ret = -EINVAL;
			}
		}

		if (sde_crtc_state->user_roi_list.num_rects) {
			sde_kms_rect_merge_rectangles(&sde_crtc_state->user_roi_list, &roi);
			if (!sde_kms_rect_is_equal(&mode_roi, &roi)) {
				SDE_ERROR_ENC(sde_enc,
					"roi (%d,%d,%d,%d) on crtc invalid during modeset\n",
					roi.x, roi.y, roi.w, roi.h);
				ret = -EINVAL;
			}
		}
	}

	return ret;
}

static int _sde_encoder_atomic_check_reserve(struct drm_encoder *drm_enc,
	struct drm_crtc_state *crtc_state,
	struct drm_connector_state *conn_state,
	struct sde_encoder_virt *sde_enc, struct sde_kms *sde_kms,
	struct sde_connector *sde_conn,
	struct sde_connector_state *sde_conn_state)
{
	int ret = 0;
	struct drm_display_mode *adj_mode = &crtc_state->adjusted_mode;
	struct msm_sub_mode sub_mode;

	if (sde_conn && msm_atomic_needs_modeset(crtc_state, conn_state)) {
		struct msm_display_topology *topology = NULL;

		ret = sde_connector_state_get_sub_mode(conn_state, &sub_mode);
		if (ret) {
			SDE_ERROR_ENC(sde_enc, "failed to get sub mode, rc=%d\n", ret);
			return ret;
		}

		ret = sde_connector_get_mode_info(&sde_conn->base,
				adj_mode, &sub_mode, &sde_conn_state->mode_info);
		if (ret) {
			SDE_ERROR_ENC(sde_enc,
				"failed to get mode info, rc = %d\n", ret);
			return ret;
		}

		if (sde_conn_state->mode_info.comp_info.comp_type &&
			sde_conn_state->mode_info.comp_info.comp_ratio >=
					MSM_DISPLAY_COMPRESSION_RATIO_MAX) {
			SDE_ERROR_ENC(sde_enc,
				"invalid compression ratio: %d\n",
				sde_conn_state->mode_info.comp_info.comp_ratio);
			ret = -EINVAL;
			return ret;
		}

		/* Reserve dynamic resources, indicating atomic_check phase */
		ret = sde_rm_reserve(&sde_kms->rm, drm_enc, crtc_state,
			conn_state, true);
		if (ret) {
			if (ret != -EAGAIN)
				SDE_ERROR_ENC(sde_enc,
					"RM failed to reserve resources, rc = %d\n", ret);
			return ret;
		}

		/**
		 * Update connector state with the topology selected for the
		 * resource set validated. Reset the topology if we are
		 * de-activating crtc.
		 */
		if (crtc_state->active) {
			topology = &sde_conn_state->mode_info.topology;
			ret = sde_rm_update_topology(&sde_kms->rm,
					conn_state, topology);
			if (ret) {
				SDE_ERROR_ENC(sde_enc,
					"RM failed to update topology, rc: %d\n", ret);
				return ret;
			}
		}

		ret = sde_connector_set_blob_data(conn_state->connector,
				conn_state,
				CONNECTOR_PROP_SDE_INFO);
		if (ret) {
			SDE_ERROR_ENC(sde_enc,
				"connector failed to update info, rc: %d\n",
				ret);
			return ret;
		}
	}

	return ret;
}

static void _sde_encoder_get_qsync_fps_callback(struct drm_encoder *drm_enc,
	u32 *qsync_fps, struct drm_connector_state *conn_state, struct sde_connector *sde_conn)
{
	struct sde_encoder_virt *sde_enc;
	int rc = 0;

	if (!qsync_fps)
		return;

	*qsync_fps = 0;
	if (!drm_enc) {
		SDE_ERROR("invalid drm encoder\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_enc->cur_master && !sde_conn) {
		SDE_ERROR("invalid qsync settings %d %d\n", !sde_enc->cur_master,
			!sde_conn);
		return;
	}

	if (!sde_conn)
		sde_conn = to_sde_connector(sde_enc->cur_master->connector);

	if (sde_conn && sde_conn->ops.get_qsync_min_fps)
		rc = sde_conn->ops.get_qsync_min_fps(conn_state);

	if (rc < 0) {
		SDE_ERROR("invalid qsync min fps %d\n", rc);
		return;
	}

	*qsync_fps = rc;
}

static int _sde_encoder_avr_step_check(struct sde_connector *sde_conn,
		struct sde_connector_state *sde_conn_state)
{
	u32 nom_fps = drm_mode_vrefresh(sde_conn_state->msm_mode.base);
	u32 min_fps, step_fps = 0;
	u32 vtotal = sde_conn_state->msm_mode.base->vtotal;
	u32 qsync_mode = sde_connector_get_property(&sde_conn_state->base,
			CONNECTOR_PROP_QSYNC_MODE);
	u32 avr_step_state = sde_connector_get_property(&sde_conn_state->base,
			CONNECTOR_PROP_AVR_STEP_STATE);

	if (sde_conn->vrr_caps.arp_support ||
		sde_conn->vrr_caps.video_psr_support) {
		avr_step_state = AVR_STEP_ENABLE;
		qsync_mode = SDE_RM_QSYNC_CONTINUOUS_MODE;
	}

	if ((avr_step_state != AVR_STEP_ENABLE) || !sde_conn->ops.get_avr_step_fps)
		return 0;

	if (!qsync_mode && avr_step_state) {
		SDE_ERROR("invalid config: avr-step enabled without qsync\n");
		return -EINVAL;
	}

	step_fps = sde_conn->ops.get_avr_step_fps(&sde_conn_state->base);

	_sde_encoder_get_qsync_fps_callback(sde_conn_state->base.best_encoder, &min_fps,
		&sde_conn_state->base, sde_conn);
	if (!min_fps || !nom_fps || step_fps % nom_fps || step_fps % min_fps
			|| step_fps < nom_fps || (vtotal * nom_fps) % step_fps) {
		SDE_ERROR("invalid avr_step rate! nom:%u min:%u step:%u vtotal:%u\n", nom_fps,
				min_fps, step_fps, vtotal);
		return -EINVAL;
	}

	return 0;
}

static int _sde_encoder_atomic_check_qsync(struct sde_connector *sde_conn,
		struct sde_connector_state *sde_conn_state)
{
	int rc = 0;
	bool qsync_dirty, has_modeset, ept;
	struct drm_connector_state *conn_state = &sde_conn_state->base;
	u32 qsync_mode;

	has_modeset = sde_crtc_atomic_check_has_modeset(conn_state->state, conn_state->crtc);
	qsync_dirty = msm_property_is_dirty(&sde_conn->property_info,
			&sde_conn_state->property_state, CONNECTOR_PROP_QSYNC_MODE);
	ept = msm_property_is_dirty(&sde_conn->property_info,
				&sde_conn_state->property_state, CONNECTOR_PROP_EPT);

	if (has_modeset && qsync_dirty &&
		(msm_is_mode_seamless_poms(&sde_conn_state->msm_mode) ||
			msm_is_mode_seamless_dyn_clk(&sde_conn_state->msm_mode))) {
		SDE_ERROR("invalid qsync update during modeset priv flag:%x\n",
				sde_conn_state->msm_mode.private_flags);
		return -EINVAL;
	}

	qsync_mode = sde_connector_get_property(conn_state, CONNECTOR_PROP_QSYNC_MODE);

	if ((sde_conn->vrr_caps.arp_support || sde_conn->vrr_caps.video_psr_support)
			&& (qsync_mode != SDE_RM_QSYNC_CONTINUOUS_MODE))
		qsync_dirty = true;

	if (qsync_dirty || (qsync_mode && has_modeset))
		rc =  _sde_encoder_avr_step_check(sde_conn, sde_conn_state);

	return rc;
}

static int sde_encoder_virt_atomic_check(
	struct drm_encoder *drm_enc, struct drm_crtc_state *crtc_state,
	struct drm_connector_state *conn_state)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_kms *sde_kms;
	const struct drm_display_mode *mode;
	struct drm_display_mode *adj_mode;
	struct sde_connector *sde_conn = NULL;
	struct sde_connector_state *sde_conn_state = NULL;
	struct sde_crtc_state *sde_crtc_state = NULL;
	enum sde_rm_topology_name old_top;
	enum sde_rm_topology_name top_name;
	struct msm_display_info *disp_info;
	int ret = 0;

	if (!drm_enc || !crtc_state || !conn_state) {
		SDE_ERROR("invalid arg(s), drm_enc %d, crtc/conn state %d/%d\n",
				!drm_enc, !crtc_state, !conn_state);
		return -EINVAL;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	disp_info = &sde_enc->disp_info;
	SDE_DEBUG_ENC(sde_enc, "\n");

	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms)
		return -EINVAL;

	mode = &crtc_state->mode;
	adj_mode = &crtc_state->adjusted_mode;
	sde_conn = to_sde_connector(conn_state->connector);
	sde_conn_state = to_sde_connector_state(conn_state);
	sde_crtc_state = to_sde_crtc_state(crtc_state);
	ret = sde_connector_set_msm_mode(conn_state, adj_mode);
	if (ret)
		return ret;

	SDE_EVT32(DRMID(drm_enc), crtc_state->mode_changed,
		crtc_state->active_changed, crtc_state->connectors_changed);

	ret = _sde_encoder_atomic_check_phys_enc(sde_enc, crtc_state,
			conn_state);
	if (ret)
		return ret;

	ret = _sde_encoder_atomic_check_pu_roi(sde_enc, crtc_state,
			conn_state, sde_conn_state, sde_crtc_state);
	if (ret)
		return ret;

	/**
	 * record topology in previous atomic state to be able to handle
	 * topology transitions correctly.
	 */
	old_top  = sde_connector_get_property(conn_state,
				CONNECTOR_PROP_TOPOLOGY_NAME);
	ret = sde_connector_set_old_topology_name(conn_state, old_top);
	if (ret)
		return ret;

	ret = _sde_encoder_atomic_check_reserve(drm_enc, crtc_state,
			conn_state, sde_enc, sde_kms, sde_conn, sde_conn_state);
	if (ret)
		return ret;

	top_name  = sde_connector_get_property(conn_state,
				CONNECTOR_PROP_TOPOLOGY_NAME);
	if ((disp_info->capabilities & MSM_DISPLAY_SPLIT_LINK) && crtc_state->active) {
		if ((top_name != SDE_RM_TOPOLOGY_DUALPIPE_3DMERGE) &&
			       (top_name != SDE_RM_TOPOLOGY_DUALPIPE_DSCMERGE)) {
			SDE_ERROR_ENC(sde_enc, "Splitlink check failed, top_name:%d",
					 top_name);
			return -EINVAL;
		}
	}

	ret = sde_connector_roi_v1_check_roi(conn_state);
	if (ret) {
		SDE_ERROR_ENC(sde_enc, "connector roi check failed, rc: %d",
				ret);
		return ret;
	}

	drm_mode_set_crtcinfo(adj_mode, 0);

	ret = _sde_encoder_atomic_check_qsync(sde_conn, sde_conn_state);

	SDE_EVT32(DRMID(drm_enc), adj_mode->flags,
		sde_conn_state->msm_mode.private_flags,
		old_top, drm_mode_vrefresh(adj_mode), adj_mode->hdisplay,
		adj_mode->vdisplay, adj_mode->htotal, adj_mode->vtotal, ret,
		DPUID(drm_enc->dev));

	return ret;
}

static void _sde_encoder_get_connector_roi(
		struct sde_encoder_virt *sde_enc,
		struct sde_rect *merged_conn_roi)
{
	struct drm_connector *drm_conn;
	struct sde_connector_state *c_state;

	if (!sde_enc || !merged_conn_roi)
		return;

	drm_conn = sde_enc->phys_encs[0]->connector;

	if (!drm_conn || !drm_conn->state)
		return;

	c_state = to_sde_connector_state(drm_conn->state);
	sde_kms_rect_merge_rectangles(&c_state->rois, merged_conn_roi);
}

static int _sde_encoder_update_roi(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct drm_connector *drm_conn;
	struct drm_display_mode *adj_mode;
	struct sde_rect roi;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder parameter\n");
		return -EINVAL;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc->crtc || !sde_enc->crtc->state) {
		SDE_ERROR("invalid crtc parameter\n");
		return -EINVAL;
	}

	if (!sde_enc->cur_master) {
		SDE_ERROR("invalid cur_master parameter\n");
		return -EINVAL;
	}

	adj_mode = &sde_enc->cur_master->cached_mode;
	drm_conn = sde_enc->cur_master->connector;

	_sde_encoder_get_connector_roi(sde_enc, &roi);
	if (sde_kms_rect_is_null(&roi)) {
		// Use the actual active width including overlap for internal calculations
		if (sde_enc && sde_enc->mode_info.overlap)
			roi.w = adj_mode->hdisplay + sde_enc->mode_info.overlap;
		else
			roi.w = adj_mode->hdisplay;
		roi.h = adj_mode->vdisplay;
	}

	memcpy(&sde_enc->prv_conn_roi, &sde_enc->cur_conn_roi,
			sizeof(sde_enc->prv_conn_roi));
	memcpy(&sde_enc->cur_conn_roi, &roi, sizeof(sde_enc->cur_conn_roi));

	return 0;
}

static void _sde_encoder_update_ppb_size(struct drm_encoder *drm_enc)
{
	struct sde_kms *sde_kms;
	struct sde_hw_mdp *hw_mdp;
	struct drm_display_mode *mode;
	struct sde_encoder_virt *sde_enc;
	u32 pixels_per_pp, num_lm_or_pp, latency_lines;
	int i;
	enum msm_disp_op disp_op;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder parameter\n");
		return;
	}

	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc->cur_master || !sde_enc->cur_master->connector) {
		SDE_ERROR_ENC(sde_enc, "invalid master or conn\n");
		return;
	}

	/* program only for realtime displays */
	if (sde_enc->disp_info.intf_type == DRM_MODE_CONNECTOR_VIRTUAL &&
		!sde_encoder_is_loopback_display(drm_enc))
		return;

	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms) {
		SDE_ERROR_ENC(sde_enc, "invalid sde_kms\n");
		return;
	}

	/* check if hw support is available, early return if not available */
	if (sde_kms->catalog->ppb_sz_program == SDE_PPB_SIZE_THRU_NONE)
		return;

	hw_mdp = sde_kms->hw_mdp;
	if (!hw_mdp) {
		SDE_ERROR_ENC(sde_enc, "invalid mdp top\n");
		return;
	}

	mode = &drm_enc->crtc->state->adjusted_mode;
	num_lm_or_pp = sde_enc->cur_channel_cnt;
	latency_lines = sde_kms->catalog->ppb_buf_max_lines;

	for (i = 0; i < num_lm_or_pp; i++) {
		struct sde_hw_pingpong *hw_pp = sde_enc->hw_pp[i];
		if (!hw_pp) {
			SDE_ERROR_ENC(sde_enc, "invalid hw_pp i:%d pp_cnt:%d\n", i, num_lm_or_pp);
			return;
		}

		if (hw_pp->ops.set_ppb_fifo_size[disp_op]) {
			hw_pp->overlap_per_pp = sde_enc->mode_info.overlap
								/ sde_enc->cur_channel_cnt;
			pixels_per_pp = mult_frac(mode->hdisplay, latency_lines, num_lm_or_pp);
			hw_pp->ops.set_ppb_fifo_size[disp_op](hw_pp, pixels_per_pp);

			SDE_EVT32(DRMID(drm_enc), i, hw_pp->idx, mode->hdisplay, pixels_per_pp,
					sde_kms->catalog->ppb_sz_program, SDE_EVTLOG_FUNC_CASE1);
			SDE_DEBUG_ENC(sde_enc, "hw-pp i:%d pp_cnt:%d pixels_per_pp:%d\n",
					i, num_lm_or_pp, pixels_per_pp);
		} else if (hw_mdp->ops.set_ppb_fifo_size[disp_op]) {
			struct sde_connector *sde_conn =
					to_sde_connector(sde_enc->cur_master->connector);

			if (!sde_conn || !sde_conn->max_mode_width) {
				SDE_DEBUG_ENC(sde_enc, "failed to get max horizantal resolution\n");
				return;
			}

			pixels_per_pp = mult_frac(sde_conn->max_mode_width,
					latency_lines, num_lm_or_pp);
			hw_mdp->ops.set_ppb_fifo_size[disp_op](hw_mdp, hw_pp->idx, pixels_per_pp);

			SDE_EVT32(DRMID(drm_enc), i, hw_pp->idx, sde_conn->max_mode_width,
					pixels_per_pp, sde_kms->catalog->ppb_sz_program,
					SDE_EVTLOG_FUNC_CASE2);
			SDE_DEBUG_ENC(sde_enc, "hw-pp i:%d pp_cnt:%d pixels_per_pp:%d\n",
					i, num_lm_or_pp, pixels_per_pp);
		} else if (IS_DISP_OP_HWIO(disp_op)) {
			SDE_ERROR_ENC(sde_enc, "invalid - ppb fifo size support is partial\n");
		}
	}
}

void sde_encoder_helper_vsync_config(struct sde_encoder_phys *phys_enc, u32 vsync_source)
{
	struct sde_vsync_source_cfg vsync_cfg = { 0 };
	struct sde_kms *sde_kms;
	struct sde_hw_mdp *hw_mdptop;
	struct sde_encoder_virt *sde_enc;
	int i;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(phys_enc->parent);

	sde_enc = to_sde_encoder_virt(phys_enc->parent);

	if (!sde_enc) {
		SDE_ERROR("invalid param sde_enc:%d\n", sde_enc != NULL);
		return;
	} else if (sde_enc->num_phys_encs > ARRAY_SIZE(sde_enc->hw_pp)) {
		SDE_ERROR("invalid num phys enc %d/%d\n",
				sde_enc->num_phys_encs,
				(int) ARRAY_SIZE(sde_enc->hw_pp));
		return;
	}

	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms) {
		SDE_ERROR("invalid sde_kms\n");
		return;
	}

	hw_mdptop = sde_kms->hw_mdp;
	if (!hw_mdptop) {
		SDE_ERROR("invalid mdptop\n");
		return;
	}

	if (hw_mdptop->ops.setup_vsync_source[disp_op]) {
		for (i = 0; i < sde_enc->num_phys_encs; i++)
			vsync_cfg.ppnumber[i] = sde_enc->hw_pp[i]->idx;

		vsync_cfg.pp_count = sde_enc->num_phys_encs;
		vsync_cfg.frame_rate = sde_enc->mode_info.frame_rate;
		vsync_cfg.vsync_source = vsync_source;

		hw_mdptop->ops.setup_vsync_source[disp_op](hw_mdptop, &vsync_cfg);
	}
}

static void _sde_encoder_update_vsync_source(struct sde_encoder_virt *sde_enc,
			struct msm_display_info *disp_info)
{
	struct sde_encoder_phys *phys;
	struct sde_connector *sde_conn;
	int i;
	u32 vsync_source;

	if (!sde_enc || !disp_info) {
		SDE_ERROR("invalid param sde_enc:%d or disp_info:%d\n",
					sde_enc != NULL, disp_info != NULL);
		return;
	} else if (sde_enc->num_phys_encs > ARRAY_SIZE(sde_enc->hw_pp)) {
		SDE_ERROR("invalid num phys enc %d/%d\n",
				sde_enc->num_phys_encs,
				(int) ARRAY_SIZE(sde_enc->hw_pp));
		return;
	}

	sde_conn = to_sde_connector(sde_enc->phys_encs[0]->connector);

	if (sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_CMD_MODE) ||
			disp_info->vrr_caps.arp_support ||
			disp_info->vrr_caps.video_psr_support) {

		if (disp_info->is_te_using_watchdog_timer || sde_conn->panel_dead)
			vsync_source = SDE_VSYNC_SOURCE_WD_TIMER_4 + sde_enc->te_source;
		else
			vsync_source = sde_enc->te_source;

		SDE_EVT32(DRMID(&sde_enc->base), vsync_source,
				disp_info->is_te_using_watchdog_timer);

		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			phys = sde_enc->phys_encs[i];

			if (phys && phys->ops.setup_vsync_source)
				phys->ops.setup_vsync_source(phys, vsync_source, disp_info);
		}
	}
}

static void sde_encoder_control_te(struct sde_encoder_virt *sde_enc, bool enable)
{
	struct sde_encoder_phys *phys;
	int i;

	if (!sde_enc) {
		SDE_ERROR("invalid sde encoder\n");
		return;
	}

	for (i = 0; i < sde_enc->num_phys_encs && i < ARRAY_SIZE(sde_enc->phys_encs); i++) {
		phys = sde_enc->phys_encs[i];
		if (phys && phys->ops.control_te)
			phys->ops.control_te(phys, enable);
	}
}

int sde_encoder_helper_switch_vsync(struct drm_encoder *drm_enc,
	 bool watchdog_te)
{
	struct sde_encoder_virt *sde_enc;
	struct msm_display_info disp_info;

	if (!drm_enc) {
		pr_err("invalid drm encoder\n");
		return -EINVAL;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);

	sde_encoder_control_te(sde_enc, false);

	memcpy(&disp_info, &sde_enc->disp_info, sizeof(disp_info));
	disp_info.is_te_using_watchdog_timer = watchdog_te;
	_sde_encoder_update_vsync_source(sde_enc, &disp_info);

	sde_encoder_control_te(sde_enc, true);

	return 0;
}

static int _sde_encoder_rsc_client_update_vsync_wait(
	struct drm_encoder *drm_enc, struct sde_encoder_virt *sde_enc,
	int wait_vblank_crtc_id)
{
	int wait_refcount = 0, ret = 0;
	int pipe = -1;
	int wait_count = 0;
	struct drm_crtc *primary_crtc;
	struct drm_crtc *crtc;

	crtc = sde_enc->crtc;

	if (wait_vblank_crtc_id)
		wait_refcount =
			sde_rsc_client_get_vsync_refcount(sde_enc->rsc_client);
	SDE_EVT32_VERBOSE(DRMID(drm_enc), wait_vblank_crtc_id, wait_refcount,
			SDE_EVTLOG_FUNC_ENTRY);

	if (crtc->base.id != wait_vblank_crtc_id) {
		primary_crtc = drm_crtc_find(drm_enc->dev,
				NULL, wait_vblank_crtc_id);
		if (!primary_crtc) {
			SDE_ERROR_ENC(sde_enc,
					"failed to find primary crtc id %d\n",
					wait_vblank_crtc_id);
			return -EINVAL;
		}
		pipe = drm_crtc_index(primary_crtc);
	}

	/**
	 * note: VBLANK is expected to be enabled at this point in
	 * resource control state machine if on primary CRTC
	 */
	for (wait_count = 0; wait_count < MAX_RSC_WAIT; wait_count++) {
		if (sde_rsc_client_is_state_update_complete(
				sde_enc->rsc_client))
			break;

		if (crtc->base.id == wait_vblank_crtc_id)
			ret = sde_encoder_wait_for_event(drm_enc,
					MSM_ENC_VBLANK);
		else
			drm_wait_one_vblank(drm_enc->dev, pipe);

		if (ret) {
			SDE_ERROR_ENC(sde_enc,
					"wait for vblank failed ret:%d\n", ret);
			/**
			 * rsc hardware may hang without vsync. avoid rsc hang
			 * by generating the vsync from watchdog timer.
			 */
			if (crtc->base.id == wait_vblank_crtc_id)
				sde_encoder_helper_switch_vsync(drm_enc, true);
		}
	}

	if (wait_count >= MAX_RSC_WAIT)
		SDE_EVT32(DRMID(drm_enc), wait_vblank_crtc_id, wait_count,
				SDE_EVTLOG_ERROR);

	if (wait_refcount)
		sde_rsc_client_reset_vsync_refcount(sde_enc->rsc_client);
	SDE_EVT32_VERBOSE(DRMID(drm_enc), wait_vblank_crtc_id, wait_refcount,
			SDE_EVTLOG_FUNC_EXIT);

	return ret;
}

static int _sde_encoder_rsc_state_trigger(struct drm_encoder *drm_enc, enum sde_rsc_state rsc_state)
{
	struct sde_encoder_virt *sde_enc;
	struct msm_display_info *disp_info;
	struct sde_rsc_cmd_config *rsc_config;
	struct drm_crtc *crtc;
	int wait_vblank_crtc_id = SDE_RSC_INVALID_CRTC_ID;
	int ret;

	/**
	 * Already checked drm_enc, sde_enc is valid in function
	 * _sde_encoder_update_rsc_client() which pass the parameters
	 * to this function.
	 */
	sde_enc = to_sde_encoder_virt(drm_enc);
	crtc = sde_enc->crtc;
	disp_info = &sde_enc->disp_info;
	rsc_config = &sde_enc->rsc_config;

	if (rsc_state != SDE_RSC_IDLE_STATE && !sde_enc->rsc_state_init
			&& (disp_info->display_type == SDE_CONNECTOR_PRIMARY)) {
		/* update it only once */
		sde_enc->rsc_state_init = true;

		ret = sde_rsc_client_state_update(sde_enc->rsc_client,
			rsc_state, rsc_config, crtc->base.id,
			&wait_vblank_crtc_id);
	} else {
		ret = sde_rsc_client_state_update(sde_enc->rsc_client,
			rsc_state, NULL, crtc->base.id,
			&wait_vblank_crtc_id);
	}

	/**
	 * if RSC performed a state change that requires a VBLANK wait, it will
	 * set wait_vblank_crtc_id to the CRTC whose VBLANK we must wait on.
	 *
	 * if we are the primary display, we will need to enable and wait
	 * locally since we hold the commit thread
	 *
	 * if we are an external display, we must send a signal to the primary
	 * to enable its VBLANK and wait one, since the RSC hardware is driven
	 * by the primary panel's VBLANK signals
	 */
	SDE_EVT32_VERBOSE(DRMID(drm_enc), wait_vblank_crtc_id);
	if (ret) {
		SDE_ERROR_ENC(sde_enc, "sde rsc client update failed ret:%d\n", ret);
	} else if (wait_vblank_crtc_id != SDE_RSC_INVALID_CRTC_ID) {
		ret = _sde_encoder_rsc_client_update_vsync_wait(drm_enc,
			sde_enc, wait_vblank_crtc_id);
	}

	return ret;
}

static int _sde_encoder_update_rsc_client(
		struct drm_encoder *drm_enc, bool enable)
{
	struct sde_encoder_virt *sde_enc;
	struct drm_crtc *crtc;
	enum sde_rsc_state rsc_state = SDE_RSC_IDLE_STATE;
	struct sde_rsc_cmd_config *rsc_config;
	int ret;
	struct msm_display_info *disp_info;
	struct msm_mode_info *mode_info;
	u32 qsync_mode = 0, v_front_porch;
	struct drm_display_mode *mode;
	bool is_vid_mode;
	struct drm_encoder *enc;

	if (!drm_enc || !drm_enc->dev) {
		SDE_ERROR("invalid encoder arguments\n");
		return -EINVAL;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	mode_info = &sde_enc->mode_info;

	crtc = sde_enc->crtc;

	if (!sde_enc->crtc) {
		SDE_ERROR("invalid crtc parameter\n");
		return -EINVAL;
	}
	disp_info = &sde_enc->disp_info;
	rsc_config = &sde_enc->rsc_config;

	if (!sde_enc->rsc_client) {
		SDE_DEBUG_ENC(sde_enc, "rsc client not created\n");
		return 0;
	}

	/**
	 * only primary command mode panel without Qsync can request CMD state.
	 * all other panels/displays can request for VID state including
	 * secondary command mode panel.
	 * Clone mode encoder can request CLK STATE only.
	 */
	if (sde_enc->cur_master) {
		qsync_mode = sde_connector_get_qsync_mode(
				sde_enc->cur_master->connector);
		sde_enc->autorefresh_solver_disable =
			_sde_encoder_is_autorefresh_status_busy(sde_enc) ||
			_sde_encoder_is_autorefresh_enabled(sde_enc);
	}

	/* left primary encoder keep vote */
	if (sde_encoder_in_clone_mode(drm_enc)) {
		SDE_EVT32(rsc_state, SDE_EVTLOG_FUNC_CASE1);
		return 0;
	}

	if ((disp_info->display_type != SDE_CONNECTOR_PRIMARY) ||
			(disp_info->display_type && qsync_mode) ||
			sde_enc->autorefresh_solver_disable || mode_info->disable_rsc_solver)
		rsc_state = enable ? SDE_RSC_CLK_STATE : SDE_RSC_IDLE_STATE;
	else if (sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE))
		rsc_state = enable ? SDE_RSC_CMD_STATE : SDE_RSC_IDLE_STATE;
	else if (sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_VIDEO_MODE))
		rsc_state = enable ? SDE_RSC_VID_STATE : SDE_RSC_IDLE_STATE;

	drm_for_each_encoder(enc, drm_enc->dev) {
		if (enc->base.id != drm_enc->base.id &&
			 sde_encoder_in_cont_splash(enc))
			rsc_state = SDE_RSC_CLK_STATE;
	}

	is_vid_mode = sde_encoder_check_curr_mode(&sde_enc->base,
				MSM_DISPLAY_VIDEO_MODE);
	mode = &sde_enc->crtc->state->mode;
	v_front_porch = mode->vsync_start - mode->vdisplay;

	/* compare specific items and reconfigure the rsc */
	if ((rsc_config->fps != mode_info->frame_rate) ||
	    (rsc_config->vtotal != mode_info->vtotal) ||
	    (rsc_config->prefill_lines != mode_info->prefill_lines) ||
	    (rsc_config->jitter_numer != mode_info->jitter_numer) ||
	    (rsc_config->jitter_denom != mode_info->jitter_denom)) {
		rsc_config->fps = mode_info->frame_rate;
		rsc_config->vtotal = mode_info->vtotal;
		rsc_config->prefill_lines = mode_info->prefill_lines;
		rsc_config->jitter_numer = mode_info->jitter_numer;
		rsc_config->jitter_denom = mode_info->jitter_denom;
		sde_enc->rsc_state_init = false;
	}

	SDE_EVT32(DRMID(drm_enc), rsc_state, qsync_mode,
				 rsc_config->fps, sde_enc->rsc_state_init);

	ret = _sde_encoder_rsc_state_trigger(drm_enc, rsc_state);

	return ret;
}

void sde_encoder_irq_control(struct drm_encoder *drm_enc, bool enable)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_kms *sde_kms = NULL;
	struct msm_drm_private *priv;
	int i;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms) {
		SDE_ERROR("invalid kms\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);

	SDE_DEBUG_ENC(sde_enc, "enable:%d\n", enable);
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys && phys->ops.irq_control)
			phys->ops.irq_control(phys, enable);

		if (phys && phys->ops.dynamic_irq_control)
			phys->ops.dynamic_irq_control(phys, enable);
	}

	priv = sde_kms->dev->dev_private;
	if (IS_DISP_OP_HWIO(priv->disp_op))
		sde_kms_cpu_vote_for_irq(sde_kms, enable);

}

/* keep track of the userspace vblank during modeset */
static void _sde_encoder_modeset_helper_locked(struct drm_encoder *drm_enc,
		u32 sw_event)
{
	struct sde_encoder_virt *sde_enc;
	bool enable;
	int i;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	SDE_DEBUG_ENC(sde_enc, "sw_event:%d, vblank_enabled:%d\n",
			sw_event, sde_enc->vblank_enabled);

	/* nothing to do if vblank not enabled by userspace */
	if (!sde_enc->vblank_enabled)
		return;

	/* disable vblank on pre_modeset */
	if (sw_event == SDE_ENC_RC_EVENT_PRE_MODESET)
		enable = false;
	/* enable vblank on post_modeset */
	else if (sw_event == SDE_ENC_RC_EVENT_POST_MODESET)
		enable = true;
	else
		return;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys && phys->ops.control_vblank_irq)
			phys->ops.control_vblank_irq(phys, enable);
	}
}

struct sde_rsc_client *sde_encoder_get_rsc_client(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;

	if (!drm_enc)
		return NULL;
	sde_enc = to_sde_encoder_virt(drm_enc);
	return sde_enc->rsc_client;
}

static void _sde_encoder_cesta_update_self_refresh(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct sde_encoder_phys *cur_master = sde_enc->phys_encs[0];
	struct sde_cesta_client *cesta_client = sde_enc->cesta_client;
	struct sde_hw_ctl *ctl = NULL;
	struct sde_ctl_cesta_cfg cfg = {0,};
	enum msm_disp_op disp_op;

	if (!cesta_client || !sde_enc->crtc)
		return;

	if (!cur_master || !cur_master->hw_ctl)
		return;
	disp_op = sde_encoder_get_disp_op(drm_enc);
	ctl = cur_master->hw_ctl;
	if (!ctl->ops.cesta_flush[disp_op])
		return;

	cfg.index = cesta_client->scc_index;
	cfg.flags |= SDE_CTL_CESTA_CHN_WAIT;
	ctl->ops.cesta_flush[disp_op](ctl, &cfg);
	SDE_EVT32(DRMID(drm_enc));
}

static void sde_encoder_cesta_update_on_ept(struct drm_encoder *drm_enc,
			enum sde_perf_commit_state commit_state)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct sde_encoder_phys *cur_master = sde_enc->phys_encs[0];
	struct drm_connector *drm_conn;
	u64 timeout_us = 0, timeout_ns = 0, timeout_ns_left = 0, ept;
	ktime_t current_ts, ept_ts, start, end;
	char atrace_buf[64];
	bool is_cmd = false, needs_modeset = false;
	u32 loop_count = 0, i, range_in_us = 0;

	if (!cur_master || !cur_master->connector)
		return;

	if (sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE) ||
		(sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_VIDEO_MODE) &&
		sde_encoder_is_psr_supported(drm_enc)))
		is_cmd = true;

	drm_conn = cur_master->connector;
	if (sde_enc->crtc)
		needs_modeset = msm_atomic_needs_modeset(sde_enc->crtc->state, drm_conn->state);

	if (commit_state != SDE_PERF_BEGIN_COMMIT || !is_cmd || needs_modeset)
		return;

	ept = sde_connector_get_property(drm_conn->state, CONNECTOR_PROP_EPT);
	current_ts = ktime_get_ns();
	ept_ts = ept - (3 *  NSEC_PER_MSEC);

	if (ktime_compare(ept_ts, current_ts) > 0) {
		timeout_ns = ktime_sub(ept_ts, current_ts);
		timeout_us = DIV_ROUND_UP(timeout_ns, NSEC_PER_USEC);
		loop_count = DIV_ROUND_UP(timeout_us, USEC_PER_MSEC);
		timeout_ns_left = timeout_ns;
		range_in_us = 1000;
		snprintf(atrace_buf, sizeof(atrace_buf), "schedule_timeout_%llu", ept);

		for (i = 0; i < loop_count; i++) {

			start = ktime_get_ns();
			SDE_ATRACE_BEGIN(atrace_buf);
			usleep_range(range_in_us - 100, range_in_us);
			SDE_ATRACE_END(atrace_buf);
			end = ktime_get_ns();

			SDE_EVT32(i, range_in_us, ktime_to_us(timeout_ns),
				ktime_to_us(timeout_ns_left), ktime_to_us(ktime_sub(end, start)));
			if (ktime_compare(timeout_ns_left, ktime_sub(end, start)) > 0) {
				timeout_ns_left = ktime_sub(timeout_ns_left,
								ktime_sub(end, start));
				if (ktime_sub(1000 * NSEC_PER_USEC, timeout_ns_left) > 0)
					range_in_us = DIV_ROUND_UP(timeout_ns_left, 1000);
				if (range_in_us < 100)
					break;
			} else
				break;
		}
	}

	SDE_DEBUG("enc:%d, ept elapsed; ept:%llu, ept_ts:%llu, current_ts:%llu timeout:%llu\n",
		DRMID(&sde_enc->base), ept, ept_ts, current_ts, timeout_us);
	SDE_EVT32(DRMID(&sde_enc->base), ktime_to_us(current_ts), loop_count, range_in_us,
		ktime_to_us(ept_ts), ktime_to_us(timeout_ns), ktime_to_us(ept),
		ktime_to_us(timeout_ns_left));
}

static void _sde_encoder_cesta_update(struct drm_encoder *drm_enc,
			enum sde_perf_commit_state commit_state)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct sde_encoder_phys *cur_master = sde_enc->phys_encs[0];
	struct sde_cesta_client *cesta_client = sde_enc->cesta_client;
	struct sde_hw_ctl *ctl = NULL;
	struct sde_ctl_cesta_cfg cfg = {0,};
	struct sde_cesta_ctrl_cfg ctrl_cfg = {0,};
	enum sde_crtc_vm_req vm_req = VM_REQ_NONE;
	bool req_flush = false, req_scc = false, is_cmd = false;
	enum msm_disp_op disp_op;

	if (!cesta_client || !sde_enc->crtc || sde_encoder_in_clone_mode(drm_enc))
		return;

	disp_op = sde_encoder_get_disp_op(drm_enc);
	cur_master = sde_enc->phys_encs[0];
	if (!cur_master || !cur_master->hw_ctl)
		return;

	is_cmd = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE);

	sde_core_perf_crtc_update(sde_enc->crtc, commit_state);

	ctl = cur_master->hw_ctl;

	sde_encoder_cesta_update_on_ept(drm_enc, commit_state);

	if ((commit_state == SDE_PERF_COMPLETE_COMMIT)
			&& (cesta_client->vote_state != SDE_CESTA_BW_UPVOTE_CLK_DOWNVOTE)
			&& (cesta_client->vote_state != SDE_CESTA_CLK_UPVOTE_BW_DOWNVOTE)
			&& (cesta_client->vote_state != SDE_CESTA_BW_CLK_DOWNVOTE))
		return;

	/* SCC configs */
	cur_master->ops.cesta_ctrl_cfg(cur_master, &ctrl_cfg, &req_flush, &req_scc);

	/* when reserving a SCC, enable clk gating and do a force-db update */
	if (sde_enc->cesta_enable_frame) {
		sde_cesta_force_db_update(sde_enc->cesta_client, false, 0,
					false, false, is_cmd);
		sde_enc->cesta_scc_override = true;

		if (ctl->ops.cesta_scc_reserve)
			ctl->ops.cesta_scc_reserve(ctl, cesta_client->scc_index);

		if (is_cmd)
			ctrl_cfg.hw_sleep_enable = false;
	}

	/*
	 * Workaround in cmd mode to disable hw-sleep at the start of every frame,
	 * to avoid unexpected idle vote with panic/wakeup windows removed.
	 */
	if (is_cmd && commit_state == SDE_PERF_BEGIN_COMMIT
			&& !sde_enc->disp_info.disable_cesta_hw_sleep) {
		ctrl_cfg.hw_sleep_enable = false;

		sde_cesta_force_db_update(sde_enc->cesta_client,
				ctrl_cfg.auto_active_on_panic,
				ctrl_cfg.req_mode, ctrl_cfg.hw_sleep_enable, false, is_cmd);
		sde_enc->cesta_scc_override = true;
	}

	if (!sde_enc->disp_info.disable_cesta_hw_sleep) {
		/* Keep hw-sleep disabled before entering TUI session */
		vm_req = sde_crtc_get_property(to_sde_crtc_state(sde_enc->crtc->state),
				CRTC_PROP_VM_REQ_STATE);
		if (vm_req == VM_REQ_RELEASE) {
			ctrl_cfg.hw_sleep_enable = false;
			req_scc = true;
			req_flush = true;
			/* reset flag, so auto-active setting is left intact during TUI session */
			sde_enc->cesta_scc_override = false;
		} else if (vm_req == VM_REQ_ACQUIRE) {
			req_scc = true;
			req_flush = true;
		}
	}

	if (commit_state == SDE_PERF_DISABLE_COMMIT) {
		sde_cesta_ctrl_setup(cesta_client, NULL);
		sde_enc->cesta_enable_frame = true;
	} else if (req_scc || (commit_state == SDE_PERF_ENABLE_COMMIT)) {
		sde_cesta_ctrl_setup(cesta_client, &ctrl_cfg);
		sde_enc->cesta_enable_frame = false;
	}

	/* CTL cesta flush configs */
	cfg.index = cesta_client->scc_index;
	cfg.vote_state = cesta_client->vote_state;

	if (cesta_client->pwr_st_override)
		cfg.flags |= SDE_CTL_CESTA_OVERRIDE_FLAG;
	else
		cfg.flags |= SDE_CTL_CESTA_CHN_WAIT;

	if ((commit_state == SDE_PERF_ENABLE_COMMIT) || req_scc)
		cfg.flags |= SDE_CTL_CESTA_SCC_FLUSH;

	if (((cfg.vote_state != SDE_CESTA_BW_CLK_NOCHANGE) || req_flush) &&
		ctl->ops.cesta_flush[disp_op])
		ctl->ops.cesta_flush[disp_op](ctl, &cfg);

	SDE_EVT32(DRMID(drm_enc), commit_state, cfg.index, cfg.vote_state, cfg.flags, req_flush,
			req_scc, sde_enc->cesta_enable_frame, vm_req, sde_enc->mode_switch,
			ctrl_cfg.req_mode, ctrl_cfg.hw_sleep_enable, sde_enc->cesta_scc_override);
}

void sde_encoder_cancel_vrr_timers(struct drm_encoder *encoder)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys_enc;

	if (!encoder)
		return;

	sde_enc = to_sde_encoder_virt(encoder);
	if (sde_enc && sde_enc->cur_master && sde_enc->disp_info.vrr_caps.vrr_support) {
		phys_enc = sde_enc->cur_master;
		hrtimer_cancel(&phys_enc->sde_vrr_cfg.self_refresh_timer);
		SDE_EVT32(DRMID(encoder));
	}
}

void sde_encoder_vhm_wakelock(struct sde_encoder_virt *sde_enc, bool enable)
{
	struct msm_drm_private *priv;
	struct sde_kms *sde_kms;
	u32 wakelock_state;

	if (!sde_enc->disp_info.vrr_caps.video_psr_support)
		return;

	priv = sde_enc->base.dev->dev_private;
	sde_kms = to_sde_kms(priv->kms);

	wakelock_state = atomic_read(&sde_enc->vrr_info.vhm_pm_wake_lock);

	if (sde_kms->suspend_state) {
		SDE_EVT32(wakelock_state, enable);
		return;
	}

	if (enable && wakelock_state == 0) {
		atomic_set(&sde_enc->vrr_info.vhm_pm_wake_lock, 1);
		sde_power_wakelock_ctrl(&priv->phandle, true);
	} else if (!enable && wakelock_state == 1) {
		sde_power_wakelock_ctrl(&priv->phandle, false);
		atomic_set(&sde_enc->vrr_info.vhm_pm_wake_lock, 0);
	}
}

static int _sde_encoder_resource_control_helper(struct drm_encoder *drm_enc, bool enable)
{
	struct sde_kms *sde_kms;
	struct sde_encoder_virt *sde_enc =  to_sde_encoder_virt(drm_enc);
	struct msm_display_info *info;
	bool is_video_mode;
	struct sde_connector *sde_conn = NULL;
	int i, rc;
	bool enter_idle = false;
	enum  {
		REQ_OFF,
		REQ_ON,
		REQ_ENTER_IDLE,
		REQ_EXIT_IDLE
	} req;
	struct drm_crtc *drm_crtc;
	struct msm_drm_private *priv;
	enum msm_disp_op disp_op;

	info = &sde_enc->disp_info;
	sde_kms = sde_encoder_get_kms(drm_enc);
	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (!sde_kms)
		return -EINVAL;

	if (!enable && (sde_enc->rc_state == SDE_ENC_RC_STATE_IDLE ||
			sde_enc->rc_state == SDE_ENC_RC_STATE_OFF)) {
		SDE_DEBUG("unbalanced call - enable: %d, rc_state: %d", enable, sde_enc->rc_state);
		SDE_EVT32(DRMID(drm_enc), enable, sde_enc->rc_state, SDE_EVTLOG_ERROR);
		return 0;
	}

	drm_crtc = drm_enc->crtc;
	priv = drm_crtc->dev->dev_private;

	if (enable)
		req = sde_enc->rc_state == SDE_ENC_RC_STATE_IDLE ? REQ_EXIT_IDLE : REQ_ON;
	else
		req = sde_enc->rc_state == SDE_ENC_RC_STATE_PRE_OFF ? REQ_OFF : REQ_ENTER_IDLE;

	SDE_DEBUG_ENC(sde_enc, "enable:%d\n", enable);
	SDE_EVT32(DRMID(drm_enc), enable);

	is_video_mode = sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_VIDEO_MODE);

	if (!sde_enc->cur_master) {
		SDE_ERROR("encoder master not set\n");
		return -EINVAL;
	}

	if (sde_enc->cur_master->connector)
		sde_conn = to_sde_connector(sde_enc->cur_master->connector);

	if (enable) {
		/* enable SDE core clks */
		rc = pm_runtime_resume_and_get(drm_enc->dev->dev);
		if (rc < 0) {
			SDE_ERROR("failed to enable power resource %d\n", rc);
			SDE_EVT32(rc, SDE_EVTLOG_ERROR);
			return rc;
		}

		sde_enc->elevated_ahb_vote = true;
		/* enable DSI clks */
		rc = sde_connector_clk_ctrl(sde_enc->cur_master->connector, true, false);
		if (rc) {
			SDE_ERROR("failed to enable clk control %d\n", rc);
			pm_runtime_put_sync(drm_enc->dev->dev);
			return rc;
		}

		/* enable all the irq */
		sde_encoder_irq_control(drm_enc, true);

		if (req == REQ_EXIT_IDLE && is_video_mode && info->esync_enabled) {
			for (i = 0; i < sde_enc->num_phys_encs; i++) {
				struct sde_encoder_phys *phys_enc = sde_enc->phys_encs[i];

				if (phys_enc->ops.idle_pc_exit)
					phys_enc->ops.idle_pc_exit(phys_enc);
			}

			if (sde_enc->cur_master->hw_ctl &&
				sde_enc->cur_master->hw_ctl->ops.setup_intf_cfg_v1[disp_op])
				sde_enc->cur_master->hw_ctl->ops.setup_intf_cfg_v1[disp_op](
					sde_enc->cur_master->hw_ctl,
					&sde_enc->cur_master->intf_cfg_v1);

			if (sde_conn)
				sde_conn->vrr_cmd_state = VRR_CMD_IDLE_EXIT;
		}

		_sde_encoder_pm_qos_add_request(drm_enc);

	} else {
		_sde_encoder_pm_qos_remove_request(drm_enc);

		if (req == REQ_ENTER_IDLE && is_video_mode && info->esync_enabled) {
			if (sde_conn)
				sde_conn->vrr_cmd_state = VRR_CMD_IDLE_ENTRY_START;

			sde_crtc_copr_status_event_notify(drm_crtc);
			sde_encoder_cancel_vrr_timers(drm_enc);
			sde_encoder_handle_video_psr_self_refresh(sde_enc, true);
			sde_encoder_vhm_wakelock(sde_enc, false);

			for (i = 0; i < sde_enc->num_phys_encs; i++) {
				struct sde_encoder_phys *phys_enc = sde_enc->phys_encs[i];

				if (phys_enc->ops.idle_pc_enter)
					phys_enc->ops.idle_pc_enter(phys_enc);
			}

			if (sde_conn)
				sde_conn->vrr_cmd_state = VRR_CMD_IDLE_ENTRY_COMPLETE;
		}

		/* disable all the irq */
		sde_encoder_irq_control(drm_enc, false);

		/* disable all the clks and resources */
		if (info->esync_enabled)
			_sde_encoder_cesta_update(drm_enc, SDE_PERF_DISABLE_COMMIT);

		/* disable DSI clks */
		if (info->esync_enabled)
			enter_idle = req == REQ_ENTER_IDLE;
		else
			enter_idle = (sde_enc->rc_state == SDE_ENC_RC_STATE_ON) ? true : false;
		sde_connector_clk_ctrl(sde_enc->cur_master->connector, false, enter_idle);

		/* disable SDE core clks */
		pm_runtime_put_sync(drm_enc->dev->dev);

		if (req == REQ_ENTER_IDLE && is_video_mode && info->esync_enabled &&
				!pm_runtime_status_suspended(drm_enc->dev->dev)) {
			/*
			 * pm_runtime_status_suspended should only be trusted when protected
			 * by a lock, which we don't have. This could give false positives
			 * if ESD check or some other thread is running at the same time.
			 */

			SDE_DEBUG("idle entry failed, power vote still held\n");
			SDE_EVT32(SDE_EVTLOG_FUNC_CASE8);
		}
	}

	return 0;
}

bool sde_encoder_copr_allow_notify(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc =  NULL;
	struct sde_encoder_phys *phys_enc = NULL;
	struct intf_status intf_status = {0};
	enum msm_disp_op disp_op;

	if (!sde_encoder_in_video_psr(drm_enc))
		return true;

	sde_enc =  to_sde_encoder_virt(drm_enc);
	disp_op = sde_encoder_get_disp_op(drm_enc);
	phys_enc = sde_enc->phys_encs[0];
	if (phys_enc->hw_intf->ops.get_status[disp_op])
		phys_enc->hw_intf->ops.get_status[disp_op](phys_enc->hw_intf, &intf_status);

	if (intf_status.frame_count > 1)
		return true;

	return false;
}

static void sde_encoder_misr_configure(struct drm_encoder *drm_enc,
		bool enable, u32 frame_count)
{
	struct sde_encoder_virt *sde_enc;
	enum msm_disp_op disp_op;
	int i;
	int ret;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_enc->misr_reconfigure)
		return;

	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (sde_enc->hal_ops.debugfs_misr_setup[disp_op]) {
		ret = sde_enc->hal_ops.debugfs_misr_setup[disp_op](sde_enc);
		if (ret)
			SDE_ERROR("misr setup failure\n");
	} else {
		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

			if (!phys || !phys->ops.setup_misr)
				continue;

			phys->ops.setup_misr(phys, enable, frame_count);
		}
	}

	sde_enc->misr_reconfigure = false;
}

void sde_encoder_clear_fence_error_in_progress(struct sde_encoder_phys *phys_enc)
{
	struct sde_crtc *sde_crtc;

	if (!phys_enc || !phys_enc->parent || !phys_enc->parent->crtc) {
		SDE_DEBUG("invalid sde_encoder_phys.\n");
		return;
	}

	sde_crtc = to_sde_crtc(phys_enc->parent->crtc);

	if ((!phys_enc->sde_hw_fence_error_status) && (!sde_crtc->input_fence_status) &&
		phys_enc->fence_error_handle_in_progress) {
		phys_enc->fence_error_handle_in_progress = false;
		SDE_EVT32(DRMID(phys_enc->parent), phys_enc->fence_error_handle_in_progress);
	}
}

static int sde_encoder_hw_fence_signal(struct sde_encoder_phys *phys_enc)
{
#if IS_ENABLED(CONFIG_QTI_HW_FENCE)
	struct sde_hw_ctl *hw_ctl;
	struct sde_hw_fence_data *hwfence_data;
	int pending_kickoff_cnt = -1;
	int rc = 0;
	enum msm_disp_op disp_op;

	if (!phys_enc || !phys_enc->parent || !phys_enc->hw_ctl ||
			!phys_enc->hw_ctl->hwfence_data.hw_fence_handle) {
		SDE_DEBUG("invalid parameters\n");
		SDE_EVT32(SDE_EVTLOG_ERROR);
		return -EINVAL;
	}

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	hw_ctl = phys_enc->hw_ctl;
	hwfence_data = &hw_ctl->hwfence_data;

	pending_kickoff_cnt = atomic_read(&phys_enc->pending_kickoff_cnt);

	/* out of order hw fence error signal is needed for video panel. */
	if (sde_encoder_check_curr_mode(phys_enc->parent, MSM_DISPLAY_VIDEO_MODE)) {
		/* out of order hw fence error signal */
		rc = msm_hw_fence_update_txq_error(hwfence_data->hw_fence_handle->client,
			phys_enc->sde_hw_fence_handle, phys_enc->sde_hw_fence_error_value,
			MSM_HW_FENCE_UPDATE_ERROR_WITH_MOVE);
		if (rc) {
			SDE_ERROR("msm_hw_fence_update_txq_error failed, rc = %d\n", rc);
			SDE_EVT32(DRMID(phys_enc->parent), rc, SDE_EVTLOG_ERROR);
		}

	/* wait for frame done to avoid out of order signalling for cmd mode. */
	} else if (pending_kickoff_cnt) {
		SDE_EVT32(DRMID(phys_enc->parent), SDE_EVTLOG_FUNC_CASE1);
		rc = sde_encoder_wait_for_event(phys_enc->parent, MSM_ENC_TX_COMPLETE);
		if (rc && rc != -EWOULDBLOCK) {
			SDE_DEBUG("wait for frame done failed %d\n", rc);
			SDE_EVT32(DRMID(phys_enc->parent), rc, pending_kickoff_cnt,
				SDE_EVTLOG_ERROR);
		}
	}

	/* HW o/p fence override register */
	if (hw_ctl->ops.trigger_output_fence_override[disp_op]) {
		hw_ctl->ops.trigger_output_fence_override[disp_op](hw_ctl);
		SDE_DEBUG("trigger_output_fence_override executed.\n");
		SDE_EVT32(DRMID(phys_enc->parent), SDE_EVTLOG_FUNC_CASE2);
	}

	SDE_EVT32(DRMID(phys_enc->parent), SDE_EVTLOG_FUNC_EXIT);
	return rc;
#else
	return -EINVAL;
#endif /* CONFIG_QTI_HW_FENCE */
}

int sde_encoder_handle_dma_fence_out_of_order(struct drm_encoder *drm_enc)
{
	struct drm_crtc *crtc;
	struct sde_crtc *sde_crtc;
	struct sde_crtc_state *cstate;
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys_enc;
	struct sde_fence_context *ctx;
	struct drm_connector *conn;
	bool is_vid;
	int i, fence_status = 0, pending_kickoff_cnt = 0, rc = 0;
	ktime_t time_stamp;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return false;
	}

	crtc = drm_enc->crtc;
	sde_crtc = to_sde_crtc(crtc);
	cstate = to_sde_crtc_state(crtc->state);

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc || !sde_enc->phys_encs[0]) {
		SDE_ERROR("invalid params\n");
		return -EINVAL;
	}

	phys_enc = sde_enc->phys_encs[0];

	ctx = sde_crtc->output_fence;
	time_stamp = ktime_get();
	/* out of order sw fence error signal for video panel.
	 * Hold the last good frame for video mode panel.
	 */
	if (phys_enc->sde_hw_fence_error_value) {
		fence_status = phys_enc->sde_hw_fence_error_value;
		phys_enc->sde_hw_fence_error_value = 0;
	} else {
		fence_status = sde_crtc->input_fence_status;
	}

	is_vid = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_VIDEO_MODE);
	SDE_EVT32(is_vid, fence_status, phys_enc->fence_error_handle_in_progress);
	if (is_vid) {
		/* update last_good_frame_fence_seqno after at least one good frame */
		if (!phys_enc->fence_error_handle_in_progress) {
			ctx->sde_fence_error_ctx.last_good_frame_fence_seqno =
				ctx->sde_fence_error_ctx.curr_frame_fence_seqno - 1;
			phys_enc->fence_error_handle_in_progress = true;
		}

		/* signal release fence for vid panel */
		sde_fence_error_ctx_update(ctx, fence_status, HANDLE_OUT_OF_ORDER);
	} else {
		/*
		 * out of order sw fence error signal for CMD panel.
		 * always wait frame done for cmd panel.
		 * signal the sw fence error release fence for CMD panel.
		 */
		pending_kickoff_cnt = atomic_read(&phys_enc->pending_kickoff_cnt);

		if (pending_kickoff_cnt) {
			SDE_EVT32(DRMID(drm_enc), pending_kickoff_cnt, SDE_EVTLOG_FUNC_CASE1);
			rc = sde_encoder_wait_for_event(drm_enc, MSM_ENC_TX_COMPLETE);
			if (rc && rc != -EWOULDBLOCK) {
				SDE_DEBUG("wait for frame done failed %d\n", rc);
				SDE_EVT32(DRMID(drm_enc), rc, pending_kickoff_cnt,
					SDE_EVTLOG_ERROR);
			}
		}

		/* update fence error context for cmd panel */
		sde_fence_error_ctx_update(ctx, fence_status, SET_ERROR_ONLY_CMD_RELEASE);
	}

	sde_fence_signal(ctx, time_stamp, SDE_FENCE_SIGNAL, NULL);

	/**
	 * clear flag in sde_fence_error_ctx after fence signal,
	 * the last_good_frame_fence_seqno is supposed to be updated or cleared after
	 * at least one good frame in case of constant fence error
	 */
	sde_fence_error_ctx_update(ctx, 0, NO_ERROR);

	/* signal retire fence */
	for (i = 0; i < cstate->num_connectors; ++i) {
		conn = cstate->connectors[i];
		sde_connector_fence_error_ctx_signal(conn, fence_status, is_vid);
	}

	SDE_EVT32(ctx->sde_fence_error_ctx.fence_error_status,
		ctx->sde_fence_error_ctx.fence_error_state,
		ctx->sde_fence_error_ctx.last_good_frame_fence_seqno, pending_kickoff_cnt);

	return rc;
}

int sde_encoder_hw_fence_error_handle(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys_enc;
	struct msm_drm_private *priv;
	struct msm_fence_error_client_entry *entry;
	int rc = 0;
	enum msm_disp_op disp_op;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc || !sde_enc->phys_encs[0] ||
		!sde_enc->phys_encs[0]->sde_hw_fence_error_status)
		return 0;

	SDE_EVT32(DRMID(drm_enc), SDE_EVTLOG_FUNC_ENTRY);

	phys_enc = sde_enc->phys_encs[0];
	disp_op = sde_encoder_get_disp_op(phys_enc->parent);

	rc = sde_encoder_hw_fence_signal(phys_enc);
	if (rc) {
		SDE_DEBUG("sde_encoder_hw_fence_signal error, rc = %d.\n", rc);
		SDE_EVT32(DRMID(drm_enc), rc, SDE_EVTLOG_ERROR);
	}

	rc = sde_encoder_handle_dma_fence_out_of_order(phys_enc->parent);
	if (rc) {
		SDE_DEBUG("sde_encoder_handle_dma_fence_out_of_order failed, rc = %d\n", rc);
		SDE_EVT32(DRMID(phys_enc->parent), rc, SDE_EVTLOG_ERROR);
	}

	if (!phys_enc->sde_kms || !phys_enc->sde_kms->dev || !phys_enc->sde_kms->dev->dev_private) {
		SDE_EVT32(DRMID(drm_enc), SDE_EVTLOG_ERROR);
		return -EINVAL;
	}

	priv = phys_enc->sde_kms->dev->dev_private;
	list_for_each_entry(entry, &priv->fence_error_client_list, list) {
		if (!entry->ops.fence_error_handle_submodule)
			continue;

		SDE_EVT32(DRMID(drm_enc), SDE_EVTLOG_FUNC_CASE1);
		rc = entry->ops.fence_error_handle_submodule(phys_enc->hw_ctl, entry->data);
		if (rc) {
			SDE_ERROR("fence_error_handle_submodule failed for device: %d\n",
				entry->dev->id);
			SDE_EVT32(DRMID(drm_enc), rc, SDE_EVTLOG_ERROR);
		}
	}

	if (phys_enc->hw_ctl->ops.clear_flush_mask[disp_op]) {
		phys_enc->hw_ctl->ops.clear_flush_mask[disp_op](phys_enc->hw_ctl, true);
		SDE_EVT32(DRMID(drm_enc), SDE_EVTLOG_FUNC_CASE2);
	}

	phys_enc->sde_hw_fence_error_status = false;
	SDE_EVT32(DRMID(drm_enc), SDE_EVTLOG_FUNC_EXIT);
	return rc;
}

static void sde_encoder_input_event_handler(struct input_handle *handle,
	unsigned int type, unsigned int code, int value)
{
	struct drm_encoder *drm_enc = NULL;
	struct sde_encoder_virt *sde_enc = NULL;
	struct msm_drm_thread *disp_thread = NULL;
	struct msm_drm_private *priv = NULL;

	if (!handle || !handle->handler || !handle->handler->private) {
		SDE_ERROR("invalid encoder for the input event\n");
		return;
	}

	drm_enc = (struct drm_encoder *)handle->handler->private;
	if (!drm_enc->dev || !drm_enc->dev->dev_private) {
		SDE_ERROR("invalid parameters\n");
		return;
	}

	priv = drm_enc->dev->dev_private;
	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc->crtc || (sde_enc->crtc->index
			>= ARRAY_SIZE(priv->disp_thread))) {
		SDE_DEBUG_ENC(sde_enc,
			"invalid cached CRTC: %d or crtc index: %d\n",
			sde_enc->crtc == NULL,
			sde_enc->crtc ? sde_enc->crtc->index : -EINVAL);
		return;
	}

	SDE_EVT32_VERBOSE(DRMID(drm_enc));

	disp_thread = &priv->disp_thread[sde_enc->crtc->index];

	kthread_queue_work(&disp_thread->worker,
				&sde_enc->input_event_work);
}

void sde_encoder_control_idle_pc(struct drm_encoder *drm_enc, bool enable)
{
	struct sde_encoder_virt *sde_enc;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);

	/* return early if there is no state change */
	if (sde_enc->idle_pc_enabled == enable)
		return;

	sde_enc->idle_pc_enabled = enable;

	SDE_DEBUG("idle-pc state:%d\n", sde_enc->idle_pc_enabled);
	SDE_EVT32(DRMID(drm_enc), sde_enc->idle_pc_enabled);
}

void sde_encoder_begin_commit(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	bool autorefresh_en;

	/*
	 * When enabling autorefresh - its requires an override cesta flush.
	 * Fake enable_commit to achieve the configs.
	 */
	autorefresh_en = _sde_encoder_is_autorefresh_enabled(sde_enc);

	_sde_encoder_cesta_update(drm_enc, (sde_enc->cesta_enable_frame || autorefresh_en) ?
					SDE_PERF_ENABLE_COMMIT : SDE_PERF_BEGIN_COMMIT);
}

static unsigned int _sde_encoder_vrr_min_idle_time(struct sde_encoder_virt *sde_enc)
{
	unsigned int dpu_min_ms, nominal_vsync_ms, vrr_min_idle_time_ms;
	struct sde_connector *sde_conn;

	if (!sde_enc || !sde_enc->cur_master || !sde_enc->cur_master->connector) {
		SDE_ERROR("invalid encoder-connector\n");
		return 0;
	}

	sde_conn = to_sde_connector(sde_enc->cur_master->connector);

	if (!sde_conn->freq_pattern || !sde_conn->freq_pattern->needs_ap_refresh)
		return 0;

	dpu_min_ms = DIV_ROUND_UP(1000000, sde_conn->freq_pattern->freq_stepping_seq[0]);
	nominal_vsync_ms = DIV_ROUND_UP(1000, sde_enc->mode_info.frame_rate);
	vrr_min_idle_time_ms = dpu_min_ms + nominal_vsync_ms;

	if (vrr_min_idle_time_ms > IDLE_TIMEOUT_MAX) {
		vrr_min_idle_time_ms = IDLE_TIMEOUT_MAX;
		SDE_EVT32(sde_conn->freq_pattern->freq_stepping_seq[0],
			sde_enc->mode_info.frame_rate, SDE_EVTLOG_ERROR);
	} else if (vrr_min_idle_time_ms < IDLE_TIMEOUT_MIN_VRR) {
		vrr_min_idle_time_ms = IDLE_TIMEOUT_MIN_VRR;
		SDE_EVT32(vrr_min_idle_time_ms, sde_conn->freq_pattern->freq_stepping_seq[0],
			sde_enc->mode_info.frame_rate, SDE_EVTLOG_ERROR);
	}

	return vrr_min_idle_time_ms;
}

void sde_encoder_rc_restart_delayed(struct sde_encoder_virt *sde_enc,
	enum sde_enc_rc_events sw_event)
{
	struct drm_encoder *drm_enc = &sde_enc->base;
	struct msm_drm_private *priv;
	unsigned int lp, idle_pc_duration, vrr_min_idle_time = 0;
	struct msm_drm_thread *disp_thread;

	/* return early if called from esd thread */
	if (sde_enc->delay_kickoff)
		return;

	/* set idle timeout based on master connector's lp value */
	if (sde_enc->cur_master)
		lp = sde_connector_get_lp(
				sde_enc->cur_master->connector);
	else
		lp = SDE_MODE_DPMS_ON;

	if ((lp == SDE_MODE_DPMS_LP1) || (lp == SDE_MODE_DPMS_LP2))
		idle_pc_duration = IDLE_SHORT_TIMEOUT;
	else
		idle_pc_duration = IDLE_POWERCOLLAPSE_DURATION;

	if (sde_enc->disp_info.vrr_caps.video_psr_support) {
		vrr_min_idle_time = _sde_encoder_vrr_min_idle_time(sde_enc);
		idle_pc_duration = vrr_min_idle_time;
	}

	priv = drm_enc->dev->dev_private;
	disp_thread = &priv->disp_thread[sde_enc->crtc->index];

	kthread_mod_delayed_work(
			&disp_thread->worker,
			&sde_enc->delayed_off_work,
			msecs_to_jiffies(idle_pc_duration));
	SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			idle_pc_duration, vrr_min_idle_time, SDE_EVTLOG_FUNC_CASE2);
	SDE_DEBUG_ENC(sde_enc, "sw_event:%d, work scheduled\n",
			sw_event);
}

static void _sde_encoder_rc_cancel_delayed(struct sde_encoder_virt *sde_enc,
	u32 sw_event)
{
	if (kthread_cancel_delayed_work_sync(&sde_enc->delayed_off_work))
		SDE_DEBUG_ENC(sde_enc, "sw_event:%d, work cancelled\n",
				sw_event);
}

void sde_encoder_cancel_delayed_work(struct drm_encoder *encoder)
{
	struct sde_encoder_virt *sde_enc;

	if (!encoder)
		return;

	sde_enc = to_sde_encoder_virt(encoder);
	_sde_encoder_rc_cancel_delayed(sde_enc, 0);
}

static void _sde_encoder_rc_kickoff_delayed(struct sde_encoder_virt *sde_enc,
	u32 sw_event, struct sde_crtc *sde_crtc)
{
	if (_sde_encoder_is_autorefresh_enabled(sde_enc) ||
			(sde_crtc && mdnie_art_in_progress(&sde_crtc->aiqe_top_level)) ||
			(sde_crtc && sde_crtc->mdnie_ipc_disabled))
		_sde_encoder_rc_cancel_delayed(sde_enc, sw_event);
	else
		sde_encoder_rc_restart_delayed(sde_enc, sw_event);
}

static int _sde_encoder_rc_kickoff(struct drm_encoder *drm_enc,
	u32 sw_event, struct sde_encoder_virt *sde_enc, bool is_vid_mode)
{
	struct drm_crtc *crtc = drm_enc->crtc;
	struct sde_crtc *sde_crtc = to_sde_crtc(crtc);
	struct msm_display_info *info = &sde_enc->disp_info;

	int ret = 0;

	mutex_lock(&sde_enc->rc_lock);

	/* return if the resource control is already in ON state */
	if (sde_enc->rc_state == SDE_ENC_RC_STATE_ON) {
		SDE_DEBUG_ENC(sde_enc, "sw_event:%d, rc in ON state\n",
				sw_event);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_EVTLOG_FUNC_CASE1);
		goto end;
	} else if (sde_enc->rc_state != SDE_ENC_RC_STATE_OFF &&
			sde_enc->rc_state != SDE_ENC_RC_STATE_IDLE) {
		SDE_ERROR_ENC(sde_enc, "sw_event:%d, rc in state %d\n",
				sw_event, sde_enc->rc_state);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
				SDE_EVTLOG_ERROR);
		goto end;
	}

	if (is_vid_mode && !info->esync_enabled && sde_enc->rc_state == SDE_ENC_RC_STATE_IDLE) {
		sde_encoder_irq_control(drm_enc, true);
		_sde_encoder_pm_qos_add_request(drm_enc);
	} else {
		/* enable all the clks and resources */
		ret = _sde_encoder_resource_control_helper(drm_enc,
				true);
		if (ret) {
			SDE_ERROR_ENC(sde_enc,
					"sw_event:%d, rc in state %d\n",
					sw_event, sde_enc->rc_state);
			SDE_EVT32(DRMID(drm_enc), sw_event,
					sde_enc->rc_state,
					SDE_EVTLOG_ERROR);
			goto end;
		}
		_sde_encoder_update_rsc_client(drm_enc, true);
	}
	SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_ENC_RC_STATE_ON, SDE_EVTLOG_FUNC_CASE1);
	sde_enc->rc_state = SDE_ENC_RC_STATE_ON;

end:
	_sde_encoder_rc_kickoff_delayed(sde_enc, sw_event, sde_crtc);

	mutex_unlock(&sde_enc->rc_lock);
	return ret;
}

static int _sde_encoder_rc_pre_stop(struct drm_encoder *drm_enc,
	u32 sw_event, struct sde_encoder_virt *sde_enc, bool is_vid_mode)
{
	/* cancel delayed off work, if any */
	_sde_encoder_rc_cancel_delayed(sde_enc, sw_event);

	mutex_lock(&sde_enc->rc_lock);

	if ((!sde_enc->disp_info.vrr_caps.video_psr_support && is_vid_mode) &&
		  sde_enc->rc_state == SDE_ENC_RC_STATE_IDLE) {
		sde_encoder_irq_control(drm_enc, true);
	}
	/* skip if is already OFF or IDLE, resources are off already */
	else if (sde_enc->rc_state == SDE_ENC_RC_STATE_OFF ||
			sde_enc->rc_state == SDE_ENC_RC_STATE_IDLE) {
		SDE_DEBUG_ENC(sde_enc, "sw_event:%d, rc in %d state\n",
				sw_event, sde_enc->rc_state);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_EVTLOG_FUNC_CASE3);
		goto end;
	}

	/**
	 * IRQs are still enabled currently, which allows wait for
	 * VBLANK which RSC may require to correctly transition to OFF
	 */
	_sde_encoder_update_rsc_client(drm_enc, false);

	SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_ENC_RC_STATE_PRE_OFF,
			SDE_EVTLOG_FUNC_CASE3);

	sde_enc->rc_state = SDE_ENC_RC_STATE_PRE_OFF;

end:
	mutex_unlock(&sde_enc->rc_lock);
	return 0;
}

static int _sde_encoder_rc_stop(struct drm_encoder *drm_enc,
	u32 sw_event, struct sde_encoder_virt *sde_enc)
{
	int ret = 0;

	mutex_lock(&sde_enc->rc_lock);
	/* return if the resource control is already in OFF state */
	if (sde_enc->rc_state == SDE_ENC_RC_STATE_OFF) {
		SDE_DEBUG_ENC(sde_enc, "sw_event:%d, rc in OFF state\n",
				sw_event);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_EVTLOG_FUNC_CASE4);
		goto end;
	} else if (sde_enc->rc_state == SDE_ENC_RC_STATE_ON ||
		   sde_enc->rc_state == SDE_ENC_RC_STATE_MODESET) {
		SDE_ERROR_ENC(sde_enc, "sw_event:%d, rc in state %d\n",
				sw_event, sde_enc->rc_state);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
				SDE_EVTLOG_ERROR);
		ret = -EINVAL;
		goto end;
	}

	/**
	 * expect to arrive here only if in either idle state or pre-off
	 * and in IDLE state the resources are already disabled
	 */
	if (sde_enc->rc_state == SDE_ENC_RC_STATE_PRE_OFF)
		_sde_encoder_resource_control_helper(drm_enc, false);

	SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_ENC_RC_STATE_OFF, SDE_EVTLOG_FUNC_CASE4);

	sde_enc->rc_state = SDE_ENC_RC_STATE_OFF;

end:
	mutex_unlock(&sde_enc->rc_lock);
	return ret;
}

static int _sde_encoder_rc_pre_modeset(struct drm_encoder *drm_enc,
	u32 sw_event, struct sde_encoder_virt *sde_enc)
{
	int ret = 0;

	mutex_lock(&sde_enc->rc_lock);

	if (sde_enc->rc_state == SDE_ENC_RC_STATE_OFF) {
		SDE_DEBUG_ENC(sde_enc, "sw_event:%d, rc in OFF state\n",
				sw_event);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_EVTLOG_FUNC_CASE5);
		goto end;
	} else if (sde_enc->rc_state != SDE_ENC_RC_STATE_ON) {
		/* enable all the clks and resources */
		ret = _sde_encoder_resource_control_helper(drm_enc,
				true);
		if (ret) {
			SDE_ERROR_ENC(sde_enc,
					"sw_event:%d, rc in state %d\n",
					sw_event, sde_enc->rc_state);
			SDE_EVT32(DRMID(drm_enc), sw_event,
					sde_enc->rc_state,
					SDE_EVTLOG_ERROR);
			goto end;
		}

		_sde_encoder_update_rsc_client(drm_enc, true);

		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_ENC_RC_STATE_ON, SDE_EVTLOG_FUNC_CASE5);
		sde_enc->rc_state = SDE_ENC_RC_STATE_ON;
	}

	SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
		SDE_ENC_RC_STATE_MODESET, SDE_EVTLOG_FUNC_CASE5);

	sde_enc->rc_state = SDE_ENC_RC_STATE_MODESET;
	_sde_encoder_pm_qos_remove_request(drm_enc);

end:
	mutex_unlock(&sde_enc->rc_lock);
	return ret;
}

static int _sde_encoder_rc_post_modeset(struct drm_encoder *drm_enc,
	u32 sw_event, struct sde_encoder_virt *sde_enc)
{
	int ret = 0;

	mutex_lock(&sde_enc->rc_lock);

	if (sde_enc->rc_state == SDE_ENC_RC_STATE_OFF) {
		SDE_DEBUG_ENC(sde_enc, "sw_event:%d, rc in OFF state\n",
				sw_event);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_EVTLOG_FUNC_CASE5);
		goto end;
	} else if (sde_enc->rc_state != SDE_ENC_RC_STATE_MODESET) {
		SDE_ERROR_ENC(sde_enc,
				"sw_event:%d, rc:%d !MODESET state\n",
				sw_event, sde_enc->rc_state);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
				SDE_EVTLOG_ERROR);
		ret = -EINVAL;
		goto end;
	}

	/* toggle te bit to update vsync source for sim cmd mode panels */
	if (sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_CMD_MODE)
			&& sde_enc->disp_info.is_te_using_watchdog_timer) {
		sde_encoder_control_te(sde_enc, false);
		_sde_encoder_update_vsync_source(sde_enc, &sde_enc->disp_info);
		sde_encoder_control_te(sde_enc, true);
	}

	_sde_encoder_update_rsc_client(drm_enc, true);

	SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_ENC_RC_STATE_ON, SDE_EVTLOG_FUNC_CASE6);

	sde_enc->rc_state = SDE_ENC_RC_STATE_ON;
	_sde_encoder_pm_qos_add_request(drm_enc);

end:
	mutex_unlock(&sde_enc->rc_lock);
	return ret;
}

static int _sde_encoder_rc_idle(struct drm_encoder *drm_enc,
	u32 sw_event, struct sde_encoder_virt *sde_enc, bool is_vid_mode)
{
	struct msm_drm_private *priv;
	struct sde_kms *sde_kms;
	struct drm_crtc *crtc = drm_enc->crtc;
	struct sde_crtc *sde_crtc;
	struct sde_connector *sde_conn;
	struct msm_display_info *info = &sde_enc->disp_info;
	int crtc_id = 0;

	priv = drm_enc->dev->dev_private;

	if (!crtc || !sde_enc->cur_master || !priv->kms) {
		SDE_ERROR("invalid args crtc:%d master:%d\n", !crtc, !sde_enc->cur_master);
		return -EINVAL;
	}

	sde_crtc = to_sde_crtc(crtc);
	sde_kms = to_sde_kms(priv->kms);
	sde_conn = to_sde_connector(sde_enc->cur_master->connector);

	mutex_lock(&sde_enc->rc_lock);

	if (sde_conn->panel_dead) {
		SDE_DEBUG_ENC(sde_enc, "skip idle. Panel in dead state\n");
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state, SDE_EVTLOG_ERROR);
		goto end;
	} else if (sde_enc->rc_state != SDE_ENC_RC_STATE_ON) {
		SDE_DEBUG_ENC(sde_enc, "sw_event:%d, rc:%d !ON state\n",
				sw_event, sde_enc->rc_state);
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state, SDE_EVTLOG_ERROR);
		goto end;
	} else if (sde_crtc_frame_pending(sde_enc->crtc) ||
			sde_crtc->kickoff_in_progress) {
		SDE_DEBUG_ENC(sde_enc, "skip idle entry");
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			sde_crtc_frame_pending(sde_enc->crtc), SDE_EVTLOG_ERROR);
		_sde_encoder_rc_kickoff_delayed(sde_enc, sw_event, sde_crtc);
		goto end;
	} else if (sde_enc->disp_info.vrr_caps.vrr_support &&
			(!sde_conn->apply_vrr || sde_conn->bl_vrr.bl_increment_in_progress)) {
		SDE_DEBUG_ENC(sde_enc, "Skip idle entry: apply_vrr set false\n");
		SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			sde_conn->bl_vrr.bl_increment_in_progress, SDE_EVTLOG_ERROR);
		goto end;
	}

	crtc_id = drm_crtc_index(crtc);
	if (is_vid_mode && !info->esync_enabled) {
		sde_encoder_irq_control(drm_enc, false);
		_sde_encoder_pm_qos_remove_request(drm_enc);
	} else {
		if (priv->event_thread[crtc_id].thread)
			kthread_flush_worker(&priv->event_thread[crtc_id].worker);

		/* disable all the clks and resources */
		if (!info->esync_enabled)
			_sde_encoder_cesta_update(drm_enc, SDE_PERF_DISABLE_COMMIT);

		_sde_encoder_update_rsc_client(drm_enc, false);
		_sde_encoder_resource_control_helper(drm_enc, false);

		if (!sde_kms->perf.bw_vote_mode)
			memset(&sde_crtc->cur_perf, 0,
				sizeof(struct sde_core_perf_params));
	}

	SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state,
			SDE_ENC_RC_STATE_IDLE, SDE_EVTLOG_FUNC_CASE7);
	sde_enc->rc_state = SDE_ENC_RC_STATE_IDLE;

end:
	mutex_unlock(&sde_enc->rc_lock);
	return 0;
}

static int _sde_encoder_rc_early_wakeup(struct drm_encoder *drm_enc,
	u32 sw_event, struct sde_encoder_virt *sde_enc,
	struct msm_drm_private *priv, bool is_vid_mode)
{
	bool autorefresh_enabled = false;
	struct msm_drm_thread *disp_thread;
	int ret = 0, idle_pc_duration = 0;

	if (!sde_enc->crtc ||
		sde_enc->crtc->index >= ARRAY_SIZE(priv->disp_thread)) {
		SDE_DEBUG_ENC(sde_enc,
			"invalid crtc:%d or crtc index:%d , sw_event:%u\n",
			sde_enc->crtc == NULL,
			sde_enc->crtc ? sde_enc->crtc->index : -EINVAL,
			sw_event);
		return -EINVAL;
	}

	disp_thread = &priv->disp_thread[sde_enc->crtc->index];

	mutex_lock(&sde_enc->rc_lock);

	if (sde_enc->rc_state == SDE_ENC_RC_STATE_ON) {
		if (sde_enc->cur_master &&
			sde_enc->cur_master->ops.is_autorefresh_enabled)
			autorefresh_enabled =
			sde_enc->cur_master->ops.is_autorefresh_enabled(
						sde_enc->cur_master);
		if (autorefresh_enabled) {
			SDE_DEBUG_ENC(sde_enc,
				"not handling early wakeup since auto refresh is enabled\n");
			goto end;
		}

		if (!sde_crtc_frame_pending(sde_enc->crtc)) {
			kthread_mod_delayed_work(&disp_thread->worker,
					&sde_enc->delayed_off_work,
					msecs_to_jiffies(
					IDLE_POWERCOLLAPSE_DURATION));
			idle_pc_duration = IDLE_POWERCOLLAPSE_DURATION;
		}

	} else if (sde_enc->rc_state == SDE_ENC_RC_STATE_IDLE) {
		/* enable all the clks and resources */
		ret = _sde_encoder_resource_control_helper(drm_enc,
				true);
		if (ret) {
			SDE_ERROR_ENC(sde_enc,
					"sw_event:%d, rc in state %d\n",
					sw_event, sde_enc->rc_state);
			SDE_EVT32(DRMID(drm_enc), sw_event,
					sde_enc->rc_state,
					SDE_EVTLOG_ERROR);
			goto end;
		}

		_sde_encoder_update_rsc_client(drm_enc, true);

		/*
		 * In some cases, commit comes with slight delay
		 * (> 80 ms)after early wake up, prevent clock switch
		 * off to avoid jank in next update. So, increase the
		 * command mode idle timeout sufficiently to prevent
		 * such case.
		 */
		kthread_mod_delayed_work(&disp_thread->worker,
				&sde_enc->delayed_off_work,
				msecs_to_jiffies(
				IDLE_POWERCOLLAPSE_IN_EARLY_WAKEUP));
		idle_pc_duration = IDLE_POWERCOLLAPSE_IN_EARLY_WAKEUP;

		sde_enc->rc_state = SDE_ENC_RC_STATE_ON;
	}

	SDE_EVT32(DRMID(drm_enc), sw_event, sde_enc->rc_state, SDE_ENC_RC_STATE_ON,
			idle_pc_duration, SDE_EVTLOG_FUNC_CASE8);

end:
	mutex_unlock(&sde_enc->rc_lock);
	return ret;
}

static int sde_encoder_resource_control(struct drm_encoder *drm_enc,
		u32 sw_event)
{
	struct sde_encoder_virt *sde_enc;
	struct msm_drm_private *priv;
	int ret = 0;
	bool is_vid_mode = false;

	if (!drm_enc || !drm_enc->dev || !drm_enc->dev->dev_private) {
		SDE_ERROR("invalid encoder parameters, sw_event:%u\n",
				sw_event);
		return -EINVAL;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);
	priv = drm_enc->dev->dev_private;
	if (sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_VIDEO_MODE))
		is_vid_mode = true;
	/*
	 * when idle_pc is not supported, process only KICKOFF, STOP and MODESET
	 * events and return early for other events (ie wb display).
	 */
	if (!sde_enc->idle_pc_enabled &&
			(sw_event != SDE_ENC_RC_EVENT_KICKOFF &&
			sw_event != SDE_ENC_RC_EVENT_PRE_MODESET &&
			sw_event != SDE_ENC_RC_EVENT_POST_MODESET &&
			sw_event != SDE_ENC_RC_EVENT_STOP &&
			sw_event != SDE_ENC_RC_EVENT_PRE_STOP))
		return 0;

	SDE_DEBUG_ENC(sde_enc, "sw_event:%d, idle_pc:%d\n",
			sw_event, sde_enc->idle_pc_enabled);
	SDE_EVT32_VERBOSE(DRMID(drm_enc), sw_event, sde_enc->idle_pc_enabled,
			sde_enc->rc_state, SDE_EVTLOG_FUNC_ENTRY);

	switch (sw_event) {
	case SDE_ENC_RC_EVENT_KICKOFF:
		ret = _sde_encoder_rc_kickoff(drm_enc, sw_event, sde_enc,
				is_vid_mode);
		break;
	case SDE_ENC_RC_EVENT_PRE_STOP:
		ret = _sde_encoder_rc_pre_stop(drm_enc, sw_event, sde_enc,
				is_vid_mode);
		break;
	case SDE_ENC_RC_EVENT_STOP:
		ret = _sde_encoder_rc_stop(drm_enc, sw_event, sde_enc);
		break;
	case SDE_ENC_RC_EVENT_PRE_MODESET:
		ret = _sde_encoder_rc_pre_modeset(drm_enc, sw_event, sde_enc);
		break;
	case SDE_ENC_RC_EVENT_POST_MODESET:
		ret = _sde_encoder_rc_post_modeset(drm_enc, sw_event, sde_enc);
		break;
	case SDE_ENC_RC_EVENT_ENTER_IDLE:
		ret = _sde_encoder_rc_idle(drm_enc, sw_event, sde_enc,
				is_vid_mode);
		break;
	case SDE_ENC_RC_EVENT_EARLY_WAKEUP:
		ret = _sde_encoder_rc_early_wakeup(drm_enc, sw_event, sde_enc,
				priv, is_vid_mode);
		break;
	default:
		SDE_EVT32(DRMID(drm_enc), sw_event, SDE_EVTLOG_ERROR);
		SDE_ERROR("unexpected sw_event: %d\n", sw_event);
		break;
	}

	SDE_EVT32_VERBOSE(DRMID(drm_enc), sw_event, sde_enc->idle_pc_enabled,
			sde_enc->rc_state, SDE_EVTLOG_FUNC_EXIT);
	return ret;
}

static void sde_encoder_virt_mode_switch(struct drm_encoder *drm_enc,
	enum sde_intf_mode intf_mode, struct msm_display_mode *adj_mode)
{
	int i = 0;
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	bool poms_to_vid = msm_is_mode_seamless_poms_to_vid(adj_mode);
	bool poms_to_cmd = msm_is_mode_seamless_poms_to_cmd(adj_mode);

	if (poms_to_vid)
		sde_enc->disp_info.curr_panel_mode = MSM_DISPLAY_VIDEO_MODE;
	else if (poms_to_cmd)
		sde_enc->disp_info.curr_panel_mode = MSM_DISPLAY_CMD_MODE;

	_sde_encoder_update_rsc_client(drm_enc, true);

	if (intf_mode == INTF_MODE_CMD && poms_to_vid) {
		for (i = 0; i < sde_enc->num_phys_encs; i++)
			sde_enc->phys_encs[i] = sde_enc->phys_vid_encs[i];

		SDE_DEBUG_ENC(sde_enc, "switch to video physical encoder\n");
		SDE_EVT32(DRMID(&sde_enc->base), intf_mode, poms_to_cmd, poms_to_vid,
			SDE_EVTLOG_FUNC_CASE1);
	} else if (intf_mode == INTF_MODE_VIDEO && poms_to_cmd) {
		for (i = 0; i < sde_enc->num_phys_encs; i++)
			sde_enc->phys_encs[i] = sde_enc->phys_cmd_encs[i];

		SDE_DEBUG_ENC(sde_enc, "switch to command physical encoder\n");
		SDE_EVT32(DRMID(&sde_enc->base), intf_mode, poms_to_cmd, poms_to_vid,
			SDE_EVTLOG_FUNC_CASE2);
	}
}

struct drm_connector *sde_encoder_get_connector(
		struct drm_device *dev, struct drm_encoder *drm_enc)
{
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *conn = NULL, *conn_search;
	struct drm_encoder *enc_search;
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_enc)
		return NULL;

	drm_connector_list_iter_begin(dev, &conn_iter);
	drm_for_each_connector_iter(conn_search, &conn_iter) {
		if (conn_search->state && conn_search->state->best_encoder)
			enc_search = conn_search->state->best_encoder;
		else
			enc_search = conn_search->encoder;

		if (enc_search == drm_enc) {
			conn = conn_search;
			break;
		}
	}
	drm_connector_list_iter_end(&conn_iter);


	if (!conn) {
		SDE_DEBUG_ENC(sde_enc, "failed to get connector - trying cached connector\n");
		if (!sde_enc->cached_connector)
			SDE_WARN_ENC(sde_enc, "failed to get cached connector\n");
		else
			conn = sde_enc->cached_connector;
	}

	return conn;
}

static void _sde_encoder_virt_populate_hw_res(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct sde_kms *sde_kms = sde_encoder_get_kms(drm_enc);
	struct sde_rm_hw_iter pp_iter, qdss_iter;
	struct sde_rm_hw_iter dsc_iter, vdc_iter;
	struct sde_rm_hw_request request_hw;
	int i, j;
	enum msm_disp_op disp_op;

	sde_enc->cur_channel_cnt = 0;
	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_rm_init_hw_iter(&pp_iter, drm_enc->base.id, SDE_HW_BLK_PINGPONG);
	for (i = 0; i < MAX_CHANNELS_PER_ENC; i++) {
		sde_enc->hw_pp[i] = NULL;
		if (!sde_rm_get_hw(&sde_kms->rm, &pp_iter))
			break;
		sde_enc->hw_pp[i] = to_sde_hw_pingpong(pp_iter.hw);
		sde_enc->cur_channel_cnt++;
	}

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys) {
			sde_rm_init_hw_iter(&qdss_iter, drm_enc->base.id,
						SDE_HW_BLK_QDSS);
			for (j = 0; j < QDSS_MAX; j++) {
				if (sde_rm_get_hw(&sde_kms->rm, &qdss_iter)) {
					phys->hw_qdss = to_sde_hw_qdss(qdss_iter.hw);
					break;
				}
			}
		}
	}

	sde_rm_init_hw_iter(&dsc_iter, drm_enc->base.id, SDE_HW_BLK_DSC);
	for (i = 0; i < MAX_CHANNELS_PER_ENC; i++) {
		sde_enc->hw_dsc[i] = NULL;
		if (!sde_rm_get_hw(&sde_kms->rm, &dsc_iter))
			continue;
		sde_enc->hw_dsc[i] = to_sde_hw_dsc(dsc_iter.hw);
	}

	sde_rm_init_hw_iter(&vdc_iter, drm_enc->base.id, SDE_HW_BLK_VDC);
	for (i = 0; i < MAX_CHANNELS_PER_ENC; i++) {
		sde_enc->hw_vdc[i] = NULL;
		if (!sde_rm_get_hw(&sde_kms->rm, &vdc_iter))
			continue;
		sde_enc->hw_vdc[i] = to_sde_hw_vdc(vdc_iter.hw);
	}

	/* Get PP for DSC configuration */
	for (i = 0; i < MAX_CHANNELS_PER_ENC; i++) {
		struct sde_hw_pingpong *pp = NULL;
		unsigned long features = 0;

		if (!sde_enc->hw_dsc[i])
			continue;

		request_hw.id = sde_enc->hw_dsc[i]->idx;
		request_hw.type = SDE_HW_BLK_PINGPONG;
		if (!sde_rm_request_hw_blk(&sde_kms->rm, &request_hw))
			break;
		pp = to_sde_hw_pingpong(request_hw.hw);
		if (pp->ops.get_hw_caps[disp_op])
			features = pp->ops.get_hw_caps[disp_op](pp);

		if (test_bit(SDE_PINGPONG_DSC, &features))
			sde_enc->hw_dsc_pp[i] = pp;
		else
			sde_enc->hw_dsc_pp[i] = NULL;
	}
}

static int sde_encoder_virt_modeset_rc(struct drm_encoder *drm_enc,
	struct drm_display_mode *adj_mode, struct msm_display_mode *msm_mode, bool pre_modeset)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	enum sde_intf_mode intf_mode;
	struct drm_display_mode *old_adj_mode = NULL;
	int ret;
	bool is_cmd_mode = false, res_switch = false;

	if (sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE))
		is_cmd_mode = true;

	if (pre_modeset) {
		if (sde_enc->cur_master)
			old_adj_mode = &sde_enc->cur_master->cached_mode;
		if (old_adj_mode && is_cmd_mode)
			res_switch = !drm_mode_match(old_adj_mode, adj_mode,
					DRM_MODE_MATCH_TIMINGS);

		if ((res_switch && sde_enc->disp_info.is_te_using_watchdog_timer) ||
			sde_encoder_is_cwb_disabling(drm_enc, drm_enc->crtc)) {
			/*
			 * add tx wait for sim panel to avoid wd timer getting
			 * updated in middle of frame to avoid early vsync
			 */
			ret = sde_encoder_wait_for_event(drm_enc, MSM_ENC_TX_COMPLETE);
			if (ret && ret != -EWOULDBLOCK) {
				SDE_ERROR_ENC(sde_enc, "wait for idle failed %d\n", ret);
				SDE_EVT32(DRMID(drm_enc), ret, SDE_EVTLOG_ERROR);
				return ret;
			}
		}

		sde_enc->mode_switch = SDE_MODE_SWITCH_NONE;
		if (old_adj_mode) {
			if (old_adj_mode->vdisplay > adj_mode->vdisplay)
				sde_enc->mode_switch |= SDE_MODE_SWITCH_RES_DOWN;
			else if (old_adj_mode->vdisplay < adj_mode->vdisplay)
				sde_enc->mode_switch |= SDE_MODE_SWITCH_RES_UP;
			else if (drm_mode_vrefresh(old_adj_mode) > drm_mode_vrefresh(adj_mode))
				sde_enc->mode_switch |= SDE_MODE_SWITCH_FPS_DOWN;
			else if (drm_mode_vrefresh(old_adj_mode) < drm_mode_vrefresh(adj_mode))
				sde_enc->mode_switch |= SDE_MODE_SWITCH_FPS_UP;
		}

		intf_mode = sde_encoder_get_intf_mode(drm_enc);
		if (msm_is_mode_seamless_dms(msm_mode) ||
				(msm_is_mode_seamless_dyn_clk(msm_mode) &&
				 is_cmd_mode)) {
			/* restore resource state before releasing them */
			ret = sde_encoder_resource_control(drm_enc,
					SDE_ENC_RC_EVENT_PRE_MODESET);
			if (ret) {
				SDE_ERROR_ENC(sde_enc,
					"sde resource control failed: %d\n",
					ret);
				return ret;
			}

		} else if (msm_is_mode_seamless_poms(msm_mode)) {
			_sde_encoder_modeset_helper_locked(drm_enc,
					SDE_ENC_RC_EVENT_PRE_MODESET);
			sde_encoder_virt_mode_switch(drm_enc, intf_mode,
					msm_mode);
		}
	} else {
		if (msm_is_mode_seamless_dms(msm_mode) ||
				(msm_is_mode_seamless_dyn_clk(msm_mode) &&
				is_cmd_mode))
			sde_encoder_resource_control(&sde_enc->base,
					SDE_ENC_RC_EVENT_POST_MODESET);
		else if (msm_is_mode_seamless_poms(msm_mode))
			_sde_encoder_modeset_helper_locked(drm_enc,
					SDE_ENC_RC_EVENT_POST_MODESET);
	}

	return 0;
}

static void sde_encoder_virt_mode_set(struct drm_encoder *drm_enc,
				      struct drm_display_mode *mode,
				      struct drm_display_mode *adj_mode)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_kms *sde_kms;
	struct drm_connector *conn;
	struct drm_crtc_state *crtc_state;
	struct sde_crtc_state *sde_crtc_state;
	struct sde_connector_state *c_state = NULL;
	struct msm_display_mode *msm_mode;
	struct sde_crtc *sde_crtc;
	int i = 0, ret;
	int num_lm, num_intf, num_pp_per_intf;
	bool primary_loopback = false;
	enum msm_disp_op disp_op;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (!sde_kms_power_resource_is_enabled(drm_enc->dev)) {
		SDE_ERROR("power resource is not enabled\n");
		return;
	}

	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms)
		return;

	sde_enc = to_sde_encoder_virt(drm_enc);
	SDE_DEBUG_ENC(sde_enc, "\n");
	SDE_EVT32(DRMID(drm_enc));

	/*
	 * cache the crtc in sde_enc on enable for duration of use case
	 * for correctly servicing asynchronous irq events and timers
	 */
	if (!drm_enc->crtc) {
		SDE_ERROR("invalid crtc\n");
		return;
	}

	sde_enc->crtc = drm_enc->crtc;
	sde_crtc = to_sde_crtc(drm_enc->crtc);

	crtc_state = sde_crtc->base.state;
	sde_crtc_state = to_sde_crtc_state(crtc_state);
	primary_loopback = sde_crtc_state->in_loopback_transition &&
				!sde_encoder_is_loopback_display(drm_enc);

	if (!((sde_enc->disp_info.intf_type == DRM_MODE_CONNECTOR_VIRTUAL) &&
			((sde_crtc_state->cached_cwb_enc_mask & drm_encoder_mask(drm_enc)))))
		sde_crtc_set_qos_dirty(drm_enc->crtc);

	/* get and store the mode_info */
	conn = sde_encoder_get_connector(sde_kms->dev, drm_enc);
	if (!conn) {
		SDE_ERROR_ENC(sde_enc, "failed to find attached connector\n");
		return;
	} else if (!conn->state) {
		SDE_ERROR_ENC(sde_enc, "invalid connector state\n");
		return;
	}

	if (!sde_encoder_is_loopback_display(drm_enc)) {
		sde_connector_state_get_mode_info(conn->state, &sde_enc->mode_info);
		sde_encoder_dce_set_bpp(sde_enc->mode_info, sde_enc->crtc);
	}

	c_state = to_sde_connector_state(conn->state);
	if (!c_state) {
		SDE_ERROR_ENC(sde_enc, "could not get connector state");
		return;
	}

	/* cancel delayed off work, if any */
	kthread_cancel_delayed_work_sync(&sde_enc->delayed_off_work);

	/* release resources before seamless mode change */
	msm_mode = &c_state->msm_mode;

	ret = sde_encoder_virt_modeset_rc(drm_enc, adj_mode, msm_mode, true);
	if (ret)
		return;

	if (sde_enc->disp_info.vrr_caps.video_psr_support && (sde_encoder_in_cont_splash(drm_enc) ||
		msm_is_mode_seamless_emsync_fps_switch(msm_mode)))
		sde_connector_set_vrr_params(sde_enc->cur_master->connector);

	if ((sde_enc->disp_info.intf_type == DRM_MODE_CONNECTOR_VIRTUAL) &&
			((sde_crtc_state->cached_cwb_enc_mask & drm_encoder_mask(drm_enc)))) {
		SDE_EVT32(DRMID(drm_enc), sde_crtc_state->cwb_enc_mask,
				sde_crtc_state->cached_cwb_enc_mask);
		sde_crtc_state->cwb_enc_mask = sde_crtc_state->cached_cwb_enc_mask;
		sde_encoder_set_clone_mode(drm_enc, crtc_state);
		sde_crtc->cached_encoder_mask |= drm_encoder_mask(drm_enc);
	}

	/* reserve dynamic resources now, indicating non test-only */
	ret = sde_rm_reserve(&sde_kms->rm, drm_enc, drm_enc->crtc->state, conn->state, false);
	if (ret) {
		SDE_ERROR_ENC(sde_enc, "failed to reserve hw resources, %d\n", ret);
		return;
	}

	/* assign the reserved HW blocks to this encoder */
	_sde_encoder_virt_populate_hw_res(drm_enc);

	/* determine left HW PP block to map to INTF */
	num_lm = sde_enc->mode_info.topology.num_lm;
	num_intf = sde_enc->mode_info.topology.num_intf;
	num_pp_per_intf = num_lm / num_intf;
	if (!num_pp_per_intf)
		num_pp_per_intf = 1;

	/* perform mode_set on phys_encs */
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];
		struct sde_connector *sde_conn = to_sde_connector(conn->state->connector);

		if (phys) {
			if (!sde_conn->shared) {
				if (!sde_enc->hw_pp[i * num_pp_per_intf]) {
					SDE_ERROR_ENC(sde_enc, "invalid phys %d pp_per_intf %d",
						      i, num_pp_per_intf);
					return;
				}
				phys->hw_pp = sde_enc->hw_pp[i * num_pp_per_intf];
			}
			phys->connector = conn;
			if (phys->ops.mode_set)
				phys->ops.mode_set(phys, mode, adj_mode,
				&sde_crtc->reinit_crtc_mixers);

			if (sde_encoder_is_loopback_display(drm_enc)) {
				phys->hw_ctl = sde_get_primary_ctl_in_lb(crtc_state);
				if (!phys->hw_ctl) {
					SDE_ERROR_ENC(sde_enc, "no valid ctl found\n");
					return;
				}
			}
			/*
			 * Cac loopback transitions are seamless commit. So bind pp blk
			 * to intf here since virt enable won't be called during transition.
			 */
			if (primary_loopback) {
				if (phys->hw_intf->ops.bind_pingpong_blk[disp_op] &&
					phys->hw_ctl->ops.update_bitmask[disp_op])
					phys->hw_intf->ops.bind_pingpong_blk[disp_op](
						phys->hw_intf, true,
						phys->hw_pp->idx);
				phys->hw_ctl->ops.update_bitmask[disp_op](phys->hw_ctl,
						SDE_HW_FLUSH_INTF, phys->hw_intf->idx, 1);
				if (phys->hw_pp->merge_3d &&
					phys->hw_ctl->ops.update_bitmask[disp_op])
					phys->hw_ctl->ops.update_bitmask[disp_op](phys->hw_ctl,
						SDE_HW_FLUSH_MERGE_3D,
						phys->hw_pp->merge_3d->idx, 1);
			}
		}
	}

	/* update resources after seamless mode change */
	sde_encoder_virt_modeset_rc(drm_enc, adj_mode, msm_mode, false);

	if (sde_enc->hal_ops.mode_set[disp_op]) {
		ret = sde_enc->hal_ops.mode_set[disp_op](sde_enc, mode, adj_mode);
		if (ret)
			SDE_ERROR_ENC(sde_enc, "encoder modeset hal_op failure\n");
	}

}

void sde_encoder_idle_pc_enter(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);
	/*
	 * disable the vsync source after updating the
	 * rsc state. rsc state update might have vsync wait
	 * and vsync source must be disabled after it.
	 * It will avoid generating any vsync from this point
	 * till mode-2 entry. It is SW workaround for HW
	 * limitation and should not be removed without
	 * checking the updated design.
	 */
	sde_encoder_control_te(sde_enc, false);

	if (sde_enc->cur_master && sde_enc->cur_master->ops.idle_pc_cache_display_status)
		sde_enc->cur_master->ops.idle_pc_cache_display_status(sde_enc->cur_master);
}

static int _sde_encoder_input_connect(struct input_handler *handler,
	struct input_dev *dev, const struct input_device_id *id)
{
	struct input_handle *handle;
	int rc = 0;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = handler->name;

	rc = input_register_handle(handle);
	if (rc) {
		pr_err("failed to register input handle\n");
		goto error;
	}

	rc = input_open_device(handle);
	if (rc) {
		pr_err("failed to open input device\n");
		goto error_unregister;
	}

	return 0;

error_unregister:
	input_unregister_handle(handle);

error:
	kfree(handle);

	return rc;
}

static void _sde_encoder_input_disconnect(struct input_handle *handle)
{
	 input_close_device(handle);
	 input_unregister_handle(handle);
	 kfree(handle);
}

/**
 * Structure for specifying event parameters on which to receive callbacks.
 * This structure will trigger a callback in case of a touch event (specified by
 * EV_ABS) where there is a change in X and Y coordinates,
 */
static const struct input_device_id sde_input_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
					BIT_MASK(ABS_MT_POSITION_X) |
					BIT_MASK(ABS_MT_POSITION_Y) },
	},
	{ },
};

static void _sde_encoder_input_handler_register(
		struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	int rc;

	if (!(sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE) ||
		sde_enc->disp_info.vrr_caps.video_psr_support) ||
		!sde_enc->input_event_enabled)
		return;

	if (sde_enc->input_handler && !sde_enc->input_handler->private) {
		sde_enc->input_handler->private = sde_enc;

		/* register input handler if not already registered */
		rc = input_register_handler(sde_enc->input_handler);
		if (rc) {
			SDE_ERROR("input_handler_register failed, rc= %d\n",
						 rc);
			kfree(sde_enc->input_handler);
		}
	}
}

static void _sde_encoder_input_handler_unregister(
		struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	if (!(sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE) ||
		sde_enc->disp_info.vrr_caps.video_psr_support) ||
		!sde_enc->input_event_enabled)
		return;

	if (sde_enc->input_handler && sde_enc->input_handler->private) {
		input_unregister_handler(sde_enc->input_handler);
		sde_enc->input_handler->private = NULL;
	}

}

static int _sde_encoder_input_handler(
		struct sde_encoder_virt *sde_enc)
{
	struct input_handler *input_handler = NULL;
	int rc = 0;

	if (sde_enc->input_handler) {
		SDE_ERROR_ENC(sde_enc,
				"input_handle is active. unexpected\n");
		return -EINVAL;
	}

	input_handler = kzalloc(sizeof(*sde_enc->input_handler), GFP_KERNEL);
	if (!input_handler)
		return -ENOMEM;

	input_handler->event = sde_encoder_input_event_handler;
	input_handler->connect = _sde_encoder_input_connect;
	input_handler->disconnect = _sde_encoder_input_disconnect;
	input_handler->name = "sde";
	input_handler->id_table = sde_input_ids;

	sde_enc->input_handler = input_handler;

	return rc;
}

static void _sde_encoder_misr_reconfigure(struct sde_encoder_virt *sde_enc)
{
	if (!sde_enc) {
		SDE_ERROR("invalid sde encoder\n");
		return;
	}

	if (atomic_read(&sde_enc->misr_enable))
		sde_enc->misr_reconfigure = true;
}

static void _sde_encoder_virt_enable_helper(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;
	struct sde_kms *sde_kms;
	struct sde_connector_state *c_state;
	enum msm_disp_op disp_op;
	bool is_ext_intf = false;
	int intf_type;
	int audio_core;

	if (!drm_enc || !drm_enc->dev || !drm_enc->dev->dev_private) {
		SDE_ERROR("invalid parameters\n");
		return;
	}

	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms)
		return;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc || !sde_enc->cur_master) {
		SDE_DEBUG("invalid sde encoder/master\n");
		return;
	}

	/*
	 * LB encoder does not have a separate INTF block and CTL path.
	 * Skip programming these blocks for LB encoder and set only
	 * PPB size for loopback pingpong blocks.
	 */
	if (sde_encoder_is_loopback_display(drm_enc))
		goto update_ppb;

	intf_type = sde_enc->disp_info.intf_type;
	if (intf_type == DRM_MODE_CONNECTOR_DisplayPort ||
		intf_type == DRM_MODE_CONNECTOR_HDMIA) {
		is_ext_intf = true;
		audio_core = (intf_type ==
				DRM_MODE_CONNECTOR_DisplayPort) ? 1 : 0;
	}

	if (is_ext_intf && sde_enc->cur_master->hw_mdptop &&
	    sde_enc->cur_master->hw_mdptop->ops.intf_audio_select[disp_op])
		sde_enc->cur_master->hw_mdptop->ops.intf_audio_select[disp_op](
					sde_enc->cur_master->hw_mdptop,
					audio_core);

	if (sde_enc->cur_master->hw_mdptop &&
			sde_enc->cur_master->hw_mdptop->ops.reset_ubwc[disp_op] &&
			!sde_in_trusted_vm(sde_kms))
		sde_enc->cur_master->hw_mdptop->ops.reset_ubwc[disp_op](
				sde_enc->cur_master->hw_mdptop,
				sde_kms->catalog);

	/* Timing engine enable output to Slave DPU */
	if (sde_encoder_has_dpu_ctl_op_sync(drm_enc)) {
		if (sde_encoder_phys_has_role_master_dpu_master_intf(sde_enc->cur_master)) {
			if (sde_enc->cur_master->hw_mdptop &&
				sde_enc->cur_master->hw_mdptop->ops.dpu_sync_intf_mux[disp_op])
				sde_enc->cur_master->hw_mdptop->ops.dpu_sync_intf_mux[disp_op](
					sde_enc->cur_master->hw_mdptop,
					sde_enc->cur_master->hw_intf->idx - INTF_0);

			if (sde_enc->cur_master->hw_mdptop &&
				sde_enc->cur_master->hw_mdptop->ops.flush_sync_intf_mux[disp_op])
				sde_enc->cur_master->hw_mdptop->ops.flush_sync_intf_mux[disp_op](
					sde_enc->cur_master->hw_mdptop,
					sde_enc->cur_master->hw_intf->idx - INTF_0);

			if (sde_enc->cur_master->hw_ctl &&
				sde_enc->cur_master->hw_ctl->ops.setup_flush_sync[disp_op])
				sde_enc->cur_master->hw_ctl->ops.setup_flush_sync[disp_op](
					sde_enc->cur_master->hw_ctl, true, true);
		} else if (sde_encoder_phys_has_role_slave_dpu_master_intf(sde_enc->cur_master)) {
			if (sde_enc->cur_master->hw_ctl &&
				sde_enc->cur_master->hw_ctl->ops.setup_flush_sync[disp_op])
				sde_enc->cur_master->hw_ctl->ops.setup_flush_sync[disp_op](
					sde_enc->cur_master->hw_ctl, false, true);
		}
	}


	if (sde_enc->cur_master->hw_ctl &&
			sde_enc->cur_master->hw_ctl->ops.setup_intf_cfg_v1[disp_op] &&
			!sde_enc->cur_master->cont_splash_enabled)
		sde_enc->cur_master->hw_ctl->ops.setup_intf_cfg_v1[disp_op](
				sde_enc->cur_master->hw_ctl,
				&sde_enc->cur_master->intf_cfg_v1);

	if (sde_enc->cur_master->hw_ctl)
		sde_fence_output_hw_fence_dir_write_init(sde_enc->cur_master->hw_ctl);

	_sde_encoder_update_vsync_source(sde_enc, &sde_enc->disp_info);
	if (sde_enc->disp_info.vrr_caps.arp_support)
		sde_encoder_control_te(sde_enc, true);

update_ppb:
	if (!sde_encoder_in_cont_splash(drm_enc))
		_sde_encoder_update_ppb_size(drm_enc);

	memset(&sde_enc->prv_conn_roi, 0, sizeof(sde_enc->prv_conn_roi));
	memset(&sde_enc->cur_conn_roi, 0, sizeof(sde_enc->cur_conn_roi));
	_sde_encoder_control_fal10_veto(drm_enc, true);

	if (IS_DISP_OP_HWIO(disp_op))
		atomic_set(&sde_enc->pending_commit_cnt, 0);

	if (!sde_enc->cur_master || !sde_enc->cur_master->connector) {
		SDE_ERROR_ENC(sde_enc, "invalid master or conn");
		return;
	}
	c_state = to_sde_connector_state(sde_enc->cur_master->connector->state);
	if (!c_state) {
		SDE_ERROR("invalid connector state\n");
		return;
	}

	/*
	 * During IPC or device suspend, misr ctl register is reset.
	 * Need to reconfigure misr after every IPC resume or device resume.
	 */
	_sde_encoder_misr_reconfigure(sde_enc);
}

static void _sde_encoder_setup_dither(struct sde_encoder_phys *phys)
{
	struct sde_kms *sde_kms;
	void *dither_cfg = NULL;
	int ret = 0, i = 0;
	size_t len = 0;
	enum sde_rm_topology_name topology;
	struct drm_encoder *drm_enc;
	struct msm_display_dsc_info *dsc = NULL;
	struct sde_encoder_virt *sde_enc;
	struct sde_hw_pingpong *hw_pp;
	u32 bpp, bpc;
	int num_lm;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(phys->parent);

	if (!phys || !phys->connector || !phys->hw_pp ||
			!phys->hw_pp->ops.setup_dither[disp_op] || !phys->parent)
		return;

	sde_kms = sde_encoder_get_kms(phys->parent);
	if (!sde_kms)
		return;

	topology = sde_connector_get_topology_name(phys->connector);
	if ((topology == SDE_RM_TOPOLOGY_NONE) ||
			((topology == SDE_RM_TOPOLOGY_PPSPLIT) &&
			(phys->split_role == ENC_ROLE_SLAVE)))
		return;

	drm_enc = phys->parent;
	sde_enc = to_sde_encoder_virt(drm_enc);
	dsc = &sde_enc->mode_info.comp_info.dsc_info;

	bpc = dsc->config.bits_per_component;
	bpp = dsc->config.bits_per_pixel;

	/* disable dither for 10 bpp or 10bpc dsc config or 30bpp without dsc */
	if (bpp == 10 || bpc == 10 || sde_enc->mode_info.bpp == 30) {
		num_lm = sde_rm_topology_get_num_lm(&sde_kms->rm, topology);
		for (i = 0; i < num_lm; i++) {
			hw_pp = sde_enc->hw_pp[i];
			phys->hw_pp->ops.setup_dither[disp_op](hw_pp, NULL, 0);
		}
		return;
	}

	ret = sde_connector_get_dither_cfg(phys->connector,
			phys->connector->state, &dither_cfg,
			&len, sde_enc->idle_pc_restore);

	/* skip reg writes when return values are invalid or no data */
	if (ret && ret == -ENODATA)
		return;

	num_lm = sde_rm_topology_get_num_lm(&sde_kms->rm, topology);
	for (i = 0; i < num_lm; i++) {
		hw_pp = sde_enc->hw_pp[i];
		phys->hw_pp->ops.setup_dither[disp_op](hw_pp,
				dither_cfg, len);
	}
}

void sde_encoder_virt_restore(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;
	int i;
	enum msm_disp_op disp_op;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_enc->cur_master) {
		SDE_DEBUG("virt encoder has no master\n");
		return;
	}

	memset(&sde_enc->cur_master->intf_cfg_v1, 0,
			sizeof(sde_enc->cur_master->intf_cfg_v1));
	sde_enc->idle_pc_restore = true;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (!phys)
			continue;

		if (phys->hw_ctl && phys->hw_ctl->ops.clear_pending_flush[disp_op])
			phys->hw_ctl->ops.clear_pending_flush[disp_op](phys->hw_ctl);

		if ((phys != sde_enc->cur_master) && phys->ops.restore)
			phys->ops.restore(phys);

		_sde_encoder_setup_dither(phys);
	}

	if (sde_enc->cur_master->ops.restore)
		sde_enc->cur_master->ops.restore(sde_enc->cur_master);

	_sde_encoder_virt_enable_helper(drm_enc);
	sde_encoder_control_te(sde_enc, true);
}

static void sde_encoder_populate_encoder_phys(struct drm_encoder *drm_enc,
		struct sde_encoder_virt *sde_enc, struct msm_display_mode *msm_mode)
{
	struct msm_compression_info *comp_info = &sde_enc->mode_info.comp_info;
	struct msm_display_info *disp_info = &sde_enc->disp_info;
	int i;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (!phys)
			continue;

		phys->comp_type = comp_info->comp_type;
		phys->comp_ratio = comp_info->comp_ratio;
		phys->frame_trigger_mode = sde_enc->frame_trigger_mode;
		phys->poms_align_vsync = disp_info->poms_align_vsync;
		if (phys->comp_type == MSM_DISPLAY_COMPRESSION_DSC) {
			phys->dsc_extra_pclk_cycle_cnt =
				comp_info->dsc_info.pclk_per_line;
			phys->dsc_extra_disp_width =
				comp_info->dsc_info.extra_width;
			phys->dce_bytes_per_line =
				comp_info->dsc_info.bytes_per_pkt *
				comp_info->dsc_info.pkt_per_line;
		} else if (phys->comp_type == MSM_DISPLAY_COMPRESSION_VDC) {
			phys->dce_bytes_per_line =
				comp_info->vdc_info.bytes_per_pkt *
				comp_info->vdc_info.pkt_per_line;
		}

		if (phys != sde_enc->cur_master) {
			/**
			 * on DMS request, the encoder will be enabled
			 * already. Invoke restore to reconfigure the
			 * new mode.
			 */
			if ((msm_is_mode_seamless_dms(msm_mode) ||
				msm_is_mode_seamless_dyn_clk(msm_mode)) &&
					phys->ops.restore)
				phys->ops.restore(phys);
			else if (phys->ops.enable)
				phys->ops.enable(phys);
		}

		if (atomic_read(&sde_enc->misr_enable)  && phys->ops.setup_misr &&
		(sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_VIDEO_MODE)))
			phys->ops.setup_misr(phys, true,
						sde_enc->misr_frame_count);
	}

	if ((msm_is_mode_seamless_dms(msm_mode) ||
			msm_is_mode_seamless_dyn_clk(msm_mode)) &&
			sde_enc->cur_master->ops.restore)
		sde_enc->cur_master->ops.restore(sde_enc->cur_master);
	else if (sde_enc->cur_master->ops.enable)
		sde_enc->cur_master->ops.enable(sde_enc->cur_master);
}

static void sde_encoder_off_work(struct kthread_work *work)
{
	struct sde_encoder_virt *sde_enc = container_of(work,
			struct sde_encoder_virt, delayed_off_work.work);
	struct drm_encoder *drm_enc;

	if (!sde_enc) {
		SDE_ERROR("invalid sde encoder\n");
		return;
	}
	drm_enc = &sde_enc->base;

	SDE_ATRACE_BEGIN("sde_encoder_off_work");
	mutex_lock(&sde_enc->off_work_lock);
	sde_encoder_idle_request(drm_enc);
	mutex_unlock(&sde_enc->off_work_lock);
	SDE_ATRACE_END("sde_encoder_off_work");
}

static void sde_encoder_virt_enable(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;
	bool has_master_enc = false;
	int i, ret = 0;
	struct sde_connector_state *c_state;
	struct drm_display_mode *cur_mode = NULL;
	struct msm_display_mode *msm_mode;
	enum msm_disp_op disp_op;

	if (!drm_enc || !drm_enc->crtc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_kms_power_resource_is_enabled(drm_enc->dev)) {
		SDE_ERROR_ENC(sde_enc, "power resource is not enabled\n");
		return;
	}

	if (!sde_enc->crtc)
		sde_enc->crtc = drm_enc->crtc;

	cur_mode = &sde_enc->base.crtc->state->adjusted_mode;

	SDE_DEBUG_ENC(sde_enc, "\n");
	SDE_EVT32(DRMID(drm_enc), cur_mode->hdisplay, cur_mode->vdisplay);

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys && phys->ops.is_master && phys->ops.is_master(phys)) {
			SDE_DEBUG_ENC(sde_enc, "master is now idx %d\n", i);
			sde_enc->cur_master = phys;
			has_master_enc = true;
			break;
		}
	}

	if (!has_master_enc) {
		sde_enc->cur_master = NULL;
		SDE_ERROR_ENC(sde_enc, "virt encoder has no master! num_phys %d\n", i);
		return;
	}

	_sde_encoder_input_handler_register(drm_enc);

	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (sde_enc->hal_ops.encoder_enable[disp_op]) {
		ret = sde_enc->hal_ops.encoder_enable[disp_op](sde_enc);
		if (ret)
			SDE_ERROR_ENC(sde_enc, "encoder enable failure\n");
	}


	c_state = to_sde_connector_state(sde_enc->cur_master->connector->state);
	if (!c_state) {
		SDE_ERROR_ENC(sde_enc, "invalid connector state\n");
		return;
	}

	msm_mode = &c_state->msm_mode;
	if ((drm_enc->crtc->state->connectors_changed &&
			sde_encoder_in_clone_mode(drm_enc)) ||
			!(msm_is_mode_seamless_vrr(msm_mode)
			|| msm_is_mode_seamless_dms(msm_mode)
			|| msm_is_mode_seamless_dyn_clk(msm_mode)))
		kthread_init_delayed_work(&sde_enc->delayed_off_work,
			sde_encoder_off_work);

	ret = sde_encoder_resource_control(drm_enc, SDE_ENC_RC_EVENT_KICKOFF);
	if (ret) {
		SDE_ERROR_ENC(sde_enc, "sde resource control failed: %d\n",
				ret);
		return;
	}

	if (sde_encoder_is_built_in_display(drm_enc) &&
			msm_is_mode_seamless_poms(&c_state->msm_mode))
		drm_crtc_vblank_put(sde_enc->crtc);

	memset(&sde_enc->cur_master->intf_cfg_v1, 0,
			sizeof(sde_enc->cur_master->intf_cfg_v1));

	/* turn off vsync_in to update tear check configuration */
	if (!sde_enc->disp_info.vrr_caps.video_psr_support ||
			sde_enc->crtc->state->active_changed)
		sde_encoder_control_te(sde_enc, false);
	sde_encoder_populate_encoder_phys(drm_enc, sde_enc, msm_mode);

	_sde_encoder_virt_enable_helper(drm_enc);
	atomic_set(&sde_enc->pending_commit_cnt, 0);
	if (!sde_enc->disp_info.vrr_caps.video_psr_support ||
			sde_enc->crtc->state->active_changed)
		sde_encoder_control_te(sde_enc, true);

	sde_enc->cached_connector = sde_encoder_get_connector(drm_enc->dev, drm_enc);
	if (!sde_enc->cached_connector)
		SDE_ERROR_ENC(sde_enc, "failed to cache connector\n");
}

void sde_encoder_virt_reset(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct sde_kms *sde_kms = sde_encoder_get_kms(drm_enc);
	struct sde_crtc_state *sde_crtc_state = to_sde_crtc_state(sde_enc->crtc->state);
	int i = 0;

	_sde_encoder_control_fal10_veto(drm_enc, false);

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		if (sde_enc->phys_encs[i]) {
			sde_enc->phys_encs[i]->cont_splash_enabled = false;
			sde_enc->phys_encs[i]->connector = NULL;
			sde_enc->phys_encs[i]->hw_ctl = NULL;
			sde_enc->phys_encs[i]->in_clone_mode = false;
		}
		atomic_set(&sde_enc->frame_done_cnt[i], 0);
	}

	sde_enc->cur_master = NULL;
	/*
	 * clear the cached crtc in sde_enc on use case finish, after all the
	 * outstanding events and timers have been completed
	 */
	sde_enc->crtc = NULL;
	memset(&sde_enc->mode_info, 0, sizeof(sde_enc->mode_info));
	sde_crtc_state->cached_cwb_enc_mask = 0;
	SDE_DEBUG_ENC(sde_enc, "encoder disabled\n");

	sde_rm_release(&sde_kms->rm, drm_enc, false);
}

static void _sde_encoder_helper_virt_disable(struct drm_encoder *drm_enc)
{
	int i;
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_encoder_in_clone_mode(drm_enc)) {
		/* disable autorefresh */
		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

			if (phys && phys->ops.disable_autorefresh &&
					phys->ops.wait_for_vsync_on_autorefresh_busy) {
				phys->ops.disable_autorefresh(phys);
				phys->ops.wait_for_vsync_on_autorefresh_busy(phys);
			}
		}

		/* wait for idle */
		sde_encoder_wait_for_event(drm_enc, MSM_ENC_TX_COMPLETE);
	}
}

static void sde_encoder_virt_disable(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;
	struct sde_connector *sde_conn;
	struct sde_kms *sde_kms;
	struct sde_connector_state *c_state = NULL;
	enum sde_intf_mode intf_mode;
	struct drm_crtc *drm_crtc;
	struct msm_drm_private *priv;
	struct drm_encoder *encoder;
	struct sde_crtc *sde_crtc;
	enum msm_disp_op disp_op;
	int ret, i = 0;

	if (!drm_enc || !drm_enc->dev || !drm_enc->dev->dev_private) {
		SDE_ERROR("invalid arg\n");
		return;
	}

	if (!sde_kms_power_resource_is_enabled(drm_enc->dev)) {
		SDE_ERROR("power resource is not enabled\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc->cur_master) {
		SDE_ERROR_ENC(sde_enc, "Invalid cur_master\n");
		return;
	}
	sde_conn = to_sde_connector(sde_enc->cur_master->connector);
	SDE_DEBUG_ENC(sde_enc, "\n");

	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms)
		return;

	c_state = to_sde_connector_state(sde_enc->cur_master->connector->state);
	if (!c_state) {
		SDE_ERROR("invalid connector state\n");
		return;
	}

	intf_mode = sde_encoder_get_intf_mode(drm_enc);

	drm_crtc = drm_enc->crtc;
	sde_crtc = to_sde_crtc(drm_crtc);
	priv = drm_crtc->dev->dev_private;

	SDE_EVT32(DRMID(drm_enc));

	_sde_encoder_helper_virt_disable(drm_enc);

	_sde_encoder_input_handler_unregister(drm_enc);

	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (sde_enc->hal_ops.encoder_disable[disp_op]) {
		ret = sde_enc->hal_ops.encoder_disable[disp_op](sde_enc);
		if (ret)
			SDE_ERROR_ENC(sde_enc, "encoder disable failure\n");
	}

	kthread_cancel_work_sync(&sde_enc->self_refresh_work);
	sde_encoder_cancel_vrr_timers(drm_enc);

	sde_encoder_vhm_wakelock(sde_enc, false);

	if (!sde_encoder_is_loopback_display(drm_enc))
		flush_delayed_work(&sde_conn->status_work);

	if (sde_encoder_is_built_in_display(drm_enc) &&
			msm_is_mode_seamless_poms(&c_state->msm_mode))
		drm_crtc_vblank_get(sde_enc->crtc);
	/*
	 * For primary command mode and video mode encoders, execute the
	 * resource control pre-stop operations before the physical encoders
	 * are disabled, to allow the rsc to transition its states properly.
	 *
	 * For other encoder types, rsc should not be enabled until after
	 * they have been fully disabled, so delay the pre-stop operations
	 * until after the physical disable calls have returned.
	 */
	if (sde_enc->disp_info.display_type == SDE_CONNECTOR_PRIMARY &&
	    (intf_mode == INTF_MODE_CMD || intf_mode == INTF_MODE_VIDEO)) {
		sde_encoder_resource_control(drm_enc,
				SDE_ENC_RC_EVENT_PRE_STOP);
		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

			if (phys && phys->ops.disable)
				phys->ops.disable(phys);
		}
	} else {
		sde_encoder_resource_control(drm_enc, SDE_ENC_RC_EVENT_KICKOFF);
		sde_encoder_cancel_delayed_work(drm_enc);
		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

			if (phys && phys->ops.disable)
				phys->ops.disable(phys);
		}
		sde_encoder_resource_control(drm_enc,
				SDE_ENC_RC_EVENT_PRE_STOP);
	}

	/*
	 * wait for any pending vsync timestamp event to sf
	 * to ensure vblank irq is disabled.
	 */
	if (drm_crtc && sde_enc->vblank_enabled && !msm_is_mode_seamless_poms(&c_state->msm_mode)) {
		drm_crtc_vblank_off(drm_crtc);
		kthread_flush_worker(&priv->event_thread[drm_crtc->index].worker);
	}

	sde_encoder_resource_control(drm_enc, SDE_ENC_RC_EVENT_STOP);

	/* reset connector topology name property */
	if (sde_enc->cur_master && sde_enc->cur_master->connector &&
			sde_enc->crtc && sde_enc->crtc->state->active_changed) {
		ret = sde_rm_update_topology(&sde_kms->rm,
				sde_enc->cur_master->connector->state, NULL);
		if (ret) {
			SDE_ERROR_ENC(sde_enc, "RM failed to update topology, rc: %d\n", ret);
			return;
		}
	}

	/*
	 * In case of primary and cwb disable virt reset for both the encoders
	 * should be done once primary completes the disable commit.
	 */
	if (!sde_encoder_in_clone_mode(drm_enc)) {
		drm_for_each_encoder_mask(encoder, drm_enc->dev, sde_crtc->cached_encoder_mask)
			sde_encoder_virt_reset(encoder);
	}

	/* Reset cached connector to NULL on disable */
	sde_enc->cached_connector = NULL;
}

static void _trigger_encoder_hw_fences_override(struct sde_kms *sde_kms, struct sde_hw_ctl *ctl)
{
	/* trigger hw-fences override signal */
	if (sde_kms && (sde_kms->catalog->hw_fence_rev ||
			sde_kms->catalog->is_vrr_hw_fence_enable) &&
			ctl->ops.hw_fence_trigger_sw_override[ctl->hw.disp_op])
		ctl->ops.hw_fence_trigger_sw_override[ctl->hw.disp_op](ctl);
}

void sde_encoder_helper_phys_disable(struct sde_encoder_phys *phys_enc,
		struct sde_encoder_phys_wb *wb_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_hw_ctl *ctl = phys_enc->hw_ctl;
	struct sde_ctl_flush_cfg cfg;
	struct sde_hw_dsc *hw_dsc = NULL;
	int i;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(phys_enc->parent);

	sde_enc = to_sde_encoder_virt(phys_enc->parent);

	if (phys_enc->ops.is_master && phys_enc->ops.is_master(phys_enc))
		_sde_encoder_cesta_update(&sde_enc->base, SDE_PERF_DISABLE_COMMIT);

	if (ctl->ops.reset[disp_op])
		ctl->ops.reset[disp_op](ctl);
	sde_encoder_helper_reset_mixers(phys_enc, NULL);

	if (wb_enc) {
		if (wb_enc->hw_wb->ops.bind_pingpong_blk[disp_op]) {
			wb_enc->hw_wb->ops.bind_pingpong_blk[disp_op](wb_enc->hw_wb,
					false, phys_enc->hw_pp->idx);

			if (ctl->ops.update_bitmask[disp_op])
				ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_WB,
						wb_enc->hw_wb->idx, true);
		}
	} else {
		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			if (sde_enc->phys_encs[i] &&
				phys_enc->hw_intf->ops.bind_pingpong_blk[disp_op]) {
				phys_enc->hw_intf->ops.bind_pingpong_blk[disp_op](
						sde_enc->phys_encs[i]->hw_intf, false,
						sde_enc->phys_encs[i]->hw_pp->idx);

				if (ctl->ops.update_bitmask[disp_op])
					ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_INTF,
							sde_enc->phys_encs[i]->hw_intf->idx, true);
			}
		}
	}

	if (phys_enc->hw_pp && phys_enc->hw_pp->ops.reset_3d_mode[disp_op]) {
		phys_enc->hw_pp->ops.reset_3d_mode[disp_op](phys_enc->hw_pp);

		if (ctl->ops.update_bitmask[disp_op] && phys_enc->hw_pp->merge_3d)
			ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_MERGE_3D,
					phys_enc->hw_pp->merge_3d->idx, true);
	}

	if (phys_enc->hw_cdm && phys_enc->hw_cdm->ops.bind_pingpong_blk[disp_op] &&
			phys_enc->hw_pp) {
		phys_enc->hw_cdm->ops.bind_pingpong_blk[disp_op](phys_enc->hw_cdm,
				false, phys_enc->hw_pp->idx);

		if (ctl->ops.update_bitmask[disp_op])
			ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_CDM,
					phys_enc->hw_cdm->idx, true);
	}

	if (phys_enc->hw_dnsc_blur && phys_enc->hw_dnsc_blur->ops.bind_pingpong_blk[disp_op] &&
			phys_enc->hw_pp) {
		phys_enc->hw_dnsc_blur->ops.bind_pingpong_blk[disp_op](phys_enc->hw_dnsc_blur,
				false, phys_enc->hw_pp->idx, phys_enc->in_clone_mode);

		if (ctl->ops.update_dnsc_blur_bitmask[disp_op])
			ctl->ops.update_dnsc_blur_bitmask[disp_op](ctl,
				phys_enc->hw_dnsc_blur->idx, true);
	}

	if (phys_enc == sde_enc->cur_master && phys_enc->hw_pp &&
			ctl->ops.reset_post_disable[disp_op])
		ctl->ops.reset_post_disable[disp_op](ctl, &phys_enc->intf_cfg_v1,
				phys_enc->hw_pp->merge_3d ?
				phys_enc->hw_pp->merge_3d->idx : 0);

	sde_encoder_dce_disable(sde_enc);
	for (i = 0; i < MAX_CHANNELS_PER_ENC; i++) {
		hw_dsc = sde_enc->hw_dsc[i];
		if (hw_dsc && ctl->ops.update_bitmask[disp_op])
			ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_DSC,
				hw_dsc->idx, true);
	}

	_trigger_encoder_hw_fences_override(phys_enc->sde_kms, ctl);

	sde_crtc_disable_cp_features(sde_enc->base.crtc);
	if (ctl->ops.get_pending_flush[disp_op])
		ctl->ops.get_pending_flush[disp_op](ctl, &cfg);
	SDE_EVT32(DRMID(phys_enc->parent), cfg.pending_flush_mask);
	if (ctl->ops.trigger_flush[disp_op])
		ctl->ops.trigger_flush[disp_op](ctl);
	if (ctl->ops.trigger_start[disp_op])
		ctl->ops.trigger_start[disp_op](ctl);
	if (ctl->ops.clear_pending_flush[disp_op])
		ctl->ops.clear_pending_flush[disp_op](ctl);
}

void sde_encoder_helper_phys_reset(struct sde_encoder_phys *phys_enc)
{
	struct sde_hw_ctl *ctl = phys_enc->hw_ctl;
	struct sde_ctl_flush_cfg cfg;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(phys_enc->parent);

	if (ctl->ops.reset[disp_op])
		ctl->ops.reset[disp_op](ctl);
	sde_encoder_helper_reset_mixers(phys_enc, NULL);
	if (ctl->ops.get_pending_flush[disp_op])
		ctl->ops.get_pending_flush[disp_op](ctl, &cfg);
	SDE_EVT32(DRMID(phys_enc->parent), cfg.pending_flush_mask);
	if (ctl->ops.trigger_flush[disp_op])
		ctl->ops.trigger_flush[disp_op](ctl);
	if (ctl->ops.trigger_start[disp_op])
		ctl->ops.trigger_start[disp_op](ctl);
}

static enum sde_intf sde_encoder_get_intf(struct sde_mdss_cfg *catalog,
		enum sde_intf_type type, u32 controller_id)
{
	int i = 0;

	for (i = 0; i < catalog->intf_count; i++) {
		if (catalog->intf[i].type == type
		    && catalog->intf[i].controller_id == controller_id) {
			return catalog->intf[i].id;
		}
	}

	return INTF_MAX;
}

static enum sde_wb sde_encoder_get_wb(struct sde_mdss_cfg *catalog,
		enum sde_intf_type type, u32 controller_id)
{
	if (controller_id < catalog->wb_count)
		return catalog->wb[controller_id].id;

	return WB_MAX;
}

void sde_encoder_hw_fence_status(struct sde_kms *sde_kms,
	struct drm_crtc *crtc, struct sde_hw_ctl *hw_ctl)
{
	u64 start_timestamp, end_timestamp;

	if (!sde_kms || !hw_ctl || !sde_kms->hw_mdp) {
		SDE_ERROR("invalid inputs\n");
		return;
	}

	if ((sde_kms->debugfs_hw_fence & SDE_INPUT_HW_FENCE_TIMESTAMP)
		&& sde_kms->hw_mdp->ops.hw_fence_input_status[sde_crtc_get_disp_op(crtc)]) {

		sde_kms->hw_mdp->ops.hw_fence_input_status[sde_crtc_get_disp_op(crtc)](
			sde_kms->hw_mdp, &start_timestamp, &end_timestamp);
		trace_sde_hw_fence_status(crtc->base.id, "input",
			start_timestamp, end_timestamp);
	}

	if ((sde_kms->debugfs_hw_fence & SDE_OUTPUT_HW_FENCE_TIMESTAMP)
		&& hw_ctl->ops.hw_fence_output_status[sde_crtc_get_disp_op(crtc)]) {

		hw_ctl->ops.hw_fence_output_status[sde_crtc_get_disp_op(crtc)](hw_ctl,
			&start_timestamp, &end_timestamp);
		trace_sde_hw_fence_status(crtc->base.id, "output",
			start_timestamp, end_timestamp);
	}
}

void sde_encoder_perf_uidle_status(struct sde_kms *sde_kms,
	struct drm_crtc *crtc)
{
	struct sde_hw_uidle *uidle;
	struct sde_uidle_cntr cntr;
	struct sde_uidle_status status;

	if (!sde_kms || !crtc || !sde_kms->hw_uidle) {
		pr_err("invalid params %d %d\n",
			!sde_kms, !crtc);
		return;
	}

	/* check if perf counters are enabled and setup */
	if (!sde_kms->catalog->uidle_cfg.perf_cntr_en)
		return;

	uidle = sde_kms->hw_uidle;
	if ((sde_kms->catalog->uidle_cfg.debugfs_perf & SDE_PERF_UIDLE_STATUS)
			&& uidle->ops.uidle_get_status[sde_crtc_get_disp_op(crtc)]) {

		uidle->ops.uidle_get_status[sde_crtc_get_disp_op(crtc)](uidle, &status);
		trace_sde_perf_uidle_status(
			crtc->base.id,
			status.uidle_danger_status_0,
			status.uidle_danger_status_1,
			status.uidle_safe_status_0,
			status.uidle_safe_status_1,
			status.uidle_idle_status_0,
			status.uidle_idle_status_1,
			status.uidle_fal_status_0,
			status.uidle_fal_status_1,
			status.uidle_status,
			status.uidle_en_fal10);
	}

	if ((sde_kms->catalog->uidle_cfg.debugfs_perf & SDE_PERF_UIDLE_STATUS)
			&& uidle->ops.uidle_get_status_ext1[sde_crtc_get_disp_op(crtc)]) {

		uidle->ops.uidle_get_status_ext1[sde_crtc_get_disp_op(crtc)](uidle, &status);
		trace_sde_perf_uidle_status_v1(
			crtc->base.id,
			status.uidle_danger_status_2,
			status.uidle_danger_status_3,
			status.uidle_safe_status_2,
			status.uidle_safe_status_3,
			status.uidle_idle_status_2,
			status.uidle_idle_status_3,
			status.uidle_fal_status_2,
			status.uidle_fal_status_3);
	}

	if ((sde_kms->catalog->uidle_cfg.debugfs_perf & SDE_PERF_UIDLE_CNT)
			&& uidle->ops.uidle_get_cntr[sde_crtc_get_disp_op(crtc)]) {

		uidle->ops.uidle_get_cntr[sde_crtc_get_disp_op(crtc)](uidle, &cntr);
		trace_sde_perf_uidle_cntr(
			crtc->base.id,
			cntr.fal1_gate_cntr,
			cntr.fal10_gate_cntr,
			cntr.fal_wait_gate_cntr,
			cntr.fal1_num_transitions_cntr,
			cntr.fal10_num_transitions_cntr,
			cntr.min_gate_cntr,
			cntr.max_gate_cntr);
	}
}

static void sde_encoder_vblank_callback(struct drm_encoder *drm_enc,
		struct sde_encoder_phys *phy_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;
	unsigned long lock_flags;
	ktime_t ts = 0;

	if (!drm_enc || !phy_enc || !phy_enc->sde_kms)
		return;

	SDE_ATRACE_BEGIN("encoder_vblank_callback");
	sde_enc = to_sde_encoder_virt(drm_enc);

	/*
	 * calculate accurate vsync timestamp when available
	 * set current time otherwise
	 */
	if (test_bit(SDE_FEATURE_HW_VSYNC_TS, phy_enc->sde_kms->catalog->features))
		ts = sde_encoder_calc_last_vsync_timestamp(drm_enc);
	if (!ts)
		ts = ktime_get();

	spin_lock_irqsave(&sde_enc->enc_spinlock, lock_flags);
	phy_enc->last_vsync_timestamp = ts;

	if (phy_enc->ops.is_master && phy_enc->ops.is_master(phy_enc))
		atomic_inc(&sde_enc->vsync_cnt);
	/* update count for debugfs */
	atomic_inc(&phy_enc->vsync_cnt);

	/*
	 * In case of video PSR, this will be called from sde_encoder_empulse_callback
	 * at a different cadence; but since video PSR doesn't eliminate vblanks, avoid
	 * calling the CRTC callback here in that case.
	 */
	if (sde_enc->crtc_vblank_cb && !sde_enc->disp_info.vrr_caps.video_psr_support)
		sde_enc->crtc_vblank_cb(sde_enc->crtc_vblank_cb_data, ts);
	spin_unlock_irqrestore(&sde_enc->enc_spinlock, lock_flags);

	if (phy_enc->sde_kms->catalog->uidle_cfg.debugfs_perf)
		sde_encoder_perf_uidle_status(phy_enc->sde_kms, sde_enc->crtc);

	if (phy_enc->sde_kms->debugfs_hw_fence)
		sde_encoder_hw_fence_status(phy_enc->sde_kms, sde_enc->crtc, phy_enc->hw_ctl);

	SDE_EVT32(DRMID(drm_enc), ktime_to_us(ts), atomic_read(&sde_enc->vsync_cnt));
	SDE_ATRACE_END("encoder_vblank_callback");
}

static void sde_encoder_empulse_callback(struct drm_encoder *drm_enc,
		struct sde_encoder_phys *phy_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;
	unsigned long lock_flags;
	ktime_t ts = 0;

	if (!drm_enc || !phy_enc || !phy_enc->sde_kms)
		return;

	SDE_ATRACE_BEGIN("encoder_empulse_callback");
	sde_enc = to_sde_encoder_virt(drm_enc);

	/*
	 * calculate accurate empulse timestamp when available
	 * set current time otherwise
	 */
	ts = sde_encoder_calc_last_empulse_timestamp(drm_enc);
	if (!ts)
		ts = ktime_get();

	spin_lock_irqsave(&sde_enc->enc_spinlock, lock_flags);
	phy_enc->last_vsync_timestamp = ts;
	atomic_inc(&phy_enc->empulse_count);
	if (sde_enc->crtc_vblank_cb)
		sde_enc->crtc_vblank_cb(sde_enc->crtc_vblank_cb_data, ts);
	spin_unlock_irqrestore(&sde_enc->enc_spinlock, lock_flags);

	SDE_EVT32(DRMID(drm_enc), ktime_to_us(ts), atomic_read(&phy_enc->empulse_count));
	SDE_ATRACE_END("encoder_empulse_callback");
}

static void sde_encoder_underrun_callback(struct drm_encoder *drm_enc,
		struct sde_encoder_phys *phy_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	if (!phy_enc)
		return;

	SDE_ATRACE_BEGIN("encoder_underrun_callback");
	atomic_inc(&phy_enc->underrun_cnt);
	SDE_EVT32(DRMID(drm_enc), atomic_read(&phy_enc->underrun_cnt), DPUID(drm_enc->dev));
	if (sde_enc->cur_master &&
			sde_enc->cur_master->ops.get_underrun_line_count)
		sde_enc->cur_master->ops.get_underrun_line_count(
				sde_enc->cur_master);

	trace_sde_encoder_underrun(DRMID(drm_enc),
		atomic_read(&phy_enc->underrun_cnt));

	if (phy_enc->sde_kms &&
			phy_enc->sde_kms->catalog->uidle_cfg.debugfs_perf)
		sde_encoder_perf_uidle_status(phy_enc->sde_kms, sde_enc->crtc);

	SDE_DBG_CTRL("stop_ftrace");
	SDE_DBG_CTRL("panic_underrun");

	SDE_ATRACE_END("encoder_underrun_callback");
}

void sde_encoder_register_vblank_callback(struct drm_encoder *drm_enc,
		void (*vbl_cb)(void *, ktime_t), void *vbl_data)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	unsigned long lock_flags;
	enum msm_disp_op disp_op;
	bool enable;
	int i;

	enable = vbl_cb ? true : false;

	if (!drm_enc) {
		SDE_ERROR_ENC(sde_enc, "invalid encoder\n");
		return;
	}

	SDE_DEBUG_ENC(sde_enc, "enable:%d\n", enable);
	SDE_EVT32(DRMID(drm_enc), enable);

	spin_lock_irqsave(&sde_enc->enc_spinlock, lock_flags);
	sde_enc->crtc_vblank_cb = vbl_cb;
	sde_enc->crtc_vblank_cb_data = vbl_data;
	spin_unlock_irqrestore(&sde_enc->enc_spinlock, lock_flags);

	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (sde_enc->hal_ops.enable_hw_event[disp_op]) {
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc,
				MSM_ENC_VBLANK, vbl_cb ? true : false);
		goto exit;
	}

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (!phys)
			continue;

		if (sde_enc->disp_info.vrr_caps.vrr_support) {
			if ((sde_enc->disp_info.vrr_caps.video_mrr_support ||
				 sde_enc->disp_info.emsync_switch_enabled) &&
				 phys->ops.control_esync_vsync_irq)
				phys->ops.control_esync_vsync_irq(phys, enable, true);
			else if (phys->ops.control_empulse_irq)
				phys->ops.control_empulse_irq(phys, enable);
		} else {
			if (phys->ops.control_vblank_irq)
				phys->ops.control_vblank_irq(phys, enable);
		}
	}
exit:
	sde_enc->vblank_enabled = enable;
}

void sde_encoder_register_frame_event_callback(struct drm_encoder *drm_enc,
			void (*frame_event_cb)(void *, u32 event, ktime_t ts),
			struct drm_crtc *crtc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	unsigned long lock_flags;
	bool enable;

	enable = frame_event_cb ? true : false;

	if (!drm_enc) {
		SDE_ERROR_ENC(sde_enc, "invalid encoder\n");
		return;
	}
	SDE_DEBUG_ENC(sde_enc, "\n");
	SDE_EVT32(DRMID(drm_enc), enable, 0);

	spin_lock_irqsave(&sde_enc->enc_spinlock, lock_flags);
	sde_enc->crtc_frame_event_cb = frame_event_cb;
	sde_enc->crtc_frame_event_cb_data.crtc = crtc;
	spin_unlock_irqrestore(&sde_enc->enc_spinlock, lock_flags);
}

void sde_encoder_register_display_power_event_callback(struct drm_encoder *drm_enc,
		void (*power_event_cb)(void *, u32 event), struct drm_crtc *crtc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	bool enable;
	enum msm_disp_op disp_op;
	int rc = 0;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	enable = power_event_cb ? true : false;

	mutex_lock(&sde_enc->power_event_lock);
	sde_enc->crtc_power_event_cb = power_event_cb;
	sde_enc->crtc_power_event_cb_data.crtc = crtc;
	sde_enc->crtc_power_event_cb_data.connector = sde_encoder_get_connector(drm_enc->dev,
			drm_enc);
	mutex_unlock(&sde_enc->power_event_lock);

	disp_op = sde_encoder_get_disp_op(drm_enc);
	/* Register for idle event power notification */
	if (sde_enc->hal_ops.register_power_event_notify[disp_op]) {
		rc = sde_enc->hal_ops.register_power_event_notify[disp_op](sde_enc, enable);
		if (rc)
			SDE_ERROR_ENC(sde_enc, "failed to send pwr event notification register\n");
	}
}

void sde_encoder_register_panel_dead_event_callback(struct drm_encoder *drm_enc, bool enable)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	enum msm_disp_op disp_op;
	int rc = 0;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	disp_op = sde_encoder_get_disp_op(drm_enc);
	/* Register for panel dead event notification */
	if (sde_enc->hal_ops.register_panel_dead_event_notify[disp_op]) {
		rc = sde_enc->hal_ops.register_panel_dead_event_notify[disp_op](sde_enc, enable);
		if (rc)
			SDE_ERROR_ENC(sde_enc, "failed to send panel dead notification register\n");
	}
}

static void sde_encoder_frame_done_callback(
		struct drm_encoder *drm_enc,
		struct sde_encoder_phys *ready_phys, u32 event)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct sde_kms *sde_kms = sde_encoder_get_kms(&sde_enc->base);
	unsigned int i;
	bool trigger = true;
	bool is_cmd_mode = false;
	enum sde_rm_topology_name topology = SDE_RM_TOPOLOGY_NONE;
	ktime_t ts = 0;

	if (!sde_kms || !sde_enc->cur_master) {
		SDE_ERROR_ENC(sde_enc, "invalid param: sde_kms %pK, cur_master %pK\n",
				sde_kms, sde_enc->cur_master);
		return;
	}

	sde_enc->crtc_frame_event_cb_data.connector =
				sde_enc->cur_master->connector;
	if (sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE))
		is_cmd_mode = true;

	/* get precise vsync timestamp for retire fence, if precise vsync timestamp is enabled */
	if (test_bit(SDE_FEATURE_HW_VSYNC_TS, sde_kms->catalog->features) &&
	    (event & SDE_ENCODER_FRAME_EVENT_SIGNAL_RETIRE_FENCE) &&
	    (!(event & (SDE_ENCODER_FRAME_EVENT_ERROR | SDE_ENCODER_FRAME_EVENT_PANEL_DEAD))))
		ts = sde_encoder_calc_last_vsync_timestamp(drm_enc);

	/*
	 * get current ktime for other events and when precise timestamp is not
	 * available for retire-fence
	 */
	if (!ts)
		ts = ktime_get();

	if (event & (SDE_ENCODER_FRAME_EVENT_DONE
			| SDE_ENCODER_FRAME_EVENT_ERROR
			| SDE_ENCODER_FRAME_EVENT_PANEL_DEAD) && is_cmd_mode
			&& !sde_encoder_check_ctl_done_support(drm_enc)) {

		if (ready_phys->connector)
			topology = sde_connector_get_topology_name(
							ready_phys->connector);

		/* One of the physical encoders has become idle */
		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			if (sde_enc->phys_encs[i] == ready_phys) {
				SDE_EVT32_VERBOSE(DRMID(drm_enc), i,
				     atomic_read(&sde_enc->frame_done_cnt[i]));
				if (!atomic_add_unless(
					&sde_enc->frame_done_cnt[i], 1, 2)) {
					SDE_EVT32(DRMID(drm_enc), event,
						ready_phys->intf_idx,
						SDE_EVTLOG_ERROR);
					SDE_ERROR_ENC(sde_enc,
						"intf idx:%d, event:%d\n",
						ready_phys->intf_idx, event);
					return;
				}
			}

			if (topology != SDE_RM_TOPOLOGY_PPSPLIT &&
			    atomic_read(&sde_enc->frame_done_cnt[i]) == 0)
				trigger = false;
		}

		if (trigger) {
			if (sde_enc->crtc_frame_event_cb)
				sde_enc->crtc_frame_event_cb(
					&sde_enc->crtc_frame_event_cb_data, event, ts);
			for (i = 0; i < sde_enc->num_phys_encs; i++)
				atomic_add_unless(&sde_enc->frame_done_cnt[i],
						-1, 0);
		}
	} else if (sde_enc->crtc_frame_event_cb) {
		sde_enc->crtc_frame_event_cb(&sde_enc->crtc_frame_event_cb_data, event, ts);
	}
}

int sde_encoder_idle_request(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;

	if (!drm_enc) {
		SDE_ERROR("invalid drm encoder\n");
		return -EINVAL;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	sde_encoder_resource_control(&sde_enc->base,
						SDE_ENC_RC_EVENT_ENTER_IDLE);

	return 0;
}

/**
* _sde_encoder_update_retire_txq - update tx queue for a retire hw fence
* phys: Pointer to physical encoder structure
*
*/
static inline void _sde_encoder_update_retire_txq(struct sde_encoder_phys *phys,
	struct sde_kms *sde_kms)
{
	struct sde_connector *c_conn;
	int line_count;

	c_conn = to_sde_connector(phys->connector);
	if (!c_conn) {
		SDE_ERROR("invalid connector");
		return;
	}

	line_count = sde_connector_get_property(phys->connector->state,
			CONNECTOR_PROP_EARLY_FENCE_LINE);
	if (c_conn->hwfence_wb_retire_fences_enable)
		sde_fence_update_hw_fences_txq(c_conn->retire_fence, false, line_count,
			sde_kms->debugfs_hw_fence);
}

static void sde_encoder_wait_for_esync_vsync(struct sde_encoder_phys *phys)
{
	struct sde_encoder_virt *sde_enc;
	u32 empulse_irq_refcount;
	u32 empulse_notification_sim;
	bool video_mrr_support = false;
	bool emsync_switch_enabled = false;

	if (!phys || !phys->parent) {
		SDE_ERROR("invalid params\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(phys->parent);
	if (!sde_encoder_check_curr_mode(phys->parent, MSM_DISPLAY_VIDEO_MODE) ||
		!phys->wait_esync_vsync_irq)
		return;

	video_mrr_support = sde_enc->disp_info.vrr_caps.video_mrr_support;
	emsync_switch_enabled = sde_enc->disp_info.emsync_switch_enabled;
	mutex_lock(phys->vblank_ctl_lock);

	empulse_irq_refcount = atomic_read(&phys->empulse_irq_refcount);
	empulse_notification_sim = phys->empulse_notification_sim;

	SDE_EVT32(video_mrr_support, empulse_notification_sim, empulse_irq_refcount,
		emsync_switch_enabled);

	if ((video_mrr_support || emsync_switch_enabled) && empulse_notification_sim &&
			empulse_irq_refcount == 1) {
		/* Force Remove sim refcount*/
		if (phys->ops.control_esync_vsync_irq)
			phys->ops.control_esync_vsync_irq(phys, false, false);
		/*Enable proper esync irq */
		if (phys->ops.control_esync_vsync_irq)
			phys->ops.control_esync_vsync_irq(phys, true, false);
	} else if ((video_mrr_support || emsync_switch_enabled) && empulse_irq_refcount > 1)
		SDE_EVT32(empulse_notification_sim, empulse_irq_refcount, 0xebad);

	/*acquire refcount to wait on interrupt*/
	if (phys->ops.control_esync_vsync_irq)
		phys->ops.control_esync_vsync_irq(phys, true, false);

	mutex_unlock(phys->vblank_ctl_lock);

	sde_encoder_phys_vid_wait_for_esync_vsync(phys);

	/*release refcount post wait on interrupt*/
	if (phys->ops.control_esync_vsync_irq)
		phys->ops.control_esync_vsync_irq(phys, false, true);
}

void sde_encoder_check_prog_fetch_region(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct msm_mode_info *mode_info = &sde_enc->mode_info;
	struct sde_encoder_phys *cur_master = sde_enc->cur_master;
	struct msm_display_info *disp_info = &sde_enc->disp_info;
	struct drm_connector *drm_conn;
	bool is_vid = sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_VIDEO_MODE);
	struct intf_status intf_status = {0};
	u32 u_bound, l_bound, u_bound2, l_bound2, line_count, qsync_mode, trial = 0;
	const u32 porch_margin = 40, max_trials = 20;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(drm_enc);

	if ((disp_info->intf_type != DRM_MODE_CONNECTOR_DSI) || !is_vid || !sde_enc->cesta_client
			|| !cur_master->hw_intf || !cur_master->hw_intf->ops.get_status[disp_op]
			|| !cur_master->hw_intf->ops.get_line_count[disp_op])
		return;

	drm_conn = sde_enc->cur_master->connector;
	qsync_mode = sde_connector_get_property(drm_conn->state, CONNECTOR_PROP_QSYNC_MODE);
	cur_master->hw_intf->ops.get_status[disp_op](cur_master->hw_intf, &intf_status);

	if (!intf_status.is_prog_fetch_en || !qsync_mode)
		return;

	line_count = intf_status.line_count;

	/* prog fetch region of the current frame at nominal fps */
	l_bound = mode_info->vtotal - cur_master->prog_fetch_start - porch_margin;
	u_bound = mode_info->vtotal;

	/*
	 * prog fetch region of the current frame at DPU min fps
	 * if AVR is disabled, avr_slow_total == 0, which will intentionally underflow
	 * l_bound2, and that condition will never hit
	 */
	l_bound2 = cur_master->avr_slow_vtotal - cur_master->prog_fetch_start - porch_margin;
	u_bound2 = cur_master->avr_slow_vtotal;

	if ((l_bound <= line_count && line_count <= u_bound) ||
			(l_bound2 <= line_count && line_count <= u_bound2))
		return;

	/*
	 * ctl flush when line-cnt is in prog-fetch region causes issues with cesta idle-vote
	 * at ext-vfp. As a workaround, delay the flush after the prog-fetch region.
	 */
	do {
		usleep_range(20, 25);
		line_count = cur_master->hw_intf->ops.get_line_count[disp_op](
			cur_master->hw_intf);
		trial++;
	} while ((line_count >= l_bound) && (line_count <= u_bound) && (trial < max_trials));

	SDE_EVT32(line_count, l_bound, u_bound, l_bound2, u_bound2, mode_info->vtotal,
		cur_master->avr_slow_vtotal, cur_master->prog_fetch_start,
		(trial == max_trials) ? SDE_EVTLOG_ERROR : trial);

}

void sde_encoder_post_commit_bl_sr_work(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_enc)
		return;

	if (sde_enc->vrr_info.vhm_cmd_in_progress != SDE_NO_CMD_SCHEDULED)
		sde_enc->vrr_info.vhm_cmd_in_progress = SDE_CMD_DONE;
	kthread_cancel_delayed_work_sync(&sde_enc->backlight_sr_work);
}

void sde_encoder_complete_commit(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct sde_encoder_phys *phys_enc = sde_enc->cur_master;
	struct sde_cesta_ctrl_cfg ctrl_cfg = {0,};
	struct intf_timestamps intf_ts = {0,};
	bool req_flush = false, req_scc = false, is_cmd;

	is_cmd = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE);
	SDE_EVT32(DRMID(drm_enc), sde_enc->cesta_scc_override, SDE_EVTLOG_FUNC_ENTRY);

	if (sde_enc->cesta_client && sde_enc->cesta_scc_override && phys_enc->ops.cesta_ctrl_cfg) {
		phys_enc->ops.cesta_ctrl_cfg(phys_enc, &ctrl_cfg, &req_flush, &req_scc);
		sde_cesta_force_db_update(sde_enc->cesta_client, ctrl_cfg.auto_active_on_panic,
				ctrl_cfg.req_mode, ctrl_cfg.hw_sleep_enable, true, is_cmd);
		sde_enc->cesta_scc_override = false;
	}

	sde_enc->mode_switch = SDE_MODE_SWITCH_NONE;
	_sde_encoder_cesta_update(drm_enc, SDE_PERF_COMPLETE_COMMIT);

	if (sde_enc->disp_info.vrr_caps.video_psr_support &&
		phys_enc->ops.get_intf_ts)
		phys_enc->ops.get_intf_ts(phys_enc, &intf_ts);
}


static inline void _sde_encoder_trigger_flush_helper(struct drm_encoder *drm_enc,
		struct sde_encoder_phys *phys, struct sde_hw_ctl *ctl,
		struct sde_connector *c_conn, enum msm_disp_op disp_op,
		bool is_vid_mode, bool is_dp)
{
	struct sde_encoder_virt *sde_enc;
	u32 qsync_mode;
	bool qsync_updated;

	sde_enc = to_sde_encoder_virt(drm_enc);
	qsync_updated = sde_connector_is_qsync_updated(sde_enc->cur_master->connector);
	qsync_mode = sde_connector_get_qsync_mode(sde_enc->cur_master->connector);

	if (((sde_enc->disp_info.vrr_caps.video_psr_support &&
			!phys->sde_kms->catalog->hw_fence_rev) ||
			sde_enc->disp_info.hwfence_sw_override_always) &&
			ctl->ops.hw_fence_trigger_sw_override[disp_op])
		ctl->ops.hw_fence_trigger_sw_override[disp_op](ctl);

	/* matching unblock in sde_encoder_phys_vid_handle_post_kickoff */
	if (sde_enc->disp_info.vrr_caps.video_psr_support &&
		phys->esync_pc_exit && !sde_enc->vrr_info.vhm_cmd_in_progress &&
		c_conn->ops.avoid_cmd_transfer)
		c_conn->ops.avoid_cmd_transfer(c_conn->display, true);

	/*
	 * Cesta blocks ctl flush in hardware until cesta vote is processed, but
	 * intf and periph flushes are not similarly blocked. Poll cesta's handshake
	 * status until the vote is processed, in case of intf or periph flush
	 */
	if (sde_enc->cesta_client && phys->hw_intf && is_vid_mode &&
		ctl->ops.bitmask_has_bit[disp_op] && (is_dp ||
		ctl->ops.bitmask_has_bit[disp_op](ctl, SDE_HW_FLUSH_PERIPH, phys->hw_intf->idx) ||
		ctl->ops.bitmask_has_bit[disp_op](ctl, SDE_HW_FLUSH_INTF, phys->hw_intf->idx) ||
		(!qsync_mode && qsync_updated)))
		sde_cesta_poll_handshake(sde_enc->cesta_client);

	if (sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_VIDEO_MODE))
		sde_encoder_check_prog_fetch_region(drm_enc);

	if (sde_enc->disp_info.vrr_caps.video_psr_support
		&& phys->wait_esync_vsync_irq)
		sde_encoder_wait_for_esync_vsync(phys);
}

/**
 * _sde_encoder_trigger_flush - trigger flush for a physical encoder
 * drm_enc: Pointer to drm encoder structure
 * phys: Pointer to physical encoder structure
 * extra_flush: Additional bit mask to include in flush trigger
 * config_changed: if true new config is applied, avoid increment of retire
 *	count if false
 */
static inline void _sde_encoder_trigger_flush(struct drm_encoder *drm_enc,
		struct sde_encoder_phys *phys,
		struct sde_ctl_flush_cfg *extra_flush,
		bool config_changed)
{
	struct sde_hw_ctl *ctl;
	unsigned long lock_flags;
	struct sde_encoder_virt *sde_enc;
	int pend_ret_fence_cnt;
	struct sde_connector *c_conn;
	bool is_dp, is_hdmi;
	bool is_vid_mode;
	u32 linecount = 0xffff;
	enum msm_disp_op disp_op;

	if (!drm_enc || !phys) {
		SDE_ERROR("invalid argument(s), drm_enc %d, phys_enc %d\n",
				!drm_enc, !phys);
		return;
	}

	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);
	c_conn = to_sde_connector(phys->connector);

	if (!phys->hw_pp) {
		SDE_ERROR("invalid pingpong hw\n");
		return;
	}

	ctl = phys->hw_ctl;
	if (!ctl || !phys->ops.trigger_flush) {
		SDE_ERROR("missing ctl/trigger cb\n");
		return;
	}

	if (phys->split_role == ENC_ROLE_SKIP) {
		SDE_DEBUG_ENC(to_sde_encoder_virt(phys->parent),
				"skip flush pp%d ctl%d\n",
				phys->hw_pp->idx - PINGPONG_0,
				ctl->idx - CTL_0);
		return;
	}

	is_dp = phys->hw_intf && phys->hw_intf->cap->type == INTF_DP;
	is_hdmi = phys->hw_intf && phys->hw_intf->cap->type == INTF_HDMI;
	is_vid_mode = sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_VIDEO_MODE);

	_sde_encoder_trigger_flush_helper(drm_enc, phys, ctl, c_conn,
			disp_op, is_vid_mode, is_dp);

	/* update pending counts and trigger kickoff ctl flush atomically */
	spin_lock_irqsave(&sde_enc->enc_spinlock, lock_flags);

	if (phys->ops.is_master && phys->ops.is_master(phys) && config_changed) {
		atomic_inc(&phys->pending_retire_fence_cnt);
		atomic_inc(&phys->pending_ctl_start_cnt);
	}

	pend_ret_fence_cnt = atomic_read(&phys->pending_retire_fence_cnt);

	if ((is_dp || is_hdmi) && ctl->ops.update_bitmask[disp_op]) {
		/* perform peripheral flush on every frame update for dp dsc */
		if (phys->comp_type == MSM_DISPLAY_COMPRESSION_DSC &&
				phys->comp_ratio && c_conn->ops.update_pps)
			c_conn->ops.update_pps(phys->connector, NULL, c_conn->display);

		ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_PERIPH, phys->hw_intf->idx, 1);
	}

	/* update flush mask to ignore fence error frame commit */
	if (ctl->ops.clear_flush_mask[disp_op] && phys->fence_error_handle_in_progress) {
		ctl->ops.clear_flush_mask[disp_op](ctl, false);
		SDE_EVT32(DRMID(drm_enc), SDE_EVTLOG_FUNC_CASE1);
	}

	if ((extra_flush && extra_flush->pending_flush_mask)
			&& ctl->ops.update_pending_flush[disp_op])
		ctl->ops.update_pending_flush[disp_op](ctl, extra_flush);

	if (phys->hw_intf && phys->hw_intf->ops.get_line_count[disp_op])
		linecount = phys->hw_intf->ops.get_line_count[disp_op](phys->hw_intf);
	phys->ops.trigger_flush(phys);

	spin_unlock_irqrestore(&sde_enc->enc_spinlock, lock_flags);

	if (ctl->ops.get_pending_flush[disp_op]) {
		struct sde_ctl_flush_cfg pending_flush = {0,};

		ctl->ops.get_pending_flush[disp_op](ctl, &pending_flush);
		SDE_EVT32(DRMID(drm_enc), phys->intf_idx - INTF_0, ctl->idx - CTL_0,
				pending_flush.pending_flush_mask, pend_ret_fence_cnt,
				DPUID(drm_enc->dev), linecount, SDE_EVTLOG_FUNC_CASE1);
	} else {
		SDE_EVT32(DRMID(drm_enc), phys->intf_idx - INTF_0, ctl->idx - CTL_0,
				pend_ret_fence_cnt, DPUID(drm_enc->dev), SDE_EVTLOG_FUNC_CASE2);
	}
}

/**
 * _sde_encoder_trigger_start - trigger start for a physical encoder
 * phys: Pointer to physical encoder structure
 */
static inline void _sde_encoder_trigger_start(struct sde_encoder_phys *phys)
{
	struct sde_hw_ctl *ctl;
	struct sde_encoder_virt *sde_enc;

	if (!phys) {
		SDE_ERROR("invalid argument(s)\n");
		return;
	}

	if (!phys->hw_pp) {
		SDE_ERROR("invalid pingpong hw\n");
		return;
	}

	if (!phys->parent) {
		SDE_ERROR("invalid parent\n");
		return;
	}
	/* avoid ctrl start for encoder in clone mode */
	if (phys->in_clone_mode)
		return;

	ctl = phys->hw_ctl;
	sde_enc = to_sde_encoder_virt(phys->parent);

	if (phys->split_role == ENC_ROLE_SKIP) {
		SDE_DEBUG_ENC(sde_enc,
				"skip start pp%d ctl%d\n",
				phys->hw_pp->idx - PINGPONG_0,
				ctl->idx - CTL_0);
		return;
	}

	if (phys->ops.trigger_start && phys->enable_state != SDE_ENC_DISABLED)
		phys->ops.trigger_start(phys);
}

void sde_encoder_helper_trigger_flush(struct sde_encoder_phys *phys_enc)
{
	struct sde_hw_ctl *ctl;
	enum msm_disp_op disp_op;

	if (!phys_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	ctl = phys_enc->hw_ctl;
	if (ctl && ctl->ops.trigger_flush[disp_op])
		ctl->ops.trigger_flush[disp_op](ctl);
}

void sde_encoder_helper_trigger_start(struct sde_encoder_phys *phys_enc)
{
	struct sde_hw_ctl *ctl;
	enum msm_disp_op disp_op;

	if (!phys_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	ctl = phys_enc->hw_ctl;
	if (ctl && ctl->ops.trigger_start[disp_op]) {
		ctl->ops.trigger_start[disp_op](ctl);
		SDE_EVT32(DRMID(phys_enc->parent), ctl->idx - CTL_0, DPUID(phys_enc->parent->dev));
	}
}

void sde_encoder_helper_hw_reset(struct sde_encoder_phys *phys_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_connector *sde_con;
	void *sde_con_disp;
	struct sde_hw_ctl *ctl;
	int rc;
	enum msm_disp_op disp_op;

	if (!phys_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}
	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	sde_enc = to_sde_encoder_virt(phys_enc->parent);
	ctl = phys_enc->hw_ctl;

	if (!ctl || !ctl->ops.reset[disp_op])
		return;

	SDE_DEBUG_ENC(sde_enc, "ctl %d reset\n",  ctl->idx);
	SDE_EVT32(DRMID(phys_enc->parent), ctl->idx);

	if (phys_enc->ops.is_master && phys_enc->ops.is_master(phys_enc) &&
			phys_enc->connector) {
		sde_con = to_sde_connector(phys_enc->connector);
		sde_con_disp = sde_connector_get_display(phys_enc->connector);

		if (sde_con->ops.soft_reset) {
			rc = sde_con->ops.soft_reset(sde_con_disp);
			if (rc) {
				SDE_ERROR_ENC(sde_enc,
						"connector soft reset failure\n");
				SDE_DBG_DUMP(SDE_DBG_BUILT_IN_ALL, "panic");
			}
		}
	}

	phys_enc->enable_state = SDE_ENC_ENABLED;
}

void sde_encoder_helper_update_out_fence_txq(struct sde_encoder_virt *sde_enc, bool is_vid)
{
	struct sde_crtc *sde_crtc;
	struct sde_kms *sde_kms = NULL;

	if (!sde_enc || !sde_enc->crtc) {
		SDE_ERROR("invalid encoder %d\n", !sde_enc);
		return;
	}
	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms) {
		SDE_ERROR("invalid kms\n");
		return;
	}

	sde_crtc = to_sde_crtc(sde_enc->crtc);

	SDE_EVT32(DRMID(sde_enc->crtc), is_vid);
	sde_fence_update_hw_fences_txq(sde_crtc->output_fence, is_vid, 0, sde_kms ?
		sde_kms->debugfs_hw_fence : 0);
}

u32 sde_encoder_helper_get_bw_update_time_lines(struct sde_encoder_virt *sde_enc)
{
	struct msm_mode_info *mode_info = &sde_enc->mode_info;
	struct drm_display_mode *mode;
	struct sde_kms *sde_kms;
	u32 fps, height;
	u64 line_time_ns;

	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms) {
		SDE_ERROR("invalid kms\n");
		return 0;
	}

	mode = &sde_enc->crtc->state->mode;
	fps = sde_encoder_get_fps(&sde_enc->base);
	if (!fps) {
		SDE_ERROR("fps not set\n");
		return 0;
	}

	if (sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_CMD_MODE))
		height = mode->vdisplay;
	else
		height = mode_info->vtotal;

	line_time_ns = DIV_ROUND_UP(NSEC_PER_SEC, fps * height);

	return DIV_ROUND_UP(sde_kms->catalog->max_bw_upvote_threshold_ns, line_time_ns);
}

u32 sde_encoder_helper_calc_vsync_count(struct drm_encoder *drm_enc, u32 vtotal, u32 vrefresh)
{
	struct sde_kms *sde_kms = sde_encoder_get_kms(drm_enc);
	struct msm_drm_private *priv;
	u32 vsync_hz, vsync_count = 0;

	if (!sde_kms || !sde_kms->dev || !sde_kms->dev->dev_private) {
		SDE_ERROR("invalid sde kms\n");
		return 0;
	}

	priv = sde_kms->dev->dev_private;
	vsync_hz = sde_power_clk_get_rate(&priv->phandle, "vsync_clk");

	if (!vsync_hz || !vtotal || !vrefresh) {
		SDE_ERROR("invalid params - vsync_hz:%u, vtotal:%u, vrefresh:%u\n",
				vsync_hz, vtotal, vrefresh);
		return 0;
	}

	vsync_count = vsync_hz / (vtotal * vrefresh);

	return vsync_count;
}

static void _sde_encoder_setup_misr(struct sde_encoder_virt *sde_enc)
{
	struct sde_crtc_misr_info crtc_misr_info = {false, 0};
	struct sde_crtc *sde_crtc = to_sde_crtc(sde_enc->crtc);

	if (!sde_crtc) {
		SDE_ERROR("invalid crtc to setup misr\n");
		return;
	}

	if (atomic_read(&sde_enc->misr_enable))
		sde_encoder_misr_configure(&sde_enc->base, true,
				sde_enc->misr_frame_count);

	sde_crtc_get_misr_info(sde_enc->crtc, &crtc_misr_info);
	if (crtc_misr_info.misr_enable && sde_crtc &&
				sde_crtc->misr_reconfigure) {
		sde_crtc_misr_setup(sde_enc->crtc, true,
				crtc_misr_info.misr_frame_count);
		sde_crtc->misr_reconfigure = false;
	}
}

/**
 * _sde_encoder_kickoff_phys - handle physical encoder kickoff
 *	Iterate through the physical encoders and perform consolidated flush
 *	and/or control start triggering as needed. This is done in the virtual
 *	encoder rather than the individual physical ones in order to handle
 *	use cases that require visibility into multiple physical encoders at
 *	a time.
 * sde_enc: Pointer to virtual encoder structure
 * config_changed: if true new config is applied. Avoid regdma_flush and
 *	incrementing the retire count if false.
 */
static void _sde_encoder_kickoff_phys(struct sde_encoder_virt *sde_enc,
		bool config_changed)
{
	struct sde_hw_ctl *ctl;
	uint32_t i;
	struct sde_ctl_flush_cfg pending_flush = {0,};
	u32 pending_kickoff_cnt;
	struct msm_drm_private *priv = NULL;
	struct sde_kms *sde_kms = NULL;
	struct sde_encoder_phys *phys_enc;
	bool is_regdma_blocking = false, is_vid_mode = false;
	struct sde_crtc *sde_crtc;
	struct sde_cesta_scc_status scc_status = {0, };
	enum msm_disp_op disp_op;

	if (!sde_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	disp_op = sde_encoder_get_disp_op(&sde_enc->base);
	sde_crtc = to_sde_crtc(sde_enc->crtc);
	phys_enc = sde_enc->cur_master;

	/* reset input fence status and skip flush for fence error case. */
	if (sde_crtc && sde_crtc->input_fence_status < 0) {
		if (!sde_encoder_in_clone_mode(&sde_enc->base))
			sde_crtc->input_fence_status = 0;

		SDE_EVT32(DRMID(&sde_enc->base), sde_encoder_in_clone_mode(&sde_enc->base),
			sde_crtc->input_fence_status);

		goto handle_elevated_ahb_vote;
	}

	if (sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_VIDEO_MODE))
		is_vid_mode = true;

	is_regdma_blocking = (is_vid_mode ||
			_sde_encoder_is_autorefresh_enabled(sde_enc));

	/* don't perform flush/start operations for slave encoders */
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];
		enum sde_rm_topology_name topology = SDE_RM_TOPOLOGY_NONE;

		if (!phys || phys->enable_state == SDE_ENC_DISABLED)
			continue;

		ctl = phys->hw_ctl;
		if (!ctl)
			continue;

		if (phys->connector)
			topology = sde_connector_get_topology_name(
					phys->connector);

		if (!phys->ops.needs_single_flush ||
				!phys->ops.needs_single_flush(phys)) {
			if (config_changed && ctl->ops.reg_dma_flush[disp_op])
				ctl->ops.reg_dma_flush[disp_op](ctl, is_regdma_blocking);
			_sde_encoder_trigger_flush(&sde_enc->base, phys, 0x0,
					config_changed);
		} else if (ctl->ops.get_pending_flush[disp_op]) {
			ctl->ops.get_pending_flush[disp_op](ctl, &pending_flush);
		}
	}

	/* for split flush, combine pending flush masks and send to master */
	if (pending_flush.pending_flush_mask && sde_enc->cur_master) {
		ctl = sde_enc->cur_master->hw_ctl;
		if (config_changed && ctl->ops.reg_dma_flush[disp_op])
			ctl->ops.reg_dma_flush[disp_op](ctl, is_regdma_blocking);
		_sde_encoder_trigger_flush(&sde_enc->base, sde_enc->cur_master,
						&pending_flush,
						config_changed);
	}

	/* update pending_kickoff_cnt AFTER flush but before trigger start */
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (!phys || phys->enable_state == SDE_ENC_DISABLED)
			continue;

		if (!phys->ops.needs_single_flush ||
				!phys->ops.needs_single_flush(phys)) {
			pending_kickoff_cnt =
					sde_encoder_phys_inc_pending(phys);
			SDE_EVT32(pending_kickoff_cnt, SDE_EVTLOG_FUNC_CASE1);
		} else {
			pending_kickoff_cnt =
					sde_encoder_phys_inc_pending(phys);
			SDE_EVT32(pending_kickoff_cnt,
					pending_flush.pending_flush_mask, SDE_EVTLOG_FUNC_CASE2);
		}

		atomic_inc_return(&phys->pending_te_deassert_cnt);
		SDE_EVT32(atomic_read(&phys->pending_te_deassert_cnt));
	}

	_sde_encoder_setup_misr(sde_enc);

	_sde_encoder_trigger_start(sde_enc->cur_master);

	if (sde_enc->cesta_client)
		sde_cesta_get_status(sde_enc->cesta_client, &scc_status);

handle_elevated_ahb_vote:
	if (sde_enc->elevated_ahb_vote) {
		sde_kms = sde_encoder_get_kms(&sde_enc->base);
		priv = sde_enc->base.dev->dev_private;
		if (sde_kms != NULL) {
			sde_power_scale_reg_bus(&priv->phandle,
					VOTE_INDEX_LOW,
					false);
		}
		sde_enc->elevated_ahb_vote = false;
	}

}

static void _sde_encoder_ppsplit_swap_intf_for_right_only_update(
		struct drm_encoder *drm_enc,
		unsigned long *affected_displays,
		int num_active_phys)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *master;
	enum sde_rm_topology_name topology;
	bool is_right_only;

	if (!drm_enc || !affected_displays)
		return;

	sde_enc = to_sde_encoder_virt(drm_enc);
	master = sde_enc->cur_master;
	if (!master || !master->connector)
		return;

	topology = sde_connector_get_topology_name(master->connector);
	if (topology != SDE_RM_TOPOLOGY_PPSPLIT)
		return;

	/*
	 * For pingpong split, the slave pingpong won't generate IRQs. For
	 * right-only updates, we can't swap pingpongs, or simply swap the
	 * master/slave assignment, we actually have to swap the interfaces
	 * so that the master physical encoder will use a pingpong/interface
	 * that generates irqs on which to wait.
	 */
	is_right_only = !test_bit(0, affected_displays) &&
			test_bit(1, affected_displays);

	if (is_right_only && !sde_enc->intfs_swapped) {
		/* right-only update swap interfaces */
		swap(sde_enc->phys_encs[0]->intf_idx,
				sde_enc->phys_encs[1]->intf_idx);
		sde_enc->intfs_swapped = true;
	} else if (!is_right_only && sde_enc->intfs_swapped) {
		/* left-only or full update, swap back */
		swap(sde_enc->phys_encs[0]->intf_idx,
				sde_enc->phys_encs[1]->intf_idx);
		sde_enc->intfs_swapped = false;
	}

	SDE_DEBUG_ENC(sde_enc,
			"right_only %d swapped %d phys0->intf%d, phys1->intf%d\n",
			is_right_only, sde_enc->intfs_swapped,
			sde_enc->phys_encs[0]->intf_idx - INTF_0,
			sde_enc->phys_encs[1]->intf_idx - INTF_0);
	SDE_EVT32(DRMID(drm_enc), is_right_only, sde_enc->intfs_swapped,
			sde_enc->phys_encs[0]->intf_idx - INTF_0,
			sde_enc->phys_encs[1]->intf_idx - INTF_0,
			*affected_displays);

	/* ppsplit always uses master since ppslave invalid for irqs*/
	if (num_active_phys == 1)
		*affected_displays = BIT(0);
}

static void _sde_encoder_update_master(struct drm_encoder *drm_enc,
		struct sde_encoder_kickoff_params *params)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys;
	int i, num_active_phys;
	bool master_assigned = false;

	if (!drm_enc || !params)
		return;

	sde_enc = to_sde_encoder_virt(drm_enc);

	if (sde_enc->num_phys_encs <= 1)
		return;

	/* Do not update split roles for DPU sync usecase */
	if (sde_enc->dpu_ctl_op_sync)
		return;

	/* count bits set */
	num_active_phys = hweight_long(params->affected_displays);

	SDE_DEBUG_ENC(sde_enc, "affected_displays 0x%lx num_active_phys %d\n",
			params->affected_displays, num_active_phys);
	SDE_EVT32_VERBOSE(DRMID(drm_enc), params->affected_displays,
			num_active_phys);

	/* for left/right only update, ppsplit master switches interface */
	_sde_encoder_ppsplit_swap_intf_for_right_only_update(drm_enc,
			&params->affected_displays, num_active_phys);

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		enum sde_enc_split_role prv_role, new_role;
		bool active = false;

		phys = sde_enc->phys_encs[i];
		if (!phys || !phys->ops.update_split_role || !phys->hw_pp)
			continue;

		active = test_bit(i, &params->affected_displays);
		prv_role = phys->split_role;

		if (active && num_active_phys == 1)
			new_role = ENC_ROLE_SOLO;
		else if (active && !master_assigned)
			new_role = DPU_MASTER_ENC_ROLE_MASTER;
		else if (active)
			new_role = ENC_ROLE_SLAVE;
		else
			new_role = ENC_ROLE_SKIP;

		phys->ops.update_split_role(phys, new_role);
		if (new_role == ENC_ROLE_SOLO || new_role == DPU_MASTER_ENC_ROLE_MASTER) {
			sde_enc->cur_master = phys;
			master_assigned = true;
		}

		SDE_DEBUG_ENC(sde_enc, "pp %d role prv %d new %d active %d\n",
				phys->hw_pp->idx - PINGPONG_0, prv_role,
				phys->split_role, active);
		SDE_EVT32(DRMID(drm_enc), params->affected_displays,
				phys->hw_pp->idx - PINGPONG_0, prv_role,
				phys->split_role, active, num_active_phys);
	}
}

bool sde_encoder_check_curr_mode(struct drm_encoder *drm_enc, u32 mode)
{
	struct sde_encoder_virt *sde_enc;
	struct msm_display_info *disp_info;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return false;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	disp_info = &sde_enc->disp_info;

	return (disp_info->curr_panel_mode == mode);
}

void sde_encoder_trigger_kickoff_pending(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys;
	unsigned int i;
	struct sde_hw_ctl *ctl;
	enum msm_disp_op disp_op;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}
	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);

	/* avoid ctl-prepare, when cesta is enabled */
	if (sde_enc->cesta_client)
		goto end;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];

		if (phys && phys->hw_ctl && (phys == sde_enc->cur_master) &&
			sde_encoder_check_curr_mode(drm_enc,
					MSM_DISPLAY_CMD_MODE)) {
			ctl = phys->hw_ctl;
			if (ctl->ops.trigger_pending[disp_op])
			/* update only for command mode primary ctl */
				ctl->ops.trigger_pending[disp_op](ctl);
		}
	}
end:
	sde_enc->idle_pc_restore = false;
}

static void sde_encoder_esd_trigger_work_handler(struct kthread_work *work)
{
	struct sde_encoder_virt *sde_enc = container_of(work,
				struct sde_encoder_virt, esd_trigger_work);

	if (!sde_enc) {
		SDE_ERROR("invalid sde encoder\n");
		return;
	}

	sde_encoder_resource_control(&sde_enc->base,
			SDE_ENC_RC_EVENT_KICKOFF);
}

static void _sde_encoder_avoid_prog_fetch_region(struct sde_encoder_phys *phys_enc,
	struct sde_encoder_virt *sde_enc)
{
	u32 panel_vsync_diff_us, buffer_time_us;
	u32 line_count = 0, buffer_lines, cut_off_lines;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(phys_enc->parent);

	buffer_time_us = DEVIATION_NS / 1000;
	if (phys_enc->hw_intf->ops.get_line_count[disp_op])
		line_count = phys_enc->hw_intf->ops.get_line_count[disp_op](phys_enc->hw_intf);
	panel_vsync_diff_us = buffer_time_us + phys_enc->pf_time_in_us;
	buffer_lines = DIV_ROUND_UP(buffer_time_us *
		phys_enc->cached_mode.vtotal * sde_enc->mode_info.frame_rate, 1000000);
	cut_off_lines = phys_enc->cached_mode.vtotal  - buffer_lines - phys_enc->prog_fetch_start;

	if (panel_vsync_diff_us > 2000) {
		SDE_ERROR("Programmable fetch time check failed, panel_vsync_diff_us=%u\n",
				panel_vsync_diff_us);
		panel_vsync_diff_us = 2000;
	}
	/* avoid programmable fetch region */
	if (line_count > cut_off_lines)
		usleep_range(panel_vsync_diff_us, panel_vsync_diff_us + 10);

	SDE_EVT32(line_count, cut_off_lines, sde_enc->mode_info.frame_rate,
		phys_enc->pf_time_in_us, panel_vsync_diff_us, buffer_lines,
		phys_enc->prog_fetch_start);
}

void sde_encoder_handle_video_psr_self_refresh(struct sde_encoder_virt *sde_enc,
		bool send_still_cmd)
{
	struct sde_encoder_phys *phys_enc;
	struct sde_hw_ctl *ctl;
	struct sde_ctl_flush_cfg cfg;
	u32 pf_time_in_us;
	u64 avr_step_in_ns;
	struct drm_crtc *crtc;
	struct sde_connector *sde_conn;
	struct sde_crtc *sde_crtc;
	struct intf_status intf_status = {0};
	ktime_t current_time, sr_timer_expires, diff;
	enum msm_disp_op disp_op;
	enum sde_crtc_vm_req vm_req;
	char atrace_buf[64];

	SDE_EVT32(SDE_EVTLOG_FUNC_ENTRY, send_still_cmd);
	if (!sde_enc || !sde_enc->cur_master)
		return;

	disp_op = sde_encoder_get_disp_op(&sde_enc->base);
	crtc = sde_enc->crtc;
	phys_enc = sde_enc->cur_master;
	if (!phys_enc->connector)
		return;

	vm_req = sde_crtc_get_property(to_sde_crtc_state(sde_enc->crtc->state),
			CRTC_PROP_VM_REQ_STATE);
	if (vm_req == VM_REQ_RELEASE)
		return;

	sde_conn = to_sde_connector(phys_enc->connector);

	/* Handle timer expiry scenario after idle */
	if (sde_conn->vrr_cmd_state == VRR_CMD_IDLE_ENTRY_COMPLETE) {
		SDE_EVT32(SDE_EVTLOG_FUNC_CASE1, sde_conn->last_vhm_cmd, sde_conn->vrr_cmd_state);
		return;
	}

	/* Send sticky still enable only after still disable */
	if ((phys_enc->sde_vrr_cfg.min_sr_state != SDE_MIN_SR_SCHEDULED) &&
			send_still_cmd) {
		SDE_EVT32(SDE_EVTLOG_ERROR, sde_conn->last_vhm_cmd, sde_conn->vrr_cmd_state);
		return;
	}

	if (!send_still_cmd) {
		sde_crtc = to_sde_crtc(crtc);
		current_time = ktime_get();
		sr_timer_expires = hrtimer_get_expires(&phys_enc->sde_vrr_cfg.self_refresh_timer);

		if (sde_crtc && (sde_crtc_frame_pending(sde_enc->crtc) ||
				sde_crtc->kickoff_in_progress ||
				atomic_read(&phys_enc->pending_kickoff_cnt))) {
			SDE_EVT32(sde_crtc->kickoff_in_progress,
				atomic_read(&phys_enc->pending_kickoff_cnt), SDE_EVTLOG_FUNC_CASE3);
			return;
		} else if (ktime_compare(sr_timer_expires, current_time) > 0) {
			diff = ktime_sub(sr_timer_expires, current_time);
			if (ktime_to_ns(diff) < 2 * NSEC_PER_MSEC) {
				SDE_EVT32(SDE_EVTLOG_FUNC_CASE2, ktime_to_ns(diff));
				return;
			}
		}
		if (phys_enc->hw_intf->ops.get_status[disp_op])
			phys_enc->hw_intf->ops.get_status[disp_op](phys_enc->hw_intf, &intf_status);
		if (!intf_status.is_en) {
			SDE_EVT32(SDE_EVTLOG_FUNC_CASE4);
			return;
		}

		_sde_encoder_avoid_prog_fetch_region(phys_enc, sde_enc);
	}

	current_time = ktime_get();
	avr_step_in_ns = SEC_TO_NS / sde_enc->mode_info.avr_step_fps;
	sr_timer_expires = hrtimer_get_expires(&phys_enc->sde_vrr_cfg.self_refresh_timer);
	/* Self refresh timer scheduled early case and within avr step*/
	if (ktime_compare(sr_timer_expires, current_time) > 0 &&
			(ktime_sub(sr_timer_expires, current_time) < avr_step_in_ns)) {
		diff = ktime_sub(sr_timer_expires, current_time);
		snprintf(atrace_buf, sizeof(atrace_buf), "timeout_%llu", ktime_to_us(diff));
		SDE_ATRACE_BEGIN(atrace_buf);
		usleep_range(ktime_to_us(diff), ktime_to_us(diff) + 10);
		SDE_ATRACE_END(atrace_buf);
		SDE_EVT32(ktime_to_us(diff), ktime_to_us(sr_timer_expires),
				ktime_to_us(ktime_get()), SDE_EVTLOG_FUNC_EXIT);
	}

	ctl = phys_enc->hw_ctl;
	if (ctl->ops.clear_pending_flush[disp_op])
		ctl->ops.clear_pending_flush[disp_op](ctl);
	_sde_encoder_cesta_update_self_refresh(&sde_enc->base);

	if (send_still_cmd) {
		sde_connector_update_cmd(phys_enc->connector,
			BIT(DSI_CMD_SET_STICKY_STILL_EN), true);
		phys_enc->sde_vrr_cfg.min_sr_state = SDE_MIN_SR_IN_PROGRESS;
	}

	if (ctl->ops.update_bitmask[disp_op]) {
		if (send_still_cmd)
			ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_PERIPH,
				phys_enc->hw_intf->idx, true);
		ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_INTF,
					phys_enc->hw_intf->idx, true);
	}

	_trigger_encoder_hw_fences_override(phys_enc->sde_kms, phys_enc->hw_ctl);
	if (ctl->ops.get_pending_flush[disp_op])
		ctl->ops.get_pending_flush[disp_op](ctl, &cfg);
	ctl->flush.pending_flush_mask |= BIT(17);

	if (sde_enc->cesta_client)
		sde_cesta_poll_handshake(sde_enc->cesta_client);

	if (ctl->ops.trigger_flush[disp_op])
		ctl->ops.trigger_flush[disp_op](ctl);
	if (ctl->ops.clear_pending_flush[disp_op])
		ctl->ops.clear_pending_flush[disp_op](ctl);

	SDE_EVT32(DRMID(phys_enc->parent), cfg.pending_flush_mask,
		sde_conn->vrr_cmd_state, sde_conn->last_vhm_cmd);

	if (!phys_enc->sde_kms->catalog->is_vrr_hw_fence_enable &&
			phys_enc->hw_intf->ops.avr_trigger[disp_op])
		phys_enc->hw_intf->ops.avr_trigger[disp_op](phys_enc->hw_intf);

	sde_encoder_phys_inc_pending(phys_enc);
	sde_encoder_wait_for_event(&sde_enc->base, MSM_ENC_VBLANK);

	pf_time_in_us = phys_enc->pf_time_in_us;
	if (pf_time_in_us > 2000) {
		SDE_ERROR("Programmable fetch time check failed, pf_time_in_us=%u\n",
				pf_time_in_us);
		pf_time_in_us = 2000;
	}
	/* wait for panel vsync */
	usleep_range(pf_time_in_us, pf_time_in_us + 10);

	if (send_still_cmd) {
		phys_enc->sde_vrr_cfg.min_sr_state = SDE_MIN_SR_COMPLETE;
		sde_encoder_vhm_wakelock(sde_enc, false);
		kthread_cancel_delayed_work_sync(&sde_enc->backlight_sr_work);
	}

	SDE_EVT32(SDE_EVTLOG_FUNC_EXIT, atomic_read(&phys_enc->pending_kickoff_cnt),
		send_still_cmd);
}

static void sde_encoder_handle_self_refresh(struct kthread_work *work)
{
	struct sde_encoder_virt *sde_enc = container_of(work,
				struct sde_encoder_virt, self_refresh_work);

	struct sde_kms *sde_kms;
	struct sde_connector *c_conn;

	if (!sde_enc || !sde_enc->cur_master) {
		SDE_ERROR("invalid sde encoder\n");
		return;
	}
	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	c_conn = to_sde_connector(sde_enc->cur_master->connector);

	if (!c_conn) {
		SDE_ERROR("invalid sde connector\n");
		return;
	}

	if (!sde_kms) {
		SDE_ERROR("invalid sde kms\n");
		return;
	}

	sde_vm_lock(sde_kms);
	if (!sde_vm_owns_hw(sde_kms))
		goto end;

	if (sde_enc->disp_info.vrr_caps.video_psr_support) {
		sde_connector_backlight_lock(c_conn, true);
		sde_encoder_handle_video_psr_self_refresh(sde_enc, true);
		sde_connector_backlight_lock(c_conn, false);
	} else {
		sde_connector_trigger_cmd_self_refresh(sde_enc->cur_master->connector);
	}

end:
	sde_vm_unlock(sde_kms);
}

static void sde_encoder_cmd_backlight_update(struct kthread_work *work)
{
	struct sde_encoder_virt *sde_enc = container_of(work,
				struct sde_encoder_virt, backlight_cmd_work);
	struct sde_kms *sde_kms;

	if (!sde_enc || !sde_enc->cur_master) {
		SDE_ERROR("invalid sde encoder\n");
		return;
	}

	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms) {
		SDE_ERROR("invalid sde kms\n");
		return;
	}

	sde_vm_lock(sde_kms);
	if (!sde_vm_owns_hw(sde_kms))
		goto end;

	sde_connector_trigger_cmd_backlight_update(sde_enc->cur_master->connector);

end:
	sde_vm_unlock(sde_kms);
}

static void sde_encoder_cmd_backlight_sr_work_handler(struct kthread_work *work)
{
	struct sde_encoder_virt *sde_enc = container_of(work,
				struct sde_encoder_virt, backlight_sr_work.work);
	struct sde_kms *sde_kms;

	if (!sde_enc || !sde_enc->cur_master) {
		SDE_ERROR("invalid sde encoder\n");
		return;
	}

	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms) {
		SDE_ERROR("invalid sde kms\n");
		return;
	}

	sde_vm_lock(sde_kms);
	if (!sde_vm_owns_hw(sde_kms))
		goto end;

	sde_connector_trigger_cmd_backlight_sr(sde_enc->cur_master->connector);

end:
	sde_vm_unlock(sde_kms);
}

static void sde_encoder_input_event_work_handler(struct kthread_work *work)
{
	struct sde_encoder_virt *sde_enc = container_of(work,
				struct sde_encoder_virt, input_event_work);

	if (!sde_enc || !sde_enc->input_handler) {
		SDE_ERROR("invalid args sde encoder\n");
		return;
	}

	if (!sde_enc->input_handler->private) {
		SDE_DEBUG_ENC(sde_enc, "input handler is unregistered\n");
		return;
	}

	sde_encoder_resource_control(&sde_enc->base,
			SDE_ENC_RC_EVENT_EARLY_WAKEUP);
}

static void sde_encoder_early_wakeup_work_handler(struct kthread_work *work)
{
	struct sde_encoder_virt *sde_enc = container_of(work,
			struct sde_encoder_virt, early_wakeup_work);
	struct sde_kms *sde_kms = to_sde_kms(ddev_to_msm_kms(sde_enc->base.dev));
	enum msm_disp_op disp_op;
	int rc = 0;

	if (!sde_kms)
		return;

	sde_vm_lock(sde_kms);
	if (!sde_vm_owns_hw(sde_kms)) {
		sde_vm_unlock(sde_kms);
		SDE_DEBUG("skip early wakeup for ENC-%d, HW is owned by other VM\n",
				DRMID(&sde_enc->base));
		return;
	}

	disp_op = sde_encoder_get_disp_op(&sde_enc->base);
	if (sde_enc->hal_ops.early_wakeup_call[disp_op]) {
		rc = sde_enc->hal_ops.early_wakeup_call[disp_op](sde_enc);
		if (rc)
			SDE_ERROR_ENC(sde_enc, "failed to send early wakeup call hint\n");
	}

	SDE_ATRACE_BEGIN("encoder_early_wakeup");
	sde_encoder_resource_control(&sde_enc->base,
			SDE_ENC_RC_EVENT_EARLY_WAKEUP);
	SDE_ATRACE_END("encoder_early_wakeup");
	sde_vm_unlock(sde_kms);
}

static bool _is_sde_encoder_vrr_supported(struct sde_encoder_phys *phys_enc)
{
	struct drm_connector *conn = phys_enc->connector;
	struct sde_connector *c_conn;

	c_conn = to_sde_connector(conn);
	return !!c_conn->frame_interval;
}

struct msm_freq_step_pattern *sde_encoder_get_freq_pattern(struct drm_encoder *drm_enc,
		u32 frame_interval, u32 usecase_idx)
{
	struct sde_encoder_virt *sde_enc;
	struct msm_freq_step_list *freq_step_list;
	int i, min_cnt = -1;

	if (!drm_enc) {
		SDE_ERROR("Invalid Drm Encoder\n");
		return NULL;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	freq_step_list = sde_enc->mode_info.freq_step_list;

	if (!freq_step_list) {
		if (!sde_encoder_in_cont_splash(drm_enc))
			SDE_ERROR("Invalid freq_step_list\n");
		return NULL;
	}

	for (i = 0; i < freq_step_list->count; i++) {
		if (freq_step_list->freq_pattern[i].usecase_idx == usecase_idx) {
			if (freq_step_list->freq_pattern[i].frame_interval == frame_interval) {
				min_cnt = i;
				break;
			}
			/*
			 * Find the frequency pattern with minimum frame interval from
			 * available list of frequency patterns.
			 * For example:
			 *  Given list has 3 patterns corresponding to
			 *  Frame intervals - pattern_120fps, patten_60fps, pattern_48fps.
			 *  Pattern chosen for FI: 30 = pattern_48fps.
			 *  Pattern chosen for FI: 80 = pattern_120fps.
			 */
			if (min_cnt < 0)
				min_cnt = i;
			if ((freq_step_list->freq_pattern[i].frame_interval > frame_interval) &&
				(freq_step_list->freq_pattern[i].frame_interval <
				freq_step_list->freq_pattern[min_cnt].frame_interval))
				min_cnt = i;
		}
	}

	if (min_cnt < 0) {
		SDE_ERROR("No pattern for given FI:%d and usecase_idx:%d\n",
			frame_interval, usecase_idx);
		return NULL;
	}

	return &freq_step_list->freq_pattern[min_cnt];
}

int sde_encoder_check_collision(struct sde_encoder_phys *phys_enc, u64 present_time_ns)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(phys_enc->parent);
	struct msm_mode_info *info = &sde_enc->mode_info;
	struct sde_encoder_vrr_cfg *vrr_cfg = &phys_enc->sde_vrr_cfg;
	struct msm_freq_step_pattern *curr_freq_pattern;
	u64 interval_ns, self_refresh_in_ns, mdp_transfer_time_ns;
	u32 qsync_min_fps = 0;
	int i = 0;
	bool collision_detected = false;

	if (!phys_enc || !phys_enc->parent || !phys_enc->connector || !phys_enc->connector->state) {
		SDE_ERROR("Invalid encoder state\n");
		return 0;
	}

	vrr_cfg = &phys_enc->sde_vrr_cfg;
	self_refresh_in_ns = vrr_cfg->last_image_ts_in_ns;
	curr_freq_pattern = vrr_cfg->curr_freq_pattern;

	if (!curr_freq_pattern) {
		SDE_DEBUG("curr_freq_pattern is not valid\n");
		SDE_EVT32(SDE_EVTLOG_ERROR);
		return 0;
	}

	phys_enc->parent_ops.get_qsync_fps(
			phys_enc->parent, &qsync_min_fps, phys_enc->connector->state, NULL);
	mdp_transfer_time_ns = info->mdp_transfer_time_us * 1000;

	SDE_EVT32(self_refresh_in_ns, present_time_ns,
		mdp_transfer_time_ns, curr_freq_pattern->length);
	while (self_refresh_in_ns < present_time_ns - DEVIATION_NS) {
		if (i < curr_freq_pattern->length)
			interval_ns = (SEC_TO_NS/curr_freq_pattern->freq_stepping_seq[i])*1000;
		else
			interval_ns = SEC_TO_NS/qsync_min_fps;

		SDE_EVT32(interval_ns, interval_ns>>32);
		i++;
		self_refresh_in_ns += interval_ns;

		if (present_time_ns > (self_refresh_in_ns + DEVIATION_NS) &&
			present_time_ns <
			(self_refresh_in_ns + mdp_transfer_time_ns - DEVIATION_NS)) {
			collision_detected = true;
			break;
		}
	}

	SDE_EVT32(collision_detected);
	return collision_detected;
}

void sde_encoder_handle_next_backlight_update(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_vrr_cfg *vrr_cfg;
	u64 curr_time, blv_update_ts_in_ns, blv_cmd_heads_up, blv_prevention_trigger;
	u64 next_frame_inteval_ts_in_ns, prev_frame_inteval_ts_in_ns;
	u64 frame_inteval_in_ns, nominal_vsync_ns, avr_step_in_ns;
	struct sde_encoder_phys *phys_enc;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc || !sde_enc->cur_master) {
		SDE_ERROR("invalid params\n");
		return;
	}

	phys_enc = sde_enc->cur_master;
	vrr_cfg = &phys_enc->sde_vrr_cfg;

	if (!vrr_cfg->curr_frame_interval_fps || !sde_enc->mode_info.frame_rate
			|| !sde_enc->mode_info.avr_step_fps) {
		SDE_ERROR("invalid frame rate [FI:%d fps:%d avr:%d]\n",
			!vrr_cfg->curr_frame_interval_fps, !sde_enc->mode_info.frame_rate,
			!sde_enc->mode_info.avr_step_fps);
	}

	frame_inteval_in_ns = (SEC_TO_NS / vrr_cfg->curr_frame_interval_fps) * 1000;
	nominal_vsync_ns = SEC_TO_NS / sde_enc->mode_info.frame_rate;
	avr_step_in_ns = SEC_TO_NS / sde_enc->mode_info.avr_step_fps;

	curr_time = ktime_get();
	SDE_EVT32(frame_inteval_in_ns, nominal_vsync_ns,
		avr_step_in_ns, ktime_to_us(curr_time),
		ktime_to_us(vrr_cfg->last_commit_ept_in_ns));

	prev_frame_inteval_ts_in_ns = vrr_cfg->last_commit_ept_in_ns;
	blv_cmd_heads_up = BL_HEADS_UP_TIME_US * NSEC_PER_USEC;

	/*
	 * Get the frame interval boundary where
	 * blv transfer needs to be made.
	 */
	while (prev_frame_inteval_ts_in_ns + frame_inteval_in_ns < curr_time + blv_cmd_heads_up)
		prev_frame_inteval_ts_in_ns += frame_inteval_in_ns;

	next_frame_inteval_ts_in_ns = prev_frame_inteval_ts_in_ns + frame_inteval_in_ns;
	SDE_EVT32(ktime_to_us(prev_frame_inteval_ts_in_ns),
		ktime_to_us(next_frame_inteval_ts_in_ns));

	/*
	 * blv_update_ts_in_ns is the time at which
	 * back light update SR or new image transfer starts
	 */
	blv_update_ts_in_ns = prev_frame_inteval_ts_in_ns;
	while (blv_update_ts_in_ns < (curr_time + blv_cmd_heads_up)) {
		blv_update_ts_in_ns += nominal_vsync_ns;
		/* collision with next frame interval case */
		if ((blv_update_ts_in_ns + nominal_vsync_ns) > next_frame_inteval_ts_in_ns)
			blv_update_ts_in_ns = next_frame_inteval_ts_in_ns;
	}

	blv_prevention_trigger = blv_update_ts_in_ns - blv_cmd_heads_up - curr_time;
	SDE_EVT32(ktime_to_us(blv_update_ts_in_ns), ktime_to_us(blv_prevention_trigger));
	hrtimer_start(&phys_enc->sde_vrr_cfg.backlight_timer,
			ns_to_ktime(blv_prevention_trigger), HRTIMER_MODE_REL);
}

void sde_encoder_early_ept_hint(struct drm_encoder *drm_enc, u64 frame_interval,
		u64 ept_ns)
{
	struct sde_encoder_virt *sde_enc = NULL;
	struct msm_drm_private *priv = NULL;
	struct sde_encoder_phys *phys_enc;
	struct sde_encoder_vrr_cfg *vrr_cfg;
	struct sde_kms *sde_kms;
	u64 curr_time, collision_prevention_trigger = 0;
	u64 nominal_vsync_ns, avr_step_in_ns;
	bool collision_detected = false;
	bool scheduled_timer = false;
	bool program_timer = false;
	struct sde_crtc *sde_crtc;

	SDE_EVT32(SDE_EVTLOG_FUNC_ENTRY);
	sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_enc || !sde_enc->phys_encs[0]) {
		SDE_ERROR("invalid params\n");
		return;
	}
	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms) {
		SDE_ERROR("invalid sde_kms\n");
		return;
	}

	if (sde_kms->debugfs_early_ept_handling ||
			!sde_kms->catalog->early_EPT_handling) {
		SDE_EVT32(SDE_EVTLOG_FUNC_CASE1, sde_kms->debugfs_early_ept_handling);
		return;
	}

	phys_enc = sde_enc->phys_encs[0];
	priv = drm_enc->dev->dev_private;
	vrr_cfg = &phys_enc->sde_vrr_cfg;

	if (!sde_enc->crtc || (sde_enc->crtc->index
			>= ARRAY_SIZE(priv->event_thread))) {
		SDE_EVT32(SDE_EVTLOG_FUNC_CASE2);
		SDE_ERROR("invalid CRTC: %d or crtc index: %d\n",
			sde_enc->crtc == NULL,
			sde_enc->crtc ? sde_enc->crtc->index : -EINVAL);
		return;
	}

	sde_encoder_early_wakeup(drm_enc);
	if (vrr_cfg->arp_transition_state == ARP_MODE1_IDLE ||
		vrr_cfg->arp_transition_state == ARP_MODE1_ACTIVE) {
		hrtimer_cancel(&phys_enc->sde_vrr_cfg.arp_transition_timer);
		if (ept_ns < phys_enc->sde_vrr_cfg.freq_step_timer_val_ns)
			hrtimer_cancel(&phys_enc->sde_vrr_cfg.freq_step_timer);
	}

	if (vrr_cfg->arp_transition_state == ARP_MODE1_ACTIVE)
		vrr_cfg->arp_transition_state = ARP_MODE1_IDLE;

	if (sde_kms->catalog->controlled_SR)
		collision_detected = sde_encoder_check_collision(phys_enc, ept_ns);

	if (!sde_kms->catalog->controlled_SR || collision_detected) {
		nominal_vsync_ns = SEC_TO_NS/sde_enc->mode_info.frame_rate;
		avr_step_in_ns = SEC_TO_NS/sde_enc->mode_info.avr_step_fps;
		curr_time = ktime_get();

		if (ktime_compare(hrtimer_get_expires(&phys_enc->sde_vrr_cfg.self_refresh_timer),
			curr_time) > 0) {
			hrtimer_cancel(&phys_enc->sde_vrr_cfg.self_refresh_timer);
			SDE_EVT32(SDE_EVTLOG_FUNC_CASE3);
			scheduled_timer = true;
		}

		sde_crtc = to_sde_crtc(sde_enc->crtc);
		if (curr_time - vrr_cfg->last_commit_ept_in_ns < EPT_TIMEOUT_NS ||
				sde_crtc->kickoff_in_progress) {
			SDE_ERROR("Invalid last_commit_ept_in_ns %llu ,EPt %llu, curr_time %llu\n",
				vrr_cfg->last_commit_ept_in_ns, ept_ns, curr_time);
			program_timer = false;
			SDE_EVT32(vrr_cfg->last_commit_ept_in_ns>>32,
				vrr_cfg->last_commit_ept_in_ns);
			goto bypass_srtimer;
		}
		if (ept_ns > nominal_vsync_ns + avr_step_in_ns + 2*DEVIATION_NS + curr_time) {
			program_timer = true;
			collision_prevention_trigger = ept_ns - nominal_vsync_ns
				- avr_step_in_ns - 2*DEVIATION_NS - curr_time;
		} else if (ept_ns > nominal_vsync_ns + 2*DEVIATION_NS + curr_time) {
			program_timer = true;
			collision_prevention_trigger = 0;
		} else {
			SDE_ERROR("Invalid EPT %llu, curr_time %llu\n", ept_ns, curr_time);
			program_timer = false;
		}

		if (program_timer)
			hrtimer_start(&phys_enc->sde_vrr_cfg.self_refresh_timer,
				ns_to_ktime(collision_prevention_trigger),
				HRTIMER_MODE_REL);
bypass_srtimer:
		SDE_EVT32(program_timer, sde_enc->mode_info.frame_rate,
			sde_enc->mode_info.avr_step_fps,
			collision_prevention_trigger>>32, collision_prevention_trigger, ept_ns>>32,
			ept_ns, curr_time>>32, curr_time);
	}
}

void sde_encoder_phys_arp_sw_timer_frequency_stepping(struct sde_encoder_phys *phys_enc,
	u32 new_commit)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(phys_enc->parent);
	struct sde_encoder_vrr_cfg *vrr_cfg = &phys_enc->sde_vrr_cfg;
	struct msm_freq_step_pattern *freq_pattern;
	u64 interval_ns;
	u32 qsync_min_fps = 0, avr_step_fps = 0;

	freq_pattern = vrr_cfg->curr_freq_pattern;
	avr_step_fps = sde_enc->mode_info.avr_step_fps;
	qsync_min_fps = sde_enc->mode_info.qsync_min_fps;

	if (!qsync_min_fps) {
		SDE_ERROR("Invalid qsync_min_fps\n");
		return;
	}

	if (new_commit) {
		vrr_cfg->curr_index = 0;
		interval_ns = SEC_TO_NS/freq_pattern->freq_stepping_seq[vrr_cfg->curr_index]
			- SEC_TO_NS/avr_step_fps;
		vrr_cfg->curr_index++;
	} else {
		if (vrr_cfg->curr_index < freq_pattern->length) {
			interval_ns = SEC_TO_NS/freq_pattern->freq_stepping_seq[vrr_cfg->curr_index]
				- SEC_TO_NS/avr_step_fps;
			vrr_cfg->curr_index++;
		} else
			interval_ns = SEC_TO_NS/qsync_min_fps - SEC_TO_NS/avr_step_fps;
	}

	hrtimer_start(&vrr_cfg->freq_step_timer, ns_to_ktime(interval_ns), HRTIMER_MODE_REL);

	SDE_EVT32_IRQ(new_commit, interval_ns, vrr_cfg->curr_index, qsync_min_fps, avr_step_fps);
}

static void sde_encoder_phys_update_last_image(struct sde_encoder_phys *phys_enc, u32 new_commit)
{
	struct sde_encoder_vrr_cfg *vrr_cfg = &phys_enc->sde_vrr_cfg;
	u64 mdp_ts_in_ns;

	mdp_ts_in_ns = sde_encoder_calc_last_vsync_timestamp(phys_enc->parent);
	vrr_cfg->curr_image_ts_in_ns = mdp_ts_in_ns;

	if (new_commit || vrr_cfg->is_freq_pattern_altered)
		vrr_cfg->last_image_ts_in_ns = mdp_ts_in_ns;

	SDE_EVT32(vrr_cfg->last_image_ts_in_ns);
	vrr_cfg->is_freq_pattern_altered = false;
}

static void sde_encoder_phys_update_curr_freq_pattern(struct sde_encoder_phys *phys_enc,
	u32 new_commit)
{
	struct drm_connector *conn = phys_enc->connector;
	struct sde_connector *c_conn;
	struct sde_encoder_vrr_cfg *vrr_cfg = &phys_enc->sde_vrr_cfg;
	struct msm_freq_step_pattern *new_freq_pattern, *old_freq_pattern;

	c_conn = to_sde_connector(conn);
	vrr_cfg->curr_frame_interval_fps = c_conn->frame_interval;
	new_freq_pattern = c_conn->freq_pattern;
	old_freq_pattern = vrr_cfg->curr_freq_pattern;

	if (new_commit && new_freq_pattern && old_freq_pattern &&
		(new_freq_pattern->frame_interval != old_freq_pattern->frame_interval ||
				new_freq_pattern->usecase_idx != old_freq_pattern->usecase_idx)) {
		vrr_cfg->curr_freq_pattern = new_freq_pattern;
		SDE_EVT32(DRMID(phys_enc->parent), new_freq_pattern->frame_interval,
			old_freq_pattern->frame_interval,
			new_freq_pattern->usecase_idx, old_freq_pattern->usecase_idx);
	}

	if (!old_freq_pattern)
		vrr_cfg->curr_freq_pattern = new_freq_pattern;

	SDE_EVT32(vrr_cfg->curr_frame_interval_fps);
}

static void sde_encoder_handle_collision_prior_EPT(struct sde_encoder_phys *phys_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(phys_enc->parent);
	struct sde_encoder_vrr_cfg *vrr_cfg = &phys_enc->sde_vrr_cfg;
	u64 next_frame_inteval_ts_in_ns, curr_time, collision_prevention_trigger;
	u64 frame_inteval_in_ns, nominal_vsync_ns, avr_step_in_ns;
	bool collision_detected = false;

	frame_inteval_in_ns = (SEC_TO_NS/vrr_cfg->curr_frame_interval_fps) * 1000;
	nominal_vsync_ns = SEC_TO_NS/sde_enc->mode_info.frame_rate;
	avr_step_in_ns = SEC_TO_NS/sde_enc->mode_info.avr_step_fps;
	curr_time = ktime_get();

	SDE_DEBUG("frame_inteval %llu nom %llu avrstep %llu curr %llu last_commit_ept %llu\n",
		frame_inteval_in_ns, nominal_vsync_ns,
		avr_step_in_ns, curr_time, vrr_cfg->last_commit_ept_in_ns);
	SDE_EVT32(frame_inteval_in_ns, nominal_vsync_ns,
		avr_step_in_ns, curr_time, vrr_cfg->last_commit_ept_in_ns);
	if (curr_time > vrr_cfg->last_commit_ept_in_ns + EPT_TIMEOUT_NS)
		return;

	next_frame_inteval_ts_in_ns = vrr_cfg->last_commit_ept_in_ns;
	SDE_EVT32(vrr_cfg->last_commit_ept_in_ns, vrr_cfg->last_commit_ept_in_ns>>32);
	while (next_frame_inteval_ts_in_ns - vrr_cfg->last_commit_ept_in_ns < EPT_TIMEOUT_NS) {
		next_frame_inteval_ts_in_ns += frame_inteval_in_ns;
		if (next_frame_inteval_ts_in_ns > curr_time)
			collision_detected = sde_encoder_check_collision(phys_enc,
				next_frame_inteval_ts_in_ns);
	}

	if  (collision_detected) {
		SDE_ATRACE_BEGIN("cmd_self_refresh_avoid_collision");
		collision_prevention_trigger = next_frame_inteval_ts_in_ns - nominal_vsync_ns
			- avr_step_in_ns - 2*DEVIATION_NS - curr_time;
		SDE_EVT32(collision_detected, collision_prevention_trigger>>32,
			collision_prevention_trigger);
		hrtimer_start(&phys_enc->sde_vrr_cfg.self_refresh_timer,
			ns_to_ktime(collision_prevention_trigger), HRTIMER_MODE_REL);
		SDE_ATRACE_END("cmd_self_refresh_avoid_collision");
	} else  {
		hrtimer_cancel(&phys_enc->sde_vrr_cfg.self_refresh_timer);
	}

}

void sde_encoder_handle_self_refresh_video_psr(struct sde_encoder_phys *phys_enc, u32 new_commit)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(phys_enc->parent);
	struct sde_encoder_vrr_cfg *vrr_cfg = &phys_enc->sde_vrr_cfg;
	u64 dpu_min_trigger, dpu_min_ns, avr_step_in_ns;
	ktime_t current_time, backlight_sr_timer_expires, diff;
	struct sde_connector *sde_conn = NULL;
	enum sde_crtc_vm_req vm_req;
	u32 nominal_vsync_us = 8333;

	if (sde_enc->cur_master && sde_enc->cur_master->connector)
		sde_conn = to_sde_connector(sde_enc->cur_master->connector);

	if (sde_conn && sde_conn->bl_vrr.bl_increment_in_progress) {
		backlight_sr_timer_expires =
			hrtimer_get_expires(&phys_enc->sde_vrr_cfg.backlight_timer);
		current_time = ktime_get();
		/* handle timer delays or frame interval change case */
		if (ktime_compare(backlight_sr_timer_expires, current_time) > 0) {
			diff = ktime_sub(backlight_sr_timer_expires, current_time);
			if (sde_enc->mode_info.frame_rate)
				nominal_vsync_us = USEC_PER_SEC / sde_enc->mode_info.frame_rate;

			if (ktime_to_ns(diff) < 2 * NSEC_PER_MSEC) {
				SDE_EVT32(SDE_EVTLOG_FUNC_CASE1, ktime_to_ns(diff),
					nominal_vsync_us);
				hrtimer_cancel(&phys_enc->sde_vrr_cfg.backlight_timer);
				hrtimer_start(&phys_enc->sde_vrr_cfg.backlight_timer,
				 ns_to_ktime(NSEC_PER_USEC *
				 (nominal_vsync_us - BL_HEADS_UP_TIME_US)), HRTIMER_MODE_REL);
			}
		}
	}

	if (!new_commit)
		return;

	if (sde_conn && sde_conn->vrr_cmd_state == VRR_CMD_IDLE_ENTRY_START) {
		SDE_EVT32(SDE_EVTLOG_FUNC_CASE2);
		return;
	}

	vm_req = sde_crtc_get_property(to_sde_crtc_state(sde_enc->crtc->state),
			CRTC_PROP_VM_REQ_STATE);
	if (vm_req == VM_REQ_RELEASE)
		return;

	if (!sde_crtc_frame_pending(sde_enc->crtc) ||
			phys_enc->sde_vrr_cfg.min_sr_state == SDE_MIN_SR_IN_PROGRESS) {
		SDE_EVT32(SDE_EVTLOG_FUNC_CASE3, sde_crtc_frame_pending(sde_enc->crtc));
		return;
	}
	phys_enc->sde_vrr_cfg.min_sr_state = SDE_MIN_SR_SCHEDULED;
	dpu_min_ns = (SEC_TO_NS/vrr_cfg->curr_freq_pattern->freq_stepping_seq[0])*1000;
	/* Wake up the PSR thread 4.1ms before the vsync */
	avr_step_in_ns = SEC_TO_NS/HZ_240;
	dpu_min_trigger = dpu_min_ns - avr_step_in_ns + DEVIATION_NS;
	SDE_EVT32(dpu_min_trigger>>32, dpu_min_trigger);

	hrtimer_start(&phys_enc->sde_vrr_cfg.self_refresh_timer,
			ns_to_ktime(dpu_min_trigger), HRTIMER_MODE_REL);
}

void sde_encoder_handle_frequency_stepping(struct sde_encoder_phys *phys_enc, u32 new_commit)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(phys_enc->parent);
	struct sde_encoder_vrr_cfg *vrr_cfg = &phys_enc->sde_vrr_cfg;
	u64 nominal_vsync_ns;

	if (!sde_enc->disp_info.vrr_caps.vrr_support ||
		!_is_sde_encoder_vrr_supported(phys_enc) || (phys_enc != sde_enc->cur_master))
		return;

	SDE_EVT32(sde_enc->mode_info.frame_rate);

	nominal_vsync_ns = SEC_TO_NS/sde_enc->mode_info.frame_rate;
	if (new_commit)
		vrr_cfg->last_commit_ept_in_ns = ktime_get();
	sde_encoder_phys_update_last_image(phys_enc, new_commit);
	sde_encoder_phys_update_curr_freq_pattern(phys_enc, new_commit);

	if (sde_enc->disp_info.vrr_caps.arp_support) {
		if (vrr_cfg->arp_mode_hw_te) {
			if (new_commit && vrr_cfg->arp_transition_state == ARP_MODE3_HW_TE_ON) {
				sde_encoder_handle_collision_prior_EPT(phys_enc);
				hrtimer_start(&phys_enc->sde_vrr_cfg.arp_transition_timer,
					ns_to_ktime(vrr_cfg->arp_mode_off_time_ns),
					HRTIMER_MODE_REL);
			}
			if (vrr_cfg->arp_transition_state == ARM_MODE3_TO_MODE1)
				vrr_cfg->arp_transition_state = ARP_MODE1_ACTIVE;

			if (vrr_cfg->arp_transition_state == ARP_MODE1_ACTIVE) {
				sde_encoder_phys_arp_sw_timer_frequency_stepping(phys_enc, 0);
				hrtimer_start(&phys_enc->sde_vrr_cfg.arp_transition_timer,
					ns_to_ktime(nominal_vsync_ns),
					HRTIMER_MODE_REL);
			}
		} else if (vrr_cfg->arp_mode_sw_timer_mode) {
			sde_encoder_phys_arp_sw_timer_frequency_stepping(phys_enc, new_commit);
		}
	} else if (sde_enc->disp_info.vrr_caps.video_psr_support) {
		sde_encoder_handle_self_refresh_video_psr(phys_enc, new_commit);
	} else if (sde_enc->disp_info.vrr_caps.vrr_support) {
		sde_encoder_handle_collision_prior_EPT(phys_enc);
	}
}

void sde_encoder_early_wakeup(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = NULL;
	struct msm_drm_thread *disp_thread = NULL;
	struct msm_drm_private *priv = NULL;

	priv = drm_enc->dev->dev_private;
	sde_enc = to_sde_encoder_virt(drm_enc);

	if (!sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE)) {
		SDE_DEBUG_ENC(sde_enc,
			"should only early wake up command mode display\n");
		return;
	}

	if (!sde_enc->crtc || (sde_enc->crtc->index
			>= ARRAY_SIZE(priv->event_thread))) {
		SDE_DEBUG_ENC(sde_enc, "invalid CRTC: %d or crtc index: %d\n",
			sde_enc->crtc == NULL,
			sde_enc->crtc ? sde_enc->crtc->index : -EINVAL);
		return;
	}

	disp_thread = &priv->disp_thread[sde_enc->crtc->index];

	SDE_ATRACE_BEGIN("queue_early_wakeup_work");
	kthread_queue_work(&disp_thread->worker,
				&sde_enc->early_wakeup_work);
	SDE_ATRACE_END("queue_early_wakeup_work");
}

void sde_encoder_handle_hw_fence_error(int ctl_idx, struct sde_kms *sde_kms, u32 handle, int error)
{
	struct drm_encoder *drm_enc;
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *cur_master;
	struct sde_crtc *sde_crtc;
	struct sde_crtc_state *sde_crtc_state;
	bool encoder_detected = false;
	bool handle_fence_error;

	SDE_EVT32(ctl_idx, handle, error, SDE_EVTLOG_FUNC_ENTRY);

	if (!sde_kms || !sde_kms->dev) {
		SDE_ERROR("Invalid sde_kms or sde_kms->dev\n");
		return;
	}

	drm_for_each_encoder(drm_enc, sde_kms->dev) {
		sde_enc = to_sde_encoder_virt(drm_enc);

		if (sde_enc && sde_enc->phys_encs[0] && sde_enc->phys_encs[0]->hw_ctl &&
			sde_enc->phys_encs[0]->hw_ctl->idx == ctl_idx) {
			encoder_detected = true;
			cur_master = sde_enc->phys_encs[0];
			SDE_EVT32(ctl_idx, SDE_EVTLOG_FUNC_CASE1);
			break;
		}
	}

	if (!encoder_detected) {
		SDE_DEBUG("failed to get the sde_encoder_phys.\n");
		SDE_EVT32(ctl_idx, SDE_EVTLOG_FUNC_CASE2, SDE_EVTLOG_ERROR);
		return;
	}

	if (!cur_master->parent || !cur_master->parent->crtc || !cur_master->parent->crtc->state) {
		SDE_DEBUG("unexpected null pointer in cur_master.\n");
		SDE_EVT32(ctl_idx, SDE_EVTLOG_FUNC_CASE3, SDE_EVTLOG_ERROR);
		return;
	}

	sde_crtc = to_sde_crtc(cur_master->parent->crtc);
	sde_crtc_state = to_sde_crtc_state(cur_master->parent->crtc->state);
	handle_fence_error = sde_crtc_get_property(sde_crtc_state, CRTC_PROP_HANDLE_FENCE_ERROR);
	if (!handle_fence_error) {
		SDE_DEBUG("userspace not enabled handle fence error in kernel.\n");
		SDE_EVT32(ctl_idx, SDE_EVTLOG_FUNC_CASE4);
		return;
	}

	cur_master->sde_hw_fence_handle = handle;

	if (error) {
		sde_crtc->handle_fence_error_bw_update = true;
		cur_master->sde_hw_fence_error_status = true;
		cur_master->sde_hw_fence_error_value = error;
	}

	atomic_add_unless(&cur_master->pending_retire_fence_cnt, -1, 0);
	wake_up_all(&cur_master->pending_kickoff_wq);

	SDE_EVT32(ctl_idx, error, SDE_EVTLOG_FUNC_EXIT);
}

int sde_encoder_poll_line_counts(struct drm_encoder *drm_enc)
{
	static const uint64_t timeout_us = 50000;
	static const uint64_t sleep_us = 20;
	struct sde_encoder_virt *sde_enc;
	ktime_t cur_ktime, exp_ktime;
	uint32_t line_count, tmp, i;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc->cur_master ||
			!sde_enc->cur_master->ops.get_line_count) {
		SDE_DEBUG_ENC(sde_enc, "can't get master line count\n");
		SDE_EVT32(DRMID(drm_enc), SDE_EVTLOG_ERROR);
		return -EINVAL;
	}

	exp_ktime = ktime_add_ms(ktime_get(), timeout_us / 1000);

	line_count = sde_enc->cur_master->ops.get_line_count(
			sde_enc->cur_master);

	for (i = 0; i < (timeout_us * 2 / sleep_us); ++i) {
		tmp = line_count;
		line_count = sde_enc->cur_master->ops.get_line_count(
				sde_enc->cur_master);
		if (line_count < tmp) {
			SDE_EVT32(DRMID(drm_enc), line_count);
			return 0;
		}

		cur_ktime = ktime_get();
		if (ktime_compare_safe(exp_ktime, cur_ktime) <= 0)
			break;

		usleep_range(sleep_us / 2, sleep_us);
	}

	SDE_EVT32(DRMID(drm_enc), line_count, SDE_EVTLOG_ERROR);
	return -ETIMEDOUT;
}

static int _helper_flush_qsync(struct sde_encoder_phys *phys_enc)
{
	struct drm_encoder *drm_enc;
	struct sde_rm_hw_iter rm_iter;
	bool lm_valid = false;
	bool intf_valid = false;
	enum msm_disp_op disp_op;

	if (!phys_enc || !phys_enc->parent) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	drm_enc = phys_enc->parent;

	/* Flush the interfaces for AVR update or Qsync with INTF TE */
	if (phys_enc->intf_mode == INTF_MODE_VIDEO ||
			(phys_enc->intf_mode == INTF_MODE_CMD &&
			phys_enc->has_intf_te)) {
		sde_rm_init_hw_iter(&rm_iter, drm_enc->base.id,
				SDE_HW_BLK_INTF);
		while (sde_rm_get_hw(&phys_enc->sde_kms->rm, &rm_iter)) {
			struct sde_hw_intf *hw_intf = to_sde_hw_intf(rm_iter.hw);

			if (!hw_intf)
				continue;

			if (phys_enc->hw_ctl->ops.update_bitmask[disp_op])
				phys_enc->hw_ctl->ops.update_bitmask[disp_op](
						phys_enc->hw_ctl,
						SDE_HW_FLUSH_INTF,
						hw_intf->idx, 1);

			intf_valid = true;
		}

		if (!intf_valid) {
			SDE_ERROR_ENC(to_sde_encoder_virt(drm_enc),
				"intf not found to flush\n");
			return -EFAULT;
		}
	} else {
		sde_rm_init_hw_iter(&rm_iter, drm_enc->base.id, SDE_HW_BLK_LM);
		while (sde_rm_get_hw(&phys_enc->sde_kms->rm, &rm_iter)) {
			struct sde_hw_mixer *hw_lm = to_sde_hw_mixer(rm_iter.hw);

			if (!hw_lm)
				continue;

			/* update LM flush for HW without INTF TE */
			if (phys_enc->hw_ctl->ops.update_bitmask_mixer[disp_op])
				phys_enc->hw_ctl->ops.update_bitmask_mixer[disp_op](
						phys_enc->hw_ctl,
						hw_lm->idx, 1);

			lm_valid = true;
		}

		if (!lm_valid) {
			SDE_ERROR_ENC(to_sde_encoder_virt(drm_enc),
				"lm not found to flush\n");
			return -EFAULT;
		}
	}

	return 0;
}

static void _sde_encoder_helper_hdr_plus_mempool_update(
		struct sde_encoder_virt *sde_enc)
{
	struct sde_connector_dyn_hdr_metadata *dhdr_meta = NULL;
	struct sde_hw_mdp *mdptop = NULL;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(&sde_enc->base);

	sde_enc->dynamic_hdr_updated = false;
	if (sde_enc->cur_master) {
		mdptop = sde_enc->cur_master->hw_mdptop;
		dhdr_meta = sde_connector_get_dyn_hdr_meta(
				sde_enc->cur_master->connector);
	}

	if (!mdptop || !dhdr_meta || !dhdr_meta->dynamic_hdr_update)
		return;

	if (mdptop->ops.set_hdr_plus_metadata[disp_op]) {
		sde_enc->dynamic_hdr_updated = true;
		mdptop->ops.set_hdr_plus_metadata[disp_op](
				mdptop, dhdr_meta->dynamic_hdr_payload,
				dhdr_meta->dynamic_hdr_payload_size,
				sde_enc->cur_master->intf_idx == INTF_0 ?
				0 : 1);
	}
}

void sde_encoder_needs_hw_reset(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc = to_sde_encoder_virt(drm_enc);
	struct sde_encoder_phys *phys;
	int i;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];
		if (phys && phys->ops.hw_reset)
			phys->ops.hw_reset(phys);
	}
}

static int _sde_encoder_prepare_for_kickoff_processing(struct drm_encoder *drm_enc,
		struct sde_encoder_kickoff_params *params,
		struct sde_encoder_virt *sde_enc,
		struct sde_kms *sde_kms,
		bool needs_hw_reset, bool is_cmd_mode)
{
	int rc, ret = 0;

	/* if any phys needs reset, reset all phys, in-order */
	if (needs_hw_reset)
		sde_encoder_needs_hw_reset(drm_enc);

	_sde_encoder_update_master(drm_enc, params);

	_sde_encoder_update_roi(drm_enc);

	if (sde_enc->cur_master && sde_enc->cur_master->connector) {
		rc = sde_connector_pre_kickoff(sde_enc->cur_master->connector);
		if (rc) {
			SDE_ERROR_ENC(sde_enc, "kickoff conn%d failed rc %d\n",
					sde_enc->cur_master->connector->base.id, rc);
			ret = rc;
		}
	}

	if (sde_enc->cur_master &&
			((is_cmd_mode && sde_enc->cur_master->cont_splash_enabled) ||
			!sde_enc->cur_master->cont_splash_enabled)) {
		rc = sde_encoder_dce_setup(sde_enc, params);
		if (rc) {
			SDE_ERROR_ENC(sde_enc, "failed to setup DSC: %d\n", rc);
			ret = rc;
		}
	}

	if (sde_enc->cur_master && !sde_enc->cur_master->cont_splash_enabled)
		sde_configure_qdss(sde_enc, sde_enc->cur_master->hw_qdss,
				sde_enc->cur_master, sde_kms->qdss_enabled);

	return ret;
}

void _sde_encoder_delay_kickoff_processing(struct sde_encoder_virt *sde_enc)
{
	ktime_t current_ts, ept_ts;
	u32 avr_step_fps, min_fps = 0, qsync_mode, fps;
	u64 timeout_us = 0, ept, next_vsync_time_ns;
	bool is_cmd_mode, is_vid_mode;
	char atrace_buf[64];
	struct drm_connector *drm_conn;
	struct msm_mode_info *info = &sde_enc->mode_info;
	struct sde_kms *sde_kms = sde_encoder_get_kms(&sde_enc->base);
	struct sde_encoder_phys *phy_enc = sde_enc->cur_master;

	if (!sde_enc->cur_master || !sde_enc->cur_master->connector || !sde_kms)
		return;

	drm_conn = sde_enc->cur_master->connector;
	ept = sde_connector_get_property(drm_conn->state, CONNECTOR_PROP_EPT);
	if (!ept)
		return;

	qsync_mode = sde_connector_get_property(drm_conn->state, CONNECTOR_PROP_QSYNC_MODE);
	if (qsync_mode || sde_enc->disp_info.vrr_caps.arp_support ||
			sde_enc->disp_info.vrr_caps.video_psr_support)
		_sde_encoder_get_qsync_fps_callback(&sde_enc->base, &min_fps,
			drm_conn->state, NULL);
	/* use min qsync fps, if feature is enabled; otherwise min default fps */
	min_fps = min_fps ? min_fps : DEFAULT_MIN_FPS;
	fps = sde_encoder_get_fps(&sde_enc->base);
	min_fps = min(min_fps, fps);

	is_cmd_mode = sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_CMD_MODE);

	is_vid_mode = sde_encoder_check_curr_mode(&sde_enc->base, MSM_DISPLAY_VIDEO_MODE);

	/* for cmd mode with qsync - EPT_FPS will be used to delay the processing */
	if (test_bit(SDE_FEATURE_EPT_FPS, sde_kms->catalog->features)
			&& is_cmd_mode && qsync_mode) {
		SDE_DEBUG("enc:%d, ept:%llu not applicable for cmd mode with qsync enabled",
				DRMID(&sde_enc->base), ept);
		return;
	}

	avr_step_fps = info->avr_step_fps;

	/*
	 * EPT will be handled through num_avr_step for video mode panels
	 * with qsync + avr_step enabled
	 */
	if (avr_step_fps && is_vid_mode && test_bit(SDE_INTF_NUM_AVR_STEP,
			&sde_enc->cur_master->hw_intf->cap->features))
		return;

	current_ts = ktime_get_ns();
	/* ept is in ns and avr_step is mulitple of refresh rate */
	ept_ts = avr_step_fps ? ept - DIV_ROUND_UP(NSEC_PER_SEC, avr_step_fps) + NSEC_PER_MSEC
				: ept - EPT_BACKOFF_THRESHOLD;

	/* ept time already elapsed */
	if (ept_ts <= current_ts) {
		SDE_DEBUG("enc:%d, ept elapsed; ept:%llu, ept_ts:%llu, current_ts:%llu\n",
				DRMID(&sde_enc->base), ept, ept_ts, current_ts);
		SDE_EVT32(DRMID(&sde_enc->base), qsync_mode, avr_step_fps, min_fps, fps,
			ktime_to_us(current_ts), ktime_to_us(ept_ts), SDE_EVTLOG_FUNC_CASE1);
		return;
	}

	next_vsync_time_ns = DIV_ROUND_UP(NSEC_PER_SEC, fps) + phy_enc->last_vsync_timestamp;
	/* ept time is within last & next vsync expected with current fps */
	if (!(qsync_mode || avr_step_fps) && (ept_ts < next_vsync_time_ns)) {
		SDE_EVT32(DRMID(&sde_enc->base), qsync_mode, avr_step_fps, min_fps, fps,
			ktime_to_us(current_ts), ktime_to_us(ept), ktime_to_us(ept_ts),
			ktime_to_us(next_vsync_time_ns), is_cmd_mode, SDE_EVTLOG_FUNC_CASE2);
		return;
	}

	timeout_us = DIV_ROUND_UP((ept_ts - current_ts), 1000);
	/* validate timeout is not beyond 10 seconds */
	if (timeout_us > MAX_EPT_TIMEOUT_US) {
		pr_err_ratelimited(
		"enc:%d, invalid timeout_us:%llu; ept:%llu, ept_ts:%llu, cur_ts:%llu min_fps:%d, fps:%d, qsync_mode:%d, avr_step_fps:%d\n",
			DRMID(&sde_enc->base), timeout_us, ept, ept_ts, current_ts,
			min_fps, fps, qsync_mode, avr_step_fps);
		SDE_EVT32(DRMID(&sde_enc->base), qsync_mode, avr_step_fps,
			min_fps, fps, ktime_to_us(current_ts),
			ktime_to_us(ept_ts), timeout_us, SDE_EVTLOG_ERROR);
		return;
	}

	snprintf(atrace_buf, sizeof(atrace_buf), "schedule_timeout_%llu", ept);
	SDE_ATRACE_BEGIN(atrace_buf);
	usleep_range((timeout_us - USEC_PER_MSEC), timeout_us);
	SDE_ATRACE_END(atrace_buf);

	SDE_EVT32(DRMID(&sde_enc->base), qsync_mode, avr_step_fps, min_fps, fps,
		ktime_to_us(current_ts), ktime_to_us(ept_ts), timeout_us, SDE_EVTLOG_FUNC_CASE3);
}

static void sde_encoder_set_flush_sync_mode(struct sde_encoder_virt *sde_enc)
{
	struct sde_crtc_state *cstate;
	struct sde_encoder_phys *cur_master;
	bool async_flush_en = false;
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(&sde_enc->base);

	cstate = to_sde_crtc_state(sde_enc->crtc->state);
	cur_master = sde_enc->cur_master;

	if (!cur_master || !cur_master->hw_ctl ||
		!cur_master->hw_ctl->ops.enable_sync_mode[disp_op])
		return;

	async_flush_en = sde_crtc_get_property(cstate,
					CRTC_PROP_FLUSH_SYNC_EN) ? false : true;

	if (sde_enc->crtc->state->active_changed ||
		cur_master->cont_splash_enabled)
		async_flush_en = true;

	cur_master->hw_ctl->ops.enable_sync_mode[disp_op](cur_master->hw_ctl, async_flush_en);
}

int sde_encoder_prepare_for_kickoff(struct drm_encoder *drm_enc,
		struct sde_encoder_kickoff_params *params)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys, *cur_master;
	struct sde_kms *sde_kms = NULL;
	struct sde_crtc *sde_crtc;
	bool needs_hw_reset = false, is_cmd_mode;
	int i, rc, ret = 0;
	struct msm_display_info *disp_info;

	if (!drm_enc || !params || !drm_enc->dev ||
		!drm_enc->dev->dev_private) {
		SDE_ERROR("invalid args\n");
		return -EINVAL;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);
	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms)
		return -EINVAL;

	disp_info = &sde_enc->disp_info;
	sde_crtc = to_sde_crtc(sde_enc->crtc);

	SDE_DEBUG_ENC(sde_enc, "\n");
	SDE_EVT32(DRMID(drm_enc), DPUID(drm_enc->dev));

	cur_master = sde_enc->cur_master;
	is_cmd_mode = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CMD_MODE);
	if (cur_master && cur_master->connector)
		sde_enc->frame_trigger_mode =
				sde_connector_get_property(cur_master->connector->state,
					CONNECTOR_PROP_CMD_FRAME_TRIGGER_MODE);

	_sde_encoder_helper_hdr_plus_mempool_update(sde_enc);

	/* prepare for next kickoff, may include waiting on previous kickoff */
	SDE_ATRACE_BEGIN("sde_encoder_prepare_for_kickoff");
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];
		params->frame_trigger_mode = sde_enc->frame_trigger_mode;
		params->recovery_events_enabled =
					sde_enc->recovery_events_enabled;
		if (phys) {
			if (sde_enc->disp_info.vrr_caps.vrr_support &&
				(ktime_compare(hrtimer_get_expires(
			  &phys->sde_vrr_cfg.self_refresh_timer), ktime_get()) > 0)) {
				hrtimer_cancel(&phys->sde_vrr_cfg.self_refresh_timer);
				SDE_EVT32(SDE_EVTLOG_FUNC_CASE1);
			}

			if (phys->ops.prepare_for_kickoff) {
				rc = phys->ops.prepare_for_kickoff(
						phys, params);
				if (rc)
					ret = rc;
			}
			if (phys->enable_state == SDE_ENC_ERR_NEEDS_HW_RESET)
				needs_hw_reset = true;
			_sde_encoder_setup_dither(phys);

			if (sde_enc->cur_master &&
					sde_connector_is_qsync_updated(
					sde_enc->cur_master->connector))
				_helper_flush_qsync(phys);
		}
	}

	if (sde_encoder_has_dpu_ctl_op_sync(drm_enc))
		sde_encoder_set_flush_sync_mode(sde_enc);

	if (is_cmd_mode && sde_enc->cur_master &&
			 (sde_connector_is_qsync_updated(sde_enc->cur_master->connector) ||
			 _sde_encoder_is_autorefresh_enabled(sde_enc)))
		_sde_encoder_update_rsc_client(drm_enc, true);

	rc = sde_encoder_resource_control(drm_enc, SDE_ENC_RC_EVENT_KICKOFF);
	if (rc) {
		SDE_ERROR_ENC(sde_enc, "resource kickoff failed rc %d\n", rc);
		ret = rc;
		goto end;
	}

	ret = _sde_encoder_prepare_for_kickoff_processing(drm_enc, params, sde_enc, sde_kms,
			needs_hw_reset, is_cmd_mode);

end:
	SDE_ATRACE_END("sde_encoder_prepare_for_kickoff");
	return ret;
}

void sde_encoder_kickoff(struct drm_encoder *drm_enc, bool config_changed)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys;
	struct sde_kms *sde_kms;
	enum msm_disp_op disp_op;
	unsigned int i;
	int ret;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}

	SDE_ATRACE_BEGIN("encoder_kickoff");
	sde_enc = to_sde_encoder_virt(drm_enc);

	SDE_DEBUG_ENC(sde_enc, "\n");

	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (sde_enc->hal_ops.kickoff[disp_op]) {

		_sde_encoder_setup_misr(sde_enc);

		ret = sde_enc->hal_ops.kickoff[disp_op](sde_enc, config_changed);
		if (ret)
			SDE_ERROR("kickoff halop failed ret:%d\n", ret);

		SDE_ATRACE_END("encoder_kickoff");
		return;
	}

	if (sde_enc->delay_kickoff) {
		u32 loop_count = 20;
		u32 sleep = DELAY_KICKOFF_POLL_TIMEOUT_US / loop_count;

		for (i = 0; i < loop_count; i++) {
			usleep_range(sleep, sleep * 2);
			if (!sde_enc->delay_kickoff)
				break;
		}

		SDE_EVT32(DRMID(drm_enc), i, SDE_EVTLOG_FUNC_CASE1);
	}

	/* update txq for any output retire hw-fence (wb-path) */
	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms) {
		SDE_ERROR("invalid sde_kms\n");
		return;
	}
	if (sde_enc->cur_master)
		_sde_encoder_update_retire_txq(sde_enc->cur_master, sde_kms);

	/* delay frame kickoff based on expected present time */
	_sde_encoder_delay_kickoff_processing(sde_enc);

	/* All phys encs are ready to go, trigger the kickoff */
	_sde_encoder_kickoff_phys(sde_enc, config_changed);

	/* allow phys encs to handle any post-kickoff business */
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];
		if (phys && phys->ops.handle_post_kickoff)
			phys->ops.handle_post_kickoff(phys);
	}

	if (sde_enc->autorefresh_solver_disable &&
			!_sde_encoder_is_autorefresh_enabled(sde_enc))
		_sde_encoder_update_rsc_client(drm_enc, true);

	SDE_ATRACE_END("encoder_kickoff");
}

void sde_encoder_helper_get_pp_line_count(struct drm_encoder *drm_enc,
			struct sde_hw_pp_vsync_info *info)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys;
	int i, ret;
	enum msm_disp_op disp_op;

	if (!drm_enc || !info)
		return;

	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];
		if (phys && phys->hw_intf && phys->hw_pp
				&& phys->hw_intf->ops.get_vsync_info[disp_op]) {
			ret = phys->hw_intf->ops.get_vsync_info[disp_op](
						phys->hw_intf, &info[i]);
			if (!ret) {
				info[i].pp_idx = phys->hw_pp->idx - PINGPONG_0;
				info[i].intf_idx = phys->hw_intf->idx - INTF_0;
			}
		}
	}
}

void sde_encoder_get_transfer_time(struct drm_encoder *drm_enc,
			u32 *transfer_time_us)
{
	struct sde_encoder_virt *sde_enc;
	struct msm_mode_info *info;

	if (!drm_enc || !transfer_time_us) {
		SDE_ERROR("bad arg: encoder:%d transfer_time:%d\n", !drm_enc,
				!transfer_time_us);
		return;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	info = &sde_enc->mode_info;

	*transfer_time_us = info->mdp_transfer_time_us;
}

static u32 sde_encoder_get_idle_fps(struct sde_encoder_virt *sde_enc)
{
	struct msm_freq_step_pattern *curr_freq_pattern;
	struct sde_encoder_phys *phys_enc;
	u32 fps;

	if (!sde_enc->disp_info.vrr_caps.video_psr_support)
		return sde_enc->mode_info.frame_rate;

	phys_enc = sde_enc->cur_master;
	if (!phys_enc || !phys_enc->sde_vrr_cfg.curr_freq_pattern)
		return IDLE_FPS;

	curr_freq_pattern = phys_enc->sde_vrr_cfg.curr_freq_pattern;
	fps = curr_freq_pattern->freq_stepping_seq[curr_freq_pattern->length - 1] / 1000;

	return fps;
}

u32 sde_encoder_helper_get_kickoff_timeout_ms(struct drm_encoder *drm_enc)
{
	struct drm_encoder *src_enc = drm_enc;
	struct sde_encoder_virt *sde_enc;
	struct sde_kms *sde_kms;
	u32 fps;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return DEFAULT_KICKOFF_TIMEOUT_MS;
	}

	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms)
		return DEFAULT_KICKOFF_TIMEOUT_MS;

	if (sde_encoder_in_clone_mode(drm_enc))
		src_enc = sde_crtc_get_src_encoder_of_clone(drm_enc->crtc);

	if (!src_enc)
		return DEFAULT_KICKOFF_TIMEOUT_MS;

	if (test_bit(SDE_FEATURE_EMULATED_ENV, sde_kms->catalog->features))
		return MAX_KICKOFF_TIMEOUT_MS;

	sde_enc = to_sde_encoder_virt(src_enc);
	fps = sde_encoder_get_idle_fps(sde_enc);

	if (!fps || fps >= DEFAULT_TIMEOUT_FPS_THRESHOLD)
		return DEFAULT_KICKOFF_TIMEOUT_MS;
	else
		return (SEC_TO_MILLI_SEC / fps) * 2;
}

int sde_encoder_get_avr_status(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *master;
	bool is_vid_mode;
	enum msm_disp_op disp_op;

	if (!drm_enc)
		return -EINVAL;

	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);
	master = sde_enc->cur_master;
	is_vid_mode = sde_encoder_check_curr_mode(drm_enc, MSM_DISPLAY_CAP_VID_MODE);
	if (!master || !is_vid_mode || !sde_connector_get_qsync_mode(master->connector))
		return -ENODATA;

	if (!master->hw_intf->ops.get_avr_status[disp_op])
		return IS_DISP_OP_HFI(disp_op) ? 0 : -EOPNOTSUPP;

	return master->hw_intf->ops.get_avr_status[disp_op](master->hw_intf);
}

int sde_encoder_helper_reset_mixers(struct sde_encoder_phys *phys_enc,
		struct drm_framebuffer *fb)
{
	struct drm_encoder *drm_enc;
	struct sde_hw_mixer_cfg mixer;
	struct sde_rm_hw_iter lm_iter;
	bool lm_valid = false;
	enum msm_disp_op disp_op;

	if (!phys_enc || !phys_enc->parent) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	drm_enc = phys_enc->parent;
	memset(&mixer, 0, sizeof(mixer));

	/* reset associated CTL/LMs */
	if (phys_enc->hw_ctl->ops.clear_all_blendstages[disp_op])
		phys_enc->hw_ctl->ops.clear_all_blendstages[disp_op](phys_enc->hw_ctl);

	sde_rm_init_hw_iter(&lm_iter, drm_enc->base.id, SDE_HW_BLK_LM);
	while (sde_rm_get_hw(&phys_enc->sde_kms->rm, &lm_iter)) {
		struct sde_hw_mixer *hw_lm = to_sde_hw_mixer(lm_iter.hw);

		if (!hw_lm)
			continue;

		/* need to flush LM to remove it */
		if (phys_enc->hw_ctl->ops.update_bitmask_mixer[disp_op])
			phys_enc->hw_ctl->ops.update_bitmask_mixer[disp_op](
					phys_enc->hw_ctl,
					hw_lm->idx, 1);

		if (fb) {
			/* assume a single LM if targeting a frame buffer */
			if (lm_valid)
				continue;

			mixer.out_height = fb->height;
			mixer.out_width = fb->width;

			if (hw_lm->ops.setup_mixer_out[disp_op])
				hw_lm->ops.setup_mixer_out[disp_op](hw_lm, &mixer);
		}

		lm_valid = true;

		/* only enable border color on LM */
		if (phys_enc->hw_ctl->ops.setup_blendstage[disp_op])
			phys_enc->hw_ctl->ops.setup_blendstage[disp_op](
				phys_enc->hw_ctl, hw_lm->idx, NULL, false);

		if (hw_lm->ops.clear_all_blendstages[disp_op])
			hw_lm->ops.clear_all_blendstages[disp_op](hw_lm);

		if (phys_enc->hw_ctl->ops.set_active_lms[disp_op])
			phys_enc->hw_ctl->ops.set_active_lms[disp_op](phys_enc->hw_ctl, NULL);

		if (phys_enc->hw_ctl && phys_enc->hw_ctl->ops.set_active_fetch_pipes[disp_op])
			phys_enc->hw_ctl->ops.set_active_fetch_pipes[disp_op](phys_enc->hw_ctl,
				NULL);

		if (phys_enc->hw_ctl && phys_enc->hw_ctl->ops.set_active_pipes[disp_op])
			phys_enc->hw_ctl->ops.set_active_pipes[disp_op](phys_enc->hw_ctl, NULL);
	}

	if (!lm_valid) {
		SDE_ERROR_ENC(to_sde_encoder_virt(drm_enc), "lm not found\n");
		return -EFAULT;
	}
	return 0;
}

void sde_encoder_helper_hw_fence_sw_override(struct sde_encoder_phys *phys_enc,
		struct sde_hw_ctl *ctl)
{
	enum msm_disp_op disp_op = sde_encoder_get_disp_op(phys_enc->parent);

	if (!ctl || !ctl->ops.hw_fence_trigger_sw_override[disp_op])
		return;

	SDE_EVT32(DRMID(phys_enc->parent), ctl->idx, ctl->ops.get_hw_fence_status[disp_op] ?
		ctl->ops.get_hw_fence_status[disp_op](ctl) : SDE_EVTLOG_ERROR);
	sde_encoder_helper_reset_mixers(phys_enc, NULL);
	ctl->ops.hw_fence_trigger_sw_override[disp_op](ctl);
}

int sde_encoder_update_periph_flush(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys;
	int i;
	struct sde_hw_ctl *ctl;
	enum msm_disp_op disp_op;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}
	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];

		if (!test_bit(SDE_INTF_PERIPHERAL_FLUSH, &phys->hw_intf->cap->features))
			return -EOPNOTSUPP;

		if (phys && phys->hw_ctl) {
			ctl = phys->hw_ctl;
			if (ctl->ops.update_bitmask[disp_op]) {
				ctl->ops.update_bitmask[disp_op](ctl, SDE_HW_FLUSH_PERIPH,
					phys->hw_intf->idx, 1);
				SDE_EVT32(phys->hw_intf->idx);
			}
		}
	}

	return 0;
}

int sde_encoder_prepare_commit(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys;
	int i, rc = 0, ret = 0;
	struct sde_hw_ctl *ctl;
	enum msm_disp_op disp_op;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}
	disp_op = sde_encoder_get_disp_op(drm_enc);
	sde_enc = to_sde_encoder_virt(drm_enc);

	/* update the qsync and vrr parameters for the current frame */
	if (sde_enc->cur_master) {
		sde_connector_set_qsync_params(sde_enc->cur_master->connector);
		sde_connector_set_vrr_params(sde_enc->cur_master->connector);
		sde_encoder_vhm_wakelock(sde_enc, true);
	}

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];
		if (phys && phys->ops.prepare_commit)
			phys->ops.prepare_commit(phys);

		if (phys && phys->enable_state == SDE_ENC_ERR_NEEDS_HW_RESET)
			ret = -ETIMEDOUT;

		if (phys && phys->hw_ctl) {
			ctl = phys->hw_ctl;
			/*
			 * avoid clearing the pending flush during the first
			 * frame update after idle power collpase as the
			 * restore path would have updated the pending flush
			 */
			if (!sde_enc->idle_pc_restore &&
					ctl->ops.clear_pending_flush[disp_op])
				ctl->ops.clear_pending_flush[disp_op](ctl);
		}
	}

	if (sde_enc->cur_master && sde_enc->cur_master->connector) {
		rc = sde_connector_prepare_commit(
				  sde_enc->cur_master->connector);
		if (rc)
			SDE_ERROR_ENC(sde_enc,
				      "prepare commit failed conn %d rc %d\n",
				      sde_enc->cur_master->connector->base.id,
				      rc);
	}

	return ret;
}

void sde_encoder_helper_setup_misr(struct sde_encoder_phys *phys_enc,
						bool enable, u32 frame_count)
{
	enum msm_disp_op disp_op;
	if (!phys_enc)
		return;

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	if (phys_enc->hw_intf && phys_enc->hw_intf->ops.setup_misr[disp_op])
		phys_enc->hw_intf->ops.setup_misr[disp_op](phys_enc->hw_intf,
				enable, frame_count);
}

int sde_encoder_helper_collect_misr(struct sde_encoder_phys *phys_enc,
		bool nonblock, u32 *misr_value)
{
	enum msm_disp_op disp_op;
	if (!phys_enc)
		return -EINVAL;

	disp_op = sde_encoder_get_disp_op(phys_enc->parent);
	return phys_enc->hw_intf && phys_enc->hw_intf->ops.collect_misr[disp_op] ?
			phys_enc->hw_intf->ops.collect_misr[disp_op](phys_enc->hw_intf,
			nonblock, misr_value) : -ENOTSUPP;
}

int sde_encoder_helper_inc_pending(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	unsigned long lock_flags;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);

	spin_lock_irqsave(&sde_enc->enc_spinlock, lock_flags);
	atomic_inc(&sde_enc->pending_commit_cnt);
	spin_unlock_irqrestore(&sde_enc->enc_spinlock, lock_flags);

	return atomic_read(&sde_enc->pending_commit_cnt);
}

void sde_encoder_helper_reset_pending(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys_enc;
	unsigned long lock_flags;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);

	spin_lock_irqsave(&sde_enc->enc_spinlock, lock_flags);

	/* clear all three: commit gates COMMIT_DONE, release gates TX_COMPLETE */
	SDE_EVT32(DRMID(drm_enc), atomic_read(&sde_enc->pending_commit_cnt));
	atomic_set(&sde_enc->pending_commit_cnt, 0);

	phys_enc = sde_enc->cur_master;
	if (phys_enc) {
		SDE_EVT32(DRMID(drm_enc),
			atomic_read(&phys_enc->pending_retire_fence_cnt),
			atomic_read(&phys_enc->pending_release_fence_cnt));
		atomic_set(&phys_enc->pending_retire_fence_cnt, 0);
		atomic_set(&phys_enc->pending_release_fence_cnt, 0);
	}

	spin_unlock_irqrestore(&sde_enc->enc_spinlock, lock_flags);
}

#if IS_ENABLED(CONFIG_DEBUG_FS)
static int _sde_encoder_status_show(struct seq_file *s, void *data)
{
	struct sde_encoder_virt *sde_enc;
	enum msm_disp_op disp_op;
	int i, rc = 0;

	if (!s || !s->private)
		return -EINVAL;

	sde_enc = s->private;

	mutex_lock(&sde_enc->enc_lock);
	disp_op = sde_encoder_get_disp_op(&sde_enc->base);
	if (sde_enc->hal_ops.debugfs_dump_status[disp_op]) {
		rc = sde_enc->hal_ops.debugfs_dump_status[disp_op](sde_enc, s);
		if (rc)
			SDE_DEBUG_ENC(sde_enc,
				"failed to dump debugfs status with error:%d\n", rc);
		mutex_unlock(&sde_enc->enc_lock);
		return rc;
	}

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (!phys)
			continue;

		seq_printf(s, "intf:%d    vsync:%8d     underrun:%8d    ",
				phys->intf_idx - INTF_0,
				atomic_read(&phys->vsync_cnt),
				atomic_read(&phys->underrun_cnt));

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
	}
	mutex_unlock(&sde_enc->enc_lock);

	return 0;
}

static int _sde_encoder_debugfs_status_open(struct inode *inode,
		struct file *file)
{
	return single_open(file, _sde_encoder_status_show, inode->i_private);
}

static ssize_t _sde_encoder_arp_sim_mode_write(struct file *file,
		const char __user *user_buf, size_t count, loff_t *ppos)
{
	struct sde_encoder_virt *sde_enc;
	char buf[MISR_BUFF_SIZE + 1];
	size_t buff_copy;
	u32 sim_mode = 0;

	if (!file || !file->private_data)
		return -EINVAL;

	sde_enc = file->private_data;
	if (!sde_enc)
		return -EINVAL;

	buff_copy = min_t(size_t, count, MISR_BUFF_SIZE);
	if (copy_from_user(buf, user_buf, buff_copy))
		return -EINVAL;

	buf[buff_copy] = 0; /* end of string */

	if (kstrtouint(buf, 0, &sim_mode))
		return -EFAULT;

	sde_enc->vrr_info.sim_arp_panel_mode.mode = sim_mode;
	if (sde_enc->vrr_info.sim_arp_panel_mode.mode >= ARP_SIM_MODE_MAX)
		return -EFAULT;

	if (sde_enc->vrr_info.sim_arp_panel_mode.mode == ARP_SIM_FIXED)
		sde_enc->vrr_info.debugfs_arp_te_in_ms =
			sde_enc->vrr_info.sim_arp_panel_mode.arp_te_time_in_ms;

	return count;
}

static ssize_t _sde_encoder_parse_freq_step_table(struct sde_encoder_virt *sde_enc)
{
	u32 length = 0;
	u32 count = 0;
	u32 *freq_pattern_arr32;
	u32 len = 0;
	u32 k = 0;
	int i, j;
	struct msm_debugfs_freq_pattern *freq_pattern;

	for (i = 0; i < MAX_FREQ_SEQ_SIZE; i++) {
		if (sde_enc->vrr_info.debugfs_freq_array[i] == 0)
			break;
		length++;
	}

	count = length / 2;
	if (!sde_enc->vrr_info.debugfs_freq_pattern) {
		freq_pattern = kcalloc(count, sizeof(*freq_pattern), GFP_KERNEL);

		if (!freq_pattern) {
			SDE_ERROR("failed to allocate freq_pattern memory\n");
			return -ENOMEM;
		}
		sde_enc->vrr_info.debugfs_freq_pattern = freq_pattern;
	} else {
		freq_pattern = sde_enc->vrr_info.debugfs_freq_pattern;
	}

	sde_enc->mode_info.freq_step_list->count = count;
	for (i = 0; i < length; i += 2) {
		freq_pattern->frame_interval = sde_enc->vrr_info.debugfs_freq_array[i];
		freq_pattern->num_freq_steps = sde_enc->vrr_info.debugfs_freq_array[i+1];
		len += freq_pattern->num_freq_steps;
		freq_pattern++;
	}

	if (!sde_enc->vrr_info.debugfs_freq_pattern->freq_stepping_seq) {
		freq_pattern_arr32 = kcalloc(len, sizeof(u32), GFP_KERNEL);
		if (!freq_pattern_arr32) {
			kfree(freq_pattern);
			sde_enc->vrr_info.debugfs_freq_pattern = NULL;
			SDE_ERROR("failed to allocate memory\n");
			return -ENOMEM;
		}
	} else {
		freq_pattern_arr32 =
		 sde_enc->vrr_info.debugfs_freq_pattern->freq_stepping_seq;
	}

	freq_pattern = sde_enc->vrr_info.debugfs_freq_pattern;
	for (i = 0; i < count; i++) {
		for (j = 0; j < freq_pattern[i].num_freq_steps; j++) {
			freq_pattern_arr32[k] = freq_pattern[i].frame_interval;
			k++;
		}
	}

	sde_enc->vrr_info.debugfs_freq_pattern->freq_stepping_seq = freq_pattern_arr32;
	sde_enc->vrr_info.debugfs_freq_pattern->index = 0;
	sde_enc->vrr_info.debugfs_freq_pattern->length = len;

	return 0;
}

static ssize_t _sde_encoder_arp_freq_steps_write(struct file *file,
		const char __user *user_buf, size_t count, loff_t *ppos)
{
	struct sde_encoder_virt *sde_enc;
	static u32 freq_patterrn_arr32[MAX_FREQ_SEQ_SIZE];
	char buf[MISR_BUFF_SIZE + 1];
	size_t buff_copy = 0;
	int rc = 0;

	buff_copy = min_t(size_t, count, SZ_512);

	if (!file || !file->private_data)
		return -EINVAL;

	sde_enc = file->private_data;
	if (!sde_enc)
		return -EINVAL;

	if (copy_from_user(buf, user_buf, buff_copy))
		return -EINVAL;

	buf[buff_copy] = 0; /* end of string */
	if (sscanf(buf, "%u %u %u %u %u",
		&freq_patterrn_arr32[0],
		&freq_patterrn_arr32[1],
		&freq_patterrn_arr32[2],
		&freq_patterrn_arr32[3],
		&freq_patterrn_arr32[4]) > MAX_FREQ_SEQ_SIZE) {
		pr_err("Frequency pattern exceeding count\n");
		rc = -EFAULT;
		goto out;
	}
	sde_enc->vrr_info.debugfs_freq_array = freq_patterrn_arr32;
	rc = _sde_encoder_parse_freq_step_table(sde_enc);
	return count;
out:
	return rc;
}

static ssize_t _sde_encoder_misr_setup(struct file *file,
		const char __user *user_buf, size_t count, loff_t *ppos)
{
	struct sde_encoder_virt *sde_enc;
	char buf[MISR_BUFF_SIZE + 1];
	size_t buff_copy;
	u32 frame_count, enable;
	struct sde_kms *sde_kms = NULL;
	struct drm_encoder *drm_enc;

	if (!file || !file->private_data)
		return -EINVAL;

	sde_enc = file->private_data;
	if (!sde_enc)
		return -EINVAL;

	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms)
		return -EINVAL;

	drm_enc = &sde_enc->base;

	if (sde_kms_is_secure_session_inprogress(sde_kms)) {
		SDE_DEBUG_ENC(sde_enc, "misr enable/disable not allowed\n");
		return -ENOTSUPP;
	}

	buff_copy = min_t(size_t, count, MISR_BUFF_SIZE);
	if (copy_from_user(buf, user_buf, buff_copy))
		return -EINVAL;

	buf[buff_copy] = 0; /* end of string */

	if (sscanf(buf, "%u %u", &enable, &frame_count) != 2)
		return -EINVAL;

	atomic_set(&sde_enc->misr_enable, enable);
	sde_enc->misr_reconfigure = true;
	sde_enc->misr_frame_count = frame_count;

	return count;
}

static ssize_t _sde_encoder_arp_sim_mode_read(struct file *file,
		char __user *user_buff, size_t count, loff_t *ppos)
{
	struct sde_encoder_virt *sde_enc;
	int len = 0;
	char buf[MISR_BUFF_SIZE + 1] = {'\0'};

	if (*ppos)
		return 0;

	if (!file || !file->private_data)
		return -EINVAL;

	sde_enc = file->private_data;
	len = scnprintf(buf, sizeof(buf),
				"mode %d arp_te_time_in_ms %u\n",
				sde_enc->vrr_info.sim_arp_panel_mode.mode,
				sde_enc->vrr_info.sim_arp_panel_mode.arp_te_time_in_ms);

	if (len < 0 || len >= sizeof(buf))
		return 0;

	if ((count < sizeof(buf)) || copy_to_user(user_buff, buf, len))
		return -EFAULT;

	*ppos += len;   /* increase offset */

	return len;
}

static ssize_t _sde_encoder_arp_freq_steps_read(struct file *file,
		char __user *user_buff, size_t count, loff_t *ppos)
{
	struct sde_encoder_virt *sde_enc;
	int len = 0;
	char buf[MAX_FREQ_SEQ_SIZE * sizeof(u32)  + 1] = {'\0'};

	if (*ppos)
		return 0;

	if (!file || !file->private_data)
		return -EINVAL;

	sde_enc = file->private_data;

	if (!sde_enc->vrr_info.debugfs_freq_array)
		return -EINVAL;

	len = scnprintf(buf, sizeof(buf),
				"%u %u %u %u %u\n",
				sde_enc->vrr_info.debugfs_freq_array[0],
				sde_enc->vrr_info.debugfs_freq_array[1],
				sde_enc->vrr_info.debugfs_freq_array[2],
				sde_enc->vrr_info.debugfs_freq_array[3],
				sde_enc->vrr_info.debugfs_freq_array[4]);

	if (len < 0 || len >= sizeof(buf))
		return 0;

	if ((count < sizeof(buf)) || copy_to_user(user_buff, buf, len))
		return -EFAULT;

	*ppos += len;   /* increase offset */
	return len;
}

static ssize_t _sde_encoder_misr_read(struct file *file,
		char __user *user_buff, size_t count, loff_t *ppos)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_kms *sde_kms = NULL;
	struct drm_encoder *drm_enc;
	int i = 0, len = 0;
	char buf[MISR_BUFF_SIZE + 1] = {'\0'};
	int rc;
	enum msm_disp_op disp_op;
	int ret = 0;
	bool pm_enabled = false;

	if (*ppos)
		return 0;

	if (!file || !file->private_data)
		return -EINVAL;

	sde_enc = file->private_data;
	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms)
		return -EINVAL;

	if (sde_kms_is_secure_session_inprogress(sde_kms)) {
		SDE_DEBUG_ENC(sde_enc, "misr read not allowed\n");
		return -ENOTSUPP;
	}
	drm_enc = &sde_enc->base;

	disp_op = sde_encoder_get_disp_op(drm_enc);

	if (!atomic_read(&sde_enc->misr_enable)) {
		len += scnprintf(buf + len, MISR_BUFF_SIZE - len,
				"disabled\n");
		goto buff_check;
	}

	rc = pm_runtime_resume_and_get(drm_enc->dev->dev);
	if (rc < 0) {
		SDE_ERROR("failed to enable power resource %d\n", rc);
		SDE_EVT32(rc, SDE_EVTLOG_ERROR);
		return rc;
	}
	pm_enabled = true;

	if (sde_enc->hal_ops.debugfs_misr_read[disp_op]) {
		ret = sde_enc->hal_ops.debugfs_misr_read[disp_op](
				sde_enc);
		if (ret) {
			SDE_ERROR("debugfs_misr_read failed, rc: %d\n", rc);
			len += scnprintf(buf + len, MISR_BUFF_SIZE - len, "invalid\n");
		} else {
			for (i = 0; i < sde_enc->misr_vals.count; i++) {
				len += scnprintf(buf + len, MISR_BUFF_SIZE - len,
						"Intf idx:%d\n", i);
				len += scnprintf(buf + len, MISR_BUFF_SIZE - len, "0x%x\n",
						sde_enc->misr_vals.misr_values[i]);
			}
		}
		goto buff_check;
	}

	sde_vm_lock(sde_kms);
	if (!sde_vm_owns_hw(sde_kms)) {
		SDE_DEBUG("op not supported due to HW unavailablity\n");
		rc = -EOPNOTSUPP;
		sde_vm_unlock(sde_kms);
		goto end;
	}

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];
		u32 misr_value = 0;

		if (!phys || !phys->ops.collect_misr) {
			len += scnprintf(buf + len, MISR_BUFF_SIZE - len,
					"invalid\n");
			SDE_ERROR_ENC(sde_enc, "invalid misr ops\n");
			continue;
		}

		rc = phys->ops.collect_misr(phys, false, &misr_value);
		if (rc) {
			len += scnprintf(buf + len, MISR_BUFF_SIZE - len,
					"invalid\n");
			SDE_ERROR_ENC(sde_enc, "failed to collect misr %d\n",
					rc);
			continue;
		} else {
			len += scnprintf(buf + len, MISR_BUFF_SIZE - len,
					"Intf idx:%d\n",
					phys->intf_idx - INTF_0);
			len += scnprintf(buf + len, MISR_BUFF_SIZE - len,
					"0x%x\n", misr_value);
		}
	}
	sde_vm_unlock(sde_kms);

buff_check:
	if (count <= len) {
		len = 0;
		goto end;
	}

	if (copy_to_user(user_buff, buf, len)) {
		len = -EFAULT;
		goto end;
	}

	*ppos += len;   /* increase offset */

end:
	if (pm_enabled)
		pm_runtime_put_sync(drm_enc->dev->dev);
	return len;
}

static int _sde_encoder_init_debugfs(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_kms *sde_kms;
	int i;

	static const struct file_operations debugfs_status_fops = {
		.open =		_sde_encoder_debugfs_status_open,
		.read =		seq_read,
		.llseek =	seq_lseek,
		.release =	single_release,
	};

	static const struct file_operations sde_arp_sim_mode_fops = {
		.open = simple_open,
		.read = _sde_encoder_arp_sim_mode_read,
		.write = _sde_encoder_arp_sim_mode_write,
	};

	static const struct file_operations debugfs_arp_freq_steps_fops = {
			.open = simple_open,
			.read = _sde_encoder_arp_freq_steps_read,
			.write = _sde_encoder_arp_freq_steps_write,
	};

	static const struct file_operations debugfs_misr_fops = {
		.open = simple_open,
		.read = _sde_encoder_misr_read,
		.write = _sde_encoder_misr_setup,
	};

	char name[SDE_NAME_SIZE];

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);
	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms) {
		SDE_ERROR("invalid sde_kms\n");
		return -EINVAL;
	}

	snprintf(name, SDE_NAME_SIZE, "encoder%u", drm_enc->base.id);

	/* create overall sub-directory for the encoder */
	sde_enc->debugfs_root = debugfs_create_dir(name,
			drm_enc->dev->primary->debugfs_root);
	if (!sde_enc->debugfs_root)
		return -ENOMEM;

	/* don't error check these */
	debugfs_create_file("status", 0400,
		sde_enc->debugfs_root, sde_enc, &debugfs_status_fops);

	debugfs_create_file("sim_arp_panel_mode", 0600,
		sde_enc->debugfs_root, sde_enc, &sde_arp_sim_mode_fops);

	debugfs_create_u32("arp_te_time_in_ms", 0600, sde_enc->debugfs_root,
		&sde_enc->vrr_info.sim_arp_panel_mode.arp_te_time_in_ms);

	debugfs_create_file("arp_freq_steps", 0600, sde_enc->debugfs_root,
			sde_enc, &debugfs_arp_freq_steps_fops);

	debugfs_create_file("misr_data", 0600,
		sde_enc->debugfs_root, sde_enc, &debugfs_misr_fops);

	debugfs_create_bool("idle_power_collapse", 0600, sde_enc->debugfs_root,
			&sde_enc->idle_pc_enabled);

	debugfs_create_u32("frame_trigger_mode", 0400, sde_enc->debugfs_root,
			&sde_enc->frame_trigger_mode);

	debugfs_create_x32("dynamic_irqs_config", 0600, sde_enc->debugfs_root,
			(u32 *)&sde_enc->dynamic_irqs_config);

	for (i = 0; i < sde_enc->num_phys_encs; i++)
		if (sde_enc->phys_encs[i] &&
				sde_enc->phys_encs[i]->ops.late_register)
			sde_enc->phys_encs[i]->ops.late_register(
					sde_enc->phys_encs[i],
					sde_enc->debugfs_root);

	return 0;
}

static void _sde_encoder_destroy_debugfs(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;

	if (!drm_enc)
		return;

	sde_enc = to_sde_encoder_virt(drm_enc);
	debugfs_remove_recursive(sde_enc->debugfs_root);
}
#else
static int _sde_encoder_init_debugfs(struct drm_encoder *drm_enc)
{
	return 0;
}

static void _sde_encoder_destroy_debugfs(struct drm_encoder *drm_enc)
{
}
#endif /* CONFIG_DEBUG_FS */

static int sde_encoder_late_register(struct drm_encoder *encoder)
{
	return _sde_encoder_init_debugfs(encoder);
}

static void sde_encoder_early_unregister(struct drm_encoder *encoder)
{
	_sde_encoder_destroy_debugfs(encoder);
}

static int sde_encoder_virt_add_phys_encs(
		struct msm_display_info *disp_info,
		struct sde_encoder_virt *sde_enc,
		struct sde_enc_phys_init_params *params)
{
	struct sde_encoder_phys *enc = NULL;
	u32 display_caps = disp_info->capabilities;

	SDE_DEBUG_ENC(sde_enc, "\n");

	/*
	 * We may create up to NUM_PHYS_ENCODER_TYPES physical encoder types
	 * in this function, check up-front.
	 */
	if (sde_enc->num_phys_encs + NUM_PHYS_ENCODER_TYPES >=
			ARRAY_SIZE(sde_enc->phys_encs)) {
		SDE_ERROR_ENC(sde_enc, "too many physical encoders %d\n",
			  sde_enc->num_phys_encs);
		return -EINVAL;
	}

	if (display_caps & MSM_DISPLAY_LOOPBACK_MODE) {
		enc = sde_encoder_phys_vid_init(params, true);
		if (IS_ERR_OR_NULL(enc)) {
			SDE_ERROR_ENC(sde_enc, "failed to init lb enc %ld\n",
				PTR_ERR(enc));
			return !enc ? -EINVAL : PTR_ERR(enc);
		}

		sde_enc->phys_lb_encs[sde_enc->num_phys_encs] = enc;
	}

	if (display_caps & MSM_DISPLAY_CAP_VID_MODE) {
		enc = sde_encoder_phys_vid_init(params, false);

		if (IS_ERR_OR_NULL(enc)) {
			SDE_ERROR_ENC(sde_enc, "failed to init vid enc: %ld\n",
				PTR_ERR(enc));
			return !enc ? -EINVAL : PTR_ERR(enc);
		}

		sde_enc->phys_vid_encs[sde_enc->num_phys_encs] = enc;
	}

	if (display_caps & MSM_DISPLAY_CAP_CMD_MODE) {
		enc = sde_encoder_phys_cmd_init(params);

		if (IS_ERR_OR_NULL(enc)) {
			SDE_ERROR_ENC(sde_enc, "failed to init cmd enc: %ld\n",
				PTR_ERR(enc));
			return !enc ? -EINVAL : PTR_ERR(enc);
		}
		sde_enc->phys_cmd_encs[sde_enc->num_phys_encs] = enc;
	}

	if (disp_info->curr_panel_mode == MSM_DISPLAY_VIDEO_MODE)
		sde_enc->phys_encs[sde_enc->num_phys_encs] =
			sde_enc->phys_vid_encs[sde_enc->num_phys_encs];
	else if (disp_info->curr_panel_mode == MSM_DISPLAY_CMD_MODE)
		sde_enc->phys_encs[sde_enc->num_phys_encs] =
			sde_enc->phys_cmd_encs[sde_enc->num_phys_encs];
	else
		sde_enc->phys_encs[sde_enc->num_phys_encs] =
			sde_enc->phys_lb_encs[sde_enc->num_phys_encs];

	++sde_enc->num_phys_encs;

	return 0;
}

/**
 * sde_encoder_get_clones - Calculate the possible_clones for SDE encoder
 * @sde_enc:        DRM encoder pointer
 * Returns:         possible_clones mask
 */
uint32_t sde_encoder_get_clones(struct drm_encoder *drm_enc)
{
	struct drm_encoder *curr;
	int type = drm_enc->encoder_type;
	uint32_t clone_mask = drm_encoder_mask(drm_enc);

	/*
	 * Set writeback as possible clones of real-time DSI encoders and vice
	 * versa
	 *
	 * Writeback encoders can't be clones of each other and DSI
	 * encoders can't be clones of each other.
	 *
	 * TODO: Add DP encoders as valid possible clones for writeback encoders
	 * (and vice versa) once concurrent writeback has been validated for DP
	 */
	drm_for_each_encoder(curr, drm_enc->dev) {
		if ((type == DRM_MODE_ENCODER_VIRTUAL &&
				curr->encoder_type != DRM_MODE_ENCODER_VIRTUAL) ||
				(type != DRM_MODE_ENCODER_VIRTUAL &&
				curr->encoder_type == DRM_MODE_ENCODER_VIRTUAL))
			clone_mask |= drm_encoder_mask(curr);
	}

	return clone_mask;
}

static int sde_encoder_virt_add_phys_enc_wb(struct sde_encoder_virt *sde_enc,
		struct sde_enc_phys_init_params *params)
{
	struct sde_encoder_phys *enc = NULL;

	if (!sde_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	SDE_DEBUG_ENC(sde_enc, "\n");

	if (sde_enc->num_phys_encs + 1 >= ARRAY_SIZE(sde_enc->phys_encs)) {
		SDE_ERROR_ENC(sde_enc, "too many physical encoders %d\n",
			  sde_enc->num_phys_encs);
		return -EINVAL;
	}

	enc = sde_encoder_phys_wb_init(params);

	if (IS_ERR_OR_NULL(enc)) {
		SDE_ERROR_ENC(sde_enc, "failed to init wb enc: %ld\n",
			PTR_ERR(enc));
		return !enc ? -EINVAL : PTR_ERR(enc);
	}

	sde_enc->phys_encs[sde_enc->num_phys_encs] = enc;
	++sde_enc->num_phys_encs;

	return 0;
}

static int sde_encoder_setup_display(struct sde_encoder_virt *sde_enc,
				 struct sde_kms *sde_kms,
				 struct msm_display_info *disp_info,
				 int *drm_enc_mode)
{
	int ret = 0;
	int i = 0;
	enum sde_intf_type intf_type;
	struct sde_encoder_virt_ops parent_ops = {
		sde_encoder_vblank_callback,
		sde_encoder_empulse_callback,
		sde_encoder_underrun_callback,
		sde_encoder_frame_done_callback,
		_sde_encoder_get_qsync_fps_callback,
	};
	struct sde_enc_phys_init_params phys_params;
	bool is_lb_encoder = false;

	if (!sde_enc || !sde_kms) {
		SDE_ERROR("invalid arg(s), enc %d kms %d\n",
				!sde_enc, !sde_kms);
		return -EINVAL;
	}

	is_lb_encoder = disp_info->capabilities & MSM_DISPLAY_LOOPBACK_MODE;
	memset(&phys_params, 0, sizeof(phys_params));
	phys_params.sde_kms = sde_kms;
	phys_params.parent = &sde_enc->base;

	if (!is_lb_encoder)
		phys_params.parent_ops = parent_ops;

	phys_params.enc_spinlock = &sde_enc->enc_spinlock;
	phys_params.vblank_ctl_lock = &sde_enc->vblank_ctl_lock;
	atomic_set(&sde_enc->vsync_cnt, 0);

	SDE_DEBUG("\n");

	if (disp_info->intf_type == DRM_MODE_CONNECTOR_DSI) {
		*drm_enc_mode = DRM_MODE_ENCODER_DSI;
		intf_type = INTF_DSI;
	} else if (disp_info->intf_type == DRM_MODE_CONNECTOR_eDP) {
		*drm_enc_mode = DRM_MODE_ENCODER_TMDS;
		intf_type = INTF_DP;
	} else if (disp_info->intf_type == DRM_MODE_CONNECTOR_HDMIA) {
		*drm_enc_mode = DRM_MODE_ENCODER_TMDS;
		intf_type = INTF_HDMI;
	} else if (disp_info->intf_type == DRM_MODE_CONNECTOR_DisplayPort) {
		if (disp_info->capabilities & MSM_DISPLAY_CAP_MST_MODE)
			*drm_enc_mode = DRM_MODE_ENCODER_DPMST;
		else
			*drm_enc_mode = DRM_MODE_ENCODER_TMDS;
		intf_type = INTF_DP;
	} else if (disp_info->intf_type == DRM_MODE_CONNECTOR_VIRTUAL) {
		*drm_enc_mode = DRM_MODE_ENCODER_VIRTUAL;
		intf_type = is_lb_encoder ? INTF_LB : INTF_WB;
	} else {
		SDE_ERROR_ENC(sde_enc, "unsupported display interface type\n");
		return -EINVAL;
	}

	WARN_ON(disp_info->num_of_h_tiles < 1);

	sde_enc->display_num_of_h_tiles = disp_info->num_of_h_tiles;
	sde_enc->te_source = disp_info->te_source;

	SDE_DEBUG("dsi_info->num_of_h_tiles %d\n", disp_info->num_of_h_tiles);

	if (!is_lb_encoder) {
		sde_enc->idle_pc_enabled = test_bit(SDE_FEATURE_IDLE_PC,
						sde_kms->catalog->features);
		if (test_bit(SDE_MDP_DUAL_DPU_SYNC, &sde_kms->catalog->mdp[0].features))
			sde_enc->dpu_ctl_op_sync = disp_info->ctl_op_sync;
		sde_enc->input_event_enabled = test_bit(SDE_FEATURE_TOUCH_WAKEUP,
						sde_kms->catalog->features);
	}

	sde_enc->ctl_done_supported = test_bit(SDE_FEATURE_CTL_DONE,
						sde_kms->catalog->features);

	mutex_lock(&sde_enc->enc_lock);
	for (i = 0; i < disp_info->num_of_h_tiles && !ret; i++) {
		/*
		 * Left-most tile is at index 0, content is controller id
		 * h_tile_instance_ids[2] = {0, 1}; DSI0 = left, DSI1 = right
		 * h_tile_instance_ids[2] = {1, 0}; DSI1 = left, DSI0 = right
		 * If Dual DPU sync is enabled, roles are decided from ctl_op_sync
		 * and is_master populated from dsi driver.
		 */
		u32 controller_id = disp_info->h_tile_instance[i];

		if (disp_info->num_of_h_tiles > 1) {
			if (i == 0 && sde_enc->dpu_ctl_op_sync && !disp_info->is_master)
				phys_params.split_role = DPU_SLAVE_ENC_ROLE_MASTER;
			else if (i == 0)
				phys_params.split_role = DPU_MASTER_ENC_ROLE_MASTER;
			else
				phys_params.split_role = ENC_ROLE_SLAVE;
		} else if (sde_enc->dpu_ctl_op_sync) {
			phys_params.split_role = disp_info->is_master ? DPU_MASTER_ENC_ROLE_MASTER
					: DPU_SLAVE_ENC_ROLE_MASTER;
		} else {
			phys_params.split_role = ENC_ROLE_SOLO;
		}

		SDE_DEBUG("h_tile_instance %d = %d, split_role %d\n",
				i, controller_id, phys_params.split_role);

		if (sde_enc->ops.phys_init) {
			struct sde_encoder_phys *enc;

			enc = sde_enc->ops.phys_init(intf_type, controller_id, &phys_params);

			if (enc) {
				sde_enc->phys_encs[sde_enc->num_phys_encs] = enc;
				++sde_enc->num_phys_encs;
			} else {
				SDE_ERROR_ENC(sde_enc, "failed to add phys encs\n");
			}
			continue;
		}

		if (intf_type == INTF_LB) {
			phys_params.intf_idx = INTF_MAX;
			phys_params.wb_idx = WB_MAX;
		} else if (intf_type == INTF_WB) {
			phys_params.intf_idx = INTF_MAX;
			phys_params.wb_idx = sde_encoder_get_wb(
					sde_kms->catalog,
					intf_type, controller_id);
			if (phys_params.wb_idx == WB_MAX) {
				SDE_ERROR_ENC(sde_enc,
					"could not get wb: type %d, id %d\n",
					intf_type, controller_id);
				ret = -EINVAL;
			}
		} else {
			phys_params.wb_idx = WB_MAX;
			phys_params.intf_idx = sde_encoder_get_intf(
					sde_kms->catalog, intf_type,
					controller_id);
			if (phys_params.intf_idx == INTF_MAX) {
				SDE_ERROR_ENC(sde_enc,
					"could not get wb: type %d, id %d\n",
					intf_type, controller_id);
				ret = -EINVAL;
			}
		}

		if (!ret) {
			if (intf_type == INTF_WB)
				ret = sde_encoder_virt_add_phys_enc_wb(sde_enc,
						&phys_params);
			else
				ret = sde_encoder_virt_add_phys_encs(
						disp_info,
						sde_enc,
						&phys_params);
			if (ret)
				SDE_ERROR_ENC(sde_enc,
						"failed to add phys encs\n");
		}
	}

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *vid_phys = sde_enc->phys_vid_encs[i];
		struct sde_encoder_phys *cmd_phys = sde_enc->phys_cmd_encs[i];

		if (vid_phys) {
			atomic_set(&vid_phys->vsync_cnt, 0);
			atomic_set(&vid_phys->underrun_cnt, 0);
		}

		if (cmd_phys) {
			atomic_set(&cmd_phys->vsync_cnt, 0);
			atomic_set(&cmd_phys->underrun_cnt, 0);
		}

	}
	mutex_unlock(&sde_enc->enc_lock);

	return ret;
}

void sde_encoder_phys_cancel_backlight_timer(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys_enc;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc || !sde_enc->cur_master)
		return;
	phys_enc = sde_enc->cur_master;

	if (ktime_compare(hrtimer_get_expires(&phys_enc->sde_vrr_cfg.backlight_timer),
			ktime_get()) > 0)
		hrtimer_cancel(&phys_enc->sde_vrr_cfg.backlight_timer);
}

enum hrtimer_restart sde_encoder_phys_backlight_timer_cb(struct hrtimer *timer)
{
	struct sde_encoder_vrr_cfg *vrr_cfg;
	struct sde_encoder_phys *phys_enc;
	struct msm_drm_thread *event_thread = NULL, *disp_thread = NULL;
	struct msm_drm_private *priv = NULL;
	struct sde_encoder_virt *sde_enc = NULL;

	vrr_cfg = container_of(timer, struct sde_encoder_vrr_cfg, backlight_timer);
	phys_enc = container_of(vrr_cfg, struct sde_encoder_phys, sde_vrr_cfg);
	if (!phys_enc || !phys_enc->parent || !phys_enc->parent->dev
			|| !phys_enc->parent->dev->dev_private) {
		SDE_ERROR("invalid parameters\n");
		SDE_EVT32_IRQ(SDE_EVTLOG_FUNC_CASE1);
		return HRTIMER_NORESTART;
	}

	SDE_EVT32_IRQ(DRMID(phys_enc->parent));
	priv = phys_enc->parent->dev->dev_private;
	sde_enc = to_sde_encoder_virt(phys_enc->parent);
	if (!sde_enc->crtc || (sde_enc->crtc->index
			>= ARRAY_SIZE(priv->event_thread))) {
		pr_err("invalid cached CRTC: %d or crtc index: %d\n",
			sde_enc->crtc == NULL,
			sde_enc->crtc ? sde_enc->crtc->index : -EINVAL);
		return HRTIMER_NORESTART;
	}

	sde_encoder_rc_restart_delayed(sde_enc, SDE_ENC_RC_EVENT_KICKOFF);
	event_thread = &priv->event_thread[sde_enc->crtc->index];

	kthread_queue_work(&event_thread->worker,
				   &sde_enc->backlight_cmd_work);

	disp_thread = &priv->disp_thread[sde_enc->crtc->index];

	/* trigger self refresh if no frame scheduled */
	if (sde_enc->crtc && sde_crtc_no_frame_in_progress(sde_enc->crtc))
		kthread_mod_delayed_work(&disp_thread->worker,
				&sde_enc->backlight_sr_work, msecs_to_jiffies(1));
	return HRTIMER_NORESTART;
}

enum hrtimer_restart sde_encoder_phys_phys_self_refresh_helper(struct hrtimer *timer)
{
	struct sde_encoder_vrr_cfg *vrr_cfg = container_of(timer, struct sde_encoder_vrr_cfg,
		self_refresh_timer);
	struct sde_encoder_phys *phys_enc = container_of(vrr_cfg, struct sde_encoder_phys,
		sde_vrr_cfg);
	struct msm_drm_thread *disp_thread = NULL;
	struct msm_drm_private *priv = NULL;
	struct sde_encoder_virt *sde_enc = NULL;

	SDE_EVT32_IRQ(SDE_EVTLOG_FUNC_ENTRY);

	if (!phys_enc || !phys_enc->parent || !phys_enc->parent->dev
			|| !phys_enc->parent->dev->dev_private) {
		SDE_ERROR("invalid parameters\n");
		return HRTIMER_NORESTART;
	}

	priv = phys_enc->parent->dev->dev_private;
	sde_enc = to_sde_encoder_virt(phys_enc->parent);
	if (!sde_enc->crtc || (sde_enc->crtc->index
			>= ARRAY_SIZE(priv->disp_thread))) {
		SDE_DEBUG("invalid cached CRTC: %d or crtc index: %d\n",
			sde_enc->crtc == NULL,
			sde_enc->crtc ? sde_enc->crtc->index : -EINVAL);
		SDE_EVT32(SDE_EVTLOG_ERROR);
		return HRTIMER_NORESTART;
	}

	disp_thread = &priv->disp_thread[sde_enc->crtc->index];

	kthread_queue_work(&disp_thread->worker,
				   &sde_enc->self_refresh_work);

	return HRTIMER_NORESTART;
}

static const struct drm_encoder_helper_funcs sde_encoder_helper_funcs = {
	.mode_set = sde_encoder_virt_mode_set,
	.disable = sde_encoder_virt_disable,
	.enable = sde_encoder_virt_enable,
	.atomic_check = sde_encoder_virt_atomic_check,
};

static const struct drm_encoder_funcs sde_encoder_funcs = {
		.destroy = sde_encoder_destroy,
		.late_register = sde_encoder_late_register,
		.early_unregister = sde_encoder_early_unregister,
};

struct drm_encoder *sde_encoder_init(struct drm_device *dev, struct msm_display_info *disp_info,
		struct sde_cesta_client *cesta_client)
{
	return sde_encoder_init_with_ops(dev, disp_info, NULL, cesta_client);
}

struct drm_encoder *sde_encoder_init_with_ops(struct drm_device *dev,
		struct msm_display_info *disp_info, const struct sde_encoder_ops *ops,
		struct sde_cesta_client *cesta_client)
{
	struct msm_drm_private *priv = dev->dev_private;
	struct sde_kms *sde_kms = to_sde_kms(priv->kms);
	struct drm_encoder *drm_enc = NULL;
	struct sde_encoder_virt *sde_enc = NULL;
	int drm_enc_mode = DRM_MODE_ENCODER_NONE;
	char name[SDE_NAME_SIZE];
	int ret = 0, i, intf_index = INTF_MAX;
	struct sde_encoder_phys *phys = NULL;
	enum sde_rsc_client_type client_type;

	sde_enc = kzalloc(sizeof(*sde_enc), GFP_KERNEL);
	if (!sde_enc) {
		ret = -ENOMEM;
		goto fail;
	}

	if (IS_DISP_OP_HFI(priv->disp_op)) {
		ret = hfi_encoder_init(dev, sde_enc);
		if (ret)
			goto fail;
	}

	if (ops)
		sde_enc->ops = *ops;

	mutex_init(&sde_enc->enc_lock);
	mutex_init(&sde_enc->power_event_lock);
	ret = sde_encoder_setup_display(sde_enc, sde_kms, disp_info,
			&drm_enc_mode);
	if (ret)
		goto fail;

	sde_enc->cur_master = NULL;
	spin_lock_init(&sde_enc->enc_spinlock);
	mutex_init(&sde_enc->vblank_ctl_lock);
	for (i = 0; i < MAX_PHYS_ENCODERS_PER_VIRTUAL; i++)
		atomic_set(&sde_enc->frame_done_cnt[i], 0);
	drm_enc = &sde_enc->base;
	drm_encoder_init(dev, drm_enc, &sde_encoder_funcs, drm_enc_mode, NULL);
	drm_encoder_helper_add(drm_enc, &sde_encoder_helper_funcs);

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];
		if (!phys)
			continue;
		if (phys->ops.is_master && phys->ops.is_master(phys))
			intf_index = phys->intf_idx - INTF_0;
	}

	if (!sde_enc->ops.phys_init && !(disp_info->capabilities & MSM_DISPLAY_LOOPBACK_MODE)) {
		client_type = (disp_info->display_type == SDE_CONNECTOR_PRIMARY) ?
				SDE_RSC_PRIMARY_DISP_CLIENT : SDE_RSC_EXTERNAL_DISP_CLIENT;
		snprintf(name, SDE_NAME_SIZE, "rsc_enc%u", drm_enc->base.id);

		sde_enc->rsc_client = sde_rsc_client_create(DPUID(dev), name, client_type,
							    intf_index + 1);
		if (IS_ERR_OR_NULL(sde_enc->rsc_client)) {
			SDE_DEBUG("sde rsc client create failed :%ld\n",
				  PTR_ERR(sde_enc->rsc_client));
			sde_enc->rsc_client = NULL;
		}
	}

	if ((disp_info->capabilities & MSM_DISPLAY_CAP_CMD_MODE ||
			disp_info->vrr_caps.video_psr_support) && sde_enc->input_event_enabled) {
		ret = _sde_encoder_input_handler(sde_enc);
		if (ret)
			SDE_ERROR(
			"input handler registration failed, rc = %d\n", ret);
	}

	/* Keep posted start as default configuration in driver
	   if SBLUT is supported on target. Do not allow HAL to
	   override driver's default frame trigger mode.
	*/
	if(sde_kms->catalog->dma_cfg.reg_dma_blks[REG_DMA_TYPE_SB].valid)
		sde_enc->frame_trigger_mode = FRAME_DONE_WAIT_POSTED_START;

	mutex_init(&sde_enc->off_work_lock);
	mutex_init(&sde_enc->rc_lock);
	sde_enc->vblank_enabled = false;
	sde_enc->qdss_status = false;

	if (!(disp_info->capabilities & MSM_DISPLAY_LOOPBACK_MODE)) {
		kthread_init_delayed_work(&sde_enc->delayed_off_work,
				sde_encoder_off_work);
		kthread_init_work(&sde_enc->input_event_work,
			sde_encoder_input_event_work_handler);

		kthread_init_work(&sde_enc->early_wakeup_work,
			sde_encoder_early_wakeup_work_handler);

		kthread_init_work(&sde_enc->esd_trigger_work,
			sde_encoder_esd_trigger_work_handler);
	}

	kthread_init_work(&sde_enc->self_refresh_work,
			sde_encoder_handle_self_refresh);

	kthread_init_work(&sde_enc->backlight_cmd_work,
			sde_encoder_cmd_backlight_update);

	kthread_init_delayed_work(&sde_enc->backlight_sr_work,
			sde_encoder_cmd_backlight_sr_work_handler);

	memcpy(&sde_enc->disp_info, disp_info, sizeof(*disp_info));

	sde_enc->cesta_client = cesta_client;
	sde_enc->cesta_enable_frame = true;
	sde_enc->mode_switch = SDE_MODE_SWITCH_NONE;

	SDE_DEBUG_ENC(sde_enc, "created\n");

	return drm_enc;

fail:
	SDE_ERROR("failed to create encoder\n");
	if (drm_enc)
		sde_encoder_destroy(drm_enc);

	return ERR_PTR(ret);
}

u32 sde_encoder_phys_delay_dcs(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct msm_mode_info *mode_info;
	struct sde_encoder_phys *phys_enc;
	enum msm_disp_op disp_op;
	u32 linecount = 0xffff;
	u32 reserve_lines = VTOTAL_RESERVE_LINES;
	u32 fps, height;
	u32 line_time_us, delay_time, end_time, start_time;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!sde_enc || !sde_enc->cur_master)
		return 0;
	phys_enc = sde_enc->cur_master;
	mode_info = &sde_enc->mode_info;

	disp_op = sde_encoder_get_disp_op(drm_enc);

	fps = sde_encoder_get_fps(&sde_enc->base);
	if (!fps)
		return 0;

	height = mode_info->vtotal;
	if (phys_enc->hw_intf && phys_enc->hw_intf->ops.get_line_count[disp_op])
		linecount = phys_enc->hw_intf->ops.get_line_count[disp_op](phys_enc->hw_intf);

	SDE_EVT32(SDE_EVTLOG_FUNC_CASE1, linecount, fps);
	if (linecount <= 1 || linecount > (height - reserve_lines)) {
		SDE_EVT32(linecount, height);
		return 0;
	}

	line_time_us = DIV_ROUND_UP(USEC_PER_SEC, fps * height);
	delay_time = line_time_us * (height - reserve_lines - linecount);
	start_time = ktime_get();
	usleep_range(delay_time, delay_time + 100);
	end_time = ktime_get();

	if (phys_enc->hw_intf && phys_enc->hw_intf->ops.get_line_count[disp_op])
		linecount = phys_enc->hw_intf->ops.get_line_count[disp_op](phys_enc->hw_intf);
	SDE_EVT32(SDE_EVTLOG_FUNC_CASE2, linecount, height,
		ktime_sub(end_time, start_time), line_time_us);

	return delay_time;
}

int sde_encoder_wait_for_event(struct drm_encoder *drm_enc,
	enum msm_event_wait event)
{
	int (*fn_wait)(struct sde_encoder_phys *phys_enc) = NULL;
	struct sde_encoder_virt *sde_enc = NULL;
	int i, ret = 0, count = 0;
	char atrace_buf[32];
	enum msm_disp_op disp_op;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return -EINVAL;
	}
	sde_enc = to_sde_encoder_virt(drm_enc);
	SDE_DEBUG_ENC(sde_enc, "\n");

	disp_op = sde_encoder_get_disp_op(drm_enc);
	if (sde_enc->hal_ops.wait_for_event[disp_op]) {
		count = sde_enc->hal_ops.wait_for_event[disp_op](sde_enc, event);
		if (count <= 0) {
			ret = -ETIMEDOUT;
			SDE_ERROR("wait for event failure\n");
		}

		return ret;
	}

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		switch (event) {
		case MSM_ENC_COMMIT_DONE:
			fn_wait = phys->ops.wait_for_commit_done;
			break;
		case MSM_ENC_TX_COMPLETE:
			fn_wait = phys->ops.wait_for_tx_complete;
			break;
		case MSM_ENC_VBLANK:
			fn_wait = phys->ops.wait_for_vblank;
			break;
		case MSM_ENC_ACTIVE_REGION:
			fn_wait = phys->ops.wait_for_active;
			break;
		default:
			SDE_ERROR_ENC(sde_enc, "unknown wait event %d\n",
					event);
			return -EINVAL;
		}

		if (phys && fn_wait) {
			snprintf(atrace_buf, sizeof(atrace_buf),
				"wait_completion_event_%d", event);
			SDE_ATRACE_BEGIN(atrace_buf);
			ret = fn_wait(phys);
			SDE_ATRACE_END(atrace_buf);
			if (ret) {
				SDE_ERROR_ENC(sde_enc, "intf_type:%d, event:%d i:%d, failed:%d\n",
						sde_enc->disp_info.intf_type, event, i, ret);
				SDE_EVT32(DRMID(drm_enc), sde_enc->disp_info.intf_type, event,
						i, ret, SDE_EVTLOG_ERROR);
				return ret;
			}
		}
	}

	return ret;
}

void sde_encoder_helper_get_jitter_bounds_ns(u32 frame_rate,
		u32 jitter_num, u32 jitter_denom,
		ktime_t *l_bound, ktime_t *u_bound)
{
	ktime_t jitter_ns, frametime_ns;

	frametime_ns = (1 * 1000000000) / frame_rate;
	jitter_ns =  jitter_num * frametime_ns;
	do_div(jitter_ns, jitter_denom * 100);

	*l_bound = frametime_ns - jitter_ns;
	*u_bound = frametime_ns + jitter_ns;
}

u32 sde_encoder_get_fps(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;

	if (!drm_enc) {
		SDE_ERROR("invalid encoder\n");
		return 0;
	}

	sde_enc = to_sde_encoder_virt(drm_enc);

	return sde_enc->mode_info.frame_rate;
}

enum sde_intf_mode sde_encoder_get_intf_mode(struct drm_encoder *encoder)
{
	struct sde_encoder_virt *sde_enc = NULL;
	int i;

	if (!encoder) {
		SDE_ERROR("invalid encoder\n");
		return INTF_MODE_NONE;
	}
	sde_enc = to_sde_encoder_virt(encoder);

	if (sde_enc->cur_master)
		return sde_enc->cur_master->intf_mode;

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (phys)
			return phys->intf_mode;
	}

	return INTF_MODE_NONE;
}

u32 sde_encoder_get_frame_count(struct drm_encoder *encoder)
{
	struct sde_encoder_virt *sde_enc = NULL;
	struct sde_encoder_phys *phys;
	enum msm_disp_op disp_op;

	if (!encoder) {
		SDE_ERROR("invalid encoder\n");
		return 0;
	}

	sde_enc = to_sde_encoder_virt(encoder);

	disp_op = sde_encoder_get_disp_op(encoder);
	if (sde_enc->hal_ops.get_vblank_count[disp_op])
		return sde_enc->hal_ops.get_vblank_count[disp_op](sde_enc);

	phys = sde_enc->cur_master;
	if (sde_enc->disp_info.vrr_caps.vrr_support)
		return phys ? atomic_read(&phys->empulse_count) : 0;

	return atomic_read(&sde_enc->vsync_cnt);
}

bool sde_encoder_get_vblank_timestamp(struct drm_encoder *encoder,
		ktime_t *tvblank)
{
	struct sde_encoder_virt *sde_enc = NULL;
	struct sde_encoder_phys *phys;
	enum msm_disp_op disp_op;

	if (!encoder) {
		SDE_ERROR("invalid encoder\n");
		return false;
	}

	sde_enc = to_sde_encoder_virt(encoder);

	disp_op = sde_encoder_get_disp_op(encoder);
	if (sde_enc->hal_ops.get_vblank_timestamp[disp_op]) {
		*tvblank = sde_enc->hal_ops.get_vblank_timestamp[disp_op](sde_enc);
		return *tvblank ? true : false;
	}

	phys = sde_enc->cur_master;
	if (!phys)
		return false;

	*tvblank = phys->last_vsync_timestamp;

	return *tvblank ? true : false;
}

static void _sde_encoder_cache_hw_res_cont_splash(
		struct drm_encoder *encoder,
		struct sde_kms *sde_kms)
{
	int i, idx;
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys_enc;
	struct sde_rm_hw_iter dsc_iter, pp_iter, ctl_iter, intf_iter;

	sde_enc = to_sde_encoder_virt(encoder);

	sde_rm_init_hw_iter(&pp_iter, encoder->base.id, SDE_HW_BLK_PINGPONG);
	for (i = 0; i < MAX_CHANNELS_PER_ENC; i++) {
		sde_enc->hw_pp[i] = NULL;
		if (!sde_rm_get_hw(&sde_kms->rm, &pp_iter))
			break;
		sde_enc->hw_pp[i] = to_sde_hw_pingpong(pp_iter.hw);
	}

	sde_rm_init_hw_iter(&dsc_iter, encoder->base.id, SDE_HW_BLK_DSC);
	for (i = 0; i < MAX_CHANNELS_PER_ENC; i++) {
		sde_enc->hw_dsc[i] = NULL;
		if (!sde_rm_get_hw(&sde_kms->rm, &dsc_iter))
			break;
		sde_enc->hw_dsc[i] = to_sde_hw_dsc(dsc_iter.hw);
	}

	/*
	 * If we have multiple phys encoders with one controller, make
	 * sure to populate the controller pointer in both phys encoders.
	 */
	for (idx = 0; idx < sde_enc->num_phys_encs; idx++) {
		phys_enc = sde_enc->phys_encs[idx];
		phys_enc->hw_ctl = NULL;

		sde_rm_init_hw_iter(&ctl_iter, encoder->base.id,
				SDE_HW_BLK_CTL);
		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			if (sde_rm_get_hw(&sde_kms->rm, &ctl_iter)) {
				phys_enc->hw_ctl = to_sde_hw_ctl(ctl_iter.hw);
				pr_debug("HW CTL intf_idx:%d hw_ctl:[0x%pK]\n",
					phys_enc->intf_idx, phys_enc->hw_ctl);
			}
		}
	}

	sde_rm_init_hw_iter(&intf_iter, encoder->base.id, SDE_HW_BLK_INTF);
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		phys->hw_intf = NULL;
		if (!sde_rm_get_hw(&sde_kms->rm, &intf_iter))
			break;
		phys->hw_intf = to_sde_hw_intf(intf_iter.hw);
	}
}

/**
 * sde_encoder_update_caps_for_cont_splash - update encoder settings during
 *	device bootup when cont_splash is enabled
 * @drm_enc:	Pointer to drm encoder structure
 * @splash_display: Pointer to sde_splash_display corresponding to this encoder
 * @enable:	boolean indicates enable or displae state of splash
 * @Return:	true if successful in updating the encoder structure
 */
int sde_encoder_update_caps_for_cont_splash(struct drm_encoder *encoder,
		struct sde_splash_display *splash_display, bool enable)
{
	struct sde_encoder_virt *sde_enc;
	struct msm_drm_private *priv;
	struct sde_kms *sde_kms;
	struct drm_connector *conn = NULL;
	struct sde_connector *sde_conn = NULL;
	struct sde_connector_state *sde_conn_state = NULL;
	struct drm_display_mode *drm_mode = NULL;
	struct sde_encoder_phys *phys_enc;
	struct drm_bridge *bridge;
	int ret = 0, i;
	struct msm_sub_mode sub_mode;

	if (!encoder) {
		SDE_ERROR("invalid drm enc\n");
		return -EINVAL;
	}

	sde_enc = to_sde_encoder_virt(encoder);
	sde_kms = sde_encoder_get_kms(&sde_enc->base);
	if (!sde_kms) {
		SDE_ERROR("invalid sde_kms\n");
		return -EINVAL;
	}

	priv = encoder->dev->dev_private;

	if (!priv->num_connectors) {
		SDE_ERROR_ENC(sde_enc, "No connectors registered\n");
		return -EINVAL;
	}
	SDE_DEBUG_ENC(sde_enc,
			"num of connectors: %d\n", priv->num_connectors);

	SDE_DEBUG_ENC(sde_enc, "enable: %d\n", enable);
	if (!enable) {
		for (i = 0; i < sde_enc->num_phys_encs; i++) {
			phys_enc = sde_enc->phys_encs[i];
			if (phys_enc)
				phys_enc->cont_splash_enabled = false;
		}
		return ret;
	}

	if (!splash_display) {
		SDE_ERROR_ENC(sde_enc, "invalid splash data\n");
		return  -EINVAL;
	}

	for (i = 0; i < priv->num_connectors; i++) {
		SDE_DEBUG_ENC(sde_enc, "connector id: %d\n",
				priv->connectors[i]->base.id);
		sde_conn = to_sde_connector(priv->connectors[i]);
		if (!sde_conn->encoder) {
			SDE_DEBUG_ENC(sde_enc,
				"encoder not attached to connector\n");
			continue;
		}
		if (sde_conn->encoder->base.id
				== encoder->base.id) {
			conn = (priv->connectors[i]);
			break;
		}
	}

	if (!conn || !conn->state) {
		SDE_ERROR_ENC(sde_enc, "connector not found\n");
		return -EINVAL;
	}

	sde_conn_state = to_sde_connector_state(conn->state);

	if (!sde_conn->ops.get_mode_info) {
		SDE_ERROR_ENC(sde_enc, "conn: get_mode_info ops not found\n");
		return -EINVAL;
	}

	sub_mode.dsc_mode = splash_display->dsc_cnt ? MSM_DISPLAY_DSC_MODE_ENABLED :
			MSM_DISPLAY_DSC_MODE_DISABLED;
	drm_mode = &encoder->crtc->state->adjusted_mode;
	ret = sde_connector_get_mode_info(&sde_conn->base,
		drm_mode, &sub_mode, &sde_conn_state->mode_info);
	if (ret) {
		SDE_ERROR_ENC(sde_enc,
			"conn: ->get_mode_info failed. ret=%d\n", ret);
		return ret;
	}

	if (sde_conn->encoder) {
		conn->state->best_encoder = sde_conn->encoder;
		SDE_DEBUG_ENC(sde_enc,
			"configured cstate->best_encoder to ID = %d\n",
			conn->state->best_encoder->base.id);
	} else {
		SDE_ERROR_ENC(sde_enc, "No encoder mapped to connector=%d\n",
				conn->base.id);
	}

	sde_enc->crtc = encoder->crtc;

	ret = sde_rm_reserve(&sde_kms->rm, encoder, encoder->crtc->state,
			conn->state, false);
	if (ret) {
		SDE_ERROR_ENC(sde_enc,
			"failed to reserve hw resources, %d\n", ret);
		return ret;
	}

	SDE_DEBUG_ENC(sde_enc, "connector topology = %llu\n",
			sde_connector_get_topology_name(conn));
	SDE_DEBUG_ENC(sde_enc, "hdisplay = %d, vdisplay = %d\n",
			drm_mode->hdisplay, drm_mode->vdisplay);
	drm_set_preferred_mode(conn, drm_mode->hdisplay, drm_mode->vdisplay);

	bridge = drm_bridge_chain_get_first_bridge(encoder);
	if (bridge) {
		SDE_DEBUG_ENC(sde_enc, "Bridge mapped to encoder\n");
		/*
		 * For cont-splash use case, we update the mode
		 * configurations manually. This will skip the
		 * usually mode set call when actual frame is
		 * pushed from framework. The bridge needs to
		 * be updated with the current drm mode by
		 * calling the bridge mode set ops.
		 */
		drm_bridge_chain_mode_set(bridge, drm_mode, drm_mode);
	} else {
		SDE_ERROR_ENC(sde_enc, "No bridge attached to encoder\n");
	}

	_sde_encoder_cache_hw_res_cont_splash(encoder, sde_kms);

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		struct sde_encoder_phys *phys = sde_enc->phys_encs[i];

		if (!phys) {
			SDE_ERROR_ENC(sde_enc,
				"phys encoders not initialized\n");
			return -EINVAL;
		}

		/* update connector for master and slave phys encoders */
		phys->connector = conn;
		phys->cont_splash_enabled = true;

		phys->hw_pp = sde_enc->hw_pp[i];
		if (phys->ops.cont_splash_mode_set)
			phys->ops.cont_splash_mode_set(phys, drm_mode);

		if (phys->ops.is_master && phys->ops.is_master(phys))
			sde_enc->cur_master = phys;
	}

	return ret;
}

int sde_encoder_display_failure_notification(struct drm_encoder *enc,
	bool skip_pre_kickoff)
{
	struct msm_drm_thread *event_thread = NULL;
	struct msm_drm_private *priv = NULL;
	struct sde_encoder_virt *sde_enc = NULL;

	if (!enc || !enc->dev || !enc->dev->dev_private) {
		SDE_ERROR("invalid parameters\n");
		return -EINVAL;
	}

	priv = enc->dev->dev_private;
	sde_enc = to_sde_encoder_virt(enc);
	if (!sde_enc->crtc || (sde_enc->crtc->index
			>= ARRAY_SIZE(priv->event_thread))) {
		SDE_DEBUG_ENC(sde_enc,
			"invalid cached CRTC: %d or crtc index: %d\n",
			sde_enc->crtc == NULL,
			sde_enc->crtc ? sde_enc->crtc->index : -EINVAL);
		return -EINVAL;
	}

	SDE_EVT32_VERBOSE(DRMID(enc));

	event_thread = &priv->event_thread[sde_enc->crtc->index];

	if (!skip_pre_kickoff) {
		sde_enc->delay_kickoff = true;
		kthread_queue_work(&event_thread->worker,
				   &sde_enc->esd_trigger_work);
		kthread_flush_work(&sde_enc->esd_trigger_work);
	}

	/*
	 * panel may stop generating te signal (vsync) during esd failure. rsc
	 * hardware may hang without vsync. Avoid rsc hang by generating the
	 * vsync from watchdog timer instead of panel.
	 */
	sde_encoder_helper_switch_vsync(enc, true);

	if (!skip_pre_kickoff) {
		sde_encoder_wait_for_event(enc, MSM_ENC_TX_COMPLETE);
		sde_enc->delay_kickoff = false;
	}

	return 0;
}

bool sde_encoder_recovery_events_enabled(struct drm_encoder *encoder)
{
	struct sde_encoder_virt *sde_enc;

	if (!encoder) {
		SDE_ERROR("invalid drm enc\n");
		return false;
	}

	sde_enc = to_sde_encoder_virt(encoder);

	return sde_enc->recovery_events_enabled;
}

void sde_encoder_setup_hw_recovery_event(struct drm_encoder *encoder, bool enable)
{
	struct sde_encoder_virt *sde_enc;
	enum msm_disp_op disp_op;

	if (!encoder) {
		SDE_ERROR("invalid drm enc\n");
		return;
	}

	sde_enc = to_sde_encoder_virt(encoder);
	disp_op = sde_encoder_get_disp_op(encoder);

	if (sde_enc->hal_ops.enable_hw_event[disp_op])
		sde_enc->hal_ops.enable_hw_event[disp_op](sde_enc, MSM_ENC_HW_RECOVERY, enable);

	sde_enc->recovery_events_enabled = true;
}

bool sde_encoder_needs_dsc_disable(struct drm_encoder *drm_enc)
{
	struct sde_kms *sde_kms;
	struct drm_connector *conn;
	struct sde_connector_state *conn_state;

	if (!drm_enc)
		return false;

	sde_kms = sde_encoder_get_kms(drm_enc);
	if (!sde_kms)
		return false;

	conn = sde_encoder_get_connector(sde_kms->dev, drm_enc);
	if (!conn || !conn->state)
		return false;

	conn_state = to_sde_connector_state(conn->state);
	return TOPOLOGY_DSC_MODE(conn_state->old_topology_name);
}

struct sde_hw_ctl *sde_encoder_get_hw_ctl(struct sde_connector *c_conn)
{
	struct drm_encoder *drm_enc;
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *cur_master;
	struct sde_hw_ctl *hw_ctl = NULL;

	if (!c_conn || !c_conn->hwfence_wb_retire_fences_enable)
		goto exit;

	/* get encoder to find the hw_ctl for this connector */
	drm_enc = c_conn->encoder;
	if (!drm_enc)
		goto exit;

	sde_enc = to_sde_encoder_virt(drm_enc);
	cur_master = sde_enc->phys_encs[0];
	if (!cur_master || !cur_master->hw_ctl)
		goto exit;

	hw_ctl = cur_master->hw_ctl;
	SDE_DEBUG("conn hw_ctl idx:%d intf_mode:%d\n", hw_ctl->idx, cur_master->intf_mode);

exit:
	return hw_ctl;
}

void sde_encoder_add_data_to_minidump_va(struct drm_encoder *drm_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *phys_enc;
	u32 i;

	sde_enc = to_sde_encoder_virt(drm_enc);
	for( i = 0; i < MAX_PHYS_ENCODERS_PER_VIRTUAL; i++)
	{
		phys_enc = sde_enc->phys_encs[i];
		if(phys_enc && phys_enc->ops.add_to_minidump)
			phys_enc->ops.add_to_minidump(phys_enc);

		phys_enc = sde_enc->phys_cmd_encs[i];
		if(phys_enc && phys_enc->ops.add_to_minidump)
			phys_enc->ops.add_to_minidump(phys_enc);

		phys_enc = sde_enc->phys_vid_encs[i];
		if(phys_enc && phys_enc->ops.add_to_minidump)
			phys_enc->ops.add_to_minidump(phys_enc);
	}
}

void sde_encoder_misr_sign_event_notify(struct drm_encoder *drm_enc)
{
	struct drm_event event;
	struct drm_connector *connector;
	struct sde_connector *c_conn = NULL;
	struct sde_connector_state *c_state = NULL;
	struct sde_encoder_virt *sde_enc = NULL;
	struct sde_encoder_phys *phys = NULL;
	u32 current_misr_value[MAX_DSI_DISPLAYS] = {0};
	int rc = 0, i = 0;
	bool misr_updated = false, roi_updated = false;
	struct msm_roi_list *prev_roi, *c_state_roi;

	if (!drm_enc)
		return;

	sde_enc = to_sde_encoder_virt(drm_enc);
	if (!atomic_read(&sde_enc->misr_enable)) {
		SDE_DEBUG("MISR is disabled\n");
		return;
	}

	if (!sde_enc->cur_master)
		return;
	connector = sde_enc->cur_master->connector;
	if (!connector)
		return;

	c_conn = to_sde_connector(connector);
	c_state = to_sde_connector_state(connector->state);

	atomic64_set(&c_conn->previous_misr_sign.num_valid_misr, 0);
	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		phys = sde_enc->phys_encs[i];

		if (!phys || !phys->ops.collect_misr) {
			SDE_DEBUG("invalid misr ops idx:%d\n", i);
			continue;
		}

		rc = phys->ops.collect_misr(phys, true, &current_misr_value[i]);
		if (rc) {
			SDE_ERROR("failed to collect misr %d\n", rc);
			return;
		}

		atomic64_inc(&c_conn->previous_misr_sign.num_valid_misr);
	}

	for (i = 0; i < sde_enc->num_phys_encs; i++) {
		if (current_misr_value[i] != c_conn->previous_misr_sign.misr_sign_value[i]) {
			c_conn->previous_misr_sign.misr_sign_value[i] = current_misr_value[i];
			misr_updated = true;
		}
	}

	prev_roi = &c_conn->previous_misr_sign.roi_list;
	c_state_roi = &c_state->rois;

	if (prev_roi->num_rects != c_state_roi->num_rects) {
		roi_updated = true;
	} else {
		for (i = 0; i < prev_roi->num_rects; i++) {
			if (IS_ROI_UPDATED(prev_roi->roi[i], c_state_roi->roi[i]))
				roi_updated = true;
		}
	}

	if (roi_updated)
		memcpy(&c_conn->previous_misr_sign.roi_list, &c_state->rois, sizeof(c_state->rois));

	if (misr_updated || roi_updated) {
		event.type = DRM_EVENT_MISR_SIGN;
		event.length = sizeof(c_conn->previous_misr_sign);
		msm_mode_object_event_notify(&connector->base, connector->dev, &event,
						(u8 *)&c_conn->previous_misr_sign);
	}
}

void sde_encoder_check_frame_pending(struct msm_kms *kms, struct drm_crtc *crtc)
{
	struct drm_encoder *encoder;
	struct drm_device *dev;
	struct sde_encoder_virt *sde_enc;
	struct sde_encoder_phys *cur_master;
	struct sde_connector *sde_conn;
	enum msm_disp_op disp_op;
	bool is_cmd, is_vid;

	if (!kms || !crtc || !crtc->state || !crtc->dev) {
		SDE_ERROR("invalid params\n");
		return;
	}

	dev = crtc->dev;

	list_for_each_entry(encoder, &dev->mode_config.encoder_list, head) {
		if (encoder->crtc != crtc)
			continue;

		is_cmd = sde_encoder_check_curr_mode(encoder, MSM_DISPLAY_CMD_MODE);
		is_vid = sde_encoder_check_curr_mode(encoder, MSM_DISPLAY_VIDEO_MODE);
		sde_enc = to_sde_encoder_virt(encoder);
		cur_master = sde_enc->cur_master;

		if (!cur_master || !cur_master->hw_ctl)
			return;

		disp_op = sde_encoder_get_disp_op(cur_master->parent);

		if (is_cmd && cur_master->hw_ctl->ops.get_scheduler_status[disp_op]) {
			if (cur_master->hw_ctl->ops.get_scheduler_status[disp_op](
				cur_master->hw_ctl) & BIT(0))
				return;

			if (!atomic_read(&cur_master->pending_kickoff_cnt))
				sde_encoder_phys_inc_pending(cur_master);
		}

		if (cur_master && cur_master->connector) {
			sde_conn = to_sde_connector(cur_master->connector);

			if (is_vid && sde_conn && sde_conn->vrr_caps.has_vhm_capability)
				sde_encoder_phys_inc_pending(cur_master);
		}

		int ret = sde_encoder_wait_for_event(encoder, MSM_ENC_TX_COMPLETE);

		if (ret && ret != -EWOULDBLOCK) {
			SDE_INFO(
			"[crtc: %d][enc: %d][vhm_cap: %d][panel:%d][ret: %d]\n",
			crtc->base.id, encoder->base.id, sde_conn->vrr_caps.has_vhm_capability,
			is_vid, ret);
			break;
		}
	}
}

