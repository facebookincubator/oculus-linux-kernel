// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026, Meta Platforms, Inc. and affiliates.
 *
 * Novatek NT383xx Touch Offload Driver
 *
 * This module implements the touch offload sysfs interface for the
 * Novatek NT383xx touch controller. Touch offload allows the SOC to
 * hand off touch control to the MCU during deep sleep, enabling
 * power savings while maintaining touch wake functionality.
 *
 * Touch Offload Flow:
 * 1. SOC writes "1" to novatek_touch_offload sysfs node
 * 2. Driver sends GLink IPC ENTRY_PREP/ENTRY commands to MCU
 * 3. Driver switches eGPIO mux via pinctrl_select_state()
 * 4. Touch IRQ and signals are now routed to MCU
 * 5. SOC enters deep sleep, MCU handles touch wake events
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/pinctrl/consumer.h>
#include <linux/gpio.h>
#include <linux/sysfs.h>

#include "nt383xx.h"

/* Include GLink interface for MCU communication */
#if defined(CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK)
#include <glink_interface.h>
#endif

/* Touch Offload States */
#define NVT_TOUCH_OFFLOAD_DISABLED	0
#define NVT_TOUCH_OFFLOAD_ENABLED	1
#define NVT_TOUCH_OFFLOAD_TRANSITIONING	2

/* GLink command timeouts */
#define NVT_MCU_ACK_TIMEOUT_MS	1500
#define NVT_GLINK_RETRY_COUNT	3
/* Rate limited to prevent overwhelming GLink intent queue. 400 ms allows a
 * handoff and a handback (~200 ms each) to be issued back to back; the channel
 * carries 4 RX intents (see qcom,glinkpkt-am-touch), so a switch no longer
 * depends on a single intent being recycled in time.
 */
#define NVT_OFFLOAD_RATE_LIMIT_MS	400

/* MCU acknowledgment synchronization */
#if defined(CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK)
static DECLARE_COMPLETION(nvt_glink_ack);
static int nvt_glink_ack_status;

/*
 * GLink channel state callback
 * Called when GLink channel state changes
 */
static void nvt_glink_channel_state_cb(bool state)
{
	int32_t i;

	NVT_LOG("GLink channel state changed: %s\n",
		state ? "connected" : "disconnected");

	/*
	 * The touch GLink channel re-probes when the AWM (LPAI) firmware on
	 * the ADSP recovers from an SSR.  An SSR that lands mid display
	 * transition can drop the DRM_PANEL_EVENT_UNBLANK that clears
	 * ts->doze_mode, leaving it latched with no timeout or re-sync:
	 */
	if (!state || !ts || atomic_read(&ts->driver_removing))
		return;

	mutex_lock(&ts->lock);
	if (ts->doze_mode) {
		ts->doze_mode = false;
		if (ts->input_dev) {
			for (i = 0; i < ts->max_touch_num; i++) {
				input_mt_slot(ts->input_dev, i);
				input_mt_report_slot_state(ts->input_dev,
							   MT_TOOL_FINGER, false);
			}
			input_mt_report_pointer_emulation(ts->input_dev, false);
			input_sync(ts->input_dev);
		}
		NVT_LOG("SSR recovery: cleared stale doze_mode, touch resynced\n");
	}
	mutex_unlock(&ts->lock);
}

/*
 * GLink RX message callback
 * Called when response or message is received from MCU.
 * Runs in IPC/interrupt context — must not block.
 */
static void nvt_glink_rx_msg_cb(void *data, int len)
{
	if (data && len >= sizeof(int)) {
		int msg = *(int *)data;

		nvt_glink_ack_status = msg;
		NVT_LOG("GLink RX: MCU ack response = 0x%x\n",
			nvt_glink_ack_status);
		complete(&nvt_glink_ack);
	} else {
		NVT_ERR("GLink RX: invalid data (data=%p, len=%d)\n",
			data, len);
	}
}
#endif /* CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK */

/*
 * Initialize GLink channel for touch offload communication
 * Should be called during driver probe
 */
int nvt_touch_offload_glink_init(void)
{
#if defined(CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK)
	NVT_LOG("Initializing GLink channel for touch offload\n");
	glink_touch_channel_init(nvt_glink_channel_state_cb,
				 nvt_glink_rx_msg_cb);
	return 0;
#else
	NVT_LOG("GLink not available on this platform\n");
	return -ENODEV;
#endif
}

/*
 * nvt_glink_send_and_wait - Send GLink message and wait for MCU ACK
 * @msg_type: GLink message type value to send
 * @msg_name: Human-readable name for logging
 *
 * Return: 0 on success, -ETIMEDOUT on timeout, -EPROTO on NACK,
 *         negative errno on TX failure
 */
#if defined(CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK)
static int nvt_glink_send_and_wait(int msg_type, const char *msg_name)
{
	int ret;
	unsigned long remaining;
	ktime_t start;

	reinit_completion(&nvt_glink_ack);
	nvt_glink_ack_status = -1;

	NVT_LOG("GLink TX: %s (0x%04x)\n", msg_name, msg_type);
	ret = glink_touch_tx_msg(&msg_type, TOUCH_MSG_SIZE);
	if (ret < 0) {
		NVT_ERR("Failed to send %s: %d\n", msg_name, ret);
		return ret;
	}

	start = ktime_get();
	remaining = wait_for_completion_timeout(&nvt_glink_ack,
			msecs_to_jiffies(NVT_MCU_ACK_TIMEOUT_MS));
	if (remaining == 0) {
		NVT_ERR("%s: MCU ack timeout (%dms elapsed, limit %dms)\n",
			msg_name, (int)ktime_ms_delta(ktime_get(), start),
			NVT_MCU_ACK_TIMEOUT_MS);
		return -ETIMEDOUT;
	}

	if (nvt_glink_ack_status != 0) {
		NVT_ERR("%s: MCU nack (response=0x%x)\n",
			msg_name, nvt_glink_ack_status);
		return -EPROTO;
	}

	NVT_LOG("%s: MCU ack OK (%dms)\n", msg_name,
		(int)ktime_ms_delta(ktime_get(), start));
	return 0;
}
#endif /* CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK */

/*
 * novatek_ts_touch_entry - Hand off touch control to MCU
 *
 * Sequence:
 * 1. Send GLink TOUCH_ENTER_PREPARE to MCU
 * 2. Wait for MCU acknowledgment
 * 3. Send GLink TOUCH_ENTER to MCU
 * 4. Switch pinctrl to suspend state (eGPIO mux to MCU)
 * 5. Disable touch IRQ on SOC
 * 6. Release all touch points
 *
 * Return: 0 on success, negative errno on failure
 */
static int novatek_ts_touch_entry(struct nvt_ts_data *ts_data)
{
	int ret;
	unsigned char i;
	bool did_disable_irq = false;

	NVT_LOG("Touch entry (offload to MCU) started\n");

#if defined(CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK)
	{
		int attempt;

		/*
		 * Steps 1-2: Send ENTRY_PREP + ENTRY with retry.
		 * NFC I2C failures on the shared QUP1 wrapper can delay GLink
		 * ACK processing past the timeout (1500ms, 500ms margin over
		 * MCU's 1000ms wait).  The disruption is transient, so a single
		 * retry after MCU state recovery usually succeeds.
		 */
		for (attempt = 0; attempt <= NVT_GLINK_RETRY_COUNT; attempt++) {
			if (attempt > 0)
				NVT_LOG("Retrying touch entry (attempt %d)\n",
					attempt + 1);

			/* Step 1: Send ENTRY_PREP and wait for MCU ACK */
			ret = nvt_glink_send_and_wait(TOUCH_ENTER_PREPARE,
						      "ENTRY_PREP");
			if (ret < 0)
				return ret;

			/* Step 2: Send ENTRY and wait for MCU ACK */
			ret = nvt_glink_send_and_wait(TOUCH_ENTER, "ENTRY");
			if (ret == 0)
				break;

			/*
			 * MCU received ENTRY_PREP and may have transitioned
			 * state.  Send EXIT_PREPARE + EXIT to reset MCU back to
			 * SOC_CONTROL, otherwise the MCU is stuck and all future
			 * attempts fail.
			 *
			 * Drain any late ENTRY ACK first: nvt_glink_ack is a
			 * single static completion with no correlation ID, so a
			 * late ACK could be mistakenly consumed by the EXIT_PREP
			 * call below.
			 */
			NVT_ERR("ENTRY failed (%d), resetting MCU state (attempt %d/%d)\n",
				ret, attempt + 1, NVT_GLINK_RETRY_COUNT + 1);
			msleep(100);
			nvt_glink_send_and_wait(TOUCH_EXIT_PREPARE,
						"EXIT_PREP(recovery)");
			nvt_glink_send_and_wait(TOUCH_EXIT, "EXIT(recovery)");
		}
		if (ret < 0)
			return ret;
	}
#endif

#ifdef CONFIG_NVT_NFC_TOUCH_SUPPRESS
	/*
	 * Step 2a: Disable NFC coex IRQ before the pinctrl switch.
	 * The suspend pinctrl state changes GPIO 93 (NFC coex) eGPIO
	 * ownership from qcom,apps to qcom,remote.  If the coex IRQ
	 * is still enabled, the ownership transition can glitch
	 * GPIO 93 and disrupt in-flight NFC I2C transactions on the
	 * shared TLMM.
	 */
	cancel_delayed_work_sync(&ts_data->nfc_coex_timeout_work);
	if (ts_data->nfc_irq > 0) {
		disable_irq(ts_data->nfc_irq);
		ts_data->nfc_coex_irq_disabled = true;
	}
	atomic_set(&ts_data->nfc_active, 0);
	ts_data->nfc_touch_post_suppression = false;
	memset(ts_data->nfc_finger_active, 0, sizeof(ts_data->nfc_finger_active));
	NVT_LOG("NFC coex IRQ disabled before pinctrl switch\n");
#endif

	/*
	 * Step 2b: Disable the touch IRQ and drain any in-flight touch read
	 * BEFORE the eGPIO mux switch.  nvt_ts_work_func is a threaded ONESHOT
	 * handler that reads touch data over the shared I2C bus; disable_irq()
	 * waits for a running handler to return, so once it completes no SOC
	 * touch I2C transaction is in flight or can start.  Disabling after the
	 * mux switch (the previous order) left a window where a touch IRQ
	 * latched just before the switch could fire and drive I2C on lines the
	 * MCU now owns -> bus contention on the shared QUP.
	 */
	if (ts_data->irq_enabled) {
		disable_irq(ts_data->client->irq);
		ts_data->irq_enabled = false;
		did_disable_irq = true;
		NVT_LOG("Touch IRQ disabled before pinctrl switch\n");
	}

	/* Step 3: Switch pinctrl to suspend state (eGPIO mux to MCU) */
	if (ts_data->ts_pinctrl && ts_data->pinctrl_state_suspend) {
		ret = pinctrl_select_state(ts_data->ts_pinctrl,
					   ts_data->pinctrl_state_suspend);
		if (ret < 0) {
			NVT_ERR("Failed to select suspend pinctrl: %d\n", ret);
			/* Mux switch failed: SOC still owns touch, so re-enable
			 * the touch IRQ only if this call disabled it above.
			 * Gating on did_disable_irq (not !irq_enabled) avoids an
			 * enable_irq() refcount imbalance when the IRQ was already
			 * disabled on entry. */
			if (did_disable_irq) {
				enable_irq(ts_data->client->irq);
				ts_data->irq_enabled = true;
			}
#if defined(CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK)
			/*
			 * Both ENTRY_PREP and ENTRY succeeded â MCU believes
			 * it controls touch.  Reset MCU state to prevent it
			 * from being permanently stuck.
			 */
			msleep(100);
			nvt_glink_send_and_wait(TOUCH_EXIT_PREPARE,
						"EXIT_PREP(recovery)");
			nvt_glink_send_and_wait(TOUCH_EXIT, "EXIT(recovery)");
#endif
#ifdef CONFIG_NVT_NFC_TOUCH_SUPPRESS
			if (ts_data->nfc_coex_irq_disabled) {
				enable_irq(ts_data->nfc_irq);
				ts_data->nfc_coex_irq_disabled = false;
			}
#endif
			return ret;
		}
		NVT_LOG("Pinctrl switched to suspend (MCU) state\n");
	}

	/*
	 * Brief settle delay after the pinctrl switch.  The eGPIO
	 * ownership change can cause a transient TLMM disruption that
	 * fails in-flight NFC I2C transactions on the shared QUP1
	 * wrapper.  Allow the TLMM to stabilize.
	 */
	usleep_range(1000, 2000);


	/* Step 4: Release all touch points */
	if (ts_data->input_dev) {
		for (i = 0; i < ts_data->max_touch_num; i++) {
			input_mt_slot(ts_data->input_dev, i);
			input_mt_report_slot_state(ts_data->input_dev,
						   MT_TOOL_FINGER, false);
		}
		input_mt_report_pointer_emulation(ts_data->input_dev, false);
		input_sync(ts_data->input_dev);
		NVT_LOG("All touch points released\n");
	}

	NVT_LOG("Touch entry (offload to MCU) complete\n");
	return 0;
}

/*
 * novatek_ts_touch_exit - Return touch control to SOC
 *
 * Sequence:
 * 1. Send GLink TOUCH_EXIT_PREPARE to MCU
 * 2. Wait for MCU acknowledgment
 * 3. Switch pinctrl to active state (eGPIO mux to SOC)
 * 4. Send GLink TOUCH_EXIT to MCU
 * 5. Enable touch IRQ on SOC
 * 6. Release all touch points (sync frame)
 *
 * Return: 0 on success, negative errno on failure
 */
static int novatek_ts_touch_exit(struct nvt_ts_data *ts_data)
{
	int ret;
	unsigned char i;

	NVT_LOG("Touch exit (return to SOC) started\n");

#if defined(CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK)
	/* Step 1: Send EXIT_PREP and wait for MCU ACK */
	ret = nvt_glink_send_and_wait(TOUCH_EXIT_PREPARE, "EXIT_PREP");
	if (ret < 0)
		return ret;
#endif

	/* Step 2: Switch pinctrl to active state (eGPIO mux to SOC) */
	if (ts_data->ts_pinctrl && ts_data->pinctrl_state_active) {
		ret = pinctrl_select_state(ts_data->ts_pinctrl,
					   ts_data->pinctrl_state_active);
		if (ret < 0) {
			NVT_ERR("Failed to select active pinctrl: %d\n", ret);
			return ret;
		}
		NVT_LOG("Pinctrl switched to active (SOC) state\n");
	}

	/*
	 * Brief settle delay after the pinctrl switch.  The eGPIO
	 * ownership change for GPIO 93 (NFC coex: qcom,remote ->
	 * qcom,apps) can cause a transient TLMM disruption that
	 * fails in-flight NFC I2C transactions on the shared QUP1
	 * wrapper.  Allow the TLMM to stabilize before proceeding.
	 */
	usleep_range(1000, 2000);

#if defined(CONFIG_TOUCH_OFFLOAD_ENABLE_GLINK)
	/* Step 3: Send EXIT and wait for MCU ACK */
	ret = nvt_glink_send_and_wait(TOUCH_EXIT, "EXIT");
	if (ret < 0) {
		/*
		 * Pinctrl already switched to SOC — don't bail out.
		 * MCU state is inconsistent but SOC has the hardware.
		 * Log the error and continue with IRQ/input cleanup.
		 */
		NVT_ERR("EXIT ack failed (%d), pinctrl already on SOC\n", ret);
	}
#endif

	/* Step 4: Enable touch IRQ */
	if (!ts_data->irq_enabled) {
		enable_irq(ts_data->client->irq);
		ts_data->irq_enabled = true;
		NVT_LOG("Touch IRQ enabled\n");
	}

#ifdef CONFIG_NVT_NFC_TOUCH_SUPPRESS
	/* Step 4a: Re-enable NFC coex IRQ and read current GPIO state.
	 * NFC may have been active during offload — poll the GPIO to
	 * catch an already-asserted coex signal (Case 7: no edge fires
	 * if GPIO is already HIGH when IRQ is re-enabled).
	 */
	ts_data->nfc_touch_post_suppression = false;
	memset(ts_data->nfc_finger_active, 0, sizeof(ts_data->nfc_finger_active));
	if (ts_data->nfc_irq > 0 && ts_data->nfc_coex_irq_disabled) {
		enable_irq(ts_data->nfc_irq);
		ts_data->nfc_coex_irq_disabled = false;
		if (gpio_is_valid(ts_data->nfc_irq_gpio) &&
		    gpio_get_value(ts_data->nfc_irq_gpio)) {
			atomic_set(&ts_data->nfc_active, 1);
			/* GPIO already HIGH — start watchdog since no rising
			 * edge will fire to start it via the NFC IRQ handler.
			 */
			schedule_delayed_work(&ts_data->nfc_coex_timeout_work,
				msecs_to_jiffies(NFC_COEX_TIMEOUT_MS));
		} else {
			atomic_set(&ts_data->nfc_active, 0);
		}
		NVT_INF("NFC coex IRQ enabled, nfc_active=%d\n",
			atomic_read(&ts_data->nfc_active));
	}
#endif

	if (ts_data->doze_mode) {
		ts_data->doze_mode = false;
		NVT_LOG("Cleared stale doze_mode on touch exit (SOC reclaim)\n");
	}

	/* Step 5: Release all touch points (sync frame) */
	if (ts_data->input_dev) {
		for (i = 0; i < ts_data->max_touch_num; i++) {
			input_mt_slot(ts_data->input_dev, i);
			input_mt_report_slot_state(ts_data->input_dev,
						   MT_TOOL_FINGER, false);
		}
		input_mt_report_pointer_emulation(ts_data->input_dev, false);
		input_sync(ts_data->input_dev);
		NVT_LOG("Touch sync frame completed\n");
	}

	NVT_LOG("Touch exit (return to SOC) complete\n");
	return 0;
}

/*
 * novatek_ts_force_exit - Force return touch control to SOC
 *
 * Bypasses MCU communication. Use when MCU is unresponsive.
 *
 * Return: 0 on success, negative errno on failure
 */
static int novatek_ts_force_exit(struct nvt_ts_data *ts_data)
{
	int ret = 0;
	unsigned char i;

	/*
	 * Safety check: if touch is already on SOC (irq_enabled == true),
	 * we don't need to do anything. This prevents IRQ enable/disable
	 * imbalance if force_exit is called when touch_offload == DISABLED.
	 */
	if (ts_data->irq_enabled) {
		NVT_LOG("FORCE EXIT: Touch already on SOC, nothing to do\n");
		return 0;
	}

	NVT_LOG("FORCE EXIT: Bypassing MCU, returning touch to SOC\n");

	/* Switch pinctrl to active state (eGPIO mux to SOC) */
	if (ts_data->ts_pinctrl && ts_data->pinctrl_state_active) {
		ret = pinctrl_select_state(ts_data->ts_pinctrl,
					   ts_data->pinctrl_state_active);
		if (ret < 0) {
			NVT_ERR("FORCE EXIT: Failed to select active pinctrl: %d\n",
				ret);
			return ret;
		}
		NVT_LOG("FORCE EXIT: Pinctrl switched to active (SOC) state\n");
	} else {
		NVT_ERR("FORCE EXIT: Pinctrl not available\n");
		return -ENODEV;
	}

	/*
	 * Brief settle delay after the pinctrl switch.  The eGPIO
	 * ownership change can cause a transient TLMM disruption.
	 */
	usleep_range(1000, 2000);

	/* Enable touch IRQ */
	if (!ts_data->irq_enabled) {
		enable_irq(ts_data->client->irq);
		ts_data->irq_enabled = true;
		NVT_LOG("FORCE EXIT: Touch IRQ enabled\n");
	}

#ifdef CONFIG_NVT_NFC_TOUCH_SUPPRESS
	/* Re-enable NFC coex IRQ and poll GPIO state */
	ts_data->nfc_touch_post_suppression = false;
	memset(ts_data->nfc_finger_active, 0, sizeof(ts_data->nfc_finger_active));
	if (ts_data->nfc_irq > 0 && ts_data->nfc_coex_irq_disabled) {
		enable_irq(ts_data->nfc_irq);
		ts_data->nfc_coex_irq_disabled = false;
		if (gpio_is_valid(ts_data->nfc_irq_gpio) &&
		    gpio_get_value(ts_data->nfc_irq_gpio)) {
			atomic_set(&ts_data->nfc_active, 1);
			/* GPIO already HIGH — start watchdog since no rising
			 * edge will fire to start it via the NFC IRQ handler.
			 */
			schedule_delayed_work(&ts_data->nfc_coex_timeout_work,
				msecs_to_jiffies(NFC_COEX_TIMEOUT_MS));
		} else {
			atomic_set(&ts_data->nfc_active, 0);
		}
		NVT_INF("FORCE EXIT: NFC coex IRQ enabled, nfc_active=%d\n",
			atomic_read(&ts_data->nfc_active));
	}
#endif

	/* Release all touch points (sync frame) */
	if (ts_data->input_dev) {
		for (i = 0; i < ts_data->max_touch_num; i++) {
			input_mt_slot(ts_data->input_dev, i);
			input_mt_report_slot_state(ts_data->input_dev,
						   MT_TOOL_FINGER, false);
		}
		input_mt_report_pointer_emulation(ts_data->input_dev, false);
		input_sync(ts_data->input_dev);
		NVT_LOG("FORCE EXIT: Touch sync frame completed\n");
	}

	NVT_LOG("FORCE EXIT: Touch forced back to SOC\n");
	return 0;
}

/*
 * novatek_touch_offload_store - Sysfs store for touch offload
 *
 * Write "1" to enable touch offload (hand off to MCU)
 * Write "0" to disable touch offload (return to SOC)
 */
static ssize_t novatek_touch_offload_store(struct device *dev,
					   struct device_attribute *attr,
					   const char *buf, size_t count)
{
	int ret = 0;
	unsigned char mode;
	struct nvt_ts_data *ts_data = dev_get_drvdata(dev);
	static unsigned long last_switch_jiffies;
	unsigned long elapsed_ms;

	if (!ts_data) {
		NVT_ERR("Touch data not available\n");
		return -ENODEV;
	}

	if (count > 2)
		return -EINVAL;

	ret = kstrtou8(buf, 10, &mode);
	if (ret < 0)
		return ret;

	mutex_lock(&ts_data->lock);
	elapsed_ms = jiffies_to_msecs(jiffies - last_switch_jiffies);
	if (last_switch_jiffies && elapsed_ms < NVT_OFFLOAD_RATE_LIMIT_MS) {
		NVT_LOG("Rate limited: %lu ms since last switch\n", elapsed_ms);
		mutex_unlock(&ts_data->lock);
		return -EAGAIN;
	}

	switch (mode) {
	case 0: /* Disable - return to SOC */
		NVT_LOG("Disabling touch offload (return to SOC)\n");
		ts_data->touch_offload = NVT_TOUCH_OFFLOAD_TRANSITIONING;

		ret = novatek_ts_touch_exit(ts_data);
		if (ret < 0) {
			NVT_ERR("Failed to disable touch offload: %d\n", ret);
			ts_data->touch_offload = NVT_TOUCH_OFFLOAD_ENABLED;
		} else {
			ts_data->touch_offload = NVT_TOUCH_OFFLOAD_DISABLED;
			NVT_LOG("Touch offload disabled successfully\n");
		}
		break;

	case 1: /* Enable - hand off to MCU */
		NVT_LOG("Enabling touch offload (hand off to MCU)\n");
		ts_data->touch_offload = NVT_TOUCH_OFFLOAD_TRANSITIONING;

		ret = novatek_ts_touch_entry(ts_data);
		if (ret < 0) {
			NVT_ERR("Failed to enable touch offload: %d\n", ret);
			ts_data->touch_offload = NVT_TOUCH_OFFLOAD_DISABLED;
		} else {
			ts_data->touch_offload = NVT_TOUCH_OFFLOAD_ENABLED;
			NVT_LOG("Touch offload enabled successfully\n");
		}
		break;

	default:
		NVT_ERR("Invalid touch offload mode: %d\n", mode);
		mutex_unlock(&ts_data->lock);
		return -EINVAL;
	}

	last_switch_jiffies = jiffies;
	mutex_unlock(&ts_data->lock);

	/*
	 * Propagate an entry/exit failure to userspace. The MCU handshake can fail
	 * after all retries (e.g. -ETIMEDOUT when an ACK is lost), and touch_offload
	 * above already records the rolled-back ownership. Returning count here
	 * regardless would tell the writer the switch succeeded, leaving the HAL
	 * to continue a handoff whose touch half never happened.
	 */
	return (ret < 0) ? ret : count;
}

/*
 * novatek_touch_offload_show - Sysfs show for touch offload state
 */
static ssize_t novatek_touch_offload_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	struct nvt_ts_data *ts_data = dev_get_drvdata(dev);

	if (!ts_data) {
		NVT_ERR("Touch data not available\n");
		return scnprintf(buf, PAGE_SIZE, "-1\n");
	}

	return scnprintf(buf, PAGE_SIZE, "%d\n", ts_data->touch_offload);
}

/*
 * novatek_touch_force_disable_store - Force disable touch offload
 *
 * Write "1" to force disable without MCU acknowledgment.
 * Bypasses GLink IPC and directly switches eGPIO mux to SOC.
 */
static ssize_t novatek_touch_force_disable_store(struct device *dev,
						 struct device_attribute *attr,
						 const char *buf,
						 size_t count)
{
	int ret = 0;
	unsigned char mode;
	struct nvt_ts_data *ts_data = dev_get_drvdata(dev);

	if (!ts_data) {
		NVT_ERR("Touch data not available\n");
		return -ENODEV;
	}

	if (count > 2)
		return -EINVAL;

	ret = kstrtou8(buf, 10, &mode);
	if (ret < 0)
		return ret;

	if (mode != 1) {
		NVT_ERR("Force disable requires writing '1'\n");
		return -EINVAL;
	}

	mutex_lock(&ts_data->lock);

	if (ts_data->touch_offload == NVT_TOUCH_OFFLOAD_DISABLED) {
		NVT_LOG("Touch offload already disabled\n");
		mutex_unlock(&ts_data->lock);
		return count;
	}

	NVT_LOG("Force disabling touch offload (bypassing MCU)\n");
	ts_data->touch_offload = NVT_TOUCH_OFFLOAD_TRANSITIONING;
	ts_data->force_disable_count++;

	ret = novatek_ts_force_exit(ts_data);
	if (ret < 0) {
		NVT_ERR("Force disable failed: %d\n", ret);
		ts_data->touch_offload = NVT_TOUCH_OFFLOAD_ENABLED;
	} else {
		ts_data->touch_offload = NVT_TOUCH_OFFLOAD_DISABLED;
		NVT_LOG("Touch offload force disabled successfully\n");
	}

	mutex_unlock(&ts_data->lock);
	return count;
}

/*
 * novatek_touch_force_disable_show - Show force disable count
 */
static ssize_t novatek_touch_force_disable_show(struct device *dev,
						struct device_attribute *attr,
						char *buf)
{
	struct nvt_ts_data *ts_data = dev_get_drvdata(dev);

	if (!ts_data) {
		NVT_ERR("Touch data not available\n");
		return scnprintf(buf, PAGE_SIZE, "-1\n");
	}

	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 ts_data->force_disable_count);
}

/*
 * nfc_coex_state_show - Sysfs show for NFC coex GPIO and driver state
 */
static ssize_t nfc_coex_state_show(struct device *dev,
                                   struct device_attribute *attr, char *buf) {
#ifdef CONFIG_NVT_NFC_TOUCH_SUPPRESS
  int gpio_val;
  int drv_state;
  struct nvt_ts_data *ts = dev_get_drvdata(dev);
  if (!ts) {
    NVT_ERR("Touch data not available\n");
    return scnprintf(buf, PAGE_SIZE, "gpio=-1 active=-1\n");
  }
  gpio_val =
      gpio_is_valid(ts->nfc_irq_gpio) ? gpio_get_value(ts->nfc_irq_gpio) : -1;
  drv_state = atomic_read(&ts->nfc_active);
  return scnprintf(buf, PAGE_SIZE, "gpio=%d active=%d\n", gpio_val, drv_state);
#else
  return scnprintf(buf, PAGE_SIZE, "gpio=-1 active=-1\n");
#endif
}

static DEVICE_ATTR_RW(novatek_touch_offload);
static DEVICE_ATTR_RW(novatek_touch_force_disable);
static DEVICE_ATTR_RO(nfc_coex_state);

static struct attribute *nvt_touch_offload_attrs[] = {
	&dev_attr_novatek_touch_offload.attr,
	&dev_attr_novatek_touch_force_disable.attr,
	&dev_attr_nfc_coex_state.attr,
	NULL
};

static const struct attribute_group nvt_touch_offload_attr_group = {
	.attrs = nvt_touch_offload_attrs,
};

/*
 * nvt_touch_offload_sysfs_init - Create touch offload sysfs nodes
 *
 * Return: 0 on success, negative errno on failure
 */
int nvt_touch_offload_sysfs_init(struct nvt_ts_data *ts_data)
{
	int ret;

	if (!ts_data || !ts_data->client) {
		NVT_ERR("Invalid touch data\n");
		return -EINVAL;
	}

	/* Initialize touch offload state */
	ts_data->touch_offload = NVT_TOUCH_OFFLOAD_DISABLED;
	ts_data->force_disable_count = 0;
	ts_data->nfc_coex_irq_disabled = false;

	/* Initialize GLink channel */
	ret = nvt_touch_offload_glink_init();
	if (ret < 0) {
		NVT_LOG("GLink init returned %d (may be expected)\n", ret);
		/* Continue anyway - GLink might not be available */
	}

	/* Create sysfs attribute group */
	ret = sysfs_create_group(&ts_data->client->dev.kobj,
				 &nvt_touch_offload_attr_group);
	if (ret) {
		NVT_ERR("Failed to create touch offload sysfs: %d\n", ret);
		return ret;
	}

	NVT_LOG("Touch offload sysfs created: /sys/bus/i2c/devices/%s/novatek_touch_offload\n",
		dev_name(&ts_data->client->dev));

	return 0;
}

/*
 * nvt_touch_offload_sysfs_deinit - Remove touch offload sysfs nodes
 */
void nvt_touch_offload_sysfs_deinit(struct nvt_ts_data *ts_data)
{
	if (!ts_data || !ts_data->client) {
		NVT_ERR("Invalid touch data\n");
		return;
	}

	/* Ensure touch is returned to SOC if offloaded */
	if (ts_data->touch_offload == NVT_TOUCH_OFFLOAD_ENABLED) {
		NVT_LOG("Returning touch to SOC during cleanup\n");
		novatek_ts_touch_exit(ts_data);
		ts_data->touch_offload = NVT_TOUCH_OFFLOAD_DISABLED;
	}

	sysfs_remove_group(&ts_data->client->dev.kobj,
			   &nvt_touch_offload_attr_group);

	NVT_LOG("Touch offload sysfs removed\n");
}
