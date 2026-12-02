/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sdl_ipc wake attribution
 *
 * Copyright (c) 2026, Meta Platforms, Inc. All rights reserved.
 */
#ifndef _SDL_IPC_WAKE_H_
#define _SDL_IPC_WAKE_H_

#include <linux/spinlock.h>
#include <linux/types.h>

#define SDL_IPC_WAKE_NO_OWNER U32_MAX

struct sdl_ipc_instance;
struct sdl_ipc_hdr;

struct sdl_ipc_wake_state {
	/* Serializes the complete global and per-session attribution state. */
	spinlock_t lock;
	u64 wake_id;
	bool pm_suspended;
	bool wake_pending;
	bool wake_episode_active;
	bool wake_ws_held;
	u32 owner_session;
	u64 physical_wakes;
	u64 attributed_wakes;
	u64 control_wakes;
	u64 unattributed_wakes;
	u64 attribution_errors;
};

void sdl_ipc_wake_init(struct sdl_ipc_instance *sdl);
void sdl_ipc_wake_cleanup(struct sdl_ipc_instance *sdl);
void sdl_ipc_wake_irq(struct sdl_ipc_instance *sdl, int irq);
void sdl_ipc_wake_suspend_complete(struct sdl_ipc_instance *sdl);
void sdl_ipc_wake_resume(struct sdl_ipc_instance *sdl);
void sdl_ipc_wake_observe_rx(struct sdl_ipc_instance *sdl,
			     const struct sdl_ipc_hdr *hdr,
			     int result, bool synced);
void sdl_ipc_wake_link_error(struct sdl_ipc_instance *sdl,
			     const char *reason);

int sdl_ipc_wake_sysfs_init(struct sdl_ipc_instance *sdl);
void sdl_ipc_wake_sysfs_remove(struct sdl_ipc_instance *sdl);

#endif
