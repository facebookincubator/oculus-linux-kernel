// SPDX-License-Identifier: GPL-2.0
/*
 * sdl_ipc datalink
 *
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */
#ifndef _SDL_IPC_DATALINK_H_
#define _SDL_IPC_DATALINK_H_

#include <linux/gpio/consumer.h>
#include <linux/spi/spi.h>
#include <linux/bits.h>
#include <linux/rtmutex.h>
#include <linux/atomic.h>

#include "sdl_ipc_remote_wake.h"

#define SDL_IPC_DATALINK_DFLT_MTU	(256)

/*
 * datalink state flags
 *
 * multiple flags can be set simultaneously
 */

/* no status set */
#define SDL_IPC_DL_S_IDLE		(0x00000000)

/* the local processor is requesting work */
#define SDL_IPC_DL_S_LCL_REQ		(0)

/* the remote processor is requesting work */
#define SDL_IPC_DL_S_RMT_REQ		(1)

/* we have an ongoing SPI transaction */
#define SDL_IPC_DL_S_SPI_PEND		(2)

/* a SPI transaction has completed but hasn't been processed */
#define SDL_IPC_DL_S_SPI_DONE		(3)

/* a SPI transaction reported failure */
#define SDL_IPC_DL_S_SPI_FAIL		(4)

/* we're currently synced with remote processor */
#define SDL_IPC_DL_S_SYNCED		(5)

/* we've detected a CRC mismatch (so we want to request a retry) */
#define SDL_IPC_DL_S_CRC_ERR		(6)

/* we've received a retry request from the remote processor */
#define SDL_IPC_DL_S_RMT_RETRY		(7)

/* we're willing to attempt retransmission twice */
#define SDL_IPC_DL_S_RMT_RETRY_FIRST	(8)

/* track irq history for 16ms */
#ifdef CONFIG_HZ_100
# define IRQ_HISTORY_SIZE	(2)
#elif CONFIG_HZ_250
# define IRQ_HISTORY_SIZE	(4)
#elif CONFIG_HZ_1000
# define IRQ_HISTORY_SIZE	(16)
# warn "TODO: Fix sdl_ipc_irq_history_update() to avoid iterating over the list IRQ_HISTORY_SIZE times."
#else
# error "Unsupported"
#endif

struct sdl_ipc_instance;

struct sdl_ipc_datalink_irq_history {
	struct list_head list;

	unsigned long ts;
	unsigned short count;
};

struct sdl_ipc_datalink {
	struct sdl_ipc_instance *sdl_instance;

	u16 local_mtu; /* MTU of this SDL instance */
	u16 mtu; /* Negotiated MTU with remote instance */

	/* Used to inform remote processor we desire to transmit */
	struct gpio_descs *gpio_request_ready_out;

	/*
	 * Optional service that wakes the remote processor for us on platforms
	 * where we cannot drive the pad wired to its wake-capable input. NULL
	 * when this platform or this board has none, in which case
	 * request-rdy-out is the only signalling path.
	 */
	struct sdl_ipc_remote_wake *remote_wake;
	bool req_rdy_out_active;

	/* Used by remote processor to inform us it would like to transmit */
	struct gpio_desc *gpio_request_ready_in;
	/* irq number associated with gpio_request_ready_in */
	int irq_request_ready_in;
	/* Whether the ready_in irq is enabled or not */
	bool ready_in_irq_enabled;

	/* disable any retry-related logic, opting instead to trigger desyncs */
	bool disable_retry_logic;

	/* rx buffer matching our local MTU size */
	u8 *rx_buf;

	/*
	 * Two tx buffers matching our local MTU size each.
	 * we have multiple to facilitate retransmit requests following issues
	 * such as checksum mismatches on the remote processor.
	 */
	u8 *tx_bufs[2];

	/* structs for use with the async SPI transfer API */
	struct spi_transfer s_transfer;
	struct spi_message s_message;

	/*
	 * The state flags form the basis on which our datalink state machine
	 * operates (see SDL_IPC_DL_S_* definitions).
	 *
	 * To avoid the need of a lock, we'll guarantee that we only access this
	 * state member via atomic bitmask operations.
	 */
	unsigned long state;

	/* current tx_bufs[] index we're using (alternates between 0/1) */
	int tx_buf_index;

	/* prevent double-running stop() function */
	bool running;

	/* indicates we're in a pm suspended state */
	bool suspended;

	/* flag to help avoid races during driver removal/shutdown */
	bool removal;

	/* prevent races with driver detach, pm, SM , etc. */
	struct rt_mutex lock;

	/* used to detect timeouts which will stall our state machine */
	struct kthread_delayed_work alert_in_timeout_work;
	unsigned int alert_in_timeout_count;

	/*
	 * Time accumulated in the desynced state, exported to userspace as
	 * /sys/kernel/<devname>/ms_in_desync. Advances one timeout period per
	 * elapsed timeout and resets to 0 the moment the remote answers, so it
	 * reads 0 whenever the link is healthy. subsys_controller uses it to
	 * decide the remote is wedged and needs a reset.
	 */
	unsigned int desync_ms;

	/*
	 * Defuse a stale alert_in_timeout_work WITHOUT a synchronous cancel from
	 * the IRQ handler (which deadlocked against free_irq()/synchronize_irq()
	 * running inside the work). The IRQ handler bumps
	 * alert_in_resp_gen on every MCU response; the work snapshots it into
	 * alert_in_armed_gen each time it is (re)armed and skips remediation if the
	 * generation advanced in the meantime.
	 */
	atomic_t alert_in_resp_gen;
	int alert_in_armed_gen;

	/*
	 * True while alert_in_timeout_work has a deadline pending. Needed because
	 * the generations alone cannot distinguish "nothing armed yet" from "armed
	 * and still unanswered": both read alert_in_resp_gen == alert_in_armed_gen.
	 * Cleared by the work when it runs; see sdl_ipc_datalink_set_req_rdy_out().
	 */
	bool alert_in_deadline_active;

	struct list_head irq_history_lh;
	struct sdl_ipc_datalink_irq_history irq_history[IRQ_HISTORY_SIZE];
	unsigned long last_poll_ts;
	bool polling_enabled;
};

int sdl_ipc_datalink_init(struct sdl_ipc_instance *sdl_instance,
			  struct sdl_ipc_datalink *datalink);

int sdl_ipc_datalink_run(struct sdl_ipc_datalink *datalink);
int sdl_ipc_datalink_stop(struct sdl_ipc_datalink *datalink);
int sdl_ipc_datalink_remove(struct sdl_ipc_datalink *datalink);

int sdl_ipc_datalink_suspend(struct sdl_ipc_datalink *datalink);
int sdl_ipc_datalink_resume(struct sdl_ipc_datalink *datalink);

int sdl_ipc_datalink_request_work(struct sdl_ipc_datalink *datalink);
int sdl_ipc_datalink_process_state_machine(struct sdl_ipc_datalink *datalink);
#endif
