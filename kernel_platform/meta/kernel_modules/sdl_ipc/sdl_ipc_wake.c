// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026, Meta Platforms, Inc. All rights reserved.
 */

#include "sdl_ipc.h"

#include <linux/kernel.h>
#include <linux/sysfs.h>

struct sdl_ipc_wake_packet {
	u64 wake_id;
	bool wake_packet;
};

static bool sdl_ipc_wake_complete_locked(struct sdl_ipc_wake_state *wake)
{
	bool relax = wake->wake_ws_held;

	wake->wake_pending = false;
	wake->wake_ws_held = false;
	return relax;
}

void sdl_ipc_wake_init(struct sdl_ipc_instance *sdl)
{
	spin_lock_init(&sdl->wake.lock);
	sdl->wake.owner_session = SDL_IPC_WAKE_NO_OWNER;
}

void sdl_ipc_wake_cleanup(struct sdl_ipc_instance *sdl)
{
	unsigned long flags;
	bool relax;

	spin_lock_irqsave(&sdl->wake.lock, flags);
	relax = sdl->wake.wake_ws_held;
	sdl->wake.wake_ws_held = false;
	sdl->wake.wake_pending = false;
	sdl->wake.wake_episode_active = false;
	sdl->wake.pm_suspended = false;
	spin_unlock_irqrestore(&sdl->wake.lock, flags);

	if (relax)
		__pm_relax(sdl->wake_ws);
}

void sdl_ipc_wake_irq(struct sdl_ipc_instance *sdl, int irq)
{
	u64 wake_id = 0;
	bool started = false;

	/* The request-ready handler is threaded, so IRQ state need not be saved. */
	spin_lock(&sdl->wake.lock);
	if (sdl->wake.pm_suspended && !sdl->wake.wake_episode_active) {
		/* RX can run immediately after the IRQ, so publish after the hold. */
		__pm_stay_awake(sdl->wake_ws);
		sdl->wake.wake_ws_held = true;
		sdl->wake.wake_id++;
		sdl->wake.physical_wakes++;
		sdl->wake.wake_pending = true;
		sdl->wake.wake_episode_active = true;
		sdl->wake.owner_session = SDL_IPC_WAKE_NO_OWNER;
		wake_id = sdl->wake.wake_id;
		started = true;
	}
	spin_unlock(&sdl->wake.lock);

	if (started)
		dev_info(&sdl->spi->dev, "SDL_WAKE_IRQ id=%llu irq=%d\n",
			 wake_id, irq);
}

void sdl_ipc_wake_suspend_complete(struct sdl_ipc_instance *sdl)
{
	unsigned long flags;
	u64 wake_id = 0;
	bool incomplete = false;

	spin_lock_irqsave(&sdl->wake.lock, flags);
	/*
	 * The wake source can still be held if the prior physical wake never
	 * produced a classifiable packet. Close that episode before publishing
	 * the new suspended state. Keeping wake.lock across __pm_relax() prevents
	 * the threaded IRQ from starting a new episode whose hold would then be
	 * released here.
	 */
	if (sdl->wake.wake_pending) {
		wake_id = sdl->wake.wake_id;
		sdl->wake.unattributed_wakes++;
		sdl->wake.attribution_errors++;
		incomplete = true;
		if (sdl_ipc_wake_complete_locked(&sdl->wake))
			__pm_relax(sdl->wake_ws);
	}
	sdl->wake.wake_episode_active = false;
	sdl->wake.owner_session = SDL_IPC_WAKE_NO_OWNER;
	sdl->wake.pm_suspended = true;
	spin_unlock_irqrestore(&sdl->wake.lock, flags);

	if (incomplete)
		dev_info(&sdl->spi->dev,
			 "SDL_WAKE_UNATTRIBUTED id=%llu error=1 reason=suspend\n",
			 wake_id);
}

void sdl_ipc_wake_resume(struct sdl_ipc_instance *sdl)
{
	unsigned long flags;

	spin_lock_irqsave(&sdl->wake.lock, flags);
	sdl->wake.pm_suspended = false;
	spin_unlock_irqrestore(&sdl->wake.lock, flags);
}

static void sdl_ipc_wake_get_packet(struct sdl_ipc_instance *sdl,
				    struct sdl_ipc_wake_packet *packet)
{
	unsigned long flags;

	memset(packet, 0, sizeof(*packet));

	spin_lock_irqsave(&sdl->wake.lock, flags);
	packet->wake_id = sdl->wake.wake_id;
	packet->wake_packet = sdl->wake.wake_pending;
	spin_unlock_irqrestore(&sdl->wake.lock, flags);
}

static void
sdl_ipc_wake_account_payload(struct sdl_ipc_instance *sdl,
			     const struct sdl_ipc_wake_packet *packet,
			     unsigned int session_index, unsigned int bytes,
			     u32 *wake_packet_seen)
{
	struct sdl_ipc_session *session;
	unsigned long flags;
	u32 session_bit;

	if (!bytes || session_index >= sdl->num_sessions)
		return;

	session = &sdl->sessions[session_index];
	session_bit = BIT(session_index);

	spin_lock_irqsave(&sdl->wake.lock, flags);
	if (!sdl->wake.wake_episode_active ||
	    packet->wake_id != sdl->wake.wake_id)
		goto out;

	if (packet->wake_packet && sdl->wake.wake_pending) {
		if (sdl->wake.owner_session == SDL_IPC_WAKE_NO_OWNER) {
			sdl->wake.owner_session = session_index;
			session->causal_wake_count++;
			session->owner_bytes += bytes;
			session->last_wake_id = packet->wake_id;
		} else if (sdl->wake.owner_session == session_index) {
			session->owner_bytes += bytes;
			session->last_wake_id = packet->wake_id;
		} else {
			if (!(*wake_packet_seen & session_bit))
				session->coalesced_wake_count++;
			session->coalesced_bytes += bytes;
			session->last_wake_id = packet->wake_id;
		}
		*wake_packet_seen |= session_bit;
	} else if (!sdl->wake.wake_pending &&
		   sdl->wake.owner_session != SDL_IPC_WAKE_NO_OWNER &&
		   sdl->wake.owner_session != session_index) {
		session->piggyback_fragments++;
		session->piggyback_bytes += bytes;
		session->last_wake_id = packet->wake_id;
	}

out:
	spin_unlock_irqrestore(&sdl->wake.lock, flags);
}

static void
sdl_ipc_wake_finish_packet(struct sdl_ipc_instance *sdl,
			   const struct sdl_ipc_wake_packet *packet,
			   bool has_data, unsigned int owner_bytes)
{
	unsigned long flags;
	const char *owner_name = NULL;
	bool unattributed = false;
	bool relax = false;

	if (!packet->wake_packet)
		return;

	spin_lock_irqsave(&sdl->wake.lock, flags);
	if (!sdl->wake.wake_pending ||
	    packet->wake_id != sdl->wake.wake_id)
		goto out;

	if (has_data && sdl->wake.owner_session < sdl->num_sessions) {
		owner_name = sdl->sessions[sdl->wake.owner_session].name;
		sdl->wake.attributed_wakes++;
	} else {
		sdl->wake.unattributed_wakes++;
		unattributed = true;
	}
	relax = sdl_ipc_wake_complete_locked(&sdl->wake);

out:
	spin_unlock_irqrestore(&sdl->wake.lock, flags);

	if (relax)
		__pm_relax(sdl->wake_ws);

	if (owner_name)
		dev_info(&sdl->spi->dev,
			 "SDL_WAKE_OWNER id=%llu owner=%s bytes=%u\n",
			 packet->wake_id, owner_name, owner_bytes);
	else if (unattributed)
		dev_info(&sdl->spi->dev,
			 "SDL_WAKE_UNATTRIBUTED id=%llu error=0 reason=empty\n",
			 packet->wake_id);
}

static void sdl_ipc_wake_control(struct sdl_ipc_instance *sdl)
{
	unsigned long flags;
	u64 wake_id = 0;
	bool completed = false;
	bool relax = false;

	spin_lock_irqsave(&sdl->wake.lock, flags);
	if (sdl->wake.wake_pending) {
		wake_id = sdl->wake.wake_id;
		sdl->wake.control_wakes++;
		completed = true;
		relax = sdl_ipc_wake_complete_locked(&sdl->wake);
	}
	spin_unlock_irqrestore(&sdl->wake.lock, flags);

	if (relax)
		__pm_relax(sdl->wake_ws);
	if (completed)
		dev_info(&sdl->spi->dev, "SDL_WAKE_CONTROL id=%llu\n", wake_id);
}

static void sdl_ipc_wake_unattributed(struct sdl_ipc_instance *sdl,
				      bool attribution_error,
				      const char *reason)
{
	unsigned long flags;
	u64 wake_id = 0;
	bool completed = false;
	bool relax = false;

	spin_lock_irqsave(&sdl->wake.lock, flags);
	if (sdl->wake.wake_pending) {
		wake_id = sdl->wake.wake_id;
		sdl->wake.unattributed_wakes++;
		if (attribution_error)
			sdl->wake.attribution_errors++;
		completed = true;
		relax = sdl_ipc_wake_complete_locked(&sdl->wake);
	}
	spin_unlock_irqrestore(&sdl->wake.lock, flags);

	if (relax)
		__pm_relax(sdl->wake_ws);
	if (completed)
		dev_info(&sdl->spi->dev,
			 "SDL_WAKE_UNATTRIBUTED id=%llu error=%u reason=%s\n",
			 wake_id, attribution_error, reason);
}

static bool sdl_ipc_wake_transport_valid(const struct sdl_ipc_hdr *hdr,
					 u8 hdr_format, u16 hdr_len)
{
	const struct sdl_ipc_transport_hdr *transport_hdr;
	unsigned int notifs_len;
	unsigned int remaining_data_len;

	notifs_len = hdr_format * sizeof(struct sdl_ipc_notif);
	if (notifs_len > hdr_len)
		return false;

	remaining_data_len = hdr_len - notifs_len;
	transport_hdr = (const struct sdl_ipc_transport_hdr *)
			(hdr->payload + notifs_len);

	while (remaining_data_len >= sizeof(*transport_hdr)) {
		if (sizeof(*transport_hdr) + transport_hdr->size >
		    remaining_data_len)
			return false;

		remaining_data_len -= sizeof(*transport_hdr) + transport_hdr->size;
		transport_hdr = (const struct sdl_ipc_transport_hdr *)
				(transport_hdr->payload + transport_hdr->size);
	}

	return true;
}

void sdl_ipc_wake_observe_rx(struct sdl_ipc_instance *sdl,
			     const struct sdl_ipc_hdr *hdr,
			     int result, bool synced)
{
	const struct sdl_ipc_transport_hdr *transport_hdr;
	struct sdl_ipc_wake_packet packet;
	unsigned int remaining_data_len;
	unsigned int notifs_len;
	unsigned int owner_bytes = 0;
	u32 wake_packet_seen = 0;
	u32 owner = SDL_IPC_WAKE_NO_OWNER;
	u16 hdr_crc;
	bool hdr_retry;
	bool has_data = false;
	u8 hdr_format;
	u16 hdr_len;

	/* Observe the completed packet without changing link-layer decisions. */
	sdl_ipc_from_hdr(hdr, &hdr_crc, &hdr_retry, &hdr_format, &hdr_len);
	(void)hdr_retry;

	if (hdr_len + sizeof(*hdr) > sdl->datalink.local_mtu) {
		sdl_ipc_wake_unattributed(sdl, true, "header");
		return;
	}

	if (sdl_ipc_calc_hdr_crc((struct sdl_ipc_hdr *)hdr) != hdr_crc) {
		if (result)
			sdl_ipc_wake_unattributed(sdl, true, "crc");
		return;
	}

	if (hdr_format > SDL_IPC_HDR_FMT_MAX_NOTIF) {
		sdl_ipc_wake_control(sdl);
		return;
	}

	if (result || !synced ||
	    !sdl_ipc_wake_transport_valid(hdr, hdr_format, hdr_len)) {
		sdl_ipc_wake_unattributed(sdl, true, "transport");
		return;
	}

	sdl_ipc_wake_get_packet(sdl, &packet);
	notifs_len = hdr_format * sizeof(struct sdl_ipc_notif);
	remaining_data_len = hdr_len - notifs_len;
	transport_hdr = (const struct sdl_ipc_transport_hdr *)
			(hdr->payload + notifs_len);

	while (remaining_data_len >= sizeof(*transport_hdr)) {
		if (transport_hdr->size &&
		    transport_hdr->channel < sdl->num_sessions) {
			has_data = true;
			if (packet.wake_packet) {
				if (owner == SDL_IPC_WAKE_NO_OWNER)
					owner = transport_hdr->channel;
				if (owner == transport_hdr->channel)
					owner_bytes += transport_hdr->size;
			}
			sdl_ipc_wake_account_payload(sdl, &packet,
						     transport_hdr->channel,
						     transport_hdr->size,
						     &wake_packet_seen);
		}

		remaining_data_len -= sizeof(*transport_hdr) + transport_hdr->size;
		transport_hdr = (const struct sdl_ipc_transport_hdr *)
				(transport_hdr->payload + transport_hdr->size);
	}

	sdl_ipc_wake_finish_packet(sdl, &packet, has_data, owner_bytes);
}

void sdl_ipc_wake_link_error(struct sdl_ipc_instance *sdl,
			     const char *reason)
{
	sdl_ipc_wake_unattributed(sdl, true, reason);
}

static ssize_t sdl_wake_stats_sysfs_read(struct kobject *kobj,
					 struct kobj_attribute *attr,
					 char *buf)
{
	struct sdl_ipc_instance *sdl = container_of(attr,
						     struct sdl_ipc_instance,
						     sdl_wake_stats_attr);
	unsigned long flags;
	ssize_t len = 0;
	int i;

	spin_lock_irqsave(&sdl->wake.lock, flags);
	len += sysfs_emit_at(buf, len, "version 1\n");
	len += sysfs_emit_at(buf, len,
		"physical_wakes attributed_wakes control_wakes unattributed_wakes attribution_errors pending\n");
	len += sysfs_emit_at(buf, len, "%llu %llu %llu %llu %llu %u\n\n",
		sdl->wake.physical_wakes,
		sdl->wake.attributed_wakes,
		sdl->wake.control_wakes,
		sdl->wake.unattributed_wakes,
		sdl->wake.attribution_errors,
		sdl->wake.wake_pending);
	len += sysfs_emit_at(buf, len,
		"name causal_wakes coalesced_wakes owner_bytes coalesced_bytes piggyback_fragments piggyback_bytes last_wake_id\n");

	for (i = 0; i < sdl->num_initialized_sessions; i++) {
		struct sdl_ipc_session *session = &sdl->sessions[i];

		len += sysfs_emit_at(buf, len,
			"%s %llu %llu %llu %llu %llu %llu %llu\n",
			session->name,
			session->causal_wake_count,
			session->coalesced_wake_count,
			session->owner_bytes,
			session->coalesced_bytes,
			session->piggyback_fragments,
			session->piggyback_bytes,
			session->last_wake_id);
	}
	spin_unlock_irqrestore(&sdl->wake.lock, flags);

	return len;
}

int sdl_ipc_wake_sysfs_init(struct sdl_ipc_instance *sdl)
{
	int ret;

	sdl->sdl_wake_stats_attr.attr.name = "sdl_wake_stats";
	sdl->sdl_wake_stats_attr.attr.mode = 0444;
	sdl->sdl_wake_stats_attr.show = sdl_wake_stats_sysfs_read;
	sdl->sdl_wake_stats_attr.store = NULL;

	sysfs_attr_init(&sdl->sdl_wake_stats_attr.attr);
	ret = sysfs_create_file(sdl->status_in_kobject,
				&sdl->sdl_wake_stats_attr.attr);
	if (ret) {
		dev_err(&sdl->spi->dev,
			"%s: failed to create sdl_wake_stats; ret=%d\n",
			__func__, ret);
		return ret;
	}

	sdl->sdl_wake_stats_sysfs_created = true;
	return 0;
}

void sdl_ipc_wake_sysfs_remove(struct sdl_ipc_instance *sdl)
{
	if (!sdl->sdl_wake_stats_sysfs_created)
		return;

	sysfs_remove_file(sdl->status_in_kobject,
			  &sdl->sdl_wake_stats_attr.attr);
	sdl->sdl_wake_stats_sysfs_created = false;
}
