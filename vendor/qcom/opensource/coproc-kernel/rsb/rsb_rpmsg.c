/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/rpmsg.h>
#include "rsb_rpmsg.h"

static struct rsb_rpmsg_dev *pdev;
struct rsb_channel_ops rsb_ops;

/*
 * rsb_channel_init - Initializes callback functions for channel state and message reception
 * @fn1: Callback for GLINK channel state changes
 * @fn2: Callback for receiving messages from remote processor
 */
void rsb_channel_init(void (*fn1)(bool), void (*fn2)(void *data, int len))
{
	rsb_ops.glink_channel_state = fn1;
	rsb_ops.rx_msg = fn2;
}
EXPORT_SYMBOL(rsb_channel_init);

/*
 * rsb_rpmsg_tx_msg - Sends a message to the remote processor via RPMSG
 * @msg: Pointer to the message buffer
 * @len: Length of the message
 *
 * Returns 0 on success or a negative error code on failure.
 */
int rsb_rpmsg_tx_msg(void *msg, size_t len)
{
	int ret = 0;

	if (!pdev || !pdev->chnl_state) {
		pr_err("RSB RPMSG: Channel is not available\n");
		return -ENETRESET;
	}

	if (!msg || len == 0) {
		pr_warn("RSB RPMSG: Empty message, nothing to send\n");
		return -EINVAL;
	}

	ret = rpmsg_send(pdev->channel, msg, len);
	if (ret)
		pr_err("RSB RPMSG: rpmsg_send failed: %d\n", ret);
	return ret;
}
EXPORT_SYMBOL(rsb_rpmsg_tx_msg);

/*
 * rsb_rpmsg_probe - Called when the RPMSG device is created
 * @rpdev: Pointer to the RPMSG device
 *
 * Allocates and initializes the RSB RPMSG device structure.
 */
static int rsb_rpmsg_probe(struct rpmsg_device *rpdev)
{
	pdev = devm_kzalloc(&rpdev->dev, sizeof(*pdev), GFP_KERNEL);
	if (!pdev)
		return -ENOMEM;

	pdev->channel = rpdev->ept;
	pdev->dev = &rpdev->dev;
	pdev->chnl_state = true;

	dev_set_drvdata(&rpdev->dev, pdev);
	/* Notify client driver that channel is up */
	if (rsb_ops.glink_channel_state)
		rsb_ops.glink_channel_state(true);
	return 0;
}

/*
 * rsb_rpmsg_remove - Called when the RPMSG device is removed
 * @rpdev: Pointer to the RPMSG device
 *
 * Cleans up the RSB RPMSG device and notifies the client.
 */
static void rsb_rpmsg_remove(struct rpmsg_device *rpdev)
{
	if (!pdev)
	return;

	pdev->chnl_state = false;
	pdev->message = NULL;

	/* Notify client driver that channel is down */
	if (rsb_ops.glink_channel_state)
		rsb_ops.glink_channel_state(false);

	dev_set_drvdata(&rpdev->dev, NULL);
	dev_dbg(&rpdev->dev, "RSB RPMSG: client driver removed\n");
}

/*
 * rsb_rpmsg_cb - Callback for receiving messages from the remote processor
 * @rpdev: RPMSG device
 * @data: Received data buffer
 * @len: Length of the received data
 * @priv: Private data (unused)
 * @src: Source address (unused)
 *
 * Passes the received message to the registered callback.
 */
static int rsb_rpmsg_cb(struct rpmsg_device *rpdev, void *data, int len, void *priv, u32 src)
{
	struct rsb_rpmsg_dev *dev = dev_get_drvdata(&rpdev->dev);

	if (!dev || !rsb_ops.rx_msg)
		return -ENODEV;

	rsb_ops.rx_msg(data, len);
	return 0;
}

/* RPMSG device ID table */
static const struct rpmsg_device_id rpmsg_driver_rsb_id_table[] = {
	{ "rsb-ctrl" },
	{},
};
MODULE_DEVICE_TABLE(rpmsg, rpmsg_driver_rsb_id_table);

/* Device tree match table */
static const struct of_device_id rpmsg_driver_rsb_of_match[] = {
	{ .compatible = "qcom,rsb-rpmsg" },
	{},
};
MODULE_DEVICE_TABLE(of, rpmsg_driver_rsb_of_match);

/* RPMSG driver structure */
static struct rpmsg_driver rpmsg_rsb_client = {
	.id_table = rpmsg_driver_rsb_id_table,
	.probe = rsb_rpmsg_probe,
	.callback = rsb_rpmsg_cb,
	.remove = rsb_rpmsg_remove,
	.drv = {
	.name = "qcom,pat9401_rsb_rpmsg",
	.of_match_table = rpmsg_driver_rsb_of_match,
	},
};
module_rpmsg_driver(rpmsg_rsb_client);

MODULE_DESCRIPTION("Qualcomm Technologies, Inc. RSB RPMSG driver");
MODULE_LICENSE("GPL v2");
