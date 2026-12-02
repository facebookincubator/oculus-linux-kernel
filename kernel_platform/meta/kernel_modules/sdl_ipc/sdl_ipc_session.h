// SPDX-License-Identifier: GPL-2.0
/*
 * sdl_ipc session
 *
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */
#ifndef _SDL_IPC_SESSION_H_
#define _SDL_IPC_SESSION_H_

#include <linux/atomic.h>
#include <linux/circ_buf.h>
#include <linux/rtmutex.h>
#include <linux/completion.h>
#include <linux/rpmsg.h>

#define SDL_IPC_SESSION_DFLT_RINGBUFFER_SIZE	(2048)
#define SDL_IPC_SESSION_MAX_COUNT		(32)
#define SDL_IPC_SESSION_MAX_PRIORITY		(127)

struct sdl_ipc_instance;
struct sdl_ipc_notif;

struct sdl_ipc_session {
	struct sdl_ipc_instance *sdl_instance;

	/* unique name for the session */
	const char *name;

	/* index used for SDL notifs/data transmissions */
	unsigned int index;

	/* session apis will be accessed by multiple threads */
	struct rt_mutex session_lock;

	/* lock specifically to prevent overlapping writes */
	struct rt_mutex write_lock;

	/* used to notify writers that new tx buf space is available */
	struct completion tx_avail_completion;

	/* between 0 and 127 (higher value = higher priority) */
	u32 priority;

	/* We stream data into/out of circular buffers */
	/* pending bytes for transmit */
	struct circ_buf ringbuf_tx;
	/* unprocessed bytes we've received */
	struct circ_buf ringbuf_rx;

	u32 ringbuf_tx_size; /* must be power of 2 */
	u32 ringbuf_rx_size; /* must be power of 2 */

	/*
	 * We inform the remote processor of newly-available rx ringbuf space
	 * via keeping track of credits. Likewise we keep track of how many
	 * credits the remote processor has advertised as available for us to
	 * transmit.
	 */
	int credits_tx; /* currently-known tx credits */
	int credits_rx_pending; /* as-of-now unadvertised rx credits */

	/* we enable sessions while datalink synced, disable while desynced */
	bool enabled;

	bool open_status_remote;
	bool open_status_local;
	bool open_status_pending;

	/* set to true when session cleanup is in progress */
	atomic_t cleanup_in_progress;

	/* rpmsg-related members */
	struct device_node *rpmsg_of_node;
	struct rpmsg_device rpmsg;
	struct rpmsg_endpoint ept;
	atomic_t destruction_announced;
	size_t rpmsg_bytes_reading;

	/* statistics via sysfs */
	u32 total_rx_count;
	u64 total_rx_bytes;
	u32 total_tx_count;
	u64 total_tx_bytes;

	struct wakeup_source *ws;

	/* AP-local wake attribution statistics, protected by wake.lock. */
	u64 causal_wake_count;
	u64 coalesced_wake_count;
	u64 owner_bytes;
	u64 coalesced_bytes;
	u64 piggyback_fragments;
	u64 piggyback_bytes;
	u64 last_wake_id;
};

int sdl_ipc_session_get_count_from_of(struct sdl_ipc_instance *sdl_instance,
				      unsigned int *count);

int sdl_ipc_session_init(struct sdl_ipc_instance *sdl_instance);

int sdl_ipc_session_cleanup(struct sdl_ipc_instance *sdl_instance);

int sdl_ipc_session_post_sync(struct sdl_ipc_session *session);
int sdl_ipc_session_post_dsync(struct sdl_ipc_session *session);

int sdl_ipc_session_process_notif(struct sdl_ipc_session *session, struct sdl_ipc_notif* notif);

int sdl_ipc_session_build_notif(struct sdl_ipc_session *session, struct sdl_ipc_notif *notif);

int sdl_ipc_session_process_data(struct sdl_ipc_session *session,
				 const u8 *data,
				 unsigned int size);

bool sdl_ipc_session_is_pending_work(struct sdl_ipc_session *session);

int sdl_ipc_session_drain_rx_buf_to_rpmsg(struct sdl_ipc_session *session);

/*
 * returns:
 * < 0 on error
 * >= 0 (number of pending credits) on success
 */
int sdl_ipc_session_drain_pending_rx_credits(struct sdl_ipc_session *session);

/*
 * returns:
 * < 0 on error
 * >= 0 (number of bytes drained and written to buf) on success
 */
int sdl_ipc_session_drain_pending_tx(struct sdl_ipc_session *session,
				     u8 *buf,
				     int max_size);

int sdl_ipc_session_try_write(struct sdl_ipc_session *session,
			      u8 *buf,
			      int size,
			      bool take_write_lock);

int sdl_ipc_session_write(struct sdl_ipc_session *session,
			  u8 *buf,
			  int size,
			  unsigned int timeout_ms);

int sdl_ipc_session_reset_credits(struct sdl_ipc_session *session);
#endif
