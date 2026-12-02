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
#include <linux/completion.h>

#include "sdl_ipc_remote_wake.h"

/* Frames queued on the SPI core at once. Two is enough to keep the bus fed. */
#define SDL_IPC_RBP_INFLIGHT	2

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
/* Defined in sdl_ipc.h, which includes us -- so only the tag is visible here. */
struct rbp_status;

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

	/*
	 * What the remote advertised in its sync packet, SDL_IPC_SYNC_CAP_*.
	 * Zero until a sync arrives that declares the capability field, which is
	 * also what a remote too old to have one leaves it at. Cleared on desync
	 * so a peer that changes underneath us has to advertise again.
	 */
	u16 remote_caps;

	/*
	 * Set while the bus is handed over to RBP for bulk firmware streaming.
	 * We stop starting SDL transactions but tear nothing down, so sessions,
	 * credits and sync state all survive and no resync is needed on the way
	 * back. Guarded by datalink->lock.
	 */
	bool rbp;

	/*
	 * Handover requested, but the packet announcing it has not been built
	 * yet. Guarded by datalink->lock.
	 */
	bool rbp_pending;

	/*
	 * The handover packet has been built and handed to SPI but has not
	 * completed yet. Kept distinct from rbp_pending because "no transfer in
	 * flight" is also true *before* we send it -- keying off that alone
	 * stands us down without ever telling the remote, leaving it
	 * handshaking into a bus nobody is driving. Guarded by datalink->lock.
	 */
	bool rbp_handover_tx;

	/* Handover is a throughput measurement: the remote drops the frames. */
	bool rbp_bench;

	/* Frame-sized bounce buffers, only allocated while RBP is in use. */
	u8 *rbp_tx_buf;
	u8 *rbp_rx_buf;

	/*
	 * Frames in flight. spi_sync() costs ~2ms per frame beyond the wire time
	 * -- queueing, DMA mapping, and two context switches to sleep and wake
	 * this thread -- all of it serialised after the previous transfer ends.
	 * Keeping a second frame queued lets the SPI core start it the moment the
	 * bus frees up, so that cost overlaps clocking instead of adding to it.
	 */
	struct rbp_slot {
		u8 *tx;
		u8 *rx;
		struct spi_transfer xfer;
		struct spi_message msg;
		struct completion done;
		bool in_flight;
	} rbp_slots[SDL_IPC_RBP_INFLIGHT];
	u32 rbp_slot_idx;

	/*
	 * Frames are larger than the PAGE_SIZE chunks sysfs hands us, so payload
	 * is accumulated here across write() calls and only clocked out once a
	 * full frame is ready. A partial remainder rides out on the END frame.
	 */
	u8 *rbp_stage;
	u32 rbp_stage_len;

#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
	/*
	 * Per-stream timing breakdown, in ns. The bus is idle between frames and
	 * an analyzer sees nothing there, so the only way to attribute that gap is
	 * to measure the stages of the send path from inside.
	 */
	u64 rbp_ns_stage;	/* user buffer -> staging buffer */
	u64 rbp_ns_copy;	/* staging buffer -> frame buffer */
	u64 rbp_ns_crc;		/* crc32 over header + payload */
	u64 rbp_ns_spi;		/* spi_sync() */
	u64 rbp_ns_wait;	/* blocked waiting for a queued frame to retire */
	u64 rbp_ns_write;	/* whole rbp_data_write() call */
#endif /* CONFIG_SDL_IPC_PKT_STATS */

	/* Stream position, so successive writes chain into one image. */
	u32 rbp_offset;
	u32 rbp_seq;

	/*
	 * The furthest offset the receiver has confirmed, as opposed to the
	 * count of what has been queued. rbp_offset runs ahead by the pipeline
	 * depth and keeps climbing whether or not anything answers, so it is not
	 * evidence that the image is landing. Seeded from the userspace seek and
	 * advanced only by a status word that passed the magic check.
	 */
	u32 rbp_committed_off;

	/*
	 * The handover alert must fall before a later request can mean that the
	 * peer restarted. The IRQ latches a qualified request, delayed work checks
	 * that it remains asserted for 100 ms, and rbp_aborting stops new frames.
	 */
	bool rbp_alert_armed;
	atomic_t rbp_alert_pending;
	atomic_t rbp_aborting;
	struct kthread_delayed_work rbp_alert_work;

#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
	/*
	 * Per-packet timing breakdown for the ordinary SDL path, in ns.
	 *
	 * Same reasoning as the RBP counters above: between packets the bus is
	 * idle with CS deasserted, so an analyzer sees nothing and the only way to
	 * attribute the gap is from inside. The five span counters tile one packet
	 * period end to end -- alert -> submit -> completion -> rx -> next alert --
	 * so they can be compared against the 205us a 256-byte frame spends on the
	 * wire at 10MHz.
	 */
	u64 pkt_ns_alert;	/* previous rx done -> remote asserted alert */
	/*
	 * The subset of the above that we actually pay for: our alert out asserted
	 * -> remote alert in observed. pkt_ns_alert also covers stretches where we
	 * simply had nothing queued, which no amount of driver work would shorten,
	 * so only this span can justify touching the handshake.
	 */
	u64 pkt_ns_handshake;
	u64 pkt_ns_handshake_max;
	u32 pkt_handshake_count;
	u64 pkt_ns_irq_to_tx;	/* alert observed -> spi_async() submitted */
	u64 pkt_ns_spi;		/* spi_async() submit -> completion callback */
	u64 pkt_ns_cb_to_rx;	/* completion callback -> worker starts rx */
	u64 pkt_ns_rx;		/* process_rx(), i.e. crc + delivery upstack */
	u64 pkt_ns_alert_max;
	/*
	 * Both of these are bimodal, so the mean alone is misleading. The worker is
	 * shared with the rx drain and the alert-in timeout, which can queue ahead
	 * of a completion; and with retry logic disabled a single CRC error takes
	 * process_rx() through a dsync carrying multi-second sleeps.
	 */
	u64 pkt_ns_cb_to_rx_max;
	u64 pkt_ns_rx_max;
	u32 pkt_count;

	/*
	 * Cost of announcing a locally initiated transfer, split out because it is
	 * only paid when we start the exchange rather than on every packet. The
	 * wake request can block for the coprocessor to report the remote awake.
	 */
	u64 pkt_ns_wake;
	u64 pkt_ns_wake_max;
	u32 pkt_wake_count;
	u64 pkt_ns_gpio;
	u32 pkt_gpio_count;

	/* Timestamps backing the spans above; see sdl_ipc_datalink_stats_*(). */
	u64 pkt_ts_alert;
	u64 pkt_ts_req_out;
	u64 pkt_ts_submit;
	u64 pkt_ts_done;
	u64 pkt_ts_rx_end;
#endif /* CONFIG_SDL_IPC_PKT_STATS */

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

/* Zero the pkt_* counters so a measurement covers one known window. */
#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
void sdl_ipc_datalink_stats_reset(struct sdl_ipc_datalink *datalink);
#else
static inline void sdl_ipc_datalink_stats_reset(struct sdl_ipc_datalink *datalink) { }
#endif

/*
 * Hand the bus over to RBP for bulk firmware streaming, and take it back.
 *
 * Entering sends a SDL_IPC_HDR_FMT_RBP packet so the remote stands down at the
 * same point in the stream that we do, then stops us starting new SDL
 * transactions. Nothing is torn down, so leaving needs no resync -- we just
 * start transacting again.
 */
int sdl_ipc_datalink_rbp_enter(struct sdl_ipc_datalink *datalink, bool bench);
int sdl_ipc_datalink_rbp_send(struct sdl_ipc_datalink *datalink,
			      const void *payload,
			      u16 len,
			      u32 offset,
			      u32 seq,
			      u8 flags,
			      struct rbp_status *status_out);

/* Queue a frame without waiting for it; see the rbp_slots comment above. */
int sdl_ipc_datalink_rbp_send_async(struct sdl_ipc_datalink *datalink,
				    const void *payload,
				    u16 len,
				    u32 offset,
				    u32 seq,
				    struct rbp_status *status_out,
				    bool *status_valid);

/*
 * Wait for every queued frame to retire. last_out/have_last return the freshest
 * status seen while draining, which is the only trustworthy committed_off after
 * an error.
 */
int sdl_ipc_datalink_rbp_drain(struct sdl_ipc_datalink *datalink,
			       struct rbp_status *last_out,
			       bool *have_last);
int sdl_ipc_datalink_rbp_exit(struct sdl_ipc_datalink *datalink);
int sdl_ipc_datalink_rbp_abort(struct sdl_ipc_datalink *datalink);
#endif
