// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) Meta Platforms, Inc. and affiliates. */

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

#include "sde_disp_pwr_sync.h"

#define DISP_PWR_ACK_HIGH_TIMEOUT_MS 250
#define DISP_PWR_ACK_LOW_TIMEOUT_MS 250
#define DISP_PWR_REQUEST_CLEAR_RETRIES 3
#define DISP_PWR_REQUEST_CLEAR_RETRY_US 1000
#define DISP_PWR_SYNC_DT_PROPERTY "qcom,disp-pwr-sync"
#define DISP_PWR_SYNC_LPAI_SUBSYSTEM "lpass"
#define DISP_PWR_SYNC_TOKEN_GENERATION_SHIFT 32

static unsigned int ack_high_timeout_ms = DISP_PWR_ACK_HIGH_TIMEOUT_MS;
module_param(ack_high_timeout_ms, uint, 0644);
MODULE_PARM_DESC(ack_high_timeout_ms, "Display power gate ack-high timeout in milliseconds");

static unsigned int ack_low_timeout_ms = DISP_PWR_ACK_LOW_TIMEOUT_MS;
module_param(ack_low_timeout_ms, uint, 0644);
MODULE_PARM_DESC(ack_low_timeout_ms, "Display power gate ack-low timeout in milliseconds");

enum sde_disp_pwr_sync_state {
	SDE_DISP_PWR_SYNC_IDLE,
	SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH,
	SDE_DISP_PWR_SYNC_BYPASS_ACTIVE,
	SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_HIGH,
	SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_LOW,
	SDE_DISP_PWR_SYNC_ACTIVE,
	SDE_DISP_PWR_SYNC_WAIT_ACK_LOW,
	SDE_DISP_PWR_SYNC_DESYNCHRONIZED,
};

enum sde_disp_pwr_sync_reset_reason {
	SDE_DISP_PWR_SYNC_RESET_LPAI_SHUTDOWN,
	SDE_DISP_PWR_SYNC_RESET_LPAI_POWERUP,
	SDE_DISP_PWR_SYNC_RESET_DCP_SSR_START,
	SDE_DISP_PWR_SYNC_RESET_DCP_SSR_END,
	SDE_DISP_PWR_SYNC_RESET_REMOVE,
};

struct sde_disp_pwr_sync {
	struct device *dev;
	struct qcom_smem_state *request_state;
	u32 request_mask;
	int ack_irq;

	/* Serializes request writes against lifecycle invalidation. */
	struct mutex request_lock;
	spinlock_t lock; /* protects state and statistics below */
	enum sde_disp_pwr_sync_state state;
	wait_queue_head_t ack_wait;
	struct notifier_block lpai_ssr_nb;
	void *lpai_ssr_handle;
	bool request_asserted;
	bool ack_asserted;
	bool ack_high_seen;
	bool ack_entry_available;
	bool session_synchronized;
	bool lpai_online;
	bool dcp_recovering;
	bool reset_in_progress;
	u32 session_generation;
	u32 next_sequence;
	u64 active_token;

	u64 transition_count;
	u64 begin_count;
	u64 end_count;
	u64 peer_unavailable_bypass_count;
	u64 stale_ack_bypass_count;
	u64 lazy_init_timeout_count;
	u64 ack_high_timeout_count;
	u64 ack_low_timeout_count;
	u64 desync_count;
	u64 unexpected_edge_count;
	u64 stale_token_count;
	u64 lpai_shutdown_count;
	u64 lpai_powerup_count;
	u64 dcp_ssr_start_count;
	u64 dcp_ssr_end_count;
	u64 last_handshake_latency_us;
	u64 max_handshake_latency_us;

	struct dentry *debugfs_root;
};

static const char *sde_disp_pwr_sync_state_name(enum sde_disp_pwr_sync_state state)
{
	switch (state) {
	case SDE_DISP_PWR_SYNC_IDLE:
		return "IDLE";
	case SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH:
		return "WAIT_ACK_HIGH";
	case SDE_DISP_PWR_SYNC_BYPASS_ACTIVE:
		return "BYPASS_ACTIVE";
	case SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_HIGH:
		return "PROBE_WAIT_ACK_HIGH";
	case SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_LOW:
		return "PROBE_WAIT_ACK_LOW";
	case SDE_DISP_PWR_SYNC_ACTIVE:
		return "ACTIVE";
	case SDE_DISP_PWR_SYNC_WAIT_ACK_LOW:
		return "WAIT_ACK_LOW";
	case SDE_DISP_PWR_SYNC_DESYNCHRONIZED:
		return "DESYNCHRONIZED";
	default:
		return "UNKNOWN";
	}
}

static u32 sde_disp_pwr_sync_token_generation(u64 token)
{
	return token >> DISP_PWR_SYNC_TOKEN_GENERATION_SHIFT;
}

static u64 sde_disp_pwr_sync_new_token_locked(struct sde_disp_pwr_sync *sync)
{
	sync->next_sequence++;
	if (!sync->next_sequence)
		sync->next_sequence++;

	return ((u64)sync->session_generation << DISP_PWR_SYNC_TOKEN_GENERATION_SHIFT) |
		sync->next_sequence;
}

static void sde_disp_pwr_sync_desynchronize_locked(struct sde_disp_pwr_sync *sync)
{
	if (sync->state != SDE_DISP_PWR_SYNC_DESYNCHRONIZED)
		sync->desync_count++;
	sync->state = SDE_DISP_PWR_SYNC_DESYNCHRONIZED;
}

static int sde_disp_pwr_sync_read_ack(struct sde_disp_pwr_sync *sync, bool *asserted)
{
	int ret;

	/* SMP2P exposes an inbound bit to consumers as a nested IRQ line. */
	ret = irq_get_irqchip_state(sync->ack_irq, IRQCHIP_STATE_LINE_LEVEL, asserted);
	if (ret && ret != -ENODEV)
		dev_err_ratelimited(sync->dev, "failed to read ack level: %d\n", ret);

	return ret;
}

static int sde_disp_pwr_sync_set_request(struct sde_disp_pwr_sync *sync, bool asserted,
					 u32 generation, bool check_generation)
{
	unsigned long flags;
	int ret = 0;

	mutex_lock(&sync->request_lock);
	if (check_generation) {
		spin_lock_irqsave(&sync->lock, flags);
		if (sync->session_generation != generation)
			ret = -ECANCELED;
		spin_unlock_irqrestore(&sync->lock, flags);
		if (ret)
			goto unlock;
	}

	ret = qcom_smem_state_update_bits(sync->request_state, sync->request_mask,
					  asserted ? sync->request_mask : 0);
	if (ret)
		goto unlock;

	spin_lock_irqsave(&sync->lock, flags);
	if (!check_generation || sync->session_generation == generation)
		sync->request_asserted = asserted;
	spin_unlock_irqrestore(&sync->lock, flags);

unlock:
	mutex_unlock(&sync->request_lock);
	return ret;
}

static int sde_disp_pwr_sync_clear_request(struct sde_disp_pwr_sync *sync,
					    u32 generation)
{
	int attempt;
	int ret;

	for (attempt = 0; attempt < DISP_PWR_REQUEST_CLEAR_RETRIES; attempt++) {
		ret = sde_disp_pwr_sync_set_request(sync, false, generation, true);
		if (!ret || ret == -ECANCELED)
			return ret;
		if (attempt + 1 < DISP_PWR_REQUEST_CLEAR_RETRIES)
			usleep_range(DISP_PWR_REQUEST_CLEAR_RETRY_US,
				     DISP_PWR_REQUEST_CLEAR_RETRY_US * 2);
	}

	return ret;
}

static int sde_disp_pwr_sync_clear_probe_request(struct sde_disp_pwr_sync *sync,
						  u32 generation,
						  bool *ack_high_at_release,
						  int *ack_read_ret)
{
	bool ack_asserted;
	int attempt;
	int ret;

	*ack_high_at_release = false;
	*ack_read_ret = -ENODEV;
	for (attempt = 0; attempt < DISP_PWR_REQUEST_CLEAR_RETRIES; attempt++) {
		*ack_read_ret = sde_disp_pwr_sync_read_ack(sync, &ack_asserted);
		*ack_high_at_release = !*ack_read_ret && ack_asserted;
		ret = sde_disp_pwr_sync_set_request(sync, false, generation, true);
		if (!ret || ret == -ECANCELED)
			return ret;
		if (attempt + 1 < DISP_PWR_REQUEST_CLEAR_RETRIES)
			usleep_range(DISP_PWR_REQUEST_CLEAR_RETRY_US,
				     DISP_PWR_REQUEST_CLEAR_RETRY_US * 2);
	}

	*ack_high_at_release = false;
	return ret;
}

static void sde_disp_pwr_sync_reset_session(struct sde_disp_pwr_sync *sync,
					     enum sde_disp_pwr_sync_reset_reason reason)
{
	unsigned long flags;
	int ret;

	mutex_lock(&sync->request_lock);
	spin_lock_irqsave(&sync->lock, flags);
	sync->reset_in_progress = true;
	sync->session_generation++;
	if (!sync->session_generation)
		sync->session_generation++;
	sync->state = SDE_DISP_PWR_SYNC_IDLE;
	sync->active_token = 0;
	sync->session_synchronized = false;
	sync->ack_entry_available = false;
	sync->ack_asserted = false;
	sync->ack_high_seen = false;

	switch (reason) {
	case SDE_DISP_PWR_SYNC_RESET_LPAI_SHUTDOWN:
		sync->lpai_online = false;
		sync->lpai_shutdown_count++;
		break;
	case SDE_DISP_PWR_SYNC_RESET_LPAI_POWERUP:
		sync->lpai_online = true;
		sync->lpai_powerup_count++;
		break;
	case SDE_DISP_PWR_SYNC_RESET_DCP_SSR_START:
		sync->dcp_recovering = true;
		sync->dcp_ssr_start_count++;
		break;
	case SDE_DISP_PWR_SYNC_RESET_DCP_SSR_END:
		sync->dcp_recovering = false;
		sync->dcp_ssr_end_count++;
		break;
	case SDE_DISP_PWR_SYNC_RESET_REMOVE:
		sync->lpai_online = false;
		sync->dcp_recovering = true;
		break;
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	ret = qcom_smem_state_update_bits(sync->request_state, sync->request_mask, 0);
	spin_lock_irqsave(&sync->lock, flags);
	if (!ret)
		sync->request_asserted = false;
	else
		sde_disp_pwr_sync_desynchronize_locked(sync);
	spin_unlock_irqrestore(&sync->lock, flags);
	wake_up_all(&sync->ack_wait);
	spin_lock_irqsave(&sync->lock, flags);
	sync->reset_in_progress = false;
	spin_unlock_irqrestore(&sync->lock, flags);
	mutex_unlock(&sync->request_lock);

	if (ret)
		dev_warn(sync->dev, "failed to clear display power request during reset: %d\n",
			 ret);
}

static int sde_disp_pwr_sync_lpai_ssr_notifier(struct notifier_block *nb,
						unsigned long event, void *data)
{
	struct sde_disp_pwr_sync *sync =
		container_of(nb, struct sde_disp_pwr_sync, lpai_ssr_nb);

	switch (event) {
	case QCOM_SSR_BEFORE_SHUTDOWN:
		sde_disp_pwr_sync_reset_session(sync,
				SDE_DISP_PWR_SYNC_RESET_LPAI_SHUTDOWN);
		break;
	case QCOM_SSR_AFTER_POWERUP:
		sde_disp_pwr_sync_reset_session(sync,
				SDE_DISP_PWR_SYNC_RESET_LPAI_POWERUP);
		break;
	default:
		break;
	}

	return NOTIFY_DONE;
}

static void sde_disp_pwr_sync_release_pending_probe(struct sde_disp_pwr_sync *sync,
							     u32 generation)
{
	unsigned long flags;
	bool ack_asserted = false;
	bool ack_high_at_release;
	int ack_read_ret;
	int ret;

	ret = sde_disp_pwr_sync_clear_probe_request(sync, generation,
							   &ack_high_at_release,
							   &ack_read_ret);
	spin_lock_irqsave(&sync->lock, flags);
	if (generation != sync->session_generation ||
	    sync->state != SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_HIGH) {
		spin_unlock_irqrestore(&sync->lock, flags);
		return;
	}
	if (!ack_read_ret) {
		sync->ack_entry_available = true;
		sync->lpai_online = true;
		sync->ack_asserted = ack_high_at_release;
	} else {
		sync->ack_entry_available = false;
	}
	sync->ack_high_seen = ack_high_at_release;
	if (ret) {
		sync->ack_high_seen = false;
		sde_disp_pwr_sync_desynchronize_locked(sync);
	} else if (!ack_high_at_release) {
		sync->state = SDE_DISP_PWR_SYNC_IDLE;
		sync->session_synchronized = false;
	} else {
		sync->state = SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_LOW;
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	if (ret) {
		if (ret != -ECANCELED)
			dev_err(sync->dev, "failed to release pending display power probe: %d\n",
				ret);
		return;
	}
	if (!ack_high_at_release)
		return;

	ret = sde_disp_pwr_sync_read_ack(sync, &ack_asserted);
	spin_lock_irqsave(&sync->lock, flags);
	if (generation != sync->session_generation ||
	    sync->state != SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_LOW) {
		spin_unlock_irqrestore(&sync->lock, flags);
		return;
	}
	if (!ret) {
		sync->ack_entry_available = true;
		sync->lpai_online = true;
		sync->ack_asserted = ack_asserted;
		if (!ack_asserted) {
			sync->state = SDE_DISP_PWR_SYNC_IDLE;
			sync->session_synchronized = true;
			sync->ack_high_seen = false;
		}
	} else if (ret == -ENODEV) {
		sync->ack_entry_available = false;
		sync->state = SDE_DISP_PWR_SYNC_IDLE;
		sync->session_synchronized = false;
		sync->ack_high_seen = false;
	} else {
		sync->ack_entry_available = false;
		sync->ack_high_seen = false;
		sde_disp_pwr_sync_desynchronize_locked(sync);
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	if (ret && ret != -ENODEV)
		dev_err(sync->dev, "failed to read pending display power probe ack: %d\n", ret);
}

static irqreturn_t sde_disp_pwr_sync_ack_irq(int irq, void *data)
{
	struct sde_disp_pwr_sync *sync = data;
	unsigned long flags;
	bool ack_asserted;
	bool complete_high = false;
	bool complete_low = false;
	bool release_probe = false;
	u32 probe_generation = 0;
	int ret;

	ret = sde_disp_pwr_sync_read_ack(sync, &ack_asserted);
	spin_lock_irqsave(&sync->lock, flags);
	if (ret) {
		sync->ack_entry_available = false;
		if (sync->session_synchronized && sync->lpai_online &&
		    !sync->dcp_recovering && !sync->reset_in_progress) {
			sde_disp_pwr_sync_desynchronize_locked(sync);
			complete_high = true;
			complete_low = true;
		}
		goto unlock;
	}

	sync->ack_entry_available = true;
	sync->lpai_online = true;
	sync->ack_asserted = ack_asserted;
	if (sync->dcp_recovering)
		goto unlock;

	if (ack_asserted) {
		if (sync->state == SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH) {
			sync->ack_high_seen = true;
			sync->state = SDE_DISP_PWR_SYNC_ACTIVE;
			complete_high = true;
		} else if (sync->state == SDE_DISP_PWR_SYNC_BYPASS_ACTIVE) {
			sync->ack_high_seen = true;
		} else if (sync->state == SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_HIGH) {
			sync->ack_high_seen = true;
			probe_generation = sync->session_generation;
			release_probe = true;
		} else if (sync->state == SDE_DISP_PWR_SYNC_IDLE &&
			   sync->session_synchronized) {
			sync->unexpected_edge_count++;
			sde_disp_pwr_sync_desynchronize_locked(sync);
		}
	} else if (sync->state == SDE_DISP_PWR_SYNC_WAIT_ACK_LOW ||
		   sync->state == SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_LOW) {
		sync->state = SDE_DISP_PWR_SYNC_IDLE;
		sync->active_token = 0;
		if (sync->ack_high_seen)
			sync->session_synchronized = true;
		sync->ack_high_seen = false;
		complete_low = true;
	} else if ((sync->state == SDE_DISP_PWR_SYNC_BYPASS_ACTIVE ||
		    sync->state == SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_HIGH) &&
		   sync->ack_high_seen) {
		sync->unexpected_edge_count++;
		sync->ack_high_seen = false;
	} else if (sync->state == SDE_DISP_PWR_SYNC_ACTIVE) {
		sync->unexpected_edge_count++;
		sde_disp_pwr_sync_desynchronize_locked(sync);
		complete_low = true;
	}

unlock:
	spin_unlock_irqrestore(&sync->lock, flags);
	if (complete_high || complete_low)
		wake_up_all(&sync->ack_wait);
	if (release_probe)
		sde_disp_pwr_sync_release_pending_probe(sync, probe_generation);

	return IRQ_HANDLED;
}

static int sde_disp_pwr_sync_finish_begin_failure(struct sde_disp_pwr_sync *sync,
						   u32 generation, int error)
{
	unsigned long flags;
	bool reset;
	int clear_ret;

	spin_lock_irqsave(&sync->lock, flags);
	reset = sync->session_generation != generation;
	if (!reset) {
		if (error == -ETIMEDOUT)
			sync->ack_high_timeout_count++;
		sde_disp_pwr_sync_desynchronize_locked(sync);
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	if (reset)
		return 0;

	clear_ret = sde_disp_pwr_sync_clear_request(sync, generation);
	if (clear_ret == -ECANCELED)
		return 0;

	spin_lock_irqsave(&sync->lock, flags);
	if (sync->session_generation == generation) {
		sync->active_token = 0;
		sync->ack_high_seen = false;
		if (clear_ret)
			sde_disp_pwr_sync_desynchronize_locked(sync);
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	if (clear_ret) {
		dev_err(sync->dev, "failed to clear display power request: %d\n", clear_ret);
		return clear_ret;
	}

	dev_err(sync->dev, "display power ack-high handshake failed: %d\n", error);
	return error;
}

int sde_disp_pwr_sync_begin(struct sde_disp_pwr_sync *sync, u64 *token)
{
	unsigned long flags;
	bool ack_asserted = false;
	bool ack_received;
	bool bypass_active = false;
	bool was_synchronized;
	u32 generation;
	u64 start_ns;
	u64 latency_us;
	int ret;

	if (!sync || !token)
		return -EINVAL;

	*token = 0;
	disable_irq(sync->ack_irq);
	ret = sde_disp_pwr_sync_read_ack(sync, &ack_asserted);

	spin_lock_irqsave(&sync->lock, flags);
	sync->transition_count++;
	if (sync->dcp_recovering || sync->reset_in_progress) {
		ret = -EAGAIN;
		goto unlock;
	}
	if (sync->state == SDE_DISP_PWR_SYNC_DESYNCHRONIZED) {
		ret = -EIO;
		goto unlock;
	}
	if (sync->state == SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_HIGH) {
		sync->peer_unavailable_bypass_count++;
		ret = 0;
		goto unlock;
	}
	if (sync->state == SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_LOW) {
		if (!ret && !ack_asserted && sync->ack_high_seen) {
			sync->ack_entry_available = true;
			sync->ack_asserted = false;
			sync->ack_high_seen = false;
			sync->session_synchronized = true;
			sync->state = SDE_DISP_PWR_SYNC_IDLE;
		} else {
			sync->peer_unavailable_bypass_count++;
			ret = 0;
			goto unlock;
		}
	}
	if (sync->state != SDE_DISP_PWR_SYNC_IDLE) {
		ret = -EBUSY;
		goto unlock;
	}

	if (ret) {
		sync->ack_entry_available = false;
		if (ret != -ENODEV || sync->session_synchronized) {
			sde_disp_pwr_sync_desynchronize_locked(sync);
			goto unlock;
		}

		/*
		 * A late AWM can publish a low ACK without Linux observing an edge.
		 * Treat the missing IRQ level as undiscovered and emit REQ below so
		 * AWM wakes and makes the ACK entry observable.
		 */
		ack_asserted = false;
		ret = 0;
	} else {
		sync->ack_entry_available = true;
		sync->lpai_online = true;
		sync->ack_asserted = ack_asserted;
		if (ack_asserted) {
			if (sync->session_synchronized) {
				sync->unexpected_edge_count++;
				sde_disp_pwr_sync_desynchronize_locked(sync);
				ret = -EIO;
			} else {
				sync->stale_ack_bypass_count++;
				sync->peer_unavailable_bypass_count++;
				ret = 0;
			}
			goto unlock;
		}
	}

	was_synchronized = sync->session_synchronized;
	generation = sync->session_generation;
	sync->ack_high_seen = false;
	sync->state = SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH;
	sync->active_token = sde_disp_pwr_sync_new_token_locked(sync);
	sync->begin_count++;
	*token = sync->active_token;
	spin_unlock_irqrestore(&sync->lock, flags);

	start_ns = ktime_get_ns();
	ret = sde_disp_pwr_sync_set_request(sync, true, generation, true);
	if (ret) {
		enable_irq(sync->ack_irq);
		if (ret == -ECANCELED) {
			*token = 0;
			return 0;
		}
		*token = 0;
		return sde_disp_pwr_sync_finish_begin_failure(sync, generation, ret);
	}

	ret = sde_disp_pwr_sync_read_ack(sync, &ack_asserted);
	if (!ret) {
		spin_lock_irqsave(&sync->lock, flags);
		if (sync->session_generation == generation) {
			sync->ack_entry_available = true;
			sync->ack_asserted = ack_asserted;
			if (ack_asserted && sync->state == SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH) {
				sync->ack_high_seen = true;
				sync->state = SDE_DISP_PWR_SYNC_ACTIVE;
			}
		}
		ack_received = sync->session_generation == generation &&
			sync->state == SDE_DISP_PWR_SYNC_ACTIVE;
		spin_unlock_irqrestore(&sync->lock, flags);
	} else {
		spin_lock_irqsave(&sync->lock, flags);
		sync->ack_entry_available = false;
		ack_received = false;
		spin_unlock_irqrestore(&sync->lock, flags);
	}
	enable_irq(sync->ack_irq);

	if (!ack_received && !was_synchronized &&
	    (ret == -ENODEV || !ret)) {
		spin_lock_irqsave(&sync->lock, flags);
		if (sync->session_generation != generation) {
			*token = 0;
			ret = 0;
		} else if (sync->state == SDE_DISP_PWR_SYNC_ACTIVE &&
			   sync->active_token == *token) {
			ack_received = true;
			ret = 0;
		} else if (sync->state == SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH &&
			   sync->active_token == *token) {
			sync->peer_unavailable_bypass_count++;
			sync->state = SDE_DISP_PWR_SYNC_BYPASS_ACTIVE;
			bypass_active = true;
			ret = 0;
		} else {
			ret = -EIO;
		}
		spin_unlock_irqrestore(&sync->lock, flags);
		if (bypass_active)
			return 0;
		if (ret)
			goto handshake_failed;
	}

	if (!ack_received && ret)
		goto handshake_failed;

	if (!ack_received &&
	    !wait_event_timeout(sync->ack_wait,
				READ_ONCE(sync->session_generation) != generation ||
				READ_ONCE(sync->state) != SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH,
				msecs_to_jiffies(ack_high_timeout_ms))) {
		spin_lock_irqsave(&sync->lock, flags);
		if (sync->session_generation != generation) {
			*token = 0;
			spin_unlock_irqrestore(&sync->lock, flags);
			return 0;
		}
		if (sync->state == SDE_DISP_PWR_SYNC_ACTIVE &&
		    sync->active_token == *token) {
			ack_received = true;
			spin_unlock_irqrestore(&sync->lock, flags);
		} else {
			if (!was_synchronized &&
			    sync->state == SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH &&
			    sync->active_token == *token) {
				sync->ack_high_timeout_count++;
				sync->lazy_init_timeout_count++;
				sync->peer_unavailable_bypass_count++;
				sync->state = SDE_DISP_PWR_SYNC_BYPASS_ACTIVE;
				spin_unlock_irqrestore(&sync->lock, flags);
				dev_warn_ratelimited(sync->dev,
					"AWM synchronization unavailable; probing across display transition\n");
				return 0;
			}
			ret = sync->state == SDE_DISP_PWR_SYNC_WAIT_ACK_HIGH ?
				-ETIMEDOUT : -EIO;
			spin_unlock_irqrestore(&sync->lock, flags);
			goto handshake_failed;
		}
	}

	spin_lock_irqsave(&sync->lock, flags);
	if (sync->session_generation != generation) {
		*token = 0;
		ret = 0;
	} else if (sync->state != SDE_DISP_PWR_SYNC_ACTIVE ||
		   sync->active_token != *token) {
		ret = -EIO;
	} else {
		latency_us = div_u64(ktime_get_ns() - start_ns, NSEC_PER_USEC);
		sync->last_handshake_latency_us = latency_us;
		if (latency_us > sync->max_handshake_latency_us)
			sync->max_handshake_latency_us = latency_us;
		ret = 0;
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	if (ret) {
		*token = 0;
		return sde_disp_pwr_sync_finish_begin_failure(sync, generation, ret);
	}
	return 0;

handshake_failed:
	*token = 0;
	return sde_disp_pwr_sync_finish_begin_failure(sync, generation, ret);

unlock:
	spin_unlock_irqrestore(&sync->lock, flags);
	enable_irq(sync->ack_irq);
	return ret;
}

static void sde_disp_pwr_sync_cleanup_owned_request(struct sde_disp_pwr_sync *sync,
						      u32 generation)
{
	unsigned long flags;
	int ret;

	ret = sde_disp_pwr_sync_clear_request(sync, generation);
	spin_lock_irqsave(&sync->lock, flags);
	if (sync->session_generation == generation) {
		sync->active_token = 0;
		sync->ack_high_seen = false;
		if (ret)
			sde_disp_pwr_sync_desynchronize_locked(sync);
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	if (ret && ret != -ECANCELED)
		dev_err(sync->dev, "failed to clear owned display power request: %d\n", ret);
}

static void sde_disp_pwr_sync_end_bypass(struct sde_disp_pwr_sync *sync,
						  u64 token, u32 generation)
{
	unsigned long flags;
	bool ack_asserted = false;
	bool release_probe = false;
	int ret;

	disable_irq(sync->ack_irq);
	spin_lock_irqsave(&sync->lock, flags);
	if (generation != sync->session_generation || sync->active_token != token) {
		sync->stale_token_count++;
		spin_unlock_irqrestore(&sync->lock, flags);
		enable_irq(sync->ack_irq);
		return;
	}
	if (sync->state != SDE_DISP_PWR_SYNC_BYPASS_ACTIVE) {
		spin_unlock_irqrestore(&sync->lock, flags);
		enable_irq(sync->ack_irq);
		sde_disp_pwr_sync_cleanup_owned_request(sync, generation);
		return;
	}
	sync->end_count++;
	sync->active_token = 0;
	sync->ack_high_seen = false;
	sync->state = SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_HIGH;
	spin_unlock_irqrestore(&sync->lock, flags);

	ret = sde_disp_pwr_sync_read_ack(sync, &ack_asserted);
	spin_lock_irqsave(&sync->lock, flags);
	if (generation != sync->session_generation ||
	    sync->state != SDE_DISP_PWR_SYNC_PROBE_WAIT_ACK_HIGH) {
		sync->stale_token_count++;
		spin_unlock_irqrestore(&sync->lock, flags);
		enable_irq(sync->ack_irq);
		return;
	}
	if (!ret) {
		sync->ack_entry_available = true;
		sync->lpai_online = true;
		sync->ack_asserted = ack_asserted;
		if (ack_asserted) {
			sync->ack_high_seen = true;
			release_probe = true;
		}
	} else {
		sync->ack_entry_available = false;
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	if (release_probe)
		sde_disp_pwr_sync_release_pending_probe(sync, generation);
	enable_irq(sync->ack_irq);

	if (ret && ret != -ENODEV)
		dev_warn(sync->dev, "failed to sample pending display power probe ack: %d\n",
			 ret);
}

void sde_disp_pwr_sync_end(struct sde_disp_pwr_sync *sync, u64 token)
{
	unsigned long flags;
	bool ack_asserted;
	bool ack_high_at_release;
	u32 generation;
	int ack_read_ret;
	int ret;

	if (!sync || !token)
		return;

	generation = sde_disp_pwr_sync_token_generation(token);
	spin_lock_irqsave(&sync->lock, flags);
	if (generation != sync->session_generation) {
		sync->stale_token_count++;
		spin_unlock_irqrestore(&sync->lock, flags);
		return;
	}
	if (sync->active_token != token) {
		sync->stale_token_count++;
		spin_unlock_irqrestore(&sync->lock, flags);
		return;
	}
	if (sync->state == SDE_DISP_PWR_SYNC_BYPASS_ACTIVE) {
		spin_unlock_irqrestore(&sync->lock, flags);
		sde_disp_pwr_sync_end_bypass(sync, token, generation);
		return;
	}
	if (sync->state != SDE_DISP_PWR_SYNC_ACTIVE) {
		spin_unlock_irqrestore(&sync->lock, flags);
		sde_disp_pwr_sync_cleanup_owned_request(sync, generation);
		return;
	}
	spin_unlock_irqrestore(&sync->lock, flags);

	disable_irq(sync->ack_irq);
	spin_lock_irqsave(&sync->lock, flags);
	if (generation != sync->session_generation || sync->active_token != token) {
		sync->stale_token_count++;
		spin_unlock_irqrestore(&sync->lock, flags);
		enable_irq(sync->ack_irq);
		return;
	}
	if (sync->state != SDE_DISP_PWR_SYNC_ACTIVE) {
		spin_unlock_irqrestore(&sync->lock, flags);
		enable_irq(sync->ack_irq);
		sde_disp_pwr_sync_cleanup_owned_request(sync, generation);
		return;
	}
	sync->end_count++;
	sync->state = SDE_DISP_PWR_SYNC_WAIT_ACK_LOW;
	spin_unlock_irqrestore(&sync->lock, flags);

	ret = sde_disp_pwr_sync_clear_probe_request(sync, generation,
							   &ack_high_at_release,
							   &ack_read_ret);
	spin_lock_irqsave(&sync->lock, flags);
	if (generation != sync->session_generation) {
		sync->stale_token_count++;
		spin_unlock_irqrestore(&sync->lock, flags);
		enable_irq(sync->ack_irq);
		return;
	}
	if (!ack_read_ret) {
		sync->ack_entry_available = true;
		sync->lpai_online = true;
		sync->ack_asserted = ack_high_at_release;
	} else {
		sync->ack_entry_available = false;
	}
	sync->ack_high_seen = ack_high_at_release;
	if (ret || !ack_high_at_release) {
		if (!ret && !ack_read_ret)
			sync->unexpected_edge_count++;
		sync->active_token = 0;
		sync->ack_high_seen = false;
		sde_disp_pwr_sync_desynchronize_locked(sync);
	}
	spin_unlock_irqrestore(&sync->lock, flags);
	if (ret || !ack_high_at_release) {
		enable_irq(sync->ack_irq);
		if (ret != -ECANCELED)
			dev_err(sync->dev,
				"display power ack unavailable at request release: %d\n",
				ret ?: (ack_read_ret ?: -EIO));
		return;
	}

	ret = sde_disp_pwr_sync_read_ack(sync, &ack_asserted);
	spin_lock_irqsave(&sync->lock, flags);
	if (generation != sync->session_generation) {
		sync->stale_token_count++;
		spin_unlock_irqrestore(&sync->lock, flags);
		enable_irq(sync->ack_irq);
		return;
	}
	if (!ret) {
		sync->ack_entry_available = true;
		sync->ack_asserted = ack_asserted;
		if (!ack_asserted && sync->state == SDE_DISP_PWR_SYNC_WAIT_ACK_LOW) {
			sync->state = SDE_DISP_PWR_SYNC_IDLE;
			sync->active_token = 0;
			if (sync->ack_high_seen)
				sync->session_synchronized = true;
			sync->ack_high_seen = false;
		}
	}
	spin_unlock_irqrestore(&sync->lock, flags);
	enable_irq(sync->ack_irq);

	if (ret) {
		spin_lock_irqsave(&sync->lock, flags);
		if (sync->session_generation == generation) {
			sync->active_token = 0;
			sync->ack_high_seen = false;
			sde_disp_pwr_sync_desynchronize_locked(sync);
		}
		spin_unlock_irqrestore(&sync->lock, flags);
		return;
	}
	if (!ack_asserted)
		return;

	if (wait_event_timeout(sync->ack_wait,
			       READ_ONCE(sync->session_generation) != generation ||
			       READ_ONCE(sync->state) != SDE_DISP_PWR_SYNC_WAIT_ACK_LOW,
			       msecs_to_jiffies(ack_low_timeout_ms)))
		return;

	spin_lock_irqsave(&sync->lock, flags);
	if (generation == sync->session_generation) {
		sync->ack_low_timeout_count++;
		sync->active_token = 0;
		sync->ack_high_seen = false;
		sde_disp_pwr_sync_desynchronize_locked(sync);
	}
	spin_unlock_irqrestore(&sync->lock, flags);
	dev_err(sync->dev, "timed out waiting for display power ack low\n");
}

void sde_disp_pwr_sync_dcp_ssr_start(struct sde_disp_pwr_sync *sync)
{
	if (sync)
		sde_disp_pwr_sync_reset_session(sync,
				SDE_DISP_PWR_SYNC_RESET_DCP_SSR_START);
}

void sde_disp_pwr_sync_dcp_ssr_end(struct sde_disp_pwr_sync *sync)
{
	if (sync)
		sde_disp_pwr_sync_reset_session(sync,
				SDE_DISP_PWR_SYNC_RESET_DCP_SSR_END);
}

static int sde_disp_pwr_sync_debugfs_show(struct seq_file *s, void *unused)
{
	struct sde_disp_pwr_sync *sync = s->private;
	unsigned long flags;
	enum sde_disp_pwr_sync_state state;
	bool request_asserted;
	bool ack_asserted;
	bool ack_high_seen;
	bool ack_entry_available;
	bool session_synchronized;
	bool lpai_online;
	bool dcp_recovering;
	bool reset_in_progress;
	u32 session_generation;
	u64 active_token;
	u64 transition_count;
	u64 begin_count;
	u64 end_count;
	u64 peer_unavailable_bypass_count;
	u64 stale_ack_bypass_count;
	u64 lazy_init_timeout_count;
	u64 ack_high_timeout_count;
	u64 ack_low_timeout_count;
	u64 desync_count;
	u64 unexpected_edge_count;
	u64 stale_token_count;
	u64 lpai_shutdown_count;
	u64 lpai_powerup_count;
	u64 dcp_ssr_start_count;
	u64 dcp_ssr_end_count;
	u64 last_handshake_latency_us;
	u64 max_handshake_latency_us;
	bool live_ack_asserted = false;
	int ack_read_ret;

	ack_read_ret = sde_disp_pwr_sync_read_ack(sync, &live_ack_asserted);
	spin_lock_irqsave(&sync->lock, flags);
	state = sync->state;
	request_asserted = sync->request_asserted;
	ack_asserted = sync->ack_asserted;
	ack_high_seen = sync->ack_high_seen;
	ack_entry_available = sync->ack_entry_available;
	session_synchronized = sync->session_synchronized;
	lpai_online = sync->lpai_online;
	dcp_recovering = sync->dcp_recovering;
	reset_in_progress = sync->reset_in_progress;
	session_generation = sync->session_generation;
	active_token = sync->active_token;
	transition_count = sync->transition_count;
	begin_count = sync->begin_count;
	end_count = sync->end_count;
	peer_unavailable_bypass_count = sync->peer_unavailable_bypass_count;
	stale_ack_bypass_count = sync->stale_ack_bypass_count;
	lazy_init_timeout_count = sync->lazy_init_timeout_count;
	ack_high_timeout_count = sync->ack_high_timeout_count;
	ack_low_timeout_count = sync->ack_low_timeout_count;
	desync_count = sync->desync_count;
	unexpected_edge_count = sync->unexpected_edge_count;
	stale_token_count = sync->stale_token_count;
	lpai_shutdown_count = sync->lpai_shutdown_count;
	lpai_powerup_count = sync->lpai_powerup_count;
	dcp_ssr_start_count = sync->dcp_ssr_start_count;
	dcp_ssr_end_count = sync->dcp_ssr_end_count;
	last_handshake_latency_us = sync->last_handshake_latency_us;
	max_handshake_latency_us = sync->max_handshake_latency_us;
	spin_unlock_irqrestore(&sync->lock, flags);

	seq_printf(s, "state: %s\n", sde_disp_pwr_sync_state_name(state));
	seq_printf(s, "session_generation: %u\n", session_generation);
	seq_printf(s, "session_synchronized: %u\n", session_synchronized);
	seq_printf(s, "lpai_online: %u\n", lpai_online);
	seq_printf(s, "dcp_recovering: %u\n", dcp_recovering);
	seq_printf(s, "reset_in_progress: %u\n", reset_in_progress);
	seq_printf(s, "ack_entry_available: %u\n", ack_entry_available);
	seq_printf(s, "counterpart_present: %u\n", ack_read_ret == 0);
	seq_printf(s, "live_ack_asserted: %u\n", live_ack_asserted);
	seq_printf(s, "live_ack_read_error: %d\n", ack_read_ret);
	seq_printf(s, "active_commit_token: %llu\n", (unsigned long long)active_token);
	seq_printf(s, "request_asserted: %u\n", request_asserted);
	seq_printf(s, "ack_asserted: %u\n", ack_asserted);
	seq_printf(s, "ack_high_seen: %u\n", ack_high_seen);
	seq_printf(s, "transition_count: %llu\n", (unsigned long long)transition_count);
	seq_printf(s, "begin_count: %llu\n", (unsigned long long)begin_count);
	seq_printf(s, "end_count: %llu\n", (unsigned long long)end_count);
	seq_printf(s, "peer_unavailable_bypass_count: %llu\n",
		   (unsigned long long)peer_unavailable_bypass_count);
	seq_printf(s, "stale_ack_bypass_count: %llu\n",
		   (unsigned long long)stale_ack_bypass_count);
	seq_printf(s, "lazy_init_timeout_count: %llu\n",
		   (unsigned long long)lazy_init_timeout_count);
	seq_printf(s, "ack_high_timeout_count: %llu\n", (unsigned long long)ack_high_timeout_count);
	seq_printf(s, "ack_low_timeout_count: %llu\n", (unsigned long long)ack_low_timeout_count);
	seq_printf(s, "desync_count: %llu\n", (unsigned long long)desync_count);
	seq_printf(s, "unexpected_edge_count: %llu\n", (unsigned long long)unexpected_edge_count);
	seq_printf(s, "stale_token_count: %llu\n", (unsigned long long)stale_token_count);
	seq_printf(s, "lpai_shutdown_count: %llu\n", (unsigned long long)lpai_shutdown_count);
	seq_printf(s, "lpai_powerup_count: %llu\n", (unsigned long long)lpai_powerup_count);
	seq_printf(s, "dcp_ssr_start_count: %llu\n", (unsigned long long)dcp_ssr_start_count);
	seq_printf(s, "dcp_ssr_end_count: %llu\n", (unsigned long long)dcp_ssr_end_count);
	seq_printf(s, "last_handshake_latency_us: %llu\n",
		   (unsigned long long)last_handshake_latency_us);
	seq_printf(s, "max_handshake_latency_us: %llu\n",
		   (unsigned long long)max_handshake_latency_us);

	return 0;
}

static int sde_disp_pwr_sync_debugfs_open(struct inode *inode, struct file *file)
{
	return single_open(file, sde_disp_pwr_sync_debugfs_show, inode->i_private);
}

static const struct file_operations sde_disp_pwr_sync_debugfs_fops = {
	.owner = THIS_MODULE,
	.open = sde_disp_pwr_sync_debugfs_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int sde_disp_pwr_sync_probe(struct platform_device *pdev)
{
	struct sde_disp_pwr_sync *sync;
	unsigned int bit;
	int ret;

	sync = devm_kzalloc(&pdev->dev, sizeof(*sync), GFP_KERNEL);
	if (!sync)
		return -ENOMEM;

	sync->dev = &pdev->dev;
	mutex_init(&sync->request_lock);
	spin_lock_init(&sync->lock);
	init_waitqueue_head(&sync->ack_wait);
	sync->state = SDE_DISP_PWR_SYNC_IDLE;
	sync->session_generation = 1;

	sync->request_state = devm_qcom_smem_state_get(&pdev->dev, "disp-pwr-gate", &bit);
	if (IS_ERR(sync->request_state))
		return dev_err_probe(&pdev->dev, PTR_ERR(sync->request_state),
				     "failed to get display power request state\n");
	if (bit >= 32)
		return dev_err_probe(&pdev->dev, -EINVAL, "invalid display power request bit %u\n",
				     bit);
	sync->request_mask = BIT(bit);

	sync->ack_irq = platform_get_irq_byname(pdev, "disp-pwr-ack");
	if (sync->ack_irq < 0)
		return dev_err_probe(&pdev->dev, sync->ack_irq,
				     "failed to get display power ack IRQ\n");

	ret = devm_request_threaded_irq(&pdev->dev, sync->ack_irq, NULL,
					sde_disp_pwr_sync_ack_irq, IRQF_ONESHOT,
					dev_name(&pdev->dev), sync);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "failed to request display power ack IRQ\n");

	ret = sde_disp_pwr_sync_set_request(sync, false, sync->session_generation, false);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to initialize display power request\n");

	sync->lpai_ssr_nb.notifier_call = sde_disp_pwr_sync_lpai_ssr_notifier;
	sync->lpai_ssr_handle = qcom_register_ssr_notifier(DISP_PWR_SYNC_LPAI_SUBSYSTEM,
							   &sync->lpai_ssr_nb);
	if (IS_ERR(sync->lpai_ssr_handle))
		return dev_err_probe(&pdev->dev, PTR_ERR(sync->lpai_ssr_handle),
				     "failed to register LPAI restart notifier\n");

	sync->debugfs_root = debugfs_create_dir("sde_disp_pwr_sync", NULL);
	if (!IS_ERR_OR_NULL(sync->debugfs_root))
		debugfs_create_file("status", 0444, sync->debugfs_root, sync,
				    &sde_disp_pwr_sync_debugfs_fops);
	else
		sync->debugfs_root = NULL;

	platform_set_drvdata(pdev, sync);
	return 0;
}

static void sde_disp_pwr_sync_remove_common(struct platform_device *pdev)
{
	struct sde_disp_pwr_sync *sync = platform_get_drvdata(pdev);

	if (!sync)
		return;

	if (sync->lpai_ssr_handle)
		qcom_unregister_ssr_notifier(sync->lpai_ssr_handle, &sync->lpai_ssr_nb);
	debugfs_remove_recursive(sync->debugfs_root);
	sde_disp_pwr_sync_reset_session(sync, SDE_DISP_PWR_SYNC_RESET_REMOVE);
}

static void sde_disp_pwr_sync_remove(struct platform_device *pdev)
{
	sde_disp_pwr_sync_remove_common(pdev);
}

static const struct of_device_id sde_disp_pwr_sync_match[] = {
	{ .compatible = "qcom,sde-disp-pwr-sync" },
	{ }
};
MODULE_DEVICE_TABLE(of, sde_disp_pwr_sync_match);

static struct platform_driver sde_disp_pwr_sync_driver = {
	.probe = sde_disp_pwr_sync_probe,
	.remove = sde_disp_pwr_sync_remove,
	.driver = {
		.name = "sde_disp_pwr_sync",
		.of_match_table = sde_disp_pwr_sync_match,
	},
};

struct sde_disp_pwr_sync *sde_disp_pwr_sync_get(struct device *consumer)
{
	struct sde_disp_pwr_sync *sync;
	struct platform_device *pdev;
	struct device_node *node;
	struct device_link *link;

	if (!consumer->of_node ||
	    !of_find_property(consumer->of_node, DISP_PWR_SYNC_DT_PROPERTY, NULL))
		return NULL;

	node = of_parse_phandle(consumer->of_node, DISP_PWR_SYNC_DT_PROPERTY, 0);
	if (!node)
		return ERR_PTR(-EINVAL);

	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);

	sync = platform_get_drvdata(pdev);
	if (!sync) {
		put_device(&pdev->dev);
		return ERR_PTR(-EPROBE_DEFER);
	}

	link = device_link_add(consumer, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
	put_device(&pdev->dev);
	if (!link)
		return ERR_PTR(-EINVAL);

	return sync;
}

int sde_disp_pwr_sync_register(void)
{
	return platform_driver_register(&sde_disp_pwr_sync_driver);
}

void sde_disp_pwr_sync_unregister(void)
{
	platform_driver_unregister(&sde_disp_pwr_sync_driver);
}
