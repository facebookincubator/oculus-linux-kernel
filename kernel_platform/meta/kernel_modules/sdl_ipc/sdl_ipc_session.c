// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */

#include "sdl_ipc.h"
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/rpmsg.h>
#include <linux/string.h>

#include <drivers/rpmsg/rpmsg_internal.h>

/*
 * rpmsg_chrdev_register_device() hardcodes this string as its device override
 * string. We need to use the same string to unregister the rpmsg_device on
 * module remove.
 */
#define RPMSG_CHRDEV_OVERRIDE_NAME	"rpmsg_ctrl"

#define to_sdl_session(endpoint) (container_of((endpoint), struct sdl_ipc_session, ept))
#define to_sdl_session_from_rpdev(rpdev) (container_of((rpdev), struct sdl_ipc_session, rpmsg))

static ssize_t open_status_show(struct sdl_ipc_session *session, const bool *status, char *buf)
{
	bool open;

	rt_mutex_lock(&session->session_lock);
	open = *status;
	rt_mutex_unlock(&session->session_lock);

	return sysfs_emit(buf, "%d\n", open);
}

static ssize_t local_open_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sdl_ipc_session *session = to_sdl_session_from_rpdev(to_rpmsg_device(dev));

	return open_status_show(session, &session->open_status_local, buf);
}
static DEVICE_ATTR_RO(local_open);

static ssize_t remote_open_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sdl_ipc_session *session = to_sdl_session_from_rpdev(to_rpmsg_device(dev));

	return open_status_show(session, &session->open_status_remote, buf);
}
static DEVICE_ATTR_RO(remote_open);

static struct attribute *sdl_ipc_session_attrs[] = {
	&dev_attr_local_open.attr,
	&dev_attr_remote_open.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sdl_ipc_session);

static void sdl_ipc_session_notify_attr(struct sdl_ipc_session *session, const char *attr)
{
	if (session->enabled) {
		sysfs_notify(&session->rpmsg.dev.kobj, NULL, attr);
	}
}

static void sdl_ipc_session_op_destroy_ept(struct rpmsg_endpoint *ept);
static int sdl_ipc_session_op_send(struct rpmsg_endpoint *ept, void *data, int len);
static int sdl_ipc_session_op_trysend(struct rpmsg_endpoint *ept, void *data, int len);
static int sdl_ipc_session_op_sendto(struct rpmsg_endpoint *ept, void *data, int len, u32 dst);
static int sdl_ipc_session_op_trysendto(struct rpmsg_endpoint *ept, void *data, int len, u32 dst);
static int sdl_ipc_session_op_rx_done(struct rpmsg_endpoint *ept, void *data);
static struct rpmsg_endpoint *sdl_ipc_session_op_create_ept(struct rpmsg_device *rpdev,
							    rpmsg_rx_cb_t cb,
							    void *priv,
							    struct rpmsg_channel_info chinfo);
static int sdl_ipc_session_op_announce_destroy(struct rpmsg_device *rpdev);
static void sdl_ipc_session_update_rx_stat(struct sdl_ipc_session *sdl_session,
					   int bytes);
static void sdl_ipc_session_update_tx_stat(struct sdl_ipc_session *sdl_session,
					   int bytes);
static int sdl_ipc_session_init_sysfs(struct sdl_ipc_instance *sdl_instance);
static void sdl_ipc_session_remove_sysfs(struct sdl_ipc_instance *sdl_instance);

static const struct rpmsg_endpoint_ops sdl_ipc_session_endpoint_ops = {
	.destroy_ept = sdl_ipc_session_op_destroy_ept,
	.send = sdl_ipc_session_op_send,
	.trysend = sdl_ipc_session_op_trysend,
	.sendto = sdl_ipc_session_op_sendto,
	.trysendto = sdl_ipc_session_op_trysendto,
	.rx_done = sdl_ipc_session_op_rx_done,
};

static const struct rpmsg_device_ops sdl_ipc_session_device_ops = {
	.create_ept = sdl_ipc_session_op_create_ept,
	.announce_destroy = sdl_ipc_session_op_announce_destroy,
};

static void sdl_ipc_session_op_destroy_ept(struct rpmsg_endpoint *ept)
{
	struct sdl_ipc_session *session = to_sdl_session(ept);
	bool skip_locking = atomic_read(&session->destruction_announced);
	bool local_changed = false;
	int ret;

	dev_info(&session->sdl_instance->spi->dev,
		 "%s: session=\"%s\"\n",
		 __func__, session->name);

	/*
	 * If device destruction is in progress, don't lock/unlock the mutex.
	 * We already have it locked, so this is still safe.
	 */
	if (!skip_locking)
		rt_mutex_lock(&session->session_lock);

	memset(ept, 0, sizeof(*ept));

	/* update local state */
	local_changed = session->open_status_local;
	session->open_status_local = 0;
	session->open_status_pending = 1;

	/* reset rx buffer and give credits back */
	session->credits_rx_pending += CIRC_CNT(session->ringbuf_rx.head,
								   session->ringbuf_rx.tail,
								   session->ringbuf_rx_size);
	session->ringbuf_rx.head = 0;
	session->ringbuf_rx.tail = 0;

	/* reset rpmsg read counter */
	session->rpmsg_bytes_reading = 0;

	/* trigger state-machine to send disconnect notification */
	ret = sdl_ipc_datalink_request_work(&session->sdl_instance->datalink);
	if (ret) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s:  session=\"%s post destroy failed to schedule state machine; ret=%d\n",
			__func__, session->name, ret);
	}

	if (!skip_locking) {
		rt_mutex_unlock(&session->session_lock);
	} else {
		atomic_set(&session->destruction_announced, 0);
	}

	if (local_changed) {
		sdl_ipc_session_notify_attr(session, "local_open");
	}
}

static int sdl_ipc_session_op_send(struct rpmsg_endpoint *ept, void *data, int len)
{
	struct sdl_ipc_session *session = to_sdl_session(ept);
	int ret;

	ret = sdl_ipc_session_write(session, data, len, 5000);
	if (ret) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: write failed; ret=%d\n",
			__func__, ret);
		return ret;
	}
	return 0;
}

static int sdl_ipc_session_op_trysend(struct rpmsg_endpoint *ept, void *data, int len)
{
	struct sdl_ipc_session *session = to_sdl_session(ept);
	int ret;

	ret = sdl_ipc_session_try_write(session, data, len, true);
	if (ret) {
		if (ret != -ENOMEM)
			dev_err(&session->sdl_instance->spi->dev,
				"%s: try_write failed; ret=%d\n",
				__func__, ret);
		return ret;
	}
	return 0;
}

static int sdl_ipc_session_op_sendto(struct rpmsg_endpoint *ept, void *data, int len, u32 dst)
{
	struct sdl_ipc_session *session = to_sdl_session(ept);

	if (dst != session->index && dst != RPMSG_ADDR_ANY) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: dst=%u doesn't match endpt index=%u\n",
			__func__, dst, session->index);
		return -EINVAL;
	}
	return sdl_ipc_session_op_send(ept, data, len);
}

static int sdl_ipc_session_op_trysendto(struct rpmsg_endpoint *ept, void *data, int len, u32 dst)
{
	struct sdl_ipc_session *session = to_sdl_session(ept);

	if (dst != session->index && dst != RPMSG_ADDR_ANY) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: dst=%u doesn't match endpt index=%u\n",
			__func__, dst, session->index);
		return -EINVAL;
	}
	return sdl_ipc_session_op_trysend(ept, data, len);
}

static int sdl_ipc_session_op_rx_done(struct rpmsg_endpoint *ept, void *data)
{
	struct sdl_ipc_session *session = to_sdl_session(ept);
	int ret = 0;

	if (!session) {
		pr_err("%s: !session\n", __func__);
		return -EINVAL;
	}
	rt_mutex_lock(&session->session_lock);
	if (atomic_read(&session->cleanup_in_progress)) {
		dev_warn(&session->sdl_instance->spi->dev,
			 "%s: (%s) called mid session cleanup or while desynced\n",
			 __func__, session->name);
		goto err;
	}

	dev_dbg(&session->sdl_instance->spi->dev,
		"%s: (%s) bytes_reading=%zu\n",
		__func__, session->name, session->rpmsg_bytes_reading);

	if (session->rpmsg_bytes_reading == 0) {
		dev_warn(&session->sdl_instance->spi->dev,
			 "%s: (%s) called with rpmsg_bytes_reading == 0\n",
			 __func__, session->name);
		ret = -EINVAL;
		goto err;
	}

	/*
	 * Use rpmsg_bytes_reading to know how many bytes we've successfully
	 * drained from the rx ringbuffer.
	 *
	 * Increment the tail; note we can avoid modulo thanks to power
	 * of 2 ringbuf size enforcement.
	 */
	session->ringbuf_rx.tail += session->rpmsg_bytes_reading;
	session->ringbuf_rx.tail &= session->ringbuf_rx_size - 1;

	/* We'll need to advertise these credits */
	session->credits_rx_pending += session->rpmsg_bytes_reading;

	/* kick off advertising to remote proc that the credits are available */
	ret = sdl_ipc_datalink_request_work(&session->sdl_instance->datalink);
	if (ret) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: failed to schedule state machine; ret=%d\n",
			__func__, ret);
		goto err;
	}

	sdl_ipc_session_update_rx_stat(session, session->rpmsg_bytes_reading);

	/* kick off additional draining of the rx buffer */
	session->rpmsg_bytes_reading = 0;

	ret = sdl_ipc_transport_trigger_session_rx_drain_work(&session->sdl_instance->transport);
	if (ret) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: failed to schedule session_rx_drain_work; ret=%d\n",
			__func__, ret);
		goto err;
	}

err:
	rt_mutex_unlock(&session->session_lock);
	return ret;
}

static struct rpmsg_endpoint *sdl_ipc_session_op_create_ept(struct rpmsg_device *rpdev,
							    rpmsg_rx_cb_t cb,
							    void *priv,
							    struct rpmsg_channel_info chinfo)
{
	struct sdl_ipc_session *session = to_sdl_session(rpdev->ept);
	bool local_opened = false;
	int ret;

	rt_mutex_lock(&session->session_lock);
	if (atomic_read(&session->cleanup_in_progress)) {
		dev_warn(&session->sdl_instance->spi->dev,
			 "%s: (%s) called mid session cleanup or while desynced\n",
			 __func__, session->name);
		rt_mutex_unlock(&session->session_lock);
		return NULL;
	}

	/* sanity check that the name matches our session's */
	if (strcmp(chinfo.name, session->name)) {
		rt_mutex_unlock(&session->session_lock);
		dev_err(&session->sdl_instance->spi->dev,
			"%s: name mismatch \"%s\" != \"%s\"\n",
			__func__, chinfo.name, session->name);
		return NULL;
	}

	/* we only support one endpoint per session */
	if (session->ept.ops) {
		rt_mutex_unlock(&session->session_lock);
		dev_err(&session->sdl_instance->spi->dev,
			"%s: session=\"%s\" already has registered endpoint\n",
			__func__, session->name);
		return NULL;
	}

	memset(&session->ept, 0, sizeof(session->ept));

	/* make sure to reset pending rx state */
	session->rpmsg_bytes_reading = 0;

	session->ept.rpdev = rpdev;
	session->ept.cb = cb;
	session->ept.priv = priv;
	session->ept.ops = &sdl_ipc_session_endpoint_ops;
	/* we support deferred free'ing of callback rx bufs */
	session->ept.rx_done = true;
	session->open_status_local = 1;
	session->open_status_pending = 1;
	local_opened = true;

	/* trigger state-machine to send connect notification */
	ret = sdl_ipc_datalink_request_work(&session->sdl_instance->datalink);
	if (ret) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s:  session=\"%s failed to schedule state machine; ret=%d\n",
			__func__, session->name, ret);
	}

	/* we may have already had items in our rx ringbuffer */
	ret = sdl_ipc_transport_trigger_session_rx_drain_work(&session->sdl_instance->transport);
	if (ret) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: failed to sechedule session_rx_drain_work; ret=%d\n",
			__func__, ret);
		/* should still eventually recover */
	}

	rt_mutex_unlock(&session->session_lock);

	if (local_opened) {
		sdl_ipc_session_notify_attr(session, "local_open");
	}

	dev_info(&session->sdl_instance->spi->dev,
		 "%s: registered endpoint for session=\"%s\"\n",
		 __func__, session->name);

	return &session->ept;
}

static int sdl_ipc_session_op_announce_destroy(struct rpmsg_device *rpdev)
{
	struct sdl_ipc_session *session = to_sdl_session_from_rpdev(rpdev);

	dev_info(&session->sdl_instance->spi->dev,
		 "%s: session=\"%s\"\n",
		 __func__, session->name);
	/* signifies that destruction is in progress */
	atomic_set(&session->destruction_announced, 1);

	return 0;
}

static void sdl_ipc_session_rpmsg_release(struct device *dev)
{
	/* no-op */
}

int sdl_ipc_session_get_count_from_of(struct sdl_ipc_instance *sdl_instance,
				      unsigned int *count)
{
	struct device_node *child;
	struct device_node *node;
	const char *session_name;
	int ret;

	if (!sdl_instance || !count)
		return -EINVAL;

	dev_dbg(&sdl_instance->spi->dev, "%s\n", __func__);

	node = sdl_instance->spi->dev.of_node;

	*count = 0;

	/*
	 * We will iterate through all child nodes of the sdl of node. This will
	 * allow us to deduce the number of sessions defined.
	 */
	for_each_available_child_of_node(node, child) {
		/*
		 * if session-name is present, we assume this is a valid session
		 * node
		 */
		ret = of_property_read_string(child, "session-name",
					      &session_name);
		if (ret) {
			dev_err(&sdl_instance->spi->dev,
				"%s: unexpected child node without session-name\n",
				__func__);
		} else {
			(*count)++;
		}
	}

	return 0;
}

int sdl_ipc_session_init(struct sdl_ipc_instance *sdl_instance)
{
	struct device_node *child;
	struct device_node *node;
	struct sdl_ipc_session *session;
	u32 power_of_two;
	int ret;

	if (!sdl_instance || !sdl_instance->sessions)
		return -EINVAL;

	/*
	 * we'll iterate through every session node, parsing all relevant
	 * properties.
	 */
	node = sdl_instance->spi->dev.of_node;

	sdl_instance->num_initialized_sessions = 0;

	for_each_available_child_of_node(node, child) {
		/* sanity check our array bounds */
		if (sdl_instance->num_initialized_sessions >= sdl_instance->num_sessions) {
			dev_err(&sdl_instance->spi->dev,
				"%s: exceeded session count\n",
				__func__);
			ret = -ENXIO;
			goto err;
		}

		session = &sdl_instance->sessions[sdl_instance->num_initialized_sessions];
		session->index = sdl_instance->num_initialized_sessions;

		session->sdl_instance = sdl_instance;

		rt_mutex_init(&session->session_lock);
		rt_mutex_init(&session->write_lock);

		init_completion(&session->tx_avail_completion);

		/* determine session's name */
		ret = of_property_read_string(child, "session-name",
					      &session->name);
		if (ret) {
			dev_err(&sdl_instance->spi->dev,
				"%s: failed reading session-name; ret=%d\n",
				__func__, ret);
			goto err;
		}

		session->ws = wakeup_source_register(NULL,
						     session->name);

		/* determine session's priority */
		ret = of_property_read_u32(child, "priority",
					   &session->priority);
		if (ret) {
			dev_err(&sdl_instance->spi->dev,
				"%s: failed reading priority; ret=%d\n",
				__func__, ret);
			goto err;
		}

		if (session->priority > SDL_IPC_SESSION_MAX_PRIORITY) {
			dev_warn(&sdl_instance->spi->dev,
				 "%s: exceeded max priority; setting to %u\n",
				 __func__, SDL_IPC_SESSION_MAX_PRIORITY);
			session->priority = SDL_IPC_SESSION_MAX_PRIORITY;
		}

		/* determine tx and rx ringbuffer sizes */
		session->ringbuf_tx_size = SDL_IPC_SESSION_DFLT_RINGBUFFER_SIZE;
		session->ringbuf_rx_size = SDL_IPC_SESSION_DFLT_RINGBUFFER_SIZE;

		/* supplying in dts is optional, so no need to handle errors */
		of_property_read_u32(child, "tx-ringbuffer-bytes",
				     &session->ringbuf_tx_size);
		of_property_read_u32(child, "rx-ringbuffer-bytes",
				     &session->ringbuf_rx_size);

		/*
		 * ensure ringbuf sizes are powers of two in order to take
		 * advantage of circ_buf.h performance optimizations
		 */
		power_of_two = 1;
		while (power_of_two < session->ringbuf_tx_size) {
			power_of_two = power_of_two << 1;
			if (power_of_two >= 0x80000000)
				break;
		}
		session->ringbuf_tx_size = power_of_two;

		power_of_two = 1;
		while (power_of_two < session->ringbuf_rx_size) {
			power_of_two = power_of_two << 1;
			if (power_of_two >= 0x80000000)
				break;
		}
		session->ringbuf_rx_size = power_of_two;

		/* now we allocate the ring buffers */
		session->ringbuf_tx.buf = devm_kzalloc(&sdl_instance->spi->dev,
						       session->ringbuf_tx_size,
						       GFP_KERNEL);
		if (!session->ringbuf_tx.buf) {
			dev_err(&sdl_instance->spi->dev,
				"%s: failed allocating ringbuf_tx\n",
				__func__);
			ret = -ENOMEM;
			goto err;
		}

		session->ringbuf_rx.buf = devm_kzalloc(&sdl_instance->spi->dev,
						       session->ringbuf_rx_size,
						       GFP_KERNEL);
		if (!session->ringbuf_rx.buf) {
			dev_err(&sdl_instance->spi->dev,
				"%s: failed allocating ringbuf_rx\n",
				__func__);
			ret = -ENOMEM;
			goto err;
		}

		session->enabled = false;

		/* configure our rpmsg device (but don't register yet) */
		session->rpmsg_of_node = child;

		/* initialization of this session complete */
		dev_info(&sdl_instance->spi->dev,
			 "%s: parsed session name=%s idx=%u pri=%u tx_rb_sz=%u rx_rb_sz=%u\n",
			 __func__,
			 session->name,
			 session->index,
			 session->priority,
			 session->ringbuf_tx_size,
			 session->ringbuf_rx_size);

		sdl_instance->num_initialized_sessions++;
	}

	ret = sdl_ipc_session_init_sysfs(sdl_instance);

	if (ret)
		goto err;

	return 0;
err:
	if (sdl_ipc_session_cleanup(sdl_instance))
		dev_err(&sdl_instance->spi->dev,
			"%s: cleanup failed during error handling\n",
			__func__);

	return ret;
}

int sdl_ipc_session_cleanup(struct sdl_ipc_instance *sdl_instance)
{
	int i;
	int ret;
	int final_ret = 0;

	dev_info(&sdl_instance->spi->dev, "%s\n", __func__);

	sdl_ipc_session_remove_sysfs(sdl_instance);

	for (i = 0; i < sdl_instance->num_initialized_sessions; i++) {
		struct rpmsg_channel_info info;
		struct sdl_ipc_session *session = &sdl_instance->sessions[i];

		rt_mutex_lock(&session->write_lock);
		rt_mutex_lock(&session->session_lock);

		wakeup_source_unregister(session->ws);

		/* only require unregistering rpmsg if session enabled */
		if (!session->enabled) {
			rt_mutex_unlock(&session->write_lock);
			rt_mutex_unlock(&session->session_lock);
			continue;
		}

		strcpy(info.name, RPMSG_CHRDEV_OVERRIDE_NAME);
		info.src = RPMSG_ADDR_ANY;
		info.dst = session->index;

		atomic_set(&session->cleanup_in_progress, 1);

		/*
		 * Must unlock write and session locks to avoid deadlocks with
		 * rpmsg_char.c and rpmsg_ctrl.c
		 *
		 * cleanup_in_progress flag will avoid userspace actions using
		 * sessions already mid-cleanup.
		 */
		rt_mutex_unlock(&session->write_lock);
		rt_mutex_unlock(&session->session_lock);

		ret = rpmsg_unregister_device(&sdl_instance->spi->dev, &info);
		if (ret)
			dev_err(&sdl_instance->spi->dev,
				"%s: failed rpmsg_unregister_device during cleanup for session=%s; ret=%d\n",
				__func__, session->name, ret);
			/*
			 * We still want to continue trying to clean up other
			 * sessions though, so allow the loop to carry on.
			 */
	}

	return final_ret;
}

int sdl_ipc_session_post_sync(struct sdl_ipc_session *session)
{
	int ret = 0;
	struct sdl_ipc_instance *sdl_instance;

	if (!session)
		return -EINVAL;

	sdl_instance = session->sdl_instance;

	dev_dbg(&sdl_instance->spi->dev,
		"%s: (%s)\n",
		__func__, session->name);

	rt_mutex_lock(&session->session_lock);

	/* no-op if the session was already enabled */
	if (session->enabled) {
		dev_warn(&sdl_instance->spi->dev,
			"%s: (%s) already enabled\n",
			__func__, session->name);
		goto err;
	}

	/*
	 * We'll now register an rpmsg device to expose an rpmsg
	 * endpoint associated with this session. This is the mechanism
	 * by which other kernel drivers and ultimately userspace can
	 * write to and read from SDL sessions.
	 */
	memset(&session->rpmsg, 0, sizeof(session->rpmsg));
	session->rpmsg.ept = &session->ept;
	strncpy(session->rpmsg.id.name, session->name, RPMSG_NAME_SIZE);
	session->rpmsg.src = RPMSG_ADDR_ANY;
	session->rpmsg.dst = session->index;
	session->rpmsg.ops = &sdl_ipc_session_device_ops;
	session->rpmsg.dev.of_node = session->rpmsg_of_node;
	session->rpmsg.dev.release = sdl_ipc_session_rpmsg_release;
	session->rpmsg.dev.parent = &sdl_instance->spi->dev;
	session->rpmsg.dev.groups = sdl_ipc_session_groups;

	atomic_set(&session->cleanup_in_progress, 0);

	/*
	 * We use the ctrldev variant of rpmsg_register_device. The
	 * chardev driver exposes our device to userspace.
	 *
	 * TODO: If ever we want to have a kernel driver act as an rpmsg
	 * consumer for SDL, we'll want to add a dts property to control
	 * whether we use rpmsg_ctrldev_register_device or
	 * rpmsg_register_device for a given session.
	 */
	ret = rpmsg_ctrldev_register_device(&session->rpmsg);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: rpmsg device registration failed; ret=%d\n",
			__func__, ret);
		goto err;
	}

	/* we've successfully enabled the session */
	session->enabled = true;
	session->open_status_local = 0;
	session->open_status_pending = 1;

	dev_info(&sdl_instance->spi->dev,
		"%s: (%s) registered rpmsg device\n",
		__func__, session->name);

err:
	rt_mutex_unlock(&session->session_lock);
	return ret;
}

int sdl_ipc_session_post_dsync(struct sdl_ipc_session *session)
{
	int ret = 0;
	struct sdl_ipc_instance *sdl_instance;
	struct rpmsg_channel_info info;

	if (!session)
		return -EINVAL;

	sdl_instance = session->sdl_instance;

	dev_dbg(&sdl_instance->spi->dev,
		"%s: (%s)\n",
		__func__, session->name);

	rt_mutex_lock(&session->write_lock);
	rt_mutex_lock(&session->session_lock);

	/* no-op if the session was already disabled */
	if (!session->enabled) {
		dev_dbg(&sdl_instance->spi->dev,
			"%s: (%s) already disabled\n",
			__func__, session->name);
		rt_mutex_unlock(&session->session_lock);
		rt_mutex_unlock(&session->write_lock);
		goto err;
	}

	strcpy(info.name, RPMSG_CHRDEV_OVERRIDE_NAME);
	info.src = RPMSG_ADDR_ANY;
	info.dst = session->index;

	atomic_set(&session->cleanup_in_progress, 1);

	/*
	 * Must unlock write and session locks to avoid deadlocks with
	 * rpmsg_char.c and rpmsg_ctrl.c
	 *
	 * cleanup_in_progress flag will avoid userspace actions using
	 * sessions already mid-cleanup.
	 */
	rt_mutex_unlock(&session->session_lock);
	rt_mutex_unlock(&session->write_lock);

	ret = rpmsg_unregister_device(&sdl_instance->spi->dev, &info);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
			"%s: failed rpmsg_unregister_device during cleanup for session=%s; ret=%d\n",
			__func__, session->name, ret);
		goto err;
	}

	/* we've successfully disabled the session */
	session->enabled = false;
	session->open_status_local = 0;
	session->open_status_pending = 0;

	dev_info(&sdl_instance->spi->dev,
		"%s: (%s) unregistered rpmsg device\n",
		__func__, session->name);

err:
	return ret;
}

int sdl_ipc_session_process_notif(struct sdl_ipc_session *session, struct sdl_ipc_notif *notif)
{
	bool remote_changed = false;

	if (!session)
		return -EINVAL;

	rt_mutex_lock(&session->session_lock);

	session->credits_tx += notif->credit;

	if (notif->open && !session->open_status_remote) {
		// transition to open
		session->open_status_remote = true;
		remote_changed = true;
	} else if (!notif->open && session->open_status_remote) {
		// transition to closed
		session->open_status_remote = false;
		// clear tx buffer so we don't send after close
		session->ringbuf_tx.head = 0;
		session->ringbuf_tx.tail = 0;
		remote_changed = true;
	}

	dev_dbg(&session->sdl_instance->spi->dev,
		"%s: (%s) received notif open=(%d) credits=(%hu) total=(%d)\n",
		__func__, session->name,
		notif->open, notif->credit, session->credits_tx);

	rt_mutex_unlock(&session->session_lock);

	if (remote_changed) {
		sdl_ipc_session_notify_attr(session, "remote_open");
	}

	return 0;
}

int sdl_ipc_session_build_notif(struct sdl_ipc_session *session, struct sdl_ipc_notif *notif)
{
	if (!session)
		return -EINVAL;

	rt_mutex_lock(&session->session_lock);

	bool ready_to_notify = session->credits_rx_pending || session->open_status_pending;
	if(ready_to_notify) {
		notif->channel = session->index;
		// give open status
		notif->open = session->open_status_local;
		session->open_status_pending = false;
		// drain rx credit
		notif->credit = min_t(int, session->credits_rx_pending,
		      (int)SDL_IPC_CREDIT_VAL_LIMIT - 1);
		session->credits_rx_pending -= notif->credit;
	}
	rt_mutex_unlock(&session->session_lock);
	return (ready_to_notify) ? 1 : 0;
}

int sdl_ipc_session_drain_rx_buf_to_rpmsg(struct sdl_ipc_session *session)
{
	int ret = 0;
	int ret_cb = 0;
	int size_to_drain;

	if (!session)
		return -EINVAL;

	rt_mutex_lock(&session->session_lock);
	if (atomic_read(&session->cleanup_in_progress)) {
		dev_warn(&session->sdl_instance->spi->dev,
			 "%s: (%s) called mid session cleanup or while desynced\n",
			 __func__, session->name);
		rt_mutex_unlock(&session->session_lock);
		return -EPIPE;
	}

	size_to_drain = CIRC_CNT_TO_END(session->ringbuf_rx.head,
					session->ringbuf_rx.tail,
					session->ringbuf_rx_size);
	/*
	 * Here is where we pass the received buffers up the stack to the rpmsg
	 * endpoint (if it exists).
	 *
	 * Note that we provide a pointer directly into the ringbuffer. When the
	 * rx_done() op is called, we'll free up that ringbuffer space and
	 * provide the next buffer (if any).
	 */
	if (size_to_drain > 0 && session->ept.cb && session->rpmsg_bytes_reading == 0) {
		dev_dbg(&session->sdl_instance->spi->dev,
			"%s: (%s) %d\n",
			__func__, session->name, size_to_drain);
		session->rpmsg_bytes_reading = size_to_drain;
		ret_cb = session->ept.cb(&session->rpmsg,
					 session->ringbuf_rx.buf + session->ringbuf_rx.tail,
					 size_to_drain,
					 session->ept.priv,
					 session->index);
		if (ret_cb != RPMSG_DEFER && ret_cb != RPMSG_HANDLED &&
		    ret_cb != -EAGAIN) {
			dev_err(&session->sdl_instance->spi->dev,
				"%s: ept.cb() error; ret=%d\n",
				__func__, ret_cb);
			ret = ret_cb;
		}

		if (ret_cb == -EAGAIN) {
			dev_warn(&session->sdl_instance->spi->dev,
				 "%s: ept.cb() returned -EAGAIN, retrying later\n",
				 __func__);

			session->rpmsg_bytes_reading = 0;
			msleep(1);
			ret = sdl_ipc_transport_trigger_session_rx_drain_work(&session->sdl_instance->transport);
			if (ret)
				dev_err(&session->sdl_instance->spi->dev,
					"%s: failed to schedule session_rx_drain retry; ret=%d\n",
					__func__, ret);

		} else if (ret_cb != RPMSG_DEFER) {
			session->rpmsg_bytes_reading = 0;
			/*
			 * We'd normally do this in rx_done(), but we need to
			 * clean up now due to the failure or RPMSG_HANDLED
			 * code.
			 *
			 * Increment the tail; note we can avoid modulo thanks to power
			 * of 2 ringbuf size enforcement.
			 */
			session->ringbuf_rx.tail += size_to_drain;
			session->ringbuf_rx.tail &= session->ringbuf_rx_size - 1;

			/* We'll need to advertise these credits */
			session->credits_rx_pending += size_to_drain;
		}
	}

	rt_mutex_unlock(&session->session_lock);
	return ret;
}


int sdl_ipc_session_process_data(struct sdl_ipc_session *session,
				 const u8 *data,
				 unsigned int size)
{
	int ret = 0;
	int remaining_size = size;
	int avail_space;
	int space_to_end = 0;
	int size_to_fill;

	if (!session || !data || size < 1)
		return -EINVAL;

	rt_mutex_lock(&session->session_lock);

	/* keeping track of which sessions are receiving rx payloads */
	__pm_stay_awake(session->ws);

	/* only accept rx data if this end is open */
	if(!session->open_status_local) {
		dev_warn(&session->sdl_instance->spi->dev,
			"%s: (%s) local closed, droping %d rx bytes\n",
			__func__, session->name, size);
		/* give credits back */
		session->credits_rx_pending += size;
		ret = -ENOTCONN;
		goto err;
	}

	avail_space = CIRC_SPACE(session->ringbuf_rx.head,
				 session->ringbuf_rx.tail,
				 session->ringbuf_rx_size);

	/* start off with basic sanity check */
	if (size > avail_space) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: (%s) size(%u) > avail_space(%d); remote not honoring flow control?\n",
			__func__, session->name, size, avail_space);
		ret = -ENOMEM;
		goto err;
	}

	/* we loop in order to permit ringbuffer wraparound */
	do {
		space_to_end = CIRC_SPACE_TO_END(session->ringbuf_rx.head,
						 session->ringbuf_rx.tail,
						 session->ringbuf_rx_size);

		size_to_fill = min_t(int, space_to_end, remaining_size);

		memcpy(session->ringbuf_rx.buf + session->ringbuf_rx.head,
		       data,
		       size_to_fill);

		remaining_size -= size_to_fill;
		data += size_to_fill;

		/*
		 * Increment the head; note we can avoid modulo thanks to power
		 * of 2 ringbuf size enforcement.
		 */
		session->ringbuf_rx.head += size_to_fill;
		session->ringbuf_rx.head &= session->ringbuf_rx_size - 1;
	} while (remaining_size > 0);

	__pm_relax(session->ws);
	/*
	 * unlock here, since sdl_ipc_session_drain_rx_buf_to_rpmsg locks
	 * internally
	 */
	rt_mutex_unlock(&session->session_lock);

	/* See if we can provide any buffer to rpmsg endpoint (if registered) */
	ret = sdl_ipc_session_drain_rx_buf_to_rpmsg(session);
	if (ret) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: (%s) drain_rx_buf_to_rpmsg; ret=%d\n",
			 __func__, session->name, ret);
		return ret;
	}

	dev_dbg(&session->sdl_instance->spi->dev,
		"%s: (%s) consumed(%u) bytes\n",
		__func__, session->name, size);
	return 0;

err:
	__pm_relax(session->ws);
	rt_mutex_unlock(&session->session_lock);
	return ret;
}

bool sdl_ipc_session_is_pending_work(struct sdl_ipc_session *session)
{
	bool pending = false;

	if (!session)
		return false;

	/*
	 * If we need to transmit an rx credit notification or if we have bytes
	 * pending transmission, we declare that we're pending work.
	 */
	rt_mutex_lock(&session->session_lock);

	if (session->credits_rx_pending > 0 || session->open_status_pending ||
	    (session->ringbuf_tx.head != session->ringbuf_tx.tail && session->credits_tx >= SDL_IPC_TRANSPORT_MIN_PAYLOAD_SIZE))
		pending = true;

	rt_mutex_unlock(&session->session_lock);

	return pending;
}

int sdl_ipc_session_drain_pending_rx_credits(struct sdl_ipc_session *session)
{
	int drain;

	if (!session)
		return -EINVAL;

	/*
	 * Note that we be sure not to exceed the max credit value that can be
	 * advertised in a notif.
	 */
	rt_mutex_lock(&session->session_lock);

	drain = min_t(int, session->credits_rx_pending,
		      (int)SDL_IPC_CREDIT_VAL_LIMIT - 1);
	session->credits_rx_pending -= drain;

	rt_mutex_unlock(&session->session_lock);

	if (drain > 0)
		dev_dbg(&session->sdl_instance->spi->dev,
			"%s: (%s) draining %d pending rx credits\n",
			__func__, session->name, drain);
	return drain;
}

int sdl_ipc_session_drain_pending_tx(struct sdl_ipc_session *session,
				     u8 *buf,
				     int max_size)
{
	int drained_size = 0;
	int size_to_end = 0;
	int size_to_drain;

	if (!session || !buf || max_size < 1)
		return -EINVAL;

	/* We will attempt to drain whatever's in the buffer */
	rt_mutex_lock(&session->session_lock);

	/*
	 * There's no point in going further if we don't have pending bytes or
	 * if remote side lacks sufficient rx buffer space.
	 */
	if (session->ringbuf_tx.head == session->ringbuf_tx.tail ||
	    session->credits_tx < SDL_IPC_TRANSPORT_MIN_PAYLOAD_SIZE) {
		rt_mutex_unlock(&session->session_lock);
		return 0;
	}

	/* we loop to allow us to circle around the front of ringbuffer */
	do {
		size_to_drain = 0;

		size_to_end = CIRC_CNT_TO_END(session->ringbuf_tx.head,
					      session->ringbuf_tx.tail,
					      session->ringbuf_tx_size);
		if (size_to_end > 0) {
			/*
			 * Take tx credits, max size, and size to end of
			 * ringbuffer into account when determining how much to
			 * drain.
			 */
			size_to_drain = min_t(int, max_size - drained_size, size_to_end);
			size_to_drain = min_t(int, size_to_drain, session->credits_tx);

			memcpy(buf + drained_size,
			       session->ringbuf_tx.buf + session->ringbuf_tx.tail,
			       size_to_drain);

			session->credits_tx -= size_to_drain;
			drained_size += size_to_drain;

			/*
			 * Increment the tail; note we can avoid modulo thanks to power
			 * of 2 ringbuf size enforcement.
			 */
			session->ringbuf_tx.tail += size_to_drain;
			session->ringbuf_tx.tail &= session->ringbuf_tx_size - 1;
		}
	} while (size_to_drain > 0 &&
		 drained_size < max_size &&
		 session->credits_tx > 0);

	/* notify any pending write operation of additional space */
	complete(&session->tx_avail_completion);

	rt_mutex_unlock(&session->session_lock);

	dev_dbg(&session->sdl_instance->spi->dev,
		"%s: (%s) draining %d tx buffer bytes; credits_tx=%d\n",
		__func__, session->name, drained_size, session->credits_tx);

	return drained_size;
}

int sdl_ipc_session_try_write(struct sdl_ipc_session *session,
			      u8 *buf,
			      int size,
			      bool take_write_lock)
{
	int ret = 0;
	int remaining_size = size;
	int avail_space;
	int space_to_end = 0;
	int size_to_fill;

	if (!session || !buf || size < 1)
		return -EINVAL;

	dev_dbg(&session->sdl_instance->spi->dev,
		"%s: (%s) size=%d\n",
		__func__, session->name, size);

	if (take_write_lock) {
		if (!rt_mutex_trylock(&session->write_lock)) {
			dev_warn(&session->sdl_instance->spi->dev,
				 "%s: (%s) another write or cleanup operation in progress\n",
				 __func__, session->name);
			return -EBUSY;
		}
	}

	rt_mutex_lock(&session->session_lock);
	if (atomic_read(&session->cleanup_in_progress)) {
		dev_warn(&session->sdl_instance->spi->dev,
			 "%s: (%s) called mid session cleanup or while desynced\n",
			 __func__, session->name);
		ret = -EPIPE;
		goto err_unlock;
	}

	/* prevent autosuspend while we're mid-transmit */
	sdl_ipc_pm_stay_awake(session->sdl_instance);

	/* only accept new TX data if remote side is open */
	if (!session->open_status_remote) {
		dev_warn(&session->sdl_instance->spi->dev,
			"%s: (%s) remote closed, droping %d tx bytes\n",
			__func__, session->name, size);
		ret = -ENOTCONN;
		goto err;
	}

	/* synchronous write() function will wait on this completion */
	reinit_completion(&session->tx_avail_completion);

	/*
	 * First of all, it's possible that the given size would never succeed
	 * due to insufficient tx ringbuffer sizing./
	 */
	if (size > session->ringbuf_tx_size) {
		dev_err(&session->sdl_instance->spi->dev,
			"%s: (%s) requested size(%d) will never succeed to to tx_buf_size(%u)\n",
			__func__, session->name,
			size, session->ringbuf_tx_size);
		ret = -ENOMEM;
		goto err;
	}

	avail_space = CIRC_SPACE(session->ringbuf_tx.head,
				 session->ringbuf_tx.tail,
				 session->ringbuf_tx_size);

	/* not enough space */
	if (size > avail_space) {
		ret = -ENOMEM;
		goto err;
	}

	/* we loop in order to permit ringbuffer wraparound */
	do {
		space_to_end = CIRC_SPACE_TO_END(session->ringbuf_tx.head,
						 session->ringbuf_tx.tail,
						 session->ringbuf_tx_size);

		size_to_fill = min_t(int, space_to_end, remaining_size);

		memcpy(session->ringbuf_tx.buf + session->ringbuf_tx.head,
		       buf,
		       size_to_fill);

		remaining_size -= size_to_fill;
		buf += size_to_fill;

		/*
		 * Increment the head; note we can avoid modulo thanks to power
		 * of 2 ringbuf size enforcement.
		 */
		session->ringbuf_tx.head += size_to_fill;
		session->ringbuf_tx.head &= session->ringbuf_tx_size - 1;
	} while (remaining_size > 0);

	/* inform the datalink layer to process this new work */
	sdl_ipc_datalink_request_work(&session->sdl_instance->datalink);

err:
	if (ret == 0)
		sdl_ipc_session_update_tx_stat(session, size);

	sdl_ipc_pm_relax(session->sdl_instance);
err_unlock:
	if (take_write_lock)
		rt_mutex_unlock(&session->write_lock);
	rt_mutex_unlock(&session->session_lock);
	return ret;
}

int sdl_ipc_session_write(struct sdl_ipc_session *session,
			  u8 *buf,
			  int size,
			  unsigned int timeout_ms)
{
	int ret = 0;
	unsigned long timeout_j;
	const unsigned int write_lock_retry_delay_ms = 10;

	if (!session || !buf || size < 1)
		return -EINVAL;

	dev_dbg(&session->sdl_instance->spi->dev,
		"%s: (%s) size=%d timeout_ms=%u\n",
		__func__, session->name, size, timeout_ms);

	/*
	 * don't block indefinitely on this write_lock, since rpmsg endpoint
	 * removal may occur while we're attempting this write operation.
	 */
	while (!rt_mutex_trylock(&session->write_lock)) {
		bool cleanup = atomic_read(&session->cleanup_in_progress);
		if (cleanup) {
			dev_warn(&session->sdl_instance->spi->dev,
				 "%s: (%s) session cleanup in progress\n",
				 __func__, session->name);
			return -EPIPE;
		}
		if (timeout_ms == 0) {
			dev_warn(&session->sdl_instance->spi->dev,
				 "%s: (%s) another write operation in progress until we timed out\n",
				 __func__, session->name);
			return -ETIMEDOUT;
		}

		/* another operation is in progress. sleep a bit, and retry */
		msleep(write_lock_retry_delay_ms);
		timeout_ms -= min_t(unsigned int, timeout_ms, write_lock_retry_delay_ms);
	}

	/* remaining timeout in jiffies */
	timeout_j = msecs_to_jiffies(timeout_ms);

	/* prevent autosuspend while we're mid-transmit */
	sdl_ipc_pm_stay_awake(session->sdl_instance);

	/*
	 * We'll attempt to transmit using the try_write() api variant until
	 * sufficient space is available in the tx buf or we timeout.
	 *
	 * Note that this approach does have the downside that we cannot
	 * transmit chunks at a time into our buffer, so we're still limited by
	 * the tx_buf overall size. For example if we want to send a 4KB packet,
	 * our tx ringbuffer _must_ be at least 4KB in size.
	 *
	 * This seems like a good tradeoff to cut down on this function's
	 * complexity.
	 */
	while (timeout_j > 0) {
		/* attempt to write to the tx ring buffer */
		ret = sdl_ipc_session_try_write(session, buf, size, false);
		/* bail out if success or non-space-related error */
		if (ret != -ENOMEM)
			break;

		/*
		 * completion was reinit'ed in sdl_ipc_session_try_write, since
		 * session lock is held there to prevent race conditions.
		 */
		timeout_j = wait_for_completion_timeout(&session->tx_avail_completion,
							timeout_j);
		if (timeout_j == 0) {
			dev_err(&session->sdl_instance->spi->dev,
				"%s: (%s) size=%d timeout_ms=%u timed out\n",
				__func__, session->name, size, timeout_ms);
			ret = -ETIMEDOUT;
		}
	}

	sdl_ipc_pm_relax(session->sdl_instance);
	rt_mutex_unlock(&session->write_lock);
	return ret;
}

int sdl_ipc_session_reset_credits(struct sdl_ipc_session *session)
{
	if (!session)
		return -EINVAL;

	rt_mutex_lock(&session->session_lock);

	/* clear ringbuffers */
	session->ringbuf_rx.head = 0;
	session->ringbuf_rx.tail = 0;
	session->ringbuf_tx.head = 0;
	session->ringbuf_tx.tail = 0;

	session->credits_tx = 0;
	session->credits_rx_pending = CIRC_SPACE(session->ringbuf_rx.head,
						 session->ringbuf_rx.tail,
						 session->ringbuf_rx_size);

	rt_mutex_unlock(&session->session_lock);

	dev_dbg(&session->sdl_instance->spi->dev,
		"%s: (%s) credits_rx_pending=%d\n",
		__func__, session->name,
		session->credits_rx_pending);

	return 0;
}

static ssize_t sdl_session_info_sysfs_read(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	int i;
	int len = 0;
	struct sdl_ipc_instance *sdl_instance = container_of(attr, struct sdl_ipc_instance, sdl_session_info_attr);
	struct sdl_ipc_session *session;

	len += scnprintf(sdl_instance->msg, sizeof(sdl_instance->msg),
			 "%-20s %-12s %-12s %-15s %-15s %-15s %-15s\n",
			 "name", "open_local", "open_remote",
			 "rx_count", "rx_bytes", "tx_count", "tx_bytes");

	for (i = 0; i < sdl_instance->num_initialized_sessions; i++) {
		session = &sdl_instance->sessions[i];

		rt_mutex_lock(&session->session_lock);
		len += scnprintf(sdl_instance->msg + len, sizeof(sdl_instance->msg) - len,
				 "%-20s %-12d %-12d %-15u %-15llu %-15d %-15llu\n",
				 session->name,
				 session->open_status_local,
				 session->open_status_remote,
				 session->total_rx_count,
				 session->total_rx_bytes,
				 session->total_tx_count,
				 session->total_tx_bytes);

		rt_mutex_unlock(&session->session_lock);
	}

	len += sdl_ipc_remote_wake_stats(sdl_instance->datalink.remote_wake,
					 sdl_instance->msg + len,
					 sizeof(sdl_instance->msg) - len);

	return sprintf(buf, "%s\n", sdl_instance->msg);
}

static int sdl_ipc_session_init_sysfs(struct sdl_ipc_instance *sdl_instance)
{
	int ret = 0;

	sdl_instance->sdl_session_info_attr.attr.name = "sdl_session_info";
	sdl_instance->sdl_session_info_attr.attr.mode = S_IRUGO;
	sdl_instance->sdl_session_info_attr.show = sdl_session_info_sysfs_read;
	sdl_instance->sdl_session_info_attr.store = NULL;

	// Create the sysfs entry 'sdl_session_info' under /sys/kernel/cop
	sysfs_attr_init(&sdl_instance->sdl_session_info_attr.attr);
	ret = sysfs_create_file(sdl_instance->status_in_kobject, &sdl_instance->sdl_session_info_attr.attr);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
				"%s Failed to create sdl_session_info sysfs file\n",
				__func__);

	return ret;
}

static void
sdl_ipc_session_update_rx_stat(struct sdl_ipc_session *sdl_session, int bytes)
{
	sdl_session->total_rx_count++;
	sdl_session->total_rx_bytes += bytes;
}

static void
sdl_ipc_session_update_tx_stat(struct sdl_ipc_session *sdl_session, int bytes)
{
	sdl_session->total_tx_count++;
	sdl_session->total_tx_bytes += bytes;
}

static void
sdl_ipc_session_remove_sysfs(struct sdl_ipc_instance *sdl_instance)
{
	if (WARN_ON(!sdl_instance->status_in_kobject))
		return;

	sysfs_remove_file(sdl_instance->status_in_kobject,
			  &sdl_instance->sdl_session_info_attr.attr);
}
