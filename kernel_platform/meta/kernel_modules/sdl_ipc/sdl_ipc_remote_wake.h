/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sdl_ipc remote wake service
 *
 * Copyright (c) 2025, Meta Platforms, Inc. All rights reserved.
 */
#ifndef _SDL_IPC_REMOTE_WAKE_H_
#define _SDL_IPC_REMOTE_WAKE_H_

#include <linux/kconfig.h>
#include <linux/types.h>

struct sdl_ipc_instance;
struct sdl_ipc_remote_wake;

/*
 * On some platforms we cannot drive the pad wired to the remote processor's
 * wake-capable input, because that pad belongs to another subsystem. A remote
 * wake service asks whoever owns it to wake the remote on our behalf, and
 * reports back once the remote is genuinely up, so that request-rdy-out is not
 * raised before it can be seen.
 *
 * The datalink knows nothing about how that conversation happens. See Kconfig
 * for the available providers.
 */

#if IS_ENABLED(CONFIG_SDL_IPC_REMOTE_WAKE)

/**
 * sdl_ipc_remote_wake_probe() - claim this platform's remote wake service
 * @sdl_instance: owning instance; supplies the device and its of_node
 * @wakep: set to the service handle, or to NULL when the DT does not wire one
 *         up and request-rdy-out is the only signalling path
 *
 * Return: 0 on success, including when no service is wired up; negative errno
 * otherwise. -EPROBE_DEFER is possible and must be propagated.
 */
int sdl_ipc_remote_wake_probe(struct sdl_ipc_instance *sdl_instance,
			      struct sdl_ipc_remote_wake **wakep);

/**
 * sdl_ipc_remote_wake_request() - ask for the remote to be awake, and wait
 * @wake: service handle; NULL is a no-op
 *
 * Returns once the remote processor can receive, or once waiting has been
 * given up on. Callers alert either way, so there is no failure to report.
 *
 * @note May sleep.
 */
void sdl_ipc_remote_wake_request(struct sdl_ipc_remote_wake *wake);

/**
 * sdl_ipc_remote_wake_stats() - render service counters for sysfs
 * @wake: service handle; NULL renders as "none"
 * @buf: destination
 * @size: bytes available in @buf
 *
 * Return: number of characters written, as scnprintf().
 */
int sdl_ipc_remote_wake_stats(struct sdl_ipc_remote_wake *wake, char *buf, size_t size);

#else /* !CONFIG_SDL_IPC_REMOTE_WAKE */

static inline int sdl_ipc_remote_wake_probe(struct sdl_ipc_instance *sdl_instance,
					    struct sdl_ipc_remote_wake **wakep)
{
	*wakep = NULL;
	return 0;
}

static inline void sdl_ipc_remote_wake_request(struct sdl_ipc_remote_wake *wake)
{
}

static inline int sdl_ipc_remote_wake_stats(struct sdl_ipc_remote_wake *wake,
					    char *buf, size_t size)
{
	return 0;
}

#endif /* CONFIG_SDL_IPC_REMOTE_WAKE */

#endif /* _SDL_IPC_REMOTE_WAKE_H_ */
