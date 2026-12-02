// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */

#include "sdl_ipc.h"

#include <linux/of.h>
#include <linux/sched.h>
#include <uapi/linux/sched/types.h>

/*
 * This function runs on our transport kthread.
 * Our transport/datalink state machine is run from this context.
 */
static void sdl_ipc_transport_work(struct kthread_work *work)
{
	struct sdl_ipc_transport *transport;
	struct sdl_ipc_instance *sdl_instance;
	int ret;

	transport = container_of(work, struct sdl_ipc_transport,
				 transport_work);
	sdl_instance = transport->sdl_instance;

	dev_dbg(&sdl_instance->spi->dev, "%s\n", __func__);

	/* allow the datalink layer's state machine to execute */
	ret = sdl_ipc_datalink_process_state_machine(&sdl_instance->datalink);
	if (ret)
		dev_warn(&sdl_instance->spi->dev,
			 "%s: datalink process state machine failed; ret=%d\n",
			 __func__, ret);

	/* decrement wake source refcount now that this work item is complete */
	sdl_ipc_pm_relax(sdl_instance);
}

static void sdl_ipc_transport_drain_sessions_rx(struct kthread_work *work)
{
	struct sdl_ipc_transport *transport;
	struct sdl_ipc_instance *sdl_instance;
	int i;
	int ret;

	transport = container_of(work, struct sdl_ipc_transport,
				 session_rx_drain_work);
	sdl_instance = transport->sdl_instance;

	dev_dbg(&sdl_instance->spi->dev, "%s\n", __func__);

	/*
	 * Give each session a chance to drain additional data from its rx
	 * ringbuffer to any rpmsg endpoint registered.
	 */
	for (i = 0; i < sdl_instance->num_sessions; i++) {
		struct sdl_ipc_session *session = &sdl_instance->sessions[i];

		ret = sdl_ipc_session_drain_rx_buf_to_rpmsg(session);
		if (ret) {
			dev_err(&sdl_instance->spi->dev,
				"%s: (s=%s) drain_rx_to_rpmsg; ret=%d\n",
				__func__, session->name, ret);
			/* keep trying other sessions */
		}
	}

	/* decrement wake source refcount now that this work item is complete */
	sdl_ipc_pm_relax(sdl_instance);
}

int sdl_ipc_transport_init(struct sdl_ipc_instance *sdl_instance,
			   struct sdl_ipc_transport *transport)
{
	struct sdl_ipc_session *chosen_session;
	struct sdl_ipc_session *test_session;
	bool *priority_sorted_flags;
	s64 highest_priority;
	s32 transport_task_rt_priority;
	int i;
	int j;
	int ret;

	if (!sdl_instance || !transport)
		return -EINVAL;

	dev_info(&sdl_instance->spi->dev, "%s\n", __func__);

	transport->sdl_instance = sdl_instance;

	rt_mutex_init(&transport->lock);
	transport->suspended = false;

	/*
	 * The transport layer will be responsible for handling session
	 * transmission priority. To make this task simpler, we will sort an
	 * array of session pointers based on their priority values (highest to
	 * lowest priority).
	 */
	transport->num_sessions = sdl_instance->num_sessions;
	transport->priority_sorted_sessions = devm_kzalloc(&sdl_instance->spi->dev,
							   sizeof(struct sdl_ipc_stream *) * transport->num_sessions,
							   GFP_KERNEL);
	if (!transport->priority_sorted_sessions) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to allocate sorted sessions array\n",
			__func__);
		return -ENOMEM;
	}

	/* temp array we use to mark if given session has already been sorted */
	priority_sorted_flags = kzalloc(sizeof(bool) * transport->num_sessions,
					GFP_KERNEL);

	/*
	 * O(n^2) time complexity sort, but we only do it once and on a small
	 * array.
	 */
	for (i = 0; i < transport->num_sessions; i++) {
		int chosen_session_idx;
		chosen_session = NULL;
		highest_priority = -1;

		for (j = 0; j < transport->num_sessions; j++) {
			test_session = &sdl_instance->sessions[j];
			if (!priority_sorted_flags[j] &&
			    test_session->priority > highest_priority) {
				chosen_session = test_session;
				chosen_session_idx = j;
				highest_priority = chosen_session->priority;
			}
		}

		if (unlikely(!chosen_session)) {
			/* we shouldn't ever hit this */
			BUG();
		}
		transport->priority_sorted_sessions[i] = chosen_session;
		priority_sorted_flags[chosen_session_idx] = true;
	}
	kfree(priority_sorted_flags);

	/*
	 * Now we'll initialize our kthread worker for our transport layer. This
	 * worker will handle effectively all processing at the transport and
	 * underlying datalink layers.
	 */
	kthread_init_worker(&transport->transport_worker);
	kthread_init_work(&transport->transport_work, sdl_ipc_transport_work);
	kthread_init_work(&transport->session_rx_drain_work, sdl_ipc_transport_drain_sessions_rx);
	transport->transport_task = kthread_run(kthread_worker_fn,
						&transport->transport_worker,
						"sdl_t_%s",
						dev_name(&sdl_instance->spi->dev));
	if (IS_ERR(transport->transport_task)) {
		ret = PTR_ERR(transport->transport_task);
		dev_err(&sdl_instance->spi->dev,
			"%s: failed k_thread_run; ret=%d\n",
			__func__, ret);
		return ret;
	}

	/*
	 * We support optionally specifying a realtime priority in the device
	 * tree.
	 */
	ret = of_property_read_s32(sdl_instance->spi->dev.of_node,
				   "transport-task-rt-priority",
				   &transport_task_rt_priority);
	if (!ret) {
		struct sched_param sp;

		dev_info(&sdl_instance->spi->dev,
			 "%s: transport_task_rt_priority=%d\n",
			 __func__, transport_task_rt_priority);
		sp.sched_priority = transport_task_rt_priority;

		ret = sched_setscheduler(transport->transport_task,
					 SCHED_FIFO,
					 &sp);
		if (ret) {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: failed to configure rt priority; ret=%d\n",
				 __func__, ret);
			/* We will allow the driver to continue operating */
		}

		/*
		 * configure the spi controller to use realtime scheduler for
		 * pump thread
		 */
		sdl_instance->spi->rt = true;
	}

	return 0;
}

int sdl_ipc_transport_cleanup(struct sdl_ipc_transport *transport)
{
	int ret;

	dev_info(&transport->sdl_instance->spi->dev,
		 "%s\n", __func__);

	/* prevent further operations using transport layer kworker thread */
	rt_mutex_lock(&transport->lock);
	transport->removal = true;
	rt_mutex_unlock(&transport->lock);

	kthread_flush_worker(&transport->transport_worker);

	ret = kthread_stop(transport->transport_task);
	if (ret) {
		dev_err(&transport->sdl_instance->spi->dev,
			"%s: kthread_stop failed; ret=%d\n",
			__func__, ret);
		return ret;
	}

	return 0;
}

int sdl_ipc_transport_suspend(struct sdl_ipc_transport *transport)
{
	dev_dbg(&transport->sdl_instance->spi->dev,
		"%s\n", __func__);

	rt_mutex_lock(&transport->lock);
	transport->suspended = true;
	rt_mutex_unlock(&transport->lock);

	/* ensure no ongoing work */
	kthread_flush_worker(&transport->transport_worker);

	return 0;
}

int sdl_ipc_transport_resume(struct sdl_ipc_transport *transport)
{
	int ret;
	dev_dbg(&transport->sdl_instance->spi->dev,
		"%s\n", __func__);

	rt_mutex_lock(&transport->lock);
	transport->suspended = false;
	rt_mutex_unlock(&transport->lock);

	/* we need to kick the state machine back off following resume */
	ret = sdl_ipc_transport_trigger_state_machine(transport, true);
	if (ret)
		dev_err(&transport->sdl_instance->spi->dev,
			"%s: failed SM trigger; ret=%d\n", __func__, ret);

	/* likewise resume rx ringbuf draining to userspace */
	ret |= sdl_ipc_transport_trigger_session_rx_drain_work(transport);
	if (ret)
		dev_err(&transport->sdl_instance->spi->dev,
			"%s: failed rx drain trigger; ret=%d\n", __func__, ret);

	return ret;
}

int sdl_ipc_transport_trigger_state_machine(struct sdl_ipc_transport *transport, bool lock_transport)
{
	bool queued;

	if (!transport)
		return -EINVAL;

	if (lock_transport)
		rt_mutex_lock(&transport->lock);
	/* pm hooks will reschedule this work during resume */
	if (transport->suspended || transport->removal)
		goto exit;

	/* any time we have pending work, be sure to prevent autosuspend */
	sdl_ipc_pm_stay_awake(transport->sdl_instance);

	queued = kthread_queue_work(&transport->transport_worker,
				    &transport->transport_work);
	/* if work item was already pending, avoid wakesource refcount leak */
	if (!queued)
		sdl_ipc_pm_relax(transport->sdl_instance);
exit:
	if (lock_transport)
		rt_mutex_unlock(&transport->lock);
	return 0;
}

int sdl_ipc_transport_trigger_session_rx_drain_work(struct sdl_ipc_transport *transport)
{
	bool queued;

	if (!transport)
		return -EINVAL;

	rt_mutex_lock(&transport->lock);
	/* pm hooks will reschedule this work during resume */
	if (transport->suspended || transport->removal)
		goto exit;

	/* any time we have pending work, be sure to prevent autosuspend */
	sdl_ipc_pm_stay_awake(transport->sdl_instance);

	queued = kthread_queue_work(&transport->transport_worker,
				    &transport->session_rx_drain_work);
	/* if work item was already pending, avoid wakesource refcount leak */
	if (!queued)
		sdl_ipc_pm_relax(transport->sdl_instance);
exit:
	rt_mutex_unlock(&transport->lock);
	return 0;
}

int sdl_ipc_transport_process_rx(struct sdl_ipc_transport *transport,
				 const struct sdl_ipc_hdr *hdr)
{
	struct sdl_ipc_instance *sdl_instance;
	unsigned int notifs_len;
	u16 hdr_crc;
	bool hdr_retry;
	u8 hdr_format;
	u16 hdr_len;
	const struct sdl_ipc_notif *notif_iter;
	int i;
	struct sdl_ipc_session *session;
	unsigned int remaining_data_len = 0;
	struct sdl_ipc_transport_hdr *transport_hdr;
	int ret = 0;
	bool pending_session_tx = false;

	if (!transport || !hdr)
		return -EINVAL;

	sdl_instance = transport->sdl_instance;

	/* get length from the header */
	sdl_ipc_from_hdr(hdr,
			 &hdr_crc,
			 &hdr_retry,
			 &hdr_format,
			 &hdr_len);

	if (hdr_format > SDL_IPC_HDR_FMT_MAX_NOTIF) {
		dev_warn(&sdl_instance->spi->dev,
			 "%s: exceeded max expected notifs; ignoring pkt\n",
			 __func__);
		return -EINVAL;
	}

	/*
	 * Sanity check that our packet length is sufficient for the reported
	 * number of notifs.
	 */
	notifs_len = hdr_format * sizeof(struct sdl_ipc_notif);
	if (notifs_len > hdr_len) {
		dev_warn(&sdl_instance->spi->dev,
			 "%s: packet not sufficiently large for reported number of notifs\n",
			 __func__);
		return -EINVAL;
	}

	/*
	 * Now we can iterate through the notifs to report them to the relevant
	 * session.
	 */
	notif_iter = (const struct sdl_ipc_notif *)hdr->payload;
	for (i = 0; i < hdr_format; i++) {
		// get next notif in host byte-order
		struct sdl_ipc_notif notif = sdl_ipc_notif_ntoh(notif_iter);

		if (notif.channel < sdl_instance->num_sessions) {
			session = &sdl_instance->sessions[notif.channel];
			ret = sdl_ipc_session_process_notif(session, &notif);
			if(ret < 0) {
				dev_warn(&sdl_instance->spi->dev, "%s: notif process error (%d)\n", __func__, ret);
				continue;
			}
		} else {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: notif channel too large (%hhu)\n",
				 __func__, notif.channel);
		}

		/* moving on to next notif */
		notif_iter++;
	}

	/*
	 * Now let's see if there's any leftover payload in the packet. If so,
	 * that means it should be data payloads for the session layer.
	 */
	remaining_data_len = hdr_len - notifs_len;
	transport_hdr = (struct sdl_ipc_transport_hdr *)(hdr->payload + notifs_len);

	while (remaining_data_len >= sizeof(struct sdl_ipc_transport_hdr)) {
		/* sanity check that reported dlen doesn't overflow our buf */
		if (sizeof(*transport_hdr) + transport_hdr->size > remaining_data_len) {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: transport_header size(%hhu) larger than remaining pkt\n",
				 __func__, transport_hdr->size);
			ret = -EINVAL;
			break;
		}

		/* sanity check that the reported channel is valid */
		if (transport_hdr->channel < sdl_instance->num_sessions) {
			/* pass the data up to the session layer */
			session = &sdl_instance->sessions[transport_hdr->channel];
			sdl_ipc_session_process_data(session,
						     transport_hdr->payload,
						     transport_hdr->size);
		} else {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: transport_header contains invalid channel(%hhu); ignoring\n",
				 __func__, transport_hdr->channel);
		}

		/* determine how many bytes are left in packet */
		remaining_data_len -= sizeof(*transport_hdr) + transport_hdr->size;
		/* point to next transport header */
		transport_hdr = (struct sdl_ipc_transport_hdr *)(transport_hdr->payload + transport_hdr->size);
	}

	/*
	 * Determine if anything at the session layer is pending transmission.
	 * If so, we'll be sure to alert the datalink layer.
	 */
	for (i = 0; i < sdl_instance->num_sessions; i++) {
		session = &sdl_instance->sessions[i];
		if (sdl_ipc_session_is_pending_work(session)) {
			pending_session_tx = true;
			break;
		}
	}

	if (pending_session_tx)
		sdl_ipc_datalink_request_work(&sdl_instance->datalink);

	return ret;
}

int sdl_ipc_transport_process_tx(struct sdl_ipc_transport *transport,
				 struct sdl_ipc_hdr *hdr,
				 unsigned int payload_bytes_avail)
{
	struct sdl_ipc_instance *sdl_instance;
	struct sdl_ipc_notif *notif_iter;
	unsigned int notif_count = 0;
	struct sdl_ipc_transport_hdr *transport_hdr;
	struct sdl_ipc_session *session;
	unsigned int orig_payload_bytes_avail = payload_bytes_avail;
	int i;
	int ret;

	if (!transport || !hdr)
		return -EINVAL;

	sdl_instance = transport->sdl_instance;

	/*
	 * Here's the game plan for building a packet to transmit to the remote:
	 *
	 * First step is to check each of our sessions for if they have pending
	 * notifs. For example, if they've finished processing some prior data,
	 * they need to advertise those freed up rx buffer credits to the remote
	 * processor for the sake of flow control.
	 *
	 * Once we've added any notifs, we'll move onto data payloads. In this
	 * scenario we'll go in order of priority. For as long as we have room
	 * remaining in our payload_bytes_avail, we'll append transport headers
	 * with the sessions' tx payloads.
	 *
	 * Finally, we'll populate the main sdl header.
	 */

	/* First stage: notifs */
	notif_iter = (struct sdl_ipc_notif *)hdr->payload;
	for (i = 0; i < sdl_instance->num_sessions; i++) {
		if (notif_count > SDL_IPC_HDR_FMT_MAX_NOTIF) {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: we shouldn't be exceeding MAX_NOTIF...\n",
				 __func__);
			break;
		}

		if (payload_bytes_avail < sizeof(*notif_iter)) {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: we shouldn't run out of space for notifs...\n",
				 __func__);
			break;
		}

		session = &sdl_instance->sessions[i];
		struct sdl_ipc_notif notif = {0};
		ret = sdl_ipc_session_build_notif(session, &notif);
		if(unlikely(ret < 0)) {
			dev_warn(&sdl_instance->spi->dev, "%s: failed to get pending credits for session(%d); ret=%d\n",
				__func__, i, ret);
			continue;
		}
		if(likely(ret == 0)) {
			// no notif from this session
			continue;
		}

		// add notif to outgoing message in network byte-order
		*notif_iter = sdl_ipc_notif_hton(&notif);
		payload_bytes_avail -= sizeof(notif);

		notif_count++;
		notif_iter++; /* next notif slot */
	}

	/* now we're going to iterate through in priority order for payloads */
	transport_hdr = (struct sdl_ipc_transport_hdr *)notif_iter;

	for (i = 0; i < transport->num_sessions; i++) {
		int payloads_per_session = 5; /* we can tune this if need be (maybe eventually via dts) */
		bool full_break = false;

		/*
		 * The reason this inner loop exists is to allow multiple
		 * payloads from high priority sessions.
		 *
		 * Each payload is limited to 255 bytes max, so we should allow
		 * multiple per session to facilitate larger high priority
		 * transfers.
		 *
		 * Note that if our MTU is small then this doesn't really make a
		 * difference anyway. But this does make a difference for larger
		 * MTUs (e.g. 2KB).
		 */
		while (payloads_per_session--) {
			int max_size;
			int bytes_drained;

			session = transport->priority_sorted_sessions[i];

			/*
			 * Make sure we're at least able to write the transport header
			 * and a small payload.
			 */
			if (payload_bytes_avail < sizeof(*transport_hdr) + SDL_IPC_TRANSPORT_MIN_PAYLOAD_SIZE) {
				full_break = true;
				break;
			}

			max_size = min((int)(payload_bytes_avail - sizeof(*transport_hdr)),
				       (int)SDL_IPC_TRANSPORT_MAX_PAYLOAD_SIZE);

			/*
			 * Let's attempt to train bytes from the sessions tx
			 * ringbuffer.
			 */
			bytes_drained = sdl_ipc_session_drain_pending_tx(session,
									 transport_hdr->payload,
									 max_size);

			if (unlikely(bytes_drained < 0)) {
				dev_warn(&sdl_instance->spi->dev,
					 "%s: failed to drain bytes for session(%u); ret=%d\n",
					 __func__, session->index, bytes_drained);
				break;
			} else if (likely(bytes_drained == 0)) {
				/* the session doesn't need to transmit anything */
				break;
			} else if (unlikely(bytes_drained > max_size)) {
				dev_err(&sdl_instance->spi->dev,
					"%s: session(%u) reported byte_drained(%d) larger than max_size(%d)\n",
					__func__, session->index,
					bytes_drained, max_size);
				/*
				 * This is a blatant bug in the session layer
				 * code, and means it wrote beyond the buffer...
				 */
				BUG();
				break;
			}

			/* build the transport header now */
			transport_hdr->channel = (u8)session->index;
			transport_hdr->size = (u8)bytes_drained;

			payload_bytes_avail -= sizeof(*transport_hdr) + transport_hdr->size;
			transport_hdr = (struct sdl_ipc_transport_hdr *)(transport_hdr->payload + transport_hdr->size);
		}

		if (full_break)
			break;
	}

	/* finally, we can build the sdl datalink header and be done */
	sdl_ipc_make_hdr(hdr,
			 false,
			 notif_count,
			 orig_payload_bytes_avail - payload_bytes_avail);

	return 0;
}

int sdl_ipc_transport_post_sync(struct sdl_ipc_transport *transport)
{
	int ret;
	int i;

	if (!transport)
		return -EINVAL;

	dev_info(&transport->sdl_instance->spi->dev,
		 "%s: enabling sessions\n", __func__);

	for (i = 0; i < transport->num_sessions; i++) {
		ret = sdl_ipc_session_post_sync(&transport->sdl_instance->sessions[i]);
		if (ret)
			dev_err(&transport->sdl_instance->spi->dev,
				"%s: failed post_sync for session=%d; ret=%d\n",
				__func__, i, ret);

		ret = sdl_ipc_session_reset_credits(&transport->sdl_instance->sessions[i]);
		if (ret)
			dev_err(&transport->sdl_instance->spi->dev,
				"%s: failed resetting session=%d credits; ret=%d\n",
				__func__, i, ret);
	}

	return 0;
}

int sdl_ipc_transport_post_dsync(struct sdl_ipc_transport *transport)
{
	int ret;
	int i;

	if (!transport)
		return -EINVAL;

	dev_info_ratelimited(&transport->sdl_instance->spi->dev,
			     "%s: disabling sessions\n", __func__);

	for (i = 0; i < transport->num_sessions; i++) {
		ret = sdl_ipc_session_post_dsync(&transport->sdl_instance->sessions[i]);
		if (ret)
			dev_err(&transport->sdl_instance->spi->dev,
				"%s: failed post_sync for session=%d; ret=%d\n",
				__func__, i, ret);
	}

	return 0;
}
