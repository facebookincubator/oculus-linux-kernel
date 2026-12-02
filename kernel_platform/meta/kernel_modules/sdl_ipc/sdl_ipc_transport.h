// SPDX-License-Identifier: GPL-2.0
/*
 * sdl_ipc transport
 *
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */
#ifndef _SDL_IPC_TRANSPORT_H_
#define _SDL_IPC_TRANSPORT_H_

#include <linux/kthread.h>
#include <linux/rtmutex.h>

#define SDL_IPC_TRANSPORT_MAX_PAYLOAD_SIZE	(255)
#define SDL_IPC_TRANSPORT_MIN_PAYLOAD_SIZE	(8)

/*
 * The transport layer handles data payloads. Each payload is prepended by a
 * 2-byte header, consisting of channel ID and payload length. A single transfer
 * at the datalink layer can consist of multiple data and notif payloads though.
 */
struct sdl_ipc_transport_hdr {
	u8 channel; /* AKA session id */
	u8 size; /* in bytes */
	u8 payload[];
} __packed;

struct sdl_ipc_instance;
struct sdl_ipc_session;
struct sdl_ipc_hdr;

struct sdl_ipc_transport {
	struct sdl_ipc_instance *sdl_instance;

	struct sdl_ipc_session **priority_sorted_sessions;
	unsigned int num_sessions;

	struct kthread_worker transport_worker;
	struct task_struct *transport_task;
	struct kthread_work transport_work;
	struct kthread_work session_rx_drain_work;

	/* prevent races with pm suspend/resume */
	struct rt_mutex lock;
	bool suspended;
	/* transport layer mid-cleanup */
	bool removal;
};

int sdl_ipc_transport_init(struct sdl_ipc_instance *sdl_instance,
			   struct sdl_ipc_transport *transport);

int sdl_ipc_transport_cleanup(struct sdl_ipc_transport *transport);

int sdl_ipc_transport_suspend(struct sdl_ipc_transport *transport);
int sdl_ipc_transport_resume(struct sdl_ipc_transport *transport);

int sdl_ipc_transport_trigger_state_machine(struct sdl_ipc_transport *transport, bool lock_transport);
int sdl_ipc_transport_trigger_session_rx_drain_work(struct sdl_ipc_transport *transport);

int sdl_ipc_transport_process_rx(struct sdl_ipc_transport *transport,
				 const struct sdl_ipc_hdr *hdr);

int sdl_ipc_transport_process_tx(struct sdl_ipc_transport *transport,
				 struct sdl_ipc_hdr *hdr,
				 unsigned int payload_bytes_avail);

int sdl_ipc_transport_post_sync(struct sdl_ipc_transport *transport);
int sdl_ipc_transport_post_dsync(struct sdl_ipc_transport *transport);
#endif
