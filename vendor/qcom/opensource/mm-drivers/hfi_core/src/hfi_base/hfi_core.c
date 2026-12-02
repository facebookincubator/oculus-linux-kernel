// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/module.h>
#include <linux/scatterlist.h>
#include <linux/bitops.h>
#include <linux/jiffies.h>
#include <linux/panic_notifier.h>
#include <linux/remoteproc/qcom_rproc.h>

#include "hfi_interface.h"
#include "hfi_core.h"
#include "hfi_if_abstraction.h"
#include "hfi_swi.h"
#include "hfi_smmu.h"
#include "hfi_ipc.h"
#include "hfi_queue_controller.h"
#include "hfi_core_debug.h"
#include "hfi_core_irq.h"
#include "hfi_core_firmware.h"
#include "hfi_core_ssr.h"

struct hfi_core_drv_data *drv_data;

static inline bool is_ssr_in_progress(void)
{
	bool in_ssr = false;

	if (atomic_read(&drv_data->disable_ssr_handling))
		return false;

	spin_lock(&drv_data->ssr_info.spin_lock);
	if (drv_data->ssr_info.ssr_in_progress)
		in_ssr = true;
	spin_unlock(&drv_data->ssr_info.spin_lock);

	return in_ssr;
}

static int hfi_core_smem_init(struct hfi_core_drv_data *drv_data)
{
	HFI_CORE_DBG_H("+\n");

	if (!drv_data) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	drv_data->smem_info.smem_state = devm_qcom_smem_state_get(drv_data->dev, "stop",
		&drv_data->smem_info.stop_bit);
	if (IS_ERR_OR_NULL(drv_data->smem_info.smem_state)) {
		HFI_CORE_DBG_INFO("failed to acquire smem state %ld\n",
			PTR_ERR(drv_data->smem_info.smem_state));
		return PTR_ERR(drv_data->smem_info.smem_state);
	}

	drv_data->smem_info.ping_bit = PING_BIT;
	drv_data->smem_info.wdog_bit = WDOG_BIT;
	drv_data->smem_info.fatal_bit = FATAL_BIT;
	drv_data->smem_info.stop_bit = STOP_BIT;

	HFI_CORE_DBG_INFO("smem init successful\n");
	return 0;
}

static void hfi_core_smem_deinit(struct hfi_core_drv_data *drv_data)
{
	HFI_CORE_DBG_H("+\n");

	if (!drv_data) {
		HFI_CORE_ERR("invalid params\n");
		return;
	}

	drv_data->smem_info.smem_state = NULL;

	HFI_CORE_DBG_INFO("smem deinit successful\n");
}

static int hfi_ipc_core_cb(void *data, enum hfi_core_client_id client_idx,
	enum ipc_notification_type ipc_notify)
{
	struct client_data *client_data;
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!drv_data || client_idx >= HFI_CORE_CLIENT_ID_MAX) {
		ret = -EINVAL;
		HFI_CORE_ERR("invalid client id provided: client_id : %d\n",
			client_idx);
		goto error;
	}
	client_data = &drv_data->client_data[client_idx];

	switch (ipc_notify) {
	case (HFI_IPC_EVENT_QUEUE_NOTIFY):
		if (client_idx != HFI_CORE_CLIENT_ID_LOOPBACK_DCP) {
#if IS_ENABLED(CONFIG_DEBUG_FS)
			if (hfi_core_loop_back_mode_enable &&
				client_data->power_event &&
				(!(*(int *)client_data->power_event))) {
				(*(int *)client_data->power_event) = true;
				wake_up_all((wait_queue_head_t *)
					client_data->wait_queue);
				break;
			}
#endif // CONFIG_DEBUG_FS
			if (client_data->xfer_event &&
				(!(*(int *)client_data->xfer_event))) {
				(*(int *)client_data->xfer_event) = true;
				wake_up_all((wait_queue_head_t *)
					client_data->wait_queue);
				break;
			}
		}
		if (client_data && client_data->cb_fn) {
			client_data->cb_fn(client_data->session,
				client_data->cb_data, HFI_CORE_EVENT_DCP_RESPONSE, true);
		}

		break;
	case (HFI_IPC_EVENT_POWER_NOTIFY):
		/* Check if this is a response to a power notification request */
		if (atomic_read(&client_data->waiting_for_power_notification)) {
			atomic_set(&client_data->waiting_for_power_notification, 0);
			/* notify IFAL about the power notification for this client */
			power_notification(client_idx, drv_data);
		} else {
			/* Display collapse happened */
			atomic_set(&drv_data->is_disp_collapsed, 1);
		}
		break;
	default:
		HFI_CORE_ERR("invalid IPC notification: %d\n", ipc_notify);
		break;
	}

	HFI_CORE_DBG_H("-\n");
error:
	return ret;
}

static int hfi_core_panic_notifier_cb(struct notifier_block *nb, unsigned long action, void *data)
{
	struct hfi_core_drv_data *drv_data = NULL;
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!nb) {
		HFI_CORE_ERR("invalid notifier block\n");
		return -EINVAL;
	}

	drv_data = container_of(nb, struct hfi_core_drv_data, panic_notifier);

	if (IS_ERR_OR_NULL(drv_data->smem_info.smem_state)) {
		HFI_CORE_ERR("invalid smem state, failed to handle panic event\n");
		return -EINVAL;
	}

	atomic_set(&drv_data->disable_ssr_handling, 1);

	ret = qcom_smem_state_update_bits(drv_data->smem_info.smem_state,
			    BIT(drv_data->smem_info.stop_bit),
			    BIT(drv_data->smem_info.stop_bit));
	if (ret) {
		HFI_CORE_ERR("failed to update stop bits %d\n", ret);
		return ret;
	}

	atomic_set(&drv_data->disable_ssr_handling, 0);

	HFI_CORE_DBG_L("kernel panic occurred! sent stop signal to DCP\n");
	HFI_CORE_DBG_H("-\n");
	return 0;
}

static int hfi_core_panic_notifier_init(struct hfi_core_drv_data *drv_data)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	drv_data->panic_notifier.notifier_call = hfi_core_panic_notifier_cb;

	ret = atomic_notifier_chain_register(&panic_notifier_list, &drv_data->panic_notifier);
	if (ret) {
		HFI_CORE_ERR("failed to register panic notifier\n");
		return ret;
	}

	HFI_CORE_DBG_H("panic notifier registered\n");
	HFI_CORE_DBG_H("-\n");

	return ret;
}

static void hfi_core_panic_notifier_deinit(struct hfi_core_drv_data *drv_data)
{
	HFI_CORE_DBG_H("+\n");

	atomic_notifier_chain_unregister(&panic_notifier_list, &drv_data->panic_notifier);

	HFI_CORE_DBG_H("panic notifier unregistered\n");
	HFI_CORE_DBG_H("-\n");
}

/*
 * The DCP shares the display IP block with the ADSP. When the ADSP is torn down
 * the DCP keeps issuing HFI transactions against it and takes a bus error
 * (dcp_wdog_bus_error_irq), which leaves it unable to complete the SSR handshake
 * that follows. Assert the stop bit while the ADSP is still up, exactly as the
 * panic path does, so the DCP stands down before its peer disappears.
 *
 * Runs inline on the ADSP shutdown path, so the ack wait is kept short: the DCP
 * acks in a few ms when it is going to ack at all, and overrunning here delays
 * the restart enough to trip the ADSP watchdog.
 */
#define HFI_CORE_STOP_ACK_TIMEOUT_MS                                        100

static int hfi_core_adsp_ssr_notifier_cb(struct notifier_block *nb, unsigned long action,
	void *data)
{
	struct hfi_core_drv_data *drv_data;
	bool has_session = false;
	int ret;

	HFI_CORE_DBG_H("+\n");

	if (!nb) {
		HFI_CORE_ERR("invalid notifier block\n");
		return NOTIFY_DONE;
	}

	if (action != QCOM_SSR_BEFORE_SHUTDOWN)
		return NOTIFY_DONE;

	drv_data = container_of(nb, struct hfi_core_drv_data, adsp_ssr_notifier);

	if (IS_ERR_OR_NULL(drv_data->smem_info.smem_state)) {
		HFI_CORE_ERR("invalid smem state, cannot quiesce dcp\n");
		return NOTIFY_DONE;
	}

	/*
	 * Only meaningful while a client holds a session: without one the DCP
	 * is not driving the display and will never send a stop ack, and this
	 * runs inline on the shutdown path where blocking stalls the restart.
	 */
	for (int id = HFI_CORE_CLIENT_ID_0; id < HFI_CORE_CLIENT_ID_MAX; id++) {
		if (drv_data->client_data[id].session) {
			has_session = true;
			break;
		}
	}

	if (!has_session) {
		HFI_CORE_DBG_SSR("no active dcp session, skipping quiesce\n");
		return NOTIFY_DONE;
	}

	ret = qcom_smem_state_update_bits(drv_data->smem_info.smem_state,
			    BIT(drv_data->smem_info.stop_bit),
			    BIT(drv_data->smem_info.stop_bit));
	if (ret) {
		HFI_CORE_ERR("failed to set stop bit, ret: %d\n", ret);
		return NOTIFY_DONE;
	}

	ret = hfi_core_irq_wait_timeout(drv_data, HFI_IRQ_SIGNAL_STOP_ACK_BIT,
		HFI_CORE_STOP_ACK_TIMEOUT_MS);
	if (ret)
		HFI_CORE_ERR("no stop ack from dcp, ret: %d\n", ret);
	else
		HFI_CORE_DBG_SSR("dcp quiesced ahead of adsp shutdown\n");

	HFI_CORE_DBG_H("-\n");
	return NOTIFY_DONE;
}

static int hfi_core_adsp_ssr_notifier_init(struct hfi_core_drv_data *drv_data)
{
	HFI_CORE_DBG_H("+\n");

	drv_data->adsp_ssr_notifier.notifier_call = hfi_core_adsp_ssr_notifier_cb;

	drv_data->adsp_ssr_handle = qcom_register_ssr_notifier("lpass",
		&drv_data->adsp_ssr_notifier);
	if (IS_ERR_OR_NULL(drv_data->adsp_ssr_handle)) {
		HFI_CORE_ERR("failed to register adsp ssr notifier, ret: %ld\n",
			PTR_ERR(drv_data->adsp_ssr_handle));
		drv_data->adsp_ssr_handle = NULL;
		return -ENODEV;
	}

	HFI_CORE_DBG_H("adsp ssr notifier registered\n");
	HFI_CORE_DBG_H("-\n");
	return 0;
}

static void hfi_core_adsp_ssr_notifier_deinit(struct hfi_core_drv_data *drv_data)
{
	HFI_CORE_DBG_H("+\n");

	if (!IS_ERR_OR_NULL(drv_data->adsp_ssr_handle)) {
		qcom_unregister_ssr_notifier(drv_data->adsp_ssr_handle,
			&drv_data->adsp_ssr_notifier);
		drv_data->adsp_ssr_handle = NULL;
	}

	HFI_CORE_DBG_H("-\n");
}

static int hfi_core_ssr_register(struct hfi_core_drv_data *drv_data)
{
	int ret = 0;

	/* initialize all ssr related IRQs */
	ret = hfi_core_ssr_irq_init(drv_data);
	if (ret) {
		HFI_CORE_DBG_INFO("failed to init ssr irq ret :%d\n", ret);
		return ret;
	}

	/* initialize firmware info */
	ret = hfi_core_firmware_init(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to init firmware, ret: %d\n", ret);
		return ret;
	}

	/* initialize ssr info */
	ret = hfi_core_ssr_init(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to init ssr, ret: %d\n", ret);
		return ret;
	}

	return ret;
}

static int hfi_core_ssr_deregister(struct hfi_core_drv_data *drv_data)
{
	int ret = 0;
	bool deinit_failed = false;

	/* Deinitialize ssr info */
	ret = hfi_core_ssr_deinit(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deinit ssr, ret: %d\n", ret);
		deinit_failed = true;
	}

	/* Deinitialize firmware info */
	ret = hfi_core_firmware_deinit(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deinit firmware, ret: %d\n", ret);
		deinit_failed = true;
	}

	/* Deinitialize all hfi core driver IRQs */
	ret = hfi_core_ssr_irq_deinit(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deinit irq ret :%d\n", ret);
		deinit_failed = true;
	}

	if (deinit_failed)
		return -EINVAL;

	return ret;
}

int hfi_core_init(struct hfi_core_drv_data *init_drv_data)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!init_drv_data) {
		HFI_CORE_ERR("invalid params\n");
		ret = -EINVAL;
		goto exit;
	}
	drv_data = init_drv_data;

	atomic_set(&drv_data->is_disp_collapsed, 0);
	for (int i = 0; i < HFI_CORE_CLIENT_ID_MAX; i++)
		atomic_set(&drv_data->client_data[i].waiting_for_power_notification, 0);

	ret = init_smmu(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to init smmu ret :%d\n", ret);
		goto exit;
	}

	ret = init_swi(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to init swi ret :%d\n", ret);
		goto exit;
	}

	ret = init_resources(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to init queues ret :%d\n", ret);
		goto exit;
	}

	ret = init_ipc(drv_data, hfi_ipc_core_cb);
	if (ret) {
		HFI_CORE_ERR("failed to init ipc ret :%d\n", ret);
		goto exit;
	}

	/* initialize ping smem info */
	ret = hfi_core_smem_init(drv_data);
	if (ret) {
		HFI_CORE_DBG_INFO("failed to init smem, ret: %d\n", ret);
	} else {
		ret = hfi_core_panic_notifier_init(drv_data);
		if (ret)
			HFI_CORE_DBG_INFO("failed to init panic notifier, ret: %d\n", ret);

		ret = hfi_core_adsp_ssr_notifier_init(drv_data);
		if (ret)
			HFI_CORE_DBG_INFO("failed to init adsp ssr notifier, ret: %d\n", ret);
	}

	/* Read SSR enable property from device tree */
	if (of_property_read_bool(((struct device *)drv_data->dev)->of_node,
				  "qcom,enable-ssr")) {
		/* Enable DCP SSR if property is present */
		HFI_CORE_DBG_SSR("enable-ssr via device tree\n");
		atomic_set(&drv_data->disable_ssr_handling, 0);
	} else {
		/* Disable DCP SSR if property is not present */
		HFI_CORE_DBG_SSR("SSR disabled (property not in device tree)\n");
		atomic_set(&drv_data->disable_ssr_handling, 1);
	}

	ret = hfi_core_ssr_register(drv_data);
	if (ret) {
		HFI_CORE_DBG_INFO("failed to register ssr ret :%d\n", ret);
	}

	ret = hfi_core_dbg_debugfs_register(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to register debugfs ret :%d\n", ret);
		goto exit;
	}

	HFI_CORE_DBG_H("-\n");
	return ret;

exit:
	hfi_core_deinit(drv_data);
	return ret;
}

int hfi_core_deinit(struct hfi_core_drv_data *drv_data)
{
	int ret = 0;
	bool deinit_failed = false;

	HFI_CORE_DBG_H("+\n");

	if (!drv_data) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	hfi_core_dbg_debugfs_unregister(drv_data);

	/* Deinitialize ssr info */
	ret = hfi_core_ssr_deregister(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deregister ssr, ret: %d\n", ret);
		deinit_failed = true;
	}

	/* Deinitialize panic notifier callback */
	hfi_core_panic_notifier_deinit(drv_data);

	/* Deinitialize adsp ssr notifier callback */
	hfi_core_adsp_ssr_notifier_deinit(drv_data);

	/* Deinitialize smem */
	hfi_core_smem_deinit(drv_data);

	ret = deinit_ipc(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deinit ipc ret :%d\n", ret);
		deinit_failed = true;
	}

	ret = deinit_resources(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deinit resources ret :%d\n", ret);
		deinit_failed = true;
	}

	ret = deinit_swi(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deinit swi ret :%d\n", ret);
		deinit_failed = true;
	}

	ret = deinit_smmu(drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deinit smmu ret :%d\n", ret);
		deinit_failed = true;
	}

	if (deinit_failed)
		ret = -EINVAL;

	HFI_CORE_DBG_H("-\n");
	return ret;
}

int hfi_core_ping_dcp(struct hfi_core_drv_data *drv_data)
{
	int ret = 0;
	int ping_failed = 0;

	HFI_CORE_DBG_H("+\n");

	if (!drv_data) {
		HFI_CORE_ERR("null driver data\n");
		return -EINVAL;
	}

	if (IS_ERR_OR_NULL(drv_data->smem_info.smem_state)) {
		HFI_CORE_ERR("invalid smem state, failed to ping dcp\n");
		return -EINVAL;
	}

	/* Set master kernel Ping bit */
	ret = qcom_smem_state_update_bits(drv_data->smem_info.smem_state,
		BIT(drv_data->smem_info.ping_bit), BIT(drv_data->smem_info.ping_bit));
	if (ret) {
		HFI_CORE_ERR("failed to update ping bits\n");
		return ret;
	}

	ping_failed = hfi_core_irq_wait(drv_data, HFI_IRQ_SIGNAL_PONG_BIT);

	/* Clear ping bit master kernel */
	ret = qcom_smem_state_update_bits(drv_data->smem_info.smem_state,
			    BIT(drv_data->smem_info.ping_bit), 0);
	if (ret) {
		HFI_CORE_ERR("failed to clear master kernel bits\n");
		return ret;
	}

	HFI_CORE_DBG_H("-\n");
	return ping_failed;
}

struct hfi_core_session *hfi_core_open_session(
	struct hfi_core_open_params *params)
{
	struct hfi_core_session *hfi_handle;
	u32 client_id;
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!params || !params->ops ||
		params->client_id >= HFI_CORE_CLIENT_ID_MAX) {
		HFI_CORE_ERR("invalid hfi open params or client id\n");
		return NULL;
	}

	if (is_ssr_in_progress())
		return NULL;

	client_id = params->client_id;

#if IS_ENABLED(CONFIG_DEBUG_FS)
	if (client_id == HFI_CORE_CLIENT_ID_0) {
		if (msm_hfi_fail_client_0_reg)
			return NULL;
	}
#endif /* CONFIG_DEBUG_FS */

	/* if same client requested again, return previous handle */
	if (drv_data->client_data[client_id].session) {
		HFI_CORE_ERR("client: %d already present\n", client_id);
		return drv_data->client_data[client_id].session;
	}

	hfi_handle = kzalloc(sizeof(*hfi_handle), GFP_KERNEL);
	if (!hfi_handle) {
		HFI_CORE_ERR("failed to allocate memory for hfi_handle\n");
		return NULL;
	}

	if (client_id != HFI_CORE_CLIENT_ID_LOOPBACK_DCP) {
		ret = set_power_vote(drv_data, true);
		if (ret) {
			HFI_CORE_ERR("failed to vote power, ret: %d\n", ret);
			goto error;
		}
	}

	hfi_handle->client_id = client_id;
	drv_data->client_data[client_id].session = hfi_handle;
	drv_data->client_data[client_id].cb_fn = params->ops->hfi_cb_fn;
	drv_data->client_data[client_id].cb_data = params->ops->cb_data;
	if (client_id == HFI_CORE_CLIENT_ID_LOOPBACK_DCP)
		goto exit;

	ret = power_init(client_id, drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to power on for client: %d ret: %d\n",
			client_id, ret);
		goto error;
	}

exit:
	HFI_CORE_DBG_H("-\n");
	return hfi_handle;

error:
	kfree(hfi_handle);
	return NULL;
}
EXPORT_SYMBOL_GPL(hfi_core_open_session);

int hfi_core_close_session(struct hfi_core_session *hfi_handle)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!hfi_handle) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	if (hfi_handle->client_id < HFI_CORE_CLIENT_ID_0 ||
		hfi_handle->client_id >= HFI_CORE_CLIENT_ID_MAX) {
		HFI_CORE_ERR("invalid client: %d\n", hfi_handle->client_id);
		return -EINVAL;
	}

	if (is_ssr_in_progress())
		return -EPERM;

	/* remove client data for drv data */
	drv_data->client_data[hfi_handle->client_id].cb_fn = NULL;
	drv_data->client_data[hfi_handle->client_id].cb_data = NULL;
	drv_data->client_data[hfi_handle->client_id].session = NULL;

	ret = power_deinit(hfi_handle->client_id, drv_data);
	if (ret) {
		HFI_CORE_ERR("failed to deinit power for client: %d ret: %d\n",
			hfi_handle->client_id, ret);
	}

	kfree(hfi_handle);

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_close_session);

int hfi_core_cmds_tx_buf_get(struct hfi_core_session *hfi_session,
	struct hfi_core_cmds_buf_desc *buff_desc)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!hfi_session || !buff_desc) {
		HFI_CORE_ERR_ONCE("invalid hfi session or buffer desc\n");
		return -EINVAL;
	}

	if (is_ssr_in_progress())
		return -EPERM;

	ret = get_tx_buffer(drv_data, hfi_session->client_id, buff_desc);
	if (ret) {
		HFI_CORE_ERR_ONCE("invalid hfi buffer descriptor\n");
		return ret;
	}

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_cmds_tx_buf_get);

int hfi_core_cmds_rx_buf_get(struct hfi_core_session *hfi_session,
	struct hfi_core_cmds_buf_desc *buff_desc)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!hfi_session || !buff_desc) {
		HFI_CORE_ERR_ONCE("invalid hfi session or buffer desc\n");
		return -EINVAL;
	}

	if (is_ssr_in_progress())
		return -EPERM;

	ret = get_rx_buffer(drv_data, hfi_session->client_id, buff_desc);
	if (ret) {
		HFI_CORE_ERR_ONCE("failed to get buffer ret:%d\n", ret);
		return ret;
	}

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_cmds_rx_buf_get);

int hfi_core_cmds_tx_buf_send(struct hfi_core_session *hfi_session,
	struct hfi_core_cmds_buf_desc **buff_desc, u32 num_buff_desc,
	u32 flags)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!hfi_session || !buff_desc) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	if (is_ssr_in_progress())
		return -EPERM;

	/* update tx-buff signal */
	ret = set_tx_buffer(drv_data, hfi_session->client_id, buff_desc,
		num_buff_desc);
	if (ret) {
		HFI_CORE_ERR("failed to set tx buff for signal\n");
		return ret;
	}
	/*
	 * Memory barrier to make sure buffer is written to queue
	 */
	wmb();

	/* trigger the ipc now after setting the tx-buff */
	if (flags & HFI_CORE_SET_FLAGS_TRIGGER_IPC) {
		ret = trigger_ipc(hfi_session->client_id, drv_data, HFI_IPC_EVENT_QUEUE_NOTIFY);
		if (ret) {
			HFI_CORE_ERR("failed to triger ipc for tx buff\n");
			return ret;
		}
	} else {
		HFI_CORE_DBG_INFO("IPC triggering not requested\n");
	}
	/*
	 * Memory barrier to make sure value is written on to ipcc register
	 */
	wmb();

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_cmds_tx_buf_send);

int hfi_core_release_rx_buffer(struct hfi_core_session *hfi_session,
	struct hfi_core_cmds_buf_desc **buff_desc, u32 num_buff_desc)
{
	if (!hfi_session || !buff_desc) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	/* release Rx Buff	*/
	return put_rx_buffer(drv_data, hfi_session->client_id, buff_desc,
		num_buff_desc);
}
EXPORT_SYMBOL_GPL(hfi_core_release_rx_buffer);

int hfi_core_release_tx_buffer(struct hfi_core_session *hfi_session,
	struct hfi_core_cmds_buf_desc **buff_desc, u32 num_buff_desc)
{
	if (!hfi_session || !buff_desc) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	/* release Tx Buff without signal */
	return put_tx_buffer(drv_data, hfi_session->client_id, buff_desc,
		num_buff_desc);
}
EXPORT_SYMBOL_GPL(hfi_core_release_tx_buffer);

int hfi_core_cmds_tx_device_buf_send(struct hfi_core_session *hfi_session,
	struct hfi_core_cmds_buf_desc **buff_desc, u32 num_buff_desc, u32 flags)
{
	int rc = 0;

	HFI_CORE_DBG_H("+\n");

	if (!hfi_session || !buff_desc) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	if (is_ssr_in_progress())
		return -EPERM;

	/* update tx-buff signal */
	rc = set_device_tx_buffer(drv_data, hfi_session->client_id, buff_desc,
		num_buff_desc);
	if (rc) {
		HFI_CORE_ERR("failed to set tx buff for signal, rc: %d\n", rc);
		return rc;
	}

	/* trigger the ipc now after setting the tx-buff */
	if (flags & HFI_CORE_SET_FLAGS_TRIGGER_IPC)
		trigger_ipc(hfi_session->client_id, drv_data,
			HFI_IPC_EVENT_QUEUE_NOTIFY);

	HFI_CORE_DBG_H("-\n");
	return rc;
}
EXPORT_SYMBOL_GPL(hfi_core_cmds_tx_device_buf_send);

int hfi_core_allocate_shared_mem(struct hfi_core_mem_alloc_info *alloc_info,
	u32 size, enum hfi_core_dma_alloc_type type, u32 flags)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!alloc_info || !size) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	if (!IS_ALIGNED(size, HFI_CORE_IOMMU_MAP_SIZE_ALIGNMENT)) {
		HFI_CORE_ERR("failed to get aligned size\n");
		return -EINVAL;
	}
	alloc_info->size_allocated = size;

	/* allocate memory */
	ret = smmu_alloc_and_map_for_drv(drv_data, &alloc_info->phy_addr,
		alloc_info->size_allocated, &alloc_info->cpu_va, type);
	if (ret) {
		HFI_CORE_ERR("failed to alloc, ret: %d\n", ret);
		return ret;
	}

	/* map memory */
	ret = smmu_mmap_for_fw(drv_data, alloc_info->phy_addr, &alloc_info->mapped_iova,
		alloc_info->size_allocated, flags);
	if (ret) {
		HFI_CORE_ERR("failed to map to fw, ret: %d\n", ret);
		goto mmap_fail;
	}

	HFI_CORE_DBG_H("-\n");
	return ret;

mmap_fail:
	/* unmap for drv */
	if (alloc_info->cpu_va)
		smmu_unmap_for_drv(alloc_info->cpu_va, alloc_info->size_allocated);
	alloc_info->size_allocated = 0;
	alloc_info->cpu_va = NULL;

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_allocate_shared_mem);

int hfi_core_deallocate_shared_mem(struct hfi_core_mem_alloc_info *alloc_info)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!alloc_info || !alloc_info->size_allocated) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	/* unmap for fw */
	ret = smmu_unmmap_for_fw(drv_data, alloc_info->mapped_iova,
		alloc_info->size_allocated);
	if (ret) {
		HFI_CORE_ERR("unmap failed\n");
		return -EINVAL;
	}
	/* unmap for drv */
	if (alloc_info->cpu_va)
		smmu_unmap_for_drv(alloc_info->cpu_va, alloc_info->size_allocated);

	HFI_CORE_DBG_H("-\n");
	return ret;

}
EXPORT_SYMBOL_GPL(hfi_core_deallocate_shared_mem);

int hfi_core_map_shared_mem(phys_addr_t phys_addr,
	u32 size, unsigned long *mapped_iova, u32 flags)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!phys_addr || !mapped_iova || !size) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	if (!IS_ALIGNED(size, HFI_CORE_IOMMU_MAP_SIZE_ALIGNMENT)) {
		HFI_CORE_ERR("failed to get aligned size\n");
		return -EINVAL;
	}

	/* map memory into fw address space */
	ret = smmu_mmap_for_fw(drv_data, phys_addr, mapped_iova,
		size, flags);
	if (ret) {
		HFI_CORE_ERR("failed to map to fw, ret: %d\n", ret);
		return -EINVAL;
	}

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_map_shared_mem);


int hfi_core_unmap_shared_mem(unsigned long *mapped_iova, u32 size)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!mapped_iova || !size) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	/* unmap memory from fw address spcae */
	ret = smmu_unmmap_for_fw(drv_data, *mapped_iova, size);
	if (ret) {
		HFI_CORE_ERR("failed to unmap to fw, ret: %d\n", ret);
		return -EINVAL;
	}

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_unmap_shared_mem);

int hfi_core_map_sg_table(struct hfi_core_mem_alloc_info *alloc_info, struct sg_table *sgt,
	u32 size, u32 flags)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!alloc_info || !sgt || !size) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	if (!IS_ALIGNED(size, HFI_CORE_IOMMU_MAP_SIZE_ALIGNMENT)) {
		HFI_CORE_ERR("failed to get aligned size\n");
		return -EINVAL;
	}

	if (!flags)
		flags = HFI_CORE_MMAP_READ | HFI_CORE_MMAP_WRITE;

	/* map sg_table into fw address space */
	ret = smmu_mmap_sgt_for_fw(drv_data, sgt, size, &alloc_info->mapped_iova, flags);
	if (ret) {
		HFI_CORE_ERR("failed to map sgt to fw, ret: %d\n", ret);
		return -EINVAL;
	}
	alloc_info->size_allocated = size;

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_map_sg_table);

int hfi_core_map_iova(struct hfi_core_mem_alloc_info *alloc_info, u32 flags)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!alloc_info || !alloc_info->size_allocated || !alloc_info->cpu_va) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	/* map memory */
	ret = smmu_mmap_for_fw(drv_data, alloc_info->phy_addr, &alloc_info->mapped_iova,
		alloc_info->size_allocated, flags);
	if (ret) {
		HFI_CORE_ERR("failed to map to fw, ret: %d\n", ret);
		return -EINVAL;
	}

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_map_iova);

int hfi_core_unmap_iova(unsigned long iova, size_t size)
{
	int ret = 0;

	HFI_CORE_DBG_H("+\n");

	if (!iova || !size) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	ret = smmu_unmmap_for_fw(drv_data, iova, size);
	if (ret) {
		HFI_CORE_ERR("iova unmap failed\n");
		return -EINVAL;
	}

	HFI_CORE_DBG_H("-\n");
	return ret;
}
EXPORT_SYMBOL_GPL(hfi_core_unmap_iova);

int hfi_core_notify_rsp_timeout(struct hfi_core_session *hfi_session)
{
	HFI_CORE_DBG_H("+\n");

	if (!hfi_session) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	if (is_ssr_in_progress())
		return -EPERM;

	return hfi_core_ping_dcp(drv_data);
}
EXPORT_SYMBOL_GPL(hfi_core_notify_rsp_timeout);

/*
 * Bring a still-running DCP to a stop before the restart tears it down.
 * hfi_core_stop_fw_comm() ends in qcom_scm_pas_shutdown(), which never returns
 * if the peripheral is still live, hanging the CPU until the apps watchdog
 * bites. The fatal-IRQ path does not need this because the DCP is already dead
 * by the time it runs. Sleeps, so callers must be in process context.
 */
static int hfi_core_stop_dcp(struct hfi_core_drv_data *drv_data)
{
	int ret, ack;

	if (IS_ERR_OR_NULL(drv_data->smem_info.smem_state)) {
		HFI_CORE_ERR("invalid smem state, cannot stop dcp\n");
		return -EINVAL;
	}

	ret = qcom_smem_state_update_bits(drv_data->smem_info.smem_state,
		BIT(drv_data->smem_info.stop_bit), BIT(drv_data->smem_info.stop_bit));
	if (ret) {
		HFI_CORE_ERR("failed to set stop bit, ret: %d\n", ret);
		return ret;
	}

	ack = hfi_core_irq_wait(drv_data, HFI_IRQ_SIGNAL_STOP_ACK_BIT);
	if (ack) {
		/*
		 * Without the ack the DCP is not quiesced, so a restart would hang
		 * in pas_shutdown. Leaving the display dead is recoverable; a
		 * watchdog reboot is not. Drop the request we made before giving up.
		 */
		HFI_CORE_ERR("no stop ack from DCP, ret: %d\n", ack);
		if (qcom_smem_state_update_bits(drv_data->smem_info.smem_state,
				BIT(drv_data->smem_info.stop_bit), 0))
			HFI_CORE_ERR("failed to clear stop bit after failed stop\n");
		return ack;
	}

	/*
	 * Leave the request asserted across the teardown; hfi_core_restart_fw_comm()
	 * releases it, the same contract the ADSP SSR path relies on. Clearing it
	 * here would let the DCP resume before qcom_scm_pas_shutdown() runs, and in
	 * practice also leaves the DCP no longer answering STOP_ACK once an ADSP
	 * restart has asserted the same bit.
	 */
	return 0;
}

int hfi_core_trigger_ssr(struct hfi_core_session *hfi_session, const char *reason)
{
	bool already_in_ssr = false;
	int ret;

	HFI_CORE_DBG_H("+\n");

	if (!hfi_session || !drv_data) {
		HFI_CORE_ERR("invalid params\n");
		return -EINVAL;
	}

	/*
	 * Unlike the fatal IRQ handler this must never panic the AP: it is
	 * driven by a software heuristic, so a false positive would take the
	 * whole device down.
	 */
	if (atomic_read(&drv_data->disable_ssr_handling)) {
		HFI_CORE_ERR("SSR handling disabled, cannot recover DCP (%s)\n",
			reason ? reason : "unspecified");
		return -EPERM;
	}

	spin_lock(&drv_data->ssr_info.spin_lock);
	if (drv_data->ssr_info.ssr_in_progress)
		already_in_ssr = true;
	else
		drv_data->ssr_info.ssr_in_progress = true;
	spin_unlock(&drv_data->ssr_info.spin_lock);

	if (already_in_ssr) {
		HFI_CORE_DBG_SSR("ssr already in progress, ignoring request\n");
		return -EALREADY;
	}

	HFI_CORE_ERR("software-triggered DCP SSR: %s\n",
		reason ? reason : "unspecified");

	ret = hfi_core_stop_dcp(drv_data);
	if (ret) {
		HFI_CORE_ERR("DCP did not stop, skipping restart to avoid a hang\n");
		spin_lock(&drv_data->ssr_info.spin_lock);
		drv_data->ssr_info.ssr_in_progress = false;
		spin_unlock(&drv_data->ssr_info.spin_lock);
		return ret;
	}

	kthread_queue_work(&drv_data->ssr_info.ssr_worker, &drv_data->ssr_info.ssr_work);
	atomic_or(BIT(HFI_IRQ_SIGNAL_SSR_BIT), &drv_data->irq_info.irq_wait_signal);
	wake_up_interruptible(&drv_data->irq_info.irq_wait_queue);

	HFI_CORE_DBG_H("-\n");
	return 0;
}
EXPORT_SYMBOL_GPL(hfi_core_trigger_ssr);

#if IS_ENABLED(CONFIG_QTI_HW_FENCE)
int hfi_core_hw_fence_init(struct hfi_core_session *hfi_session)
{
	struct synx_initialization_params synx_params = {0};
	struct hfi_core_mem_alloc_info alloc_info = {0};
	int ret = 0;
	u32 client_id;

	if (!hfi_session || !drv_data) {
		HFI_CORE_ERR("invalid hfi session or drv data\n");
		return -EINVAL;
	}

	client_id = hfi_session->client_id;
	if (client_id != HFI_CORE_CLIENT_ID_0) {
		HFI_CORE_DBG_INFO("HW fence initialization only for client_id 0, ignoring.\n");
		return 0; /* Not an error, just not applicable to other clients */
	}

	/* First initialize synx to get physical address and size */
	synx_params.name = "hfi-core-client";
	synx_params.id = SYNX_CLIENT_HW_FENCE_DCP0_CTX0;
	synx_params.ptr = (struct synx_queue_desc *)&hfi_session->hwfence_data.mem_descriptor;

	hfi_session->hwfence_data.hw_fence_handle = synx_initialize(&synx_params);
	hfi_session->hwfence_data.dma_context = dma_fence_context_alloc(1);
	hfi_session->hwfence_data.max_displays = HFI_CORE_MAX_DISPLAYS;
	atomic_set(&hfi_session->hwfence_data.hw_fence_array_seqno, 0);
	if (IS_ERR_OR_NULL(hfi_session->hwfence_data.hw_fence_handle)) {
		HFI_CORE_ERR("hw_fence_initialize failed\n");
		return -EINVAL;
	}

	alloc_info.size_allocated = hfi_session->hwfence_data.mem_descriptor.size;
	alloc_info.phy_addr = hfi_session->hwfence_data.mem_descriptor.dev_addr;

	/* Map memory for hwfence using SMMU */
	ret = smmu_mmap_for_fw(drv_data, alloc_info.phy_addr,
		&alloc_info.mapped_iova, alloc_info.size_allocated,
		HFI_CORE_MMAP_READ | HFI_CORE_MMAP_WRITE | HFI_CORE_MMAP_CACHE);
	if (ret) {
		HFI_CORE_ERR("Failed to map hwfence memory: %d\n", ret);
		synx_uninitialize(hfi_session->hwfence_data.hw_fence_handle);
		return ret;
	}

	/* Store mapped address in hwfence data */
	hfi_session->hwfence_data.mem_descriptor.vaddr = (void *)alloc_info.mapped_iova;
	hfi_session->hwfence_data.client_id = SYNX_CLIENT_HW_FENCE_DCP0_CTX0;

	return 0;
}
EXPORT_SYMBOL_GPL(hfi_core_hw_fence_init);

int hfi_core_hw_fence_deinit(struct hfi_core_session *hfi_session)
{
	int ret = 0;
	u32 client_id;

	if (!hfi_session || !drv_data) {
		HFI_CORE_ERR("invalid hfi session or drv data\n");
		return -EINVAL;
	}

	client_id = hfi_session->client_id;
	if (client_id != HFI_CORE_CLIENT_ID_0) {
		HFI_CORE_DBG_INFO("HW fence deinitialization only for client_id 0, ignoring.\n");
		return 0; /* Not an error, just not applicable to other clients */
	}

	/* Check if hw_fence_handle is valid before attempting to deinitialize */
	if (IS_ERR_OR_NULL(hfi_session->hwfence_data.hw_fence_handle)) {
		HFI_CORE_DBG_INFO("HW fence handle is invalid, skipping deinit\n");
		return 0;
	}

	/* Unmap memory for hwfence using SMMU */
	if (hfi_session->hwfence_data.mem_descriptor.vaddr) {
		ret = smmu_unmmap_for_fw(drv_data,
			(unsigned long)hfi_session->hwfence_data.mem_descriptor.vaddr,
			hfi_session->hwfence_data.mem_descriptor.size);
		if (ret) {
			HFI_CORE_ERR("Failed to unmap hwfence memory: %d\n", ret);
			/* Continue with synx_uninitialize even if unmap fails */
		}
		hfi_session->hwfence_data.mem_descriptor.vaddr = NULL;
	}

	/* Uninitialize synx */
	ret = synx_uninitialize(hfi_session->hwfence_data.hw_fence_handle);
	if (ret) {
		HFI_CORE_ERR("synx_uninitialize failed: %d\n", ret);
		return ret;
	}

	/* Clear hwfence data */
	hfi_session->hwfence_data.hw_fence_handle = NULL;
	hfi_session->hwfence_data.dma_context = 0;
	memset(&hfi_session->hwfence_data.mem_descriptor, 0,
		sizeof(hfi_session->hwfence_data.mem_descriptor));

	HFI_CORE_DBG_INFO("HW fence deinitialized successfully for client_id: %d\n", client_id);
	return 0;
}
EXPORT_SYMBOL_GPL(hfi_core_hw_fence_deinit);
#endif /* CONFIG_QTI_HW_FENCE */
