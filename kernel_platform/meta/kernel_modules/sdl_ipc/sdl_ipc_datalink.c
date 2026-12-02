// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */

#include "sdl_ipc.h"

#include <linux/types.h>
#include <linux/of.h>
#include <linux/interrupt.h>
#include <linux/delay.h>

#define SDL_DATALINK_ALERT_IN_TIMEOUT_MS	(5000)

/*
 * Enter ready_in polling mode if an IRQ occurs once every 2ms or more on
 * average.
 */
#define SDL_IPC_POLLING_ENABLE_RATE_THRESHOLD (500)

/*
 * Exit ready_in polling mode if an IRQ occurs once every 8ms or more on
 * average.
 */
#define SDL_IPC_POLLING_DIABLE_RATE_THRESHOLD (125)

static int sdl_ipc_datalink_dsync(struct sdl_ipc_datalink *datalink);

/* note: this work runs on the same kworker as our state machine */
static void sdl_ipc_datalink_alert_in_timeout_work(struct kthread_work *work)
{
	struct kthread_delayed_work *dwork;
	struct sdl_ipc_datalink *datalink;
	struct sdl_ipc_instance *sdl_instance;
	int ret;

	dwork = container_of(work, struct kthread_delayed_work, work);

	datalink = container_of(dwork, struct sdl_ipc_datalink,
				alert_in_timeout_work);

	sdl_instance = datalink->sdl_instance;

	/* avoid any races with driver removal or similar hooks */
	rt_mutex_lock(&datalink->lock);

	/*
	 * Our deadline has elapsed, whichever way we exit below. Clearing it here
	 * lets the next request arm a fresh one; until then set_req_rdy_out() leaves
	 * any in-flight deadline alone.
	 */
	datalink->alert_in_deadline_active = false;

	/*
	 * If the datalink is already stopped or removed, or if RMT_REQ has been
	 * asserted, we have no need to act.
	 */
	if (!datalink->running || datalink->removal || datalink->suspended ||
	    test_bit(SDL_IPC_DL_S_RMT_REQ, &datalink->state))
		goto out;

	/*
	 * If the MCU responded (its alert IRQ fired) since this timeout was armed,
	 * it has been superseded -- skip remediation. This replaces the IRQ
	 * handler's synchronous cancel of this work, which deadlocked against the
	 * free_irq()/synchronize_irq() in the dsync path below.
	 */
	if (atomic_read(&datalink->alert_in_resp_gen) != datalink->alert_in_armed_gen)
		goto out;

	datalink->alert_in_timeout_count++;

	/*
	 * Advance the desync clock userspace polls (ms_in_desync). Accumulating a
	 * fixed period here rather than sampling a clock keeps suspend out of the
	 * total for free: we bail above while suspended, so sleep is never counted
	 * as the remote being unresponsive.
	 */
	WRITE_ONCE(datalink->desync_ms,
		   datalink->desync_ms + SDL_DATALINK_ALERT_IN_TIMEOUT_MS);

	if (datalink->alert_in_timeout_count == 1) {
		dev_warn(&sdl_instance->spi->dev,
			 "MCU not responding: no handshake received within %d ms. "
			 "Check MCU firmware is running and GPIO configurations are correct.\n",
			 SDL_DATALINK_ALERT_IN_TIMEOUT_MS);
	} else if ((datalink->alert_in_timeout_count & 0xF) == 0) {
		/* Log every ~80s (16 * 5s) to avoid spam */
		dev_warn(&sdl_instance->spi->dev,
			 "MCU still not responding (attempt %u, %u secs elapsed)\n",
			 datalink->alert_in_timeout_count,
			 datalink->alert_in_timeout_count *
			 SDL_DATALINK_ALERT_IN_TIMEOUT_MS / 1000);
	}

	/* attempt to re-sync with the remote processor as a remediation step */
	ret = sdl_ipc_datalink_dsync(datalink);
	if (ret) {
		/* Only log on first failure; subsequent failures implied by timeout logs */
		if (datalink->alert_in_timeout_count == 1)
			dev_err(&sdl_instance->spi->dev,
				"re-sync with MCU failed (ret=%d), will keep retrying\n",
				ret);
		/*
		 * defer attempting this again; snapshot the response generation so
		 * a response during the retry window defuses it (see alert_in_armed_gen).
		 * Use kthread_mod_delayed_work() so the timer is (re)armed even if a
		 * stale instance is still pending.
		 */
		datalink->alert_in_armed_gen = atomic_read(&datalink->alert_in_resp_gen);
		datalink->alert_in_deadline_active = true;
		kthread_mod_delayed_work(&sdl_instance->transport.transport_worker,
					 &datalink->alert_in_timeout_work,
					 msecs_to_jiffies(SDL_DATALINK_ALERT_IN_TIMEOUT_MS));
	}

out:
	/* be sure we kick off another iteration of the SM now */
	ret = sdl_ipc_datalink_request_work(datalink);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to defer work to state machine; ret=%d\n",
			__func__, ret);
	}
	rt_mutex_unlock(&datalink->lock);
}

static void sdl_ipc_datalink_set_req_rdy_out(struct sdl_ipc_datalink *datalink,
					     bool active)
{
	struct gpio_descs *gpios = datalink->gpio_request_ready_out;
	unsigned long values = active ? ~0UL : 0UL;

	/*
	 * If we're setting to active, kick off a timeout for how long we'll wait
	 * for the remote processor.
	 */
	if (active) {
		int resp_gen = atomic_read(&datalink->alert_in_resp_gen);

		/*
		 * Measure from the *first unanswered* request, not the most recent one.
		 *
		 * This runs on every state machine pass that has local work to send, so
		 * arming unconditionally would restart the countdown on each request.
		 * Against an unresponsive remote that is exactly backwards: the harder a
		 * client retries, the longer we refuse to declare the link dead. Any
		 * caller looping faster than SDL_DATALINK_ALERT_IN_TIMEOUT_MS would
		 * suppress the timeout indefinitely, and with it ms_in_desync and every
		 * recovery decision built on it.
		 *
		 * So only (re)arm once the remote has actually answered since we armed --
		 * i.e. the response generation moved -- or when no deadline is pending at
		 * all. An unanswered request already being timed keeps its deadline.
		 *
		 * kthread_mod_delayed_work() rather than kthread_queue_delayed_work():
		 * on the generation-moved path a stale instance may still be pending
		 * (the IRQ handler no longer cancels it), and queue_delayed_work() is a
		 * no-op in that case, which would leave the snapshot below paired with
		 * an older deadline and judge the remote after a fraction of the timeout
		 * -- the spurious-dsync regression.
		 */
		if (!datalink->alert_in_deadline_active ||
		    resp_gen != datalink->alert_in_armed_gen) {
			datalink->alert_in_armed_gen = resp_gen;
			datalink->alert_in_deadline_active = true;
			kthread_mod_delayed_work(&datalink->sdl_instance->transport.transport_worker,
						 &datalink->alert_in_timeout_work,
						 msecs_to_jiffies(SDL_DATALINK_ALERT_IN_TIMEOUT_MS));
		}
	}

	/*
	 * The GPIO mirrors the request level, so only ask on the transition into
	 * active. Asking on every state machine iteration would be pointless
	 * work: we enter polling mode above SDL_IPC_POLLING_ENABLE_RATE_THRESHOLD
	 * and at that rate the remote is by definition already awake.
	 *
	 * This may block until the remote is ready to receive, which is the whole
	 * point -- the alert below must not go out ahead of it.
	 */
	if (active && !datalink->req_rdy_out_active)
		sdl_ipc_remote_wake_request(datalink->remote_wake);

	datalink->req_rdy_out_active = active;

	gpiod_set_array_value_cansleep(gpios->ndescs, gpios->desc,
				       gpios->info, &values);
}

static void sdl_ipc_datalink_toggle_tx_index(struct sdl_ipc_datalink *datalink)
{
	datalink->tx_buf_index = !datalink->tx_buf_index;
}

static void sdl_ipc_disable_irq(struct sdl_ipc_datalink *datalink)
{
	if (datalink->ready_in_irq_enabled) {
		disable_irq(datalink->irq_request_ready_in);
		datalink->ready_in_irq_enabled = 0;
	}
}

static void sdl_ipc_enable_irq(struct sdl_ipc_datalink *datalink)
{
	if (!datalink->ready_in_irq_enabled) {
		enable_irq(datalink->irq_request_ready_in);
		datalink->ready_in_irq_enabled = 1;
	}
}

static void sdl_ipc_datalink_spi_complete_cb(void *context)
{
	struct sdl_ipc_datalink *datalink = context;
	int ret;

	/* determine if the transfer failed */
	if (datalink->s_message.status) {
		dev_err(&datalink->sdl_instance->spi->dev,
			"%s: spi_async reported error status; ret=%d\n",
			__func__, datalink->s_message.status);
		set_bit(SDL_IPC_DL_S_SPI_FAIL, &datalink->state);
	} else {
		/* our spi transaction has completed */
		set_bit(SDL_IPC_DL_S_SPI_DONE, &datalink->state);
	}

	/* avoid triggering state machine if datalink isn't running */
	if (!datalink->running) {
		dev_dbg(&datalink->sdl_instance->spi->dev,
			"%s: datalink not running; don't trigger state machine\n",
			__func__);
		return;
	}

	/*
	 * Defer processing to transport kworker
	 * NOTE: we don't lock the transport lock in this code path, since the
	 * spi async callback isn't run in a cansleep context.
	 * In practice, the datalink layer is always cleaned up prior to the
	 * transport layer, so the lack of locking in the below function should
	 * not cause issues.
	 */
	ret = sdl_ipc_transport_trigger_state_machine(&datalink->sdl_instance->transport, false);
	if (ret) {
		dev_err(&datalink->sdl_instance->spi->dev,
			"%s: failed to trigger transport state machine; ret=%d\n",
			__func__, ret);
		/* we can at least signal an error for the next SM run */
		set_bit(SDL_IPC_DL_S_SPI_FAIL, &datalink->state);
	}
}

static int sdl_ipc_datalink_spi_async(struct sdl_ipc_datalink *datalink,
				      unsigned int len)
{
	int ret;

	/* set up the transfer */
	memset(&datalink->s_transfer, 0, sizeof(datalink->s_transfer));
	datalink->s_transfer.tx_buf = datalink->tx_bufs[datalink->tx_buf_index];
	datalink->s_transfer.rx_buf = datalink->rx_buf;
	datalink->s_transfer.len = len;

	/* set up the message (we're only using one transfer) */
	spi_message_init_with_transfers(&datalink->s_message,
					&datalink->s_transfer,
					1);
	datalink->s_message.complete = sdl_ipc_datalink_spi_complete_cb;
	datalink->s_message.context = datalink;

	/* ensure our next transfer will alternate to using the other tx buf */
	sdl_ipc_datalink_toggle_tx_index(datalink);

	set_bit(SDL_IPC_DL_S_SPI_PEND, &datalink->state);

	dev_dbg(&datalink->sdl_instance->spi->dev,
		"%s: len=%u\n",
		__func__, len);

	ret = spi_async(datalink->sdl_instance->spi, &datalink->s_message);
	if (ret) {
		clear_bit(SDL_IPC_DL_S_SPI_PEND, &datalink->state);
		dev_err(&datalink->sdl_instance->spi->dev,
			"%s: spi_async failed; ret=%d\n",
			__func__, ret);
		return ret;
	}
	return 0;
}

static void sdl_ipc_irq_history_update(struct sdl_ipc_datalink *datalink)
{
	unsigned int irqs = 0;
	unsigned long now;
	struct sdl_ipc_datalink_irq_history *hist;
	int irq_rate;

	if (sdl_ipc_poll_max_poll <= 0) {
		if (unlikely(datalink->polling_enabled)) {
			dev_dbg(&datalink->sdl_instance->spi->dev,
				"Exiting polling mode\n");
			datalink->polling_enabled = false;
		}
		return;
	}

	now = jiffies;

	hist = list_last_entry(&datalink->irq_history_lh,
				   struct sdl_ipc_datalink_irq_history, list);
	/*
	 * The irq time stamp of the latest in the queue isn't the current,
	 * delete the head (oldest)
	 */
	if (hist->ts != now) {
		hist = list_first_entry(&datalink->irq_history_lh,
					    struct sdl_ipc_datalink_irq_history,
					    list);
		list_move_tail(&hist->list, &datalink->irq_history_lh);
		hist->ts = now;
		hist->count = 1;
	} else {
		hist->count++;
	}

	list_for_each_entry_reverse(hist, &datalink->irq_history_lh, list) {
		if (time_after(now, hist->ts + IRQ_HISTORY_SIZE - 1))
			break;
		irqs += hist->count;
	}

	irq_rate = irqs * HZ / IRQ_HISTORY_SIZE;

	/*
	 * Enter into the polling mode only when ready_in irqs were asserted at
	 * a high rate for a decent amount of time. Also, exit from this mode
	 * only when the irq rate has been significantly reduced.
	 */
	if (irq_rate >= SDL_IPC_POLLING_ENABLE_RATE_THRESHOLD) {
		if (!datalink->polling_enabled)
			dev_dbg(&datalink->sdl_instance->spi->dev,
				"Entering polling mode, irq_rate=%d\n", irq_rate);
		datalink->polling_enabled = true;
	} else if (irq_rate <= SDL_IPC_POLLING_DIABLE_RATE_THRESHOLD &&
		   time_after(now, datalink->last_poll_ts + IRQ_HISTORY_SIZE - 1)) {
		if (datalink->polling_enabled)
			dev_dbg(&datalink->sdl_instance->spi->dev,
				"Exiting polling mode, irq_rate=%d\n", irq_rate);
		datalink->polling_enabled = false;
	}
}

static irqreturn_t sdl_ipc_datalink_irq_handler(int irq, void *priv)
{
	struct sdl_ipc_datalink *datalink = priv;
	int ret;

	dev_dbg(&datalink->sdl_instance->spi->dev, "%s\n", __func__);

	/*
	 * If irq is re-enabled under the ready_in polling mode, or after
	 * exiting the mode, enable_irq() would fire this interrupt handler
	 * once for the ready_in request, which has been treated already by
	 * the polling. Check if this is the case and ignore.
	 */
	if (gpiod_get_value_cansleep(datalink->gpio_request_ready_in) < 1)
		return IRQ_HANDLED;

	/* the remote processor has asserted its alert gpio */
	set_bit(SDL_IPC_DL_S_RMT_REQ, &datalink->state);

	sdl_ipc_irq_history_update(datalink);

	/*
	 * Don't kick off the state machine if datalink isn't running.
	 * It should be basically impossible to hit this case, since the irq is
	 * freed during datalink_stop().
	 */
	if (!datalink->running || datalink->removal) {
		dev_dbg(&datalink->sdl_instance->spi->dev,
			"%s: datalink not running; don't trigger state machine\n",
			__func__);
		return IRQ_HANDLED;
	}

	/*
	 * MCU responded. Bump the response generation so a pending (or
	 * about-to-run) alert_in_timeout_work defuses itself instead of running a
	 * spurious dsync.
	 *
	 * We deliberately do NOT cancel the work synchronously here. This runs in
	 * the threaded-IRQ context; a sync cancel blocks on alert_in_timeout_work,
	 * which can itself be inside free_irq()/synchronize_irq() for THIS very irq
	 * (via its dsync->stop path) -- an ABBA deadlock.
	 */
	atomic_inc(&datalink->alert_in_resp_gen);

	/* log recovery if we were previously timing out */
	if (datalink->alert_in_timeout_count > 0) {
		dev_info(&datalink->sdl_instance->spi->dev,
			 "MCU responding again after %u timeout(s)\n",
			 datalink->alert_in_timeout_count);
		datalink->alert_in_timeout_count = 0;
		/* back in sync: stand down any pending userspace restart decision */
		WRITE_ONCE(datalink->desync_ms, 0);
	}

	/* defer processing to transport kworker */
	ret = sdl_ipc_transport_trigger_state_machine(&datalink->sdl_instance->transport, true);
	if (ret) {
		dev_err(&datalink->sdl_instance->spi->dev,
			"%s: failed to trigger transport state machine; ret=%d\n",
			__func__, ret);
		/*
		 * There's not really any remediation steps we can carry out
		 * from this context.
		 */
	}

	return IRQ_HANDLED;
}

int sdl_ipc_datalink_init(struct sdl_ipc_instance *sdl_instance,
			  struct sdl_ipc_datalink *datalink)
{
	struct device_node *of_node;
	int ret, i;
	u32 temp_mtu;

	if (!sdl_instance || !datalink)
		return -EINVAL;

	dev_info(&sdl_instance->spi->dev, "%s\n", __func__);

	datalink->sdl_instance = sdl_instance;

	rt_mutex_init(&datalink->lock);

	/* response-generation defuse for alert_in_timeout_work */
	atomic_set(&datalink->alert_in_resp_gen, 0);
	datalink->alert_in_armed_gen = 0;
	datalink->alert_in_deadline_active = false;

	/* parse device tree properties */
	of_node = sdl_instance->spi->dev.of_node;
	if (!of_node) {
		dev_err(&sdl_instance->spi->dev, "%s: !of_node\n", __func__);
		return -EINVAL;
	}

	/* maximum transmission unit */
	temp_mtu = SDL_IPC_DATALINK_DFLT_MTU;
	ret = of_property_read_u32(of_node, "datalink-mtu-bytes",
				   &temp_mtu);
	if (ret) {
		dev_info(&sdl_instance->spi->dev,
			 "%s: datalink-mtu-bytes not found, using default\n",
			 __func__);
	}

	if (temp_mtu > U16_MAX) {
		dev_warn(&sdl_instance->spi->dev,
			 "%s: specified mtu of size %u too large, reducing\n",
			 __func__, temp_mtu);
		temp_mtu = U16_MAX;
	}

	datalink->local_mtu = (u16)temp_mtu;
	dev_info(&sdl_instance->spi->dev, "%s: local_mtu=%hu\n",
		 __func__, datalink->local_mtu);

	/* allocate our rx and tx buffers based on local MTU */
	datalink->rx_buf = devm_kzalloc(&sdl_instance->spi->dev,
					datalink->local_mtu,
					GFP_KERNEL);
	if (!datalink->rx_buf) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to allocate rx_buf\n",
			__func__);
		return -ENOMEM;
	}

	datalink->tx_bufs[0] = devm_kzalloc(&sdl_instance->spi->dev,
					    datalink->local_mtu,
					    GFP_KERNEL);
	if (!datalink->tx_bufs[0]) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to allocate tx_bufs[0]\n",
			__func__);
		return -ENOMEM;
	}

	datalink->tx_bufs[1] = devm_kzalloc(&sdl_instance->spi->dev,
					    datalink->local_mtu,
					    GFP_KERNEL);
	if (!datalink->tx_bufs[1]) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to allocate tx_bufs[1]\n",
			__func__);
		return -ENOMEM;
	}

	/* request ready out gpio(s) — supports one or more GPIOs */
	datalink->gpio_request_ready_out = devm_gpiod_get_array(&sdl_instance->spi->dev,
								"request-rdy-out",
								GPIOD_OUT_LOW);
	if (IS_ERR(datalink->gpio_request_ready_out)) {
		ret = PTR_ERR(datalink->gpio_request_ready_out);
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to get request-rdy-out-gpios; ret=%d\n",
			__func__, ret);
		return ret;
	}
	dev_info(&sdl_instance->spi->dev,
		 "%s: request-rdy-out: %u GPIO(s) configured\n",
		 __func__, datalink->gpio_request_ready_out->ndescs);

	/*
	 * Optional: on platforms where the pad that wakes the remote processor
	 * is not ours to drive, hand that job to whoever owns it.
	 */
	ret = sdl_ipc_remote_wake_probe(sdl_instance, &datalink->remote_wake);
	if (ret)
		return ret;

	/* request ready in gpio */
	datalink->gpio_request_ready_in = devm_gpiod_get(&sdl_instance->spi->dev,
							 "request-rdy-in",
							 GPIOD_IN);
	if (IS_ERR(datalink->gpio_request_ready_in)) {
		ret = PTR_ERR(datalink->gpio_request_ready_in);
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to get request-rdy-in-gpios; ret=%d\n",
			__func__, ret);
		return ret;
	}

	/*
	 * we need the corresponding irq for gpio_request_ready_in
	 * NOTE: we will configure the irq later in sdl_ipc_datalink_run()
	 */
	datalink->irq_request_ready_in = gpiod_to_irq(datalink->gpio_request_ready_in);
	if (datalink->irq_request_ready_in < 0) {
		ret = datalink->irq_request_ready_in;
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to map request-rdy-in to irq; ret=%d\n",
			__func__, ret);
		return ret;
	}

	/* determine if we should disable retry logic */
	datalink->disable_retry_logic = of_property_read_bool(of_node, "disable-retry-logic");
	if (datalink->disable_retry_logic)
		dev_info(&sdl_instance->spi->dev,
			 "%s: retry state machine logic is disabled\n",
			 __func__);

	/* init delayed work which will detect alert in gpio timeouts */
	kthread_init_delayed_work(&datalink->alert_in_timeout_work,
				  sdl_ipc_datalink_alert_in_timeout_work);

	/* init ready in polling */
	INIT_LIST_HEAD(&datalink->irq_history_lh);
	for (i = 0; i < ARRAY_SIZE(datalink->irq_history); i++) {
		datalink->irq_history[i].ts = jiffies - i;
		list_add(&datalink->irq_history[i].list,
			 &datalink->irq_history_lh);
	}

	datalink->polling_enabled = false;

	return 0;
}

static int sdl_ipc_datalink_irq_config(struct sdl_ipc_datalink *datalink,
				       unsigned long irq_flags)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	int ret;

	ret = request_threaded_irq(datalink->irq_request_ready_in,
				   NULL,
				   sdl_ipc_datalink_irq_handler,
				   irq_flags,
				   dev_name(&sdl_instance->spi->dev),
				   datalink);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to request irq; ret=%d\n",
			__func__, ret);
		return ret;
	}

	/*
	 * we want the remote processor to be able to wake us from a suspended
	 * state if necessary
	 */
	ret = enable_irq_wake(datalink->irq_request_ready_in);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to enable_irq_wake; ret=%d\n",
			__func__, ret);
		goto err;
	}

	datalink->ready_in_irq_enabled = true;

	return 0;
err:
	free_irq(datalink->irq_request_ready_in, datalink);
	return ret;
}

static int sdl_ipc_datalink_irq_edge_setup(struct sdl_ipc_datalink *datalink)
{
	unsigned long irq_flags = IRQF_ONESHOT;

	/*
	 * Configure our irq for the request_ready_in gpio.
	 * This is how the remote sdl processor alerts us it is either ready to
	 * receive a transmission or desires to sends us a transmission.
	 *
	 * Note that we can query the GPIO flags to determine whether we should
	 * configure the IRQ for the rising or falling edge.
	 */
	if (gpiod_is_active_low(datalink->gpio_request_ready_in))
		irq_flags |= IRQF_TRIGGER_FALLING;
	else
		irq_flags |= IRQF_TRIGGER_RISING;

	return sdl_ipc_datalink_irq_config(datalink, irq_flags);
}

static int sdl_ipc_datalink_irq_level_setup(struct sdl_ipc_datalink *datalink)
{
	unsigned long irq_flags = IRQF_ONESHOT;

	/*
	 * Configure our irq for the request_ready_in gpio.
	 * This is how the remote sdl processor alerts us it is either ready to
	 * receive a transmission or desires to sends us a transmission.
	 *
	 * Note that we can query the GPIO flags to determine whether we should
	 * configure the IRQ for the high or low level.
	 */
	if (gpiod_is_active_low(datalink->gpio_request_ready_in))
		irq_flags |= IRQF_TRIGGER_LOW;
	else
		irq_flags |= IRQF_TRIGGER_HIGH;

	return sdl_ipc_datalink_irq_config(datalink, irq_flags);
}

static void sdl_ipc_datalink_irq_free(struct sdl_ipc_datalink *datalink)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	int ret;

	ret = disable_irq_wake(datalink->irq_request_ready_in);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to disable_irq_wake; ret=%d\n",
			__func__, ret);
		/* continue to free irq regardless */
	}
	free_irq(datalink->irq_request_ready_in, datalink);
	datalink->ready_in_irq_enabled = false;
}

int sdl_ipc_datalink_run(struct sdl_ipc_datalink *datalink)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	int ret;

	dev_dbg(&sdl_instance->spi->dev, "%s\n", __func__);

	/* avoid double-running */
	if (datalink->running || datalink->removal)
		return 0;

	/* reset status, and make sure gpio is de-asserted */
	datalink->state = 0;
	datalink->tx_buf_index = 0;
	sdl_ipc_datalink_set_req_rdy_out(datalink, false);

	/* reset mtu */
	datalink->mtu = 0;

	/* configure our alert in gpio to trigger irq */
	ret = sdl_ipc_datalink_irq_edge_setup(datalink);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to configure alert in irq; ret=%d\n",
			__func__, ret);
		return ret;
	}

	/*
	 * It's important to take into account the request_ready_in gpio's
	 * initial state. Otherwise we could miss that it was ever asserted.
	 */
	if (gpiod_get_value_cansleep(datalink->gpio_request_ready_in)) {
		/*
		 * Make sure that the remote as had adequate time to pull the
		 * line low. There's a brief period after a transfer finishes
		 * where we can race with the remote to process our packets
		 * before it's able to de-assert its gpio.
		 *
		 * It's fine to sleep here, since this function should be
		 * running very infrequently (ideally only on remote restart and
		 * this driver's init) unless something is very wrong with the
		 * link.
		 *
		 * Sleeping here also helps with avoiding sync/dsync spamming.
		 */
		msleep(500);

		/* is the gpio still asserted? */
		if (gpiod_get_value_cansleep(datalink->gpio_request_ready_in)) {
			dev_info(&sdl_instance->spi->dev,
				 "%s: req-ready-in was already active prior to irq setup\n",
				 __func__);
			set_bit(SDL_IPC_DL_S_RMT_REQ, &datalink->state);
		}
	}

	datalink->running = true;
	/* we'll defer state machine processing to the transport's kworker */
	ret = sdl_ipc_datalink_request_work(datalink);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to defer work to state machine; ret=%d\n",
			__func__, ret);
		goto err;
	}

	return 0;

err:
	sdl_ipc_datalink_irq_free(datalink);
	return ret;
}

#define MAX_SPI_PENDING_WAIT_ATTEMPTS	(10)
int sdl_ipc_datalink_stop(struct sdl_ipc_datalink *datalink)
{
	int ret;
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	int attempts_remaining = MAX_SPI_PENDING_WAIT_ATTEMPTS;

	/* avoid double-stopping */
	if (!datalink->running)
		return 0;

	ret = sdl_ipc_transport_post_dsync(&sdl_instance->transport);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: transport post dsync error; ret=%d\n",
			__func__, ret);

	/*
	 * We could have an async SPI transaction in progress. Take care not to
	 * deallocate its buffers out from under it.
	 */
	while (test_bit(SDL_IPC_DL_S_SPI_PEND, &datalink->state) &&
	       !test_bit(SDL_IPC_DL_S_SPI_DONE, &datalink->state) &&
	       !test_bit(SDL_IPC_DL_S_SPI_FAIL, &datalink->state) &&
	       --attempts_remaining) {
		dev_info(&sdl_instance->spi->dev,
			 "%s: awaiting SPI transaction completion\n",
			 __func__);
		msleep(1000);
	}
	if (attempts_remaining <= 0)
		dev_err(&sdl_instance->spi->dev,
			"%s: timed out awaiting SPI transaction completion\n",
			__func__);

	sdl_ipc_datalink_irq_free(datalink);

	datalink->running = false;

	return 0;
}

int sdl_ipc_datalink_remove(struct sdl_ipc_datalink *datalink)
{
	int ret = 0;
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;

	dev_info(&sdl_instance->spi->dev, "%s\n", __func__);

	/*
	 * Before we initiate removal procedures, we have to ensure there's no
	 * state machine processing currently in-flight. After this function
	 * exits, the spidev may be getting removed, which will result in the
	 * freeing of several items which sdl_ipc_datalink_process_state_machine
	 * depends on.
	 *
	 * We set the removal flag to ensure we don't attempt further use of the
	 * datalink's dynamic allocations, even if there's some lingering state
	 * machine process event queued on our kworker.
	 */
	rt_mutex_lock(&datalink->lock);
	datalink->removal = true;

	ret = sdl_ipc_datalink_stop(datalink);

	rt_mutex_unlock(&datalink->lock);

	/*
	 * make sure to cancel the delayed without mutex locked to avoid
	 * deadlock with kworker thread
	 */
	kthread_cancel_delayed_work_sync(&datalink->alert_in_timeout_work);

	return ret;
}

/*
 * Both the datalink layer itself and upper layers (transport/sessions) can use
 * this function to request local work be performed by the datalink state
 * machine.
 */
int sdl_ipc_datalink_request_work(struct sdl_ipc_datalink *datalink)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	int ret;

	if (!datalink->running)
		return 0;

	set_bit(SDL_IPC_DL_S_LCL_REQ, &datalink->state);

	/* we'll defer state machine processing to the transport's kworker */
	ret = sdl_ipc_transport_trigger_state_machine(&sdl_instance->transport, true);
	if (ret) {
		dev_err(&datalink->sdl_instance->spi->dev,
			"%s: failed to defer to transport kworker; ret=%d\n",
			__func__, ret);
		return ret;
	}

	return 0;
}

static int sdl_ipc_datalink_dsync(struct sdl_ipc_datalink *datalink)
{
	int ret;

	ret = sdl_ipc_datalink_stop(datalink);
	if (ret) {
		dev_err(&datalink->sdl_instance->spi->dev,
			"%s: stop failed; ret=%d\n",
			__func__, ret);
		return ret;
	}

	ret = sdl_ipc_datalink_run(datalink);
	if (ret) {
		dev_err(&datalink->sdl_instance->spi->dev,
			"%s: run failed; ret=%d\n",
			__func__, ret);
		return ret;
	}

	return 0;
}

static int sdl_ipc_datalink_parse_sync(struct sdl_ipc_datalink *datalink,
				       const struct sdl_ipc_sync *sync)
{
	u8 version_major;
	u8 version_minor;
	u16 version_rev;
	u16 mtu_size;

	sdl_ipc_from_sync(sync, &version_major, &version_minor, &version_rev,
			  &mtu_size);
	if (version_major != SDL_IPC_VERSION_MAJOR ||
	    version_minor != SDL_IPC_VERSION_MINOR) {
		/* Assume that major or minor mismatch == incompatibility. */
		dev_err_ratelimited(&datalink->sdl_instance->spi->dev,
			"%s: major/minor version mismatch local(%hhu.%hhu) != remote(%hhu.%hhu)\n",
			__func__,
			(u8)SDL_IPC_VERSION_MAJOR,
			(u8)SDL_IPC_VERSION_MINOR,
			version_major,
			version_minor);
		return -EINVAL;
	} else if (version_rev != SDL_IPC_VERSION_REV) {
		/*
		 * Assume we can probably still interoperate with just a rev
		 * mismatch.
		 */
		dev_warn(&datalink->sdl_instance->spi->dev,
			 "%s: rev version mismatch local(%hhu.%hhu.%hu) != remote(%hhu.%hhu.%hu)\n",
			 __func__,
			 (u8)SDL_IPC_VERSION_MAJOR,
			 (u8)SDL_IPC_VERSION_MINOR,
			 (u16)SDL_IPC_VERSION_REV,
			 version_major,
			 version_minor,
			 version_rev);
	}

	/* determine our usable MTU */
	datalink->mtu = min_t(u16, datalink->local_mtu, mtu_size);
	dev_info(&datalink->sdl_instance->spi->dev,
		 "%s: local_mtu=%hu remote_mtu=%hu chosen_mtu=%hu\n",
		 __func__,
		 datalink->local_mtu,
		 mtu_size,
		 datalink->mtu);

	return 0;
}

static int sdl_ipc_datalink_process_rx(struct sdl_ipc_datalink *datalink)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	struct sdl_ipc_hdr *hdr = (struct sdl_ipc_hdr *)datalink->rx_buf;
	u16 crc;
	u16 hdr_crc;
	bool hdr_retry;
	u8 hdr_format;
	u16 hdr_len;
	bool error_detected = false;
	int ret = 0;
	int ret_dsync;

	/* fetch info from header */
	sdl_ipc_from_hdr(hdr, &hdr_crc, &hdr_retry, &hdr_format, &hdr_len);

	dev_dbg(&sdl_instance->spi->dev,
		"%s: crc=0x%04X retry_format_len=0x%04X retry=%hhu fmt=0x%02X len=%u hdr_crc=0x%04X\n",
		__func__, hdr->crc, hdr->retry_format_len,
		(u8)hdr_retry, hdr_format, hdr_len, hdr_crc);

	/* First, sanity check that the header's reported length is valid */
	if (hdr_len + sizeof(*hdr) > datalink->local_mtu) {
		/* we'll treat this case the same as a crc mismatch */
		dev_warn(&sdl_instance->spi->dev,
			 "%s: detected invalid len=%hu in header\n",
			 __func__, hdr_len);
		error_detected = true;
	} else {
		/* determine if crc is valid */
		crc = sdl_ipc_calc_hdr_crc(hdr);
		if (crc != hdr_crc) {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: detected crc mismatch hdr(0x%04X)!=calc(0x%04X)\n",
				 __func__, hdr_crc, crc);
			error_detected = true;
		} else {
			/* crc is good! */
			clear_bit(SDL_IPC_DL_S_CRC_ERR, &datalink->state);
		}
	}

	if (error_detected) {
		if (datalink->disable_retry_logic) {
			dev_err(&sdl_instance->spi->dev,
				"%s: retry logic disabled; dsync\n",
				__func__);
			ret = -EIO;
			goto out_dsync;
		} else if (test_bit(SDL_IPC_DL_S_CRC_ERR, &datalink->state) ||
			   test_bit(SDL_IPC_DL_S_RMT_RETRY, &datalink->state) ||
			   !test_bit(SDL_IPC_DL_S_SYNCED, &datalink->state)) {
			/* if we're already mid-retry, time to reset */
			dev_err(&sdl_instance->spi->dev,
				"%s: too many retry-inducing errors; dsync\n",
				__func__);
			ret = -EIO;
			goto out_dsync;
		} else {
			/* we will request a retry next packet we send */
			set_bit(SDL_IPC_DL_S_CRC_ERR, &datalink->state);
			ret = sdl_ipc_datalink_request_work(datalink);
			if (ret) {
				dev_err(&sdl_instance->spi->dev,
					"%s: failure to request work; ret=%d\n",
					__func__, ret);
				return ret;
			}
		}

		/* retry will be handled in process_tx(); nothing else to do here */
		return 0;
	}

	/*
	 * If we've made it this far, that means we can actually parse a valid
	 * packet.
	 */

	/* But is this a special packet with the retry bit set in the header? */
	if (hdr_retry) {
		/* Did the remote processor request a retry */
		if (hdr_format == SDL_IPC_HDR_FMT_RESEND_REQ) {
			/* yes, they want us to resend the last buffer */
			dev_warn(&sdl_instance->spi->dev,
				 "%s: received resend request from remote proc\n",
				 __func__);

			if (datalink->disable_retry_logic) {
				dev_err(&sdl_instance->spi->dev,
					"%s: retry logic disabled; dsync\n",
					__func__);
				ret = -EIO;
				goto out_dsync;
			} else if (test_bit(SDL_IPC_DL_S_RMT_RETRY, &datalink->state)) {
				/* already have one in progress, reset */
				dev_err(&sdl_instance->spi->dev,
					"%s: already have pending retry request; dsync\n",
					__func__);
				ret = -EIO;
				goto out_dsync;
			} else {
				/* we'll attempt to honor their request */
				set_bit(SDL_IPC_DL_S_RMT_RETRY, &datalink->state);
				set_bit(SDL_IPC_DL_S_RMT_RETRY_FIRST, &datalink->state);
			}
		} else {
			/*
			 * It turns out they've sent us a retry we requested
			 * from them. We'll pass it up to the transport layer.
			 */
			ret = sdl_ipc_transport_process_rx(&sdl_instance->transport,
							   hdr);
			if (ret) {
				dev_warn(&sdl_instance->spi->dev,
					 "%s: transport layer failed processing retry; ret=%d\n",
					 __func__, ret);
				goto out_dsync;
			}
		}

		/* nothing else for us to parse at this stage */
		return 0;
	}

	/* Was this a sync packet? */
	if (hdr_format == SDL_IPC_HDR_FMT_SYNC) {
		bool successful_sync = false;

		if (!test_bit(SDL_IPC_DL_S_SYNCED, &datalink->state)) {
			/*
			 * We need to make sure we're compatible with the
			 * SDL version reported by the remote.
			 */
			ret = sdl_ipc_datalink_parse_sync(datalink,
							  (const struct sdl_ipc_sync *)hdr->payload);
			if (ret) {
				dev_warn(&sdl_instance->spi->dev,
					 "%s: sync packet incompatible\n",
					 __func__);
			} else {
				/* we successfully synced */
				dev_info(&sdl_instance->spi->dev,
					 "%s: successfully synced\n",
					 __func__);

				ret = sdl_ipc_transport_post_sync(&sdl_instance->transport);
				if (ret) {
					dev_err(&sdl_instance->spi->dev,
						"%s: transport_post_sync failed; ret=%d\n",
						__func__, ret);
					return ret;
				}

				set_bit(SDL_IPC_DL_S_SYNCED, &datalink->state);
				successful_sync = true;
				ret = sdl_ipc_datalink_request_work(datalink);
			}
		} else {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: received sync when already synced\n",
				__func__);
		}

		if (!successful_sync)
			goto out_dsync;

		/* nothing else to do */
		return 0;
	}

	/*
	 * If it appears we have received a transport layer packet, but we
	 * aren't synced, we will not pass this up to the transport layer.
	 *
	 * Instead, we'll just request the state machine to run again in order
	 * to generate a sync packet on the next run.
	 */
	if (!test_bit(SDL_IPC_DL_S_SYNCED, &datalink->state)) {
		dev_warn(&sdl_instance->spi->dev,
			 "%s: cannot pass packet to transport layer prior to sync\n",
			 __func__);
		return sdl_ipc_datalink_request_work(datalink);
	}

	/*
	 * And finally, if we've made it to this point, we've just received a
	 * normal old packet to process. Hand it up to the transport layer.
	 */
	ret = sdl_ipc_transport_process_rx(&sdl_instance->transport, hdr);
	if (ret) {
		dev_warn(&sdl_instance->spi->dev,
			 "%s: transport layer failed processing pkt; ret=%d\n",
			 __func__, ret);
		goto out_dsync;
	}

	return ret;

out_dsync:
	ret_dsync = sdl_ipc_datalink_dsync(datalink);
	if (unlikely(ret_dsync)) {
		dev_err(&sdl_instance->spi->dev,
			"%s: dsync failure; ret=%d\n",
			__func__, ret_dsync);

		/* hopefully next run will not fail */
		ret_dsync = sdl_ipc_transport_trigger_state_machine(&datalink->sdl_instance->transport, true);
		if (ret_dsync)
			dev_err(&sdl_instance->spi->dev,
				"%s: failure to queue transport worker; ret=%d\n",
				__func__, ret_dsync);
	}
	return ret;
}

static int sdl_ipc_datalink_process_tx(struct sdl_ipc_datalink *datalink)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	struct sdl_ipc_hdr *hdr;
	unsigned int tx_len = datalink->mtu > 0 ? datalink->mtu : datalink->local_mtu;
	int ret;

	hdr = (struct sdl_ipc_hdr *)datalink->tx_bufs[datalink->tx_buf_index];

	if (test_bit(SDL_IPC_DL_S_CRC_ERR, &datalink->state)) {
		/* we'll request a retry from the remote */
		dev_info(&sdl_instance->spi->dev,
			 "%s: requesting retry\n",
			 __func__);

		sdl_ipc_make_hdr(hdr,
				 true,
				 SDL_IPC_HDR_FMT_RESEND_REQ,
				 0);
	} else if (!test_bit(SDL_IPC_DL_S_SYNCED, &datalink->state)) {
		struct sdl_ipc_sync *sync = (struct sdl_ipc_sync *)hdr->payload;

		/* we can't do anything else before we've synced */
		dev_info(&sdl_instance->spi->dev,
			 "%s: generating sync\n",
			 __func__);

		sdl_ipc_make_sync(sync,
				  SDL_IPC_VERSION_MAJOR,
				  SDL_IPC_VERSION_MINOR,
				  SDL_IPC_VERSION_REV,
				  datalink->local_mtu);
		sdl_ipc_make_hdr(hdr,
				 false,
				 SDL_IPC_HDR_FMT_SYNC,
				 sizeof(*sync));
	} else if (test_bit(SDL_IPC_DL_S_RMT_RETRY, &datalink->state)) {
		u16 hdr_crc;
		bool hdr_retry;
		u8 hdr_format;
		u16 hdr_len;

		/* honor retry requests from the remote */
		dev_info(&sdl_instance->spi->dev,
			 "%s: re-sending prior tx buf\n",
			 __func__);

		if (test_bit(SDL_IPC_DL_S_RMT_RETRY_FIRST, &datalink->state)) {
			clear_bit(SDL_IPC_DL_S_RMT_RETRY_FIRST, &datalink->state);
		} else {
			clear_bit(SDL_IPC_DL_S_RMT_RETRY, &datalink->state);
		}

		/*
		 * All we have to do is toggle back to the prior buffer and
		 * update the retry bit and crc.
		 */
		sdl_ipc_datalink_toggle_tx_index(datalink);
		hdr = (struct sdl_ipc_hdr *)datalink->tx_bufs[datalink->tx_buf_index];

		/* get prior header values */
		sdl_ipc_from_hdr(hdr,
				 &hdr_crc,
				 &hdr_retry,
				 &hdr_format,
				 &hdr_len);
		/* now update just the retry bit */
		sdl_ipc_make_hdr(hdr,
				 true,
				 hdr_format,
				 hdr_len);
	} else {
		unsigned int payload_bytes_avail;

		/* our header's length field is only 9 bytes */
		payload_bytes_avail = min_t(unsigned int,
					    datalink->mtu - sizeof(*hdr),
					    1 << 9);

		/*
		 * We've made it to the normal case! Allow transport layer to
		 * generate the packet.
		 */
		ret = sdl_ipc_transport_process_tx(&sdl_instance->transport,
						   hdr,
						   payload_bytes_avail);
		if (ret) {
			dev_err(&sdl_instance->spi->dev,
				"%s: transport layer failed to process tx; ret=%d\n",
				__func__, ret);
			return ret;
		}
	}

	/* finally, we conduct the SPI transaction */
	ret = sdl_ipc_datalink_spi_async(datalink, tx_len);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: datalink_spi_async error; ret=%d\n",
			 __func__, ret);
	return ret;
}

int sdl_ipc_datalink_process_state_machine(struct sdl_ipc_datalink *datalink)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	int ret = 0;
	bool ready_in = false;
	int polls_left;

	if (!datalink)
		return -EINVAL;

	/*
	 * Here we hold the datalink lock for the full duration of state machine
	 * processing. Other kernel threads could modify the state of our
	 * datalink struct via hooks such as:
	 *	- pm suspend/resume
	 *	- spidev removal
	 *
	 * By holding this lock, we can avoid race conditions with calls to
	 * sdl_ipc_datalink_remove from other threads. If the datalink's remove
	 * function has already been called, or if datalink is in it's
	 * non-running state, we bail out of this function immediately.
	 */
	rt_mutex_lock(&datalink->lock);
	if (!datalink->running || datalink->suspended)
		goto out;

	/* first check if we've failed a SPI transaction */
	if (test_bit(SDL_IPC_DL_S_SPI_FAIL, &datalink->state)) {
		dev_warn(&sdl_instance->spi->dev,
			 "%s: attempting to remediate SPI failure\n",
			 __func__);
		clear_bit(SDL_IPC_DL_S_SPI_FAIL, &datalink->state);

		ret = sdl_ipc_datalink_dsync(datalink);
		if (unlikely(ret)) {
			dev_err(&sdl_instance->spi->dev,
				"%s: dsync failure; ret=%d\n",
				__func__, ret);

			/* hopefully next run will not fail */
			ret = sdl_ipc_transport_trigger_state_machine(&datalink->sdl_instance->transport, true);
			if (ret) {
				dev_err(&sdl_instance->spi->dev,
					"%s: failure to queue transport worker; ret=%d\n",
					__func__, ret);
				goto out;
			}
		}
		goto out;
	}

	/* have we successfully completed a SPI transaction? */
	if (test_bit(SDL_IPC_DL_S_SPI_DONE, &datalink->state)) {
		clear_bit(SDL_IPC_DL_S_SPI_DONE, &datalink->state);
		clear_bit(SDL_IPC_DL_S_SPI_PEND, &datalink->state);
		sdl_ipc_datalink_set_req_rdy_out(datalink, false);

		/* time to parse the received buffer */
		ret = sdl_ipc_datalink_process_rx(datalink);
		if (ret) {
			sdl_ipc_enable_irq(datalink);
			dev_err_ratelimited(&sdl_instance->spi->dev,
					    "%s: failed process_rx; ret=%d\n",
					    __func__, ret);
			goto out;
		}

		if (datalink->polling_enabled) {
			polls_left = sdl_ipc_poll_max_poll;

			while (--polls_left >= 0) {
				ready_in = gpiod_get_value_cansleep(datalink->gpio_request_ready_in) > 0;
				if (ready_in)
					break;
				usleep_range(sdl_ipc_poll_wait_interval_us, sdl_ipc_poll_wait_interval_us + 100);
			}

			if (ready_in) {
				set_bit(SDL_IPC_DL_S_RMT_REQ, &datalink->state);
				(void) sdl_ipc_transport_trigger_state_machine(&datalink->sdl_instance->transport, true);
			} else {
				sdl_ipc_enable_irq(datalink);
			}
		}
	}

	/*
	 * If there's no SPI transaction still pending, we're free to kick off a
	 * new one.
	 */
	if (!test_bit(SDL_IPC_DL_S_SPI_PEND, &datalink->state)) {
		/* has anything requested to transfer locally? */
		if (test_bit(SDL_IPC_DL_S_LCL_REQ, &datalink->state) &&
		    !test_bit(SDL_IPC_DL_S_RMT_REQ, &datalink->state)) {
			/* request remote processor to get ready asap */
			sdl_ipc_datalink_set_req_rdy_out(datalink, true);
			clear_bit(SDL_IPC_DL_S_LCL_REQ, &datalink->state);
		}

		/*
		 * Has remote processor asserted its request gpio?
		 * This is the point where we know we can actually transfer.
		 */
		if (test_bit(SDL_IPC_DL_S_RMT_REQ, &datalink->state)) {
			sdl_ipc_datalink_set_req_rdy_out(datalink, false);

			/*
			 * The ready_in irq can inevitably assert twice if the
			 * driver enables the irq in polling mode. If we reach
			 * this point by the first irq, the second irq can
			 * still set SDL_IPC_DL_S_RMT_REQ and will lead to an
			 * invalid transaction request when it happens between
			 * clearing the flag and process_tx.
			 * Synchronize and disable the irq *before* clearing
			 * the flag.
			 */
			if (datalink->polling_enabled)
				sdl_ipc_disable_irq(datalink);

			clear_bit(SDL_IPC_DL_S_RMT_REQ, &datalink->state);

			/* time to build and execute a SPI transaction */
			ret = sdl_ipc_datalink_process_tx(datalink);
			if (ret) {
				dev_err(&sdl_instance->spi->dev,
					"%s: failed process_tx; ret=%d\n",
					__func__, ret);
				goto out;
			}
		}
	}


out:
	rt_mutex_unlock(&datalink->lock);
	return ret;
}

int sdl_ipc_datalink_suspend(struct sdl_ipc_datalink *datalink)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	int ret;

	rt_mutex_lock(&datalink->lock);
	datalink->suspended = true;

	/* we want to configure our IRQ as level triggered during suspend */
	sdl_ipc_datalink_irq_free(datalink);
	ret = sdl_ipc_datalink_irq_level_setup(datalink);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to reconfigure irq as level-based; ret=%d\n",
			__func__, ret);
	}

	rt_mutex_unlock(&datalink->lock);
	return ret;
}

int sdl_ipc_datalink_resume(struct sdl_ipc_datalink *datalink)
{
	struct sdl_ipc_instance *sdl_instance = datalink->sdl_instance;
	int ret;

	rt_mutex_lock(&datalink->lock);
	datalink->suspended = false;

	/* we want to configure our IRQ as edge triggered after resume */
	sdl_ipc_datalink_irq_free(datalink);
	ret = sdl_ipc_datalink_irq_edge_setup(datalink);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to reconfigure irq as level-based; ret=%d\n",
			__func__, ret);
	}

	/* if alert gpio asserted, ensure we set relevant status bit */
	if (gpiod_get_value_cansleep(datalink->gpio_request_ready_in)) {
		dev_dbg(&sdl_instance->spi->dev,
			"%s: req-ready-in was active during resume\n",
			__func__);
		set_bit(SDL_IPC_DL_S_RMT_REQ, &datalink->state);
	}

	rt_mutex_unlock(&datalink->lock);

	return 0;
}
