// SPDX-License-Identifier: GPL-2.0-only
/*
 * SW6100 remote wake service for sdl_ipc.
 *
 * Copyright (c) 2025, Meta Platforms, Inc. All rights reserved.
 *
 * The remote processor can only be woken through one pad, and on SW6100 that
 * pad (LPI_TO_MCU_SPARE_IO) belongs to the LPAI coprocessor rather than to us.
 * So instead of driving it we raise an SMP2P bit, and the coprocessor holds the
 * line for as long as anyone needs the remote awake, dropping it on a deadline
 * of its own once nobody has asked for a while.
 *
 * The remote must not see our SDL alert before it is actually up, so the
 * coprocessor publishes readiness back on a second SMP2P bit and a request
 * blocks until that arrives.
 */

#include "sdl_ipc.h"
#include "sdl_ipc_remote_wake.h"

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/spi/spi.h>

/*
 * How long to wait for the coprocessor to report the remote awake before
 * alerting anyway. Only ever paid on a cold wake, so it can be comfortably
 * longer than the couple of milliseconds the coprocessor actually needs.
 */
#define SDL_IPC_WAKE_ACK_TIMEOUT_MS_DFLT	(20)

/*
 * Consecutive timeouts before we stop waiting altogether. A coprocessor that is
 * not answering will not start answering because we waited a sixth time, and
 * every attempt costs the state machine thread a full timeout.
 */
#define SDL_IPC_WAKE_ACK_MAX_ATTEMPTS		(5)

static int sdl_ipc_wake_ack_timeout_ms = SDL_IPC_WAKE_ACK_TIMEOUT_MS_DFLT;
module_param(sdl_ipc_wake_ack_timeout_ms, int, 0644);
MODULE_PARM_DESC(sdl_ipc_wake_ack_timeout_ms,
	"How long to wait for the coprocessor to report the remote awake, in msecs.");

struct sdl_ipc_remote_wake {
	struct device *dev;

	/*
	 * Outbound request. This carries edge semantics rather than a level: we
	 * flip the bit once per request so that a coalesced notification on the
	 * coprocessor side still observes a change.
	 */
	struct qcom_smem_state *state;
	unsigned int state_bit;
	bool bit_value;

	/* Inbound readiness, both edges. Zero or negative when not wired up. */
	int ack_irq;
	bool remote_awake;
	struct completion ack;

	/*
	 * Set once the coprocessor has missed SDL_IPC_WAKE_ACK_MAX_ATTEMPTS acks
	 * in a row; from then on we signal but never wait. Cleared by the ack
	 * irq, so a coprocessor that comes back brings the wait back with it.
	 */
	bool wait_disabled;
	unsigned int consecutive_timeouts;

	unsigned int requests;
	unsigned int waits;
	unsigned int timeouts;
};

/*
 * The coprocessor raises the ack bit once the wake line has been asserted long
 * enough for the remote to receive, and clears it just before dropping the
 * line. smp2p gives us one irq per bit covering both edges, and no way to read
 * the level, so readiness is tracked as a shadow flag toggled per notification.
 *
 * That stays in sync because the smp2p handler diffs the whole entry against
 * its previous value: every notification is a real change, and two changes that
 * coalesce cancel out and correctly produce none.
 *
 * Runs in thread context, not hardirq -- smp2p's inbound irqs are nested.
 */
static irqreturn_t sdl_ipc_wake_ack_isr(int irq, void *data)
{
	struct sdl_ipc_remote_wake *wake = data;

	if (READ_ONCE(wake->remote_awake)) {
		WRITE_ONCE(wake->remote_awake, false);
		return IRQ_HANDLED;
	}

	WRITE_ONCE(wake->remote_awake, true);

	/* The coprocessor is answering again, so trust it again. */
	if (READ_ONCE(wake->wait_disabled)) {
		WRITE_ONCE(wake->wait_disabled, false);
		dev_info(wake->dev, "wake ack recovered; waiting for it again\n");
	}
	WRITE_ONCE(wake->consecutive_timeouts, 0);

	complete_all(&wake->ack);

	return IRQ_HANDLED;
}

void sdl_ipc_remote_wake_request(struct sdl_ipc_remote_wake *wake)
{
	bool awake;

	if (!wake)
		return;

	/*
	 * Re-arm before sampling remote_awake, so an ack arriving anywhere
	 * between here and the wait below is counted rather than discarded.
	 */
	reinit_completion(&wake->ack);
	awake = READ_ONCE(wake->remote_awake);

	wake->bit_value = !wake->bit_value;
	qcom_smem_state_update_bits(wake->state, BIT(wake->state_bit),
				    wake->bit_value ? BIT(wake->state_bit) : 0);
	wake->requests++;

	if (awake || wake->ack_irq <= 0 || READ_ONCE(wake->wait_disabled))
		return;

	/*
	 * A cold wake blocks the caller, which is the SDL state machine thread
	 * holding the datalink lock. That is only acceptable because the
	 * coprocessor holds the line rather than pulsing it: during a hold the
	 * remote stays flagged awake, so this path is reached solely when SDL
	 * has been idle and there is no throughput to stall.
	 *
	 * On timeout the caller alerts anyway -- a wedged coprocessor should
	 * degrade to a late alert, not to SDL stopping.
	 */
	wake->waits++;

	if (wait_for_completion_timeout(&wake->ack,
					msecs_to_jiffies(sdl_ipc_wake_ack_timeout_ms))) {
		WRITE_ONCE(wake->consecutive_timeouts, 0);
		return;
	}

	/*
	 * reinit_completion() stores done without taking the completion lock,
	 * so an ack landing exactly as we re-armed can be erased and we wait
	 * out the full timeout for something that already happened. The irq
	 * sets remote_awake before it completes, so re-check that: a lost ack
	 * must not count as a miss, or a handful of them would disable the
	 * wait on a coprocessor that is answering perfectly well.
	 */
	if (READ_ONCE(wake->remote_awake)) {
		WRITE_ONCE(wake->consecutive_timeouts, 0);
		return;
	}

	wake->timeouts++;

	/*
	 * Stop paying the timeout once it is clear nobody is listening. We keep
	 * signalling -- the bit is free and the coprocessor may yet come back,
	 * at which point the ack irq re-enables the wait.
	 */
	if (READ_ONCE(wake->consecutive_timeouts) + 1 >= SDL_IPC_WAKE_ACK_MAX_ATTEMPTS) {
		WRITE_ONCE(wake->wait_disabled, true);
		dev_err(wake->dev,
			"no wake ack after %d attempts at %dms; giving up on the ack and alerting without waiting\n",
			SDL_IPC_WAKE_ACK_MAX_ATTEMPTS, sdl_ipc_wake_ack_timeout_ms);
		return;
	}

	WRITE_ONCE(wake->consecutive_timeouts, READ_ONCE(wake->consecutive_timeouts) + 1);
	dev_warn_ratelimited(wake->dev, "no wake ack in %dms; alerting anyway\n",
			     sdl_ipc_wake_ack_timeout_ms);
}

int sdl_ipc_remote_wake_stats(struct sdl_ipc_remote_wake *wake, char *buf, size_t size)
{
	if (!wake)
		return scnprintf(buf, size, "\nremote_wake: none\n");

	return scnprintf(buf, size,
			 "\nremote_wake: sw6100 ack_irq=%d awake=%d waiting=%d requests=%u waits=%u timeouts=%u\n",
			 wake->ack_irq, !!READ_ONCE(wake->remote_awake),
			 !READ_ONCE(wake->wait_disabled),
			 wake->requests, wake->waits, wake->timeouts);
}

int sdl_ipc_remote_wake_probe(struct sdl_ipc_instance *sdl_instance,
			      struct sdl_ipc_remote_wake **wakep)
{
	struct device *dev = &sdl_instance->spi->dev;
	struct device_node *of_node = dev->of_node;
	struct sdl_ipc_remote_wake *wake;
	int ret;

	*wakep = NULL;

	if (!of_property_present(of_node, "qcom,smem-states")) {
		dev_info(dev, "no sdl-wake smem state; remote wake left to request-rdy-out\n");
		return 0;
	}

	wake = devm_kzalloc(dev, sizeof(*wake), GFP_KERNEL);
	if (!wake)
		return -ENOMEM;

	wake->dev = dev;
	init_completion(&wake->ack);

	wake->state = devm_qcom_smem_state_get(dev, "sdl-wake", &wake->state_bit);
	if (IS_ERR(wake->state))
		return dev_err_probe(dev, PTR_ERR(wake->state),
				     "failed to get sdl-wake smem state\n");

	wake->ack_irq = of_irq_get_byname(of_node, "sdl-wake-ack");
	if (wake->ack_irq == -EPROBE_DEFER)
		return wake->ack_irq;

	if (wake->ack_irq > 0) {
		/*
		 * smp2p maps its inbound bits as nested-thread irqs
		 * (smp2p.c, irq_set_nested_thread()), so the handler must be
		 * the threaded one -- a primary-only request is rejected with
		 * -EINVAL. The edge type comes from the DT specifier.
		 */
		ret = devm_request_threaded_irq(dev, wake->ack_irq, NULL,
						sdl_ipc_wake_ack_isr, IRQF_ONESHOT,
						"sdl-wake-ack", wake);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to request sdl-wake-ack irq\n");
	} else {
		dev_info(dev, "no sdl-wake-ack irq; alerting without waiting for the remote\n");
	}

	*wakep = wake;
	return 0;
}
