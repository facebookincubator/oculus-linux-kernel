/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
* SPI cnss protocol driver for UWB
*/

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/gpio.h>
#include <linux/of_gpio.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/clk.h>
#include <linux/of_device.h>
#include <linux/kthread.h>
#include <linux/pm_runtime.h>
#include <linux/suspend.h>
#include <linux/device.h>
#include <linux/skbuff.h>
#include <smc_uclient_driver.h>
#include <smc_client_driver.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/completion.h>
#include "spi_cnss_proto.h"

#ifdef CONFIG_SPI_LOOPBACK_ENABLED
#include "spi_stub_driver.h"
#endif
#define CREATE_TRACE_POINTS
#include "spi-cnss-trace.h"

#define WRITE_RETRY 2
#define DATA_BYTES_PER_LINE 64

// Signal definitions for Out-Of-Band signals
#define SIGIO_OOBS_SIGNAL             0x00010000
#define SIGIO_NOTIFICATION_SIGNAL     0x00020000
#define SIGIO_SOC_ACCESS_SIGNAL       0x00040000
#define SIGIO_Q6_NOTIFICATION_SIGNAL  0x00080000  // Signal for Q6 subsystem notifications
#define SIGIO_SMC_NOTIFICATION_SIGNAL 0x00100000  // Signal for SMC subsystem notifications

// GPIO state definitions
#define SIGIO_GPIO_HIGH           0x00000001
#define SIGIO_GPIO_LOW            0x00000000

// UWB SSR state definitions
#define SIGIO_SSR_ON_UWB          0x00000001
#define SIGIO_UWB_SSR_COMPLETED   0x00000002

// Q6 SSR state definitions
#define SIGIO_Q6_SSR_ON            0x00000001  // Q6 subsystem is going down
#define SIGIO_Q6_SSR_COMPLETED     0x00000002  // Q6 subsystem restart completed

// SMC notification events
#define SIGIO_SMC_RAMDUMP_FAILED    0x00000001  // SMC RAM dump failed

//SMC SSR state definitions
#define SIGIO_SMC_SSR_ON            0x00000002  // SMC subsystem is going down
#define SIGIO_SMC_SSR_COMPLETED     0x00000003  // SMC subsystem restart completed

//SoC Version
#define INVALID_SOC                 0x00
#define SOC_VERSION_1_0             0x01
#define SOC_VERSION_2_0             0x02
#define OTHER_FMD_SUPPORTED_BT_SOC  0x03

#define BTPOWER_CONFIG_MAX_TIMEOUT 600
#define ZEALIS_POWER_STATUS_MAX_TIMEOUT_MS 200
#define SMC_POWER_STATUS_MAX_TIMEOUT_MS 500
#define SMC_RECOVERY_MAX_TIMEOUT_MS 5000
#define MAX_PROP_SIZE 32
#define BT_MINOR_DEV_NUM 0
#define UWB_MINOR_DEV_NUM 1
#define SANITY_CHECK_ITERATION 5
u32 slave_config = 0x05000000;
int user_id = 0xFFFF;


#define CONFIG_SLEEP
#define CONFIG_AGGRESSIVE_SLEEP

#define NUM_OF_TRIALS_DURING_OPEN 10
#define NUM_OF_TRIALS_DURING_TRANS 5
#define NUM_OF_TRIALS_PM_GET_SYNC 3
#define PM_GET_SYNC_RETRY_DELAY_MS 500
static void spi_cnss_notify_data_avail(struct spi_cnss_user *user);
static void spi_cnss_reinit_xfer(struct spi_transfer* xfer, int size);
static int spi_cnss_register_xfer(struct spi_cnss_priv *spi_drv, u8 reg, u8 opcode);
void* spi_cnss_kzalloc(struct spi_cnss_priv *spi_drv, int size);
void spi_cnss_kfree(struct spi_cnss_priv *spi_drv, void **ptr);
void send_signal_to_subsystem(int SubSystemType, int state);
struct completion spi_smc_evt_bt_uwb_powered_up;
struct completion spi_smc_evt_bt_uwb_powered_down;
struct completion spi_smc_evt_powered_up;

#if defined(CONFIG_AGGRESSIVE_SLEEP) || defined(CONFIG_SLEEP)
static void spi_cnss_wakeup_sequence(struct spi_cnss_priv *spi_drv);
static int spi_cnss_send_byte_cmd(struct spi_cnss_priv *spi_drv, int cmd);
#endif
static int get_sub_state(void);
static void update_sub_state(int state);

static void trigger_warm_reset(void);

struct spi_cnss_priv *spi_drv = NULL;

static struct fmdOperationStruct fmdStruct;
bool isFmdEnabled = false;
static atomic_t smc_ssr_in_progress = ATOMIC_INIT(0);
static atomic_t ssr_in_progress = ATOMIC_INIT(0);

extern int get_smc_version_info(SmcVersionInfo_t *version_info);

/**
 * is_uwb_disabled_SKU(): - check if current SKU has UWB disabled.
 * Return: true if uwb is disabled on this SKU, false otherwise.
 */
static bool is_uwb_disabled_sku(void)
{
	SmcVersionInfo_t version_info;
	memset(&version_info,0,sizeof(version_info));

	int ret=get_smc_version_info(&version_info);
	if(ret != 0) {
		pr_err("%s, failed to get SMC Version info (error %d)", __func__, ret);
		return false;
	}

	pr_err("%s, feature_config value = %d ", __func__, version_info.hw_otp_info.feature_config);
	return ((version_info.hw_otp_info.feature_config & 1) != 0);
}

/**
 *qcc_bt_uwb_event_cb(): callback function is called by smc_client_driver
 */
static int qcc_bt_uwb_event_cb(struct notifier_block *this,
		unsigned long event, void *data)
{
	pr_err("%s, Entry\n", __func__);

	switch (event) {
	case POWER_UP_SUCCESS:
		pr_err("%s, Zealis POWER_UP_SUCCESS before notify\n", __func__);
		// unblock waiting on power-up completion
		complete(&spi_smc_evt_bt_uwb_powered_up);
		reinit_completion(&spi_smc_evt_bt_uwb_powered_down);
		pr_err("%s, Zealis POWER_UP_SUCCESS, after notify \n", __func__);
		break;
	case POWER_UP_FAIL:
		pr_err("%s, Zealis POWER_UP_FAIL \n", __func__);
		break;
	case POWER_DOWN_SUCCESS:
		pr_err("%s, Zealis POWER_DOWN_SUCCESS before notify \n", __func__);
		// unblock wait on power-down completion
		complete(&spi_smc_evt_bt_uwb_powered_down);
		reinit_completion(&spi_smc_evt_bt_uwb_powered_up);
		pr_err("%s, Zealis POWER_DOWN_SUCCESS, after notify \n", __func__);
		break;
	case POWER_DOWN_FAIL:
		pr_err("%s, Zealis POWER_DOWN_FAIL \n", __func__);
		break;
	case SSR_DUMP_BEGIN:
		pr_err("%s, SSR_DUMP_BEGIN  \n", __func__);
		spi_drv->ipc_log_enable = false;
		break;
	case SSR_DUMP_COMPLETED:
		pr_err("%s, SSR_DUMP_COMPLETED \n", __func__);
		atomic_set(&ssr_in_progress, 0);
		break;
	case SSR_DUMP_FAILED:
	{
		atomic_set(&ssr_in_progress, 0);
		if(!spi_drv) {
			pr_err("%s, spi_drv is null \n", __func__);
			break;
		}
		pr_err("%s, SSR_DUMP_FAILED \n", __func__);
		if (spi_drv->reftask_bt != NULL && pid_alive(spi_drv->reftask_bt))
			send_signal_to_subsystem(BLUETOOTH_SUB, (SIGIO_SMC_NOTIFICATION_SIGNAL | SIGIO_SMC_RAMDUMP_FAILED));
		else
			send_signal_to_subsystem(UWB_SUB, (SIGIO_SMC_NOTIFICATION_SIGNAL | SIGIO_SMC_RAMDUMP_FAILED));
		break;
	}
	case RAMDUMP_AVAILABLE:
	{
		if(!spi_drv) {
			pr_err("%s, spi_drv is null \n", __func__);
			break;
		}
		atomic_set(&ssr_in_progress, 1);
		pr_err("%s, RAMDUMP_AVAILABLE \n", __func__);
		spi_drv->ipc_log_enable = false;
		usleep_range(100000, 100000);
		atomic_set(&spi_drv->warm_reset_in_progress, 1);
		atomic_set(&spi_drv->client_state, ASLEEP);
		trigger_warm_reset();
		atomic_set(&spi_drv->warm_reset_in_progress, 0);
		break;
	}
	default:
		pr_err("%s, Invalid event : %lu\n", __func__, event);
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block spi_smc_bt_uwb_event_nb;
struct smc_notif_info *spi_smc_bt_uwb_notif = NULL;

static struct notifier_block spi_smc_them_nb;
static struct smc_notif_info *spi_smc_them_notif = NULL;
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
extern int spi_stub_driver_read(u8 *tx_buf, u8 *rx_buf);
extern bool spi_stub_driver_process_incoming_cmd(u8* tx_buf, u8* rx_buf, u8 cmd_len);
struct spi_cnss_priv *test_drv;

void notification_to_schedule_wq(void)
{
	pr_info("%s\n",__func__);
	queue_work(test_drv->bh_work_wq, &test_drv->bh_work);
}
EXPORT_SYMBOL(notification_to_schedule_wq);
#endif

/**
 * FTrace logging
 */
void spi_cnss_trace_log(struct device *dev, const char *fmt, ...)
{
	struct va_format vaf = {
				.fmt = fmt,
	};
	va_list args;
	va_start(args, fmt);
	vaf.va = &args;
	trace_spi_cnss_log_info(dev_name(dev), &vaf);
	va_end(args);
}

/**
 * is_peri_cmd: is cmd is peri cmd
 * @id: proto ind
 * return: true if peri cmd, false otherwise
 */
static bool is_peri_cmd(u8 id)
{
	return (id == PERI_CMD ||
			id == PERI_DATA ||
			id == PERI_EVT);
}

/**
 * get_usr: get user client
 * @proto_ind: protocol indicator
 * return: uwb if UCI req/data
 */
static int get_usr(int proto_ind)
{
	int ret = UWB;
	switch (proto_ind) {
		case UCI_REQ:
		case UCI_DATA:
			ret = UWB;
			break;
		default:
			ret = BT;
	}
	return ret;
}

/**
 * is_rx_data_valid: check if rx data is valid
 * @rx_buf: rx buf read from controller
 * return: true if data is valid, false otherwise
 */
static bool is_rx_data_valid(u8 *rx_buf)
{
	u8 *p_buf = rx_buf;
	int proto_ind = *p_buf;
	switch(proto_ind) {
		case UCI_REQ:
		case UCI_DATA:
		case PERI_CMD:
		case PERI_DATA:
		case PERI_EVT:
		case BT_CMD:
		case BT_DATA:
		case BT_EVT:
		case FW_CRASH_EVT:
			return true;
		default:
			return false;
	}
	return false;
}

static void access_req(struct work_struct *work);
static int soc_id;
static inline int get_pwr_state(void);
char *default_crash_reason = "Crash reason not found";
static inline void update_pwr_state(int state);
static inline void set_retenion_mode_state(int state);
static inline int get_retenion_mode_state(void);
static inline void set_grant_pending_state(enum grant_states state);
static inline enum grant_states get_grant_pending_state(void);
static inline void set_grant_state(enum grant_states state);
static inline enum grant_states get_grant_state(void);
/**
 * spi_cnss_notify_data_avail: notify rx available to user space
 * @usr: user-space client specific struct
 * return: void
 */
void spi_cnss_notify_data_avail(struct spi_cnss_user *usr)
{
	struct spi_cnss_priv *spi_drv = NULL;
	if (!usr) {
		pr_err("%s: usr is null\n",__func__);
		return;
	}
	spi_drv = container_of(usr, struct spi_cnss_priv, user[usr->id]);
	SPI_CNSS_DBG(spi_drv, "%s\n",__func__);
	if (!spi_drv) {
		pr_err("%s: spi drv is null\n",__func__);
		return;
	}
	SPI_CNSS_DBG(spi_drv,"%s\n",__func__);
	atomic_inc(&usr->rx_avail);
	SPI_CNSS_DBG(spi_drv,"%s: rx_avail incremented\n",__func__);
	wake_up_interruptible(&usr->readwq);
	wake_up(&usr->readq);
}

/**
 * spi_cnss_parse_and_enqueue: parse and queue data to FIFO
 * @spi_drv: pointer to main spi_cnss struct
 * @rx_buf: pointer to rx buffer
 * @data_len: rx data length
 * return: void
 */

static void spi_cnss_parse_and_enqueue(struct spi_cnss_priv *spi_drv,
					u8 *rx_buf, int data_len, bool crash_pkt)
{
	struct spi_client_request cp;
	struct spi_cnss_user *usr;
	int ret = 0;
	u8 index = FREAD_TX_SIZE;
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
	index = 0;
#endif
	if (crash_pkt) {
		cp.proto_ind = PERI_EVT;
		if(spi_drv->reftask_bt != NULL && pid_alive(spi_drv->reftask_bt))
			cp.end_point = BT;
		else if (spi_drv->reftask_uwb != NULL && pid_alive(spi_drv->reftask_uwb))
			cp.end_point = UWB;
		else {
			SPI_CNSS_ERR(spi_drv, "%s: No active tasks for crash notification\n", __func__);
			return;
		}

	} else {
		cp.proto_ind = rx_buf[index];
		ret++;
		if (is_peri_cmd(cp.proto_ind)) {
			cp.end_point = rx_buf[index+1];
			ret++;
			if (data_len >= 11 && rx_buf[index + 10] == 0x05) {
				SPI_CNSS_ERR(spi_drv, "[DEBUG] %s: Rx HCI_PERI_EDL_PATCH_GETVER rsp(len=%d): %*ph\n",
						__func__, data_len, 25, &rx_buf[index]);
			}
		} else {
			cp.end_point = get_usr(cp.proto_ind);
		}
	}
	cp.flow_id = ret;//repurposed for offset.
	cp.data_len = (data_len - ret);
	cp.data_buf = spi_cnss_kzalloc(spi_drv, data_len);
	if (cp.data_buf) {
		memcpy((u8*)cp.data_buf, rx_buf+index, data_len);
	} else {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError failed to alloc memory\n",__func__);
		spi_drv->ipc_log_enable = false;
		return;
	}
	usr = &spi_drv->user[cp.end_point];
	ret = kfifo_put(&usr->user_fifo, cp);
	if (ret == 0/*kfifo_len(&usr.user_fifo) == MAX_CLIENT_PKTS*/) {
		SPI_CNSS_ERR(spi_drv,"%s: fifo is full, and the data is freed.\n",__func__);
		usr->fifo_full = true;
		spi_cnss_kfree(spi_drv, (void **)&cp.data_buf); // the data which can't be pushed in FIFO is freed
		return;
	}
	SPI_CNSS_DBG(spi_drv, "%s: notify data available\n",__func__);
	spi_cnss_notify_data_avail(usr);
}

/**
 * spi_cnss_multi_transfer: submit multi xfers to SPI core
 * @spi_drv: pointer to main spi_cnss struct
 * @xfers: pointer to spi transfer
 * @num_xfers: number of transfers to be queued
 * return: zero if spi_sync_transfer is success
 */
#ifndef CONFIG_SPI_LOOPBACK_ENABLED
static int spi_cnss_multi_transfer(struct spi_cnss_priv *spi_drv, struct spi_transfer *xfers, int num_xfers)
{
	int ret = 0;
	SPI_CNSS_DBG(spi_drv, "%s\n",__func__);
	mutex_lock(&spi_drv->xfer_lock);
	SPI_CNSS_DBG(spi_drv, "%s acquired lock \n",__func__);
	ret = spi_sync_transfer(spi_drv->spi, xfers,num_xfers);
	mutex_unlock(&spi_drv->xfer_lock);
	SPI_CNSS_DBG(spi_drv, "%s exiting \n",__func__);
	return ret;
}
#endif

/**
 * spi_cnss_single_transfer: Submit single spi msg to SPI core
 * @spi_drv: pointer to main spi_cnss struct
 * return: zero if spi_sync_transfer is success
 */
static int spi_cnss_single_transfer(struct spi_cnss_priv *spi_drv)
{
	int ret = 0;
	SPI_CNSS_DBG(spi_drv, "%s\n",__func__);
	mutex_lock(&spi_drv->xfer_lock);
	SPI_CNSS_DBG(spi_drv, "%s acquire lock\n",__func__);
	ret = spi_sync(spi_drv->spi, &spi_drv->spi_msg1);
	mutex_unlock(&spi_drv->xfer_lock);
	SPI_CNSS_DBG(spi_drv, "%s: exit\n",__func__);
	return ret;
}

/**
 * spi_cnss_prepare_data_log: Log data dump
 * @spi_drv: pointer to main spi_cnss struct
 * @prefix: prefix to use in log
 * @str: string to dump in log
 * @total: payload size
 * @offset: start of str position
 * @size: total size str
 * return: void
 */
void spi_cnss_prepare_data_log(struct spi_cnss_priv *spi_drv, char *prefix,
										char *str, int total, int offset, int size)
{
	char buf[DATA_BYTES_PER_LINE * 5];
	char data[DATA_BYTES_PER_LINE * 5];
	int len = min(size, DATA_BYTES_PER_LINE);

	hex_dump_to_buffer(str, len, DATA_BYTES_PER_LINE, 1, buf, sizeof(buf), false);
	scnprintf(data, sizeof(data), "%s[%d-%d of %d]: %s", prefix, offset + 1,
				offset + len, total, buf);
	SPI_CNSS_DBG(spi_drv, "%s: %s\n", __func__, data);
}

/**
 * spi_cnss_kzalloc: alloc kernel memory
 * @spi_drv: pointer to main spi_cnss struct
 * @size: size of memory to allocate
 * return: pointer to allocated memory if success, null otherwise
 */
void* spi_cnss_kzalloc(struct spi_cnss_priv *spi_drv, int size)
{
	void *ptr = NULL;
	mutex_lock(&spi_drv->mem_lock);
	SPI_CNSS_DBG(spi_drv,"%s: requesting size = %d\n",__func__, size);
	ptr = kzalloc(size, GFP_ATOMIC);
	if (ptr) {
		atomic_inc(&spi_drv->spi_alloc_cnt);
		SPI_CNSS_DBG(spi_drv,"%s: Allocated Total buffers now : %d Current pointer:%p allocated size:%d\n", __func__, atomic_read(&spi_drv->spi_alloc_cnt), ptr,size);
	}
	else {
		SPI_CNSS_ERR(spi_drv,"%s: Mem alloc failed \n", __func__);
		spi_drv->ipc_log_enable = false;
	}
	mutex_unlock(&spi_drv->mem_lock);
	return ptr;
}

/**
 * spi_cnss_kfree: free allocated memory
 * @spi_drv: pointer to main spi_cnss struct
 * @ptr: pointer to allocated memory
 * return: void
 */
void spi_cnss_kfree(struct spi_cnss_priv *spi_drv, void **ptr)
{
    mutex_lock(&spi_drv->mem_lock);
    if (*ptr) {
        atomic_dec(&spi_drv->spi_alloc_cnt);
        SPI_CNSS_DBG(spi_drv, "%s: Freeing mem %p Remained allocated buffers:%d\n", __func__, *ptr, atomic_read(&spi_drv->spi_alloc_cnt));
        kfree(*ptr);
        *ptr = NULL;
    } else {
        SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError Ptr is null. Nothing to free \n", __func__);
    }
    mutex_unlock(&spi_drv->mem_lock);
}

/**
 * spi_cnss_nop_cmd: write NOP to controller
 * @spi_drv: pointer to main spi_cnss struct
 * return: spi write status
 */
static int spi_cnss_nop_cmd(struct spi_cnss_priv *spi_drv)
{
	int ret = -1;
	struct spi_transfer xfer = {
		.tx_buf = spi_drv->mem_mngr.nop_cmd_buf,
		.len = NOP_CMD_LEN,
		.speed_hz = spi_drv->spi_max_freq,
	};

	SPI_CNSS_DBG(spi_drv, "%s: writing NOP cmd\n",__func__);
	if (spi_drv->mem_mngr.nop_cmd_buf == NULL) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null\n",__func__);
		spi_drv->ipc_log_enable = false;
		return -ENOMEM;
	}
	ret = spi_sync_transfer(spi_drv->spi, &xfer, 1);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi write failed = %d\n",__func__, ret);
		spi_drv->ipc_log_enable = false;
	}
	return ret;
}

/**
 * spi_cnss_soft_reset: write NOP to controller
 * @spi_drv: pointer to main spi_cnss struct
 * return: spi write status
 */
static int spi_cnss_soft_reset(struct spi_cnss_priv *spi_drv)
{
	struct spi_transfer *xfer;
	int ret;
	u32 addr,val = 0;
	u8* soft_reset_buf = spi_cnss_kzalloc(spi_drv, IRQ_WRITE_SIZE);
	SPI_CNSS_DBG(spi_drv,"%s",__func__);

	if (!soft_reset_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError mem alloc failed\n",__func__);
		spi_drv->ipc_log_enable = false;
		return -ENOMEM;
	}
	soft_reset_buf[0] = SPI_WRITE_OPCODE;
	addr = cpu_to_be32(spi_drv->client.HCINT_BASE_ADDR);
	memcpy(&soft_reset_buf[1], &addr, ADDR_BYTES);
	val |= SOFT_RESET_IRQ;
	memcpy(&soft_reset_buf[5], &val, sizeof(u32));

	xfer = &spi_drv->spi_xfer1;
	spi_cnss_reinit_xfer(xfer, 1);

	xfer->tx_buf = &soft_reset_buf;
	xfer->len = IRQ_WRITE_SIZE;
	xfer->speed_hz = spi_drv->spi_max_freq;
	ret = spi_cnss_single_transfer(spi_drv);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv,"%s: write failed =  %d\n",__func__, ret);
		spi_drv->ipc_log_enable = false;
		goto end;
	}
	ret = spi_cnss_nop_cmd(spi_drv);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv,"%s: NOP failed = %d\n",__func__, ret);
		spi_drv->ipc_log_enable = false;
	}
end:
	spi_cnss_kfree(spi_drv, (void **)&soft_reset_buf);
	return ret;
}

static void spi_cnss_reinit_xfer(struct spi_transfer* xfer, int size)
{
	int i;
	for(i = 0; i < size; i++) {
		xfer[i].tx_buf = NULL;
		xfer[i].rx_buf = NULL;
		xfer[i].len = 0;
	}
}

/**
 * prepare_notifiers: prepare HLEN and HCIRQ spi msg
 * @spi_drv: pointer to main spi_cnss struct
 * @xfer: pointer to spi transfer
 * @index: index to spi transfer array to be populated
 * @data_len: payload length
 * return: zero on success, non-zero otherwise
 */
#ifndef CONFIG_SPI_LOOPBACK_ENABLED
static int prepare_notifiers(struct spi_cnss_priv *spi_drv,
						struct spi_transfer *xfer, int index, int data_len)
{
	//prepare HLEN
	u8 cmnd = SPI_WRITE_OPCODE;
	u8 *txbuf, *txbuf1;
	u32 val = HOST_IRQ;
	int offset;
	u32 addr;//, len;
	if (spi_drv->mem_mngr.notifier_one == NULL ||
			spi_drv->mem_mngr.notifier_two == NULL) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null!",__func__);
			spi_drv->ipc_log_enable = false;
			return -ENOMEM;
	}
	txbuf = spi_drv->mem_mngr.notifier_one;
	txbuf1 = spi_drv->mem_mngr.notifier_two;
	memcpy(txbuf, &cmnd, sizeof(cmnd));
	offset = sizeof(cmnd);
	addr = spi_drv->client.HBUF_LEN_ADDR;
	addr = cpu_to_be32(addr);
	memcpy(txbuf + offset, &addr, ADDR_BYTES);
	offset += ADDR_BYTES;
	SPI_CNSS_DBG(spi_drv, "%s: hlen = %d\n",__func__, data_len);
	memcpy(txbuf + offset, &data_len, sizeof(u32));
	xfer[index].tx_buf = txbuf;
	xfer[index].speed_hz = spi_drv->spi_max_freq;
	xfer[index].cs_change = 1;
	xfer[index].len = NOTIFIER_WRITE_SIZE;
	index++;
	offset = 0;

	xfer[index].len = IRQ_WRITE_SIZE;

	xfer[index].tx_buf = txbuf1;
	xfer[index].speed_hz = spi_drv->spi_max_freq;
	memcpy(txbuf1, &cmnd, sizeof(cmnd));
	offset = sizeof(cmnd);
	addr = spi_drv->client.HCINT_BASE_ADDR;
	addr = cpu_to_be32(addr);
	memcpy(txbuf1 + offset, &addr, ADDR_BYTES);
	offset += ADDR_BYTES;
	memcpy(txbuf1 + offset,&val, 4);
	return 0;
}

/**
 * spi_cnss_build_transfer: build spi tx msg
 * @spi_drv: pointer to main spi_cnss struct
 * @tx_buf: pointer to tx buffer
 * @rx_buf: pointer to rx buffer
 * @payload_len: payload length
 * @len: total length of tx buffer
 * return: zero on success, non-zero otherwise
 */
static int spi_cnss_build_transfer(struct spi_cnss_priv *spi_drv,
			u8* tx_buf, u8* rx_buf, int payload_len, int len, bool update_hlen)
{
	struct spi_transfer xfer[3] = {};
	//struct spi_device *spi;
	struct spi_cnss_user *user = NULL;
	int ret = 0, offset = 0, num_xfer = 0;
	mutex_lock(&spi_drv->sleep_lock);
	SPI_CNSS_DBG(spi_drv,"%s: len = %d, payload = %d\n",__func__, len, payload_len);
	xfer[offset].tx_buf = tx_buf;
	xfer[offset].speed_hz = spi_drv->spi_max_freq;
	xfer[offset].cs_change = 1;
	if (rx_buf) {
		xfer[offset].rx_buf = rx_buf;
	}
	xfer[offset].len = len;
	offset++;
	if (atomic_read(&spi_drv->write_pending) == 1) {
		user = &spi_drv->user[user_id];
		SPI_CNSS_DBG(spi_drv,"%s: check sync_wait completion user_id = %d\n",__func__, user_id);
		if (completion_done(&user->sync_wait)) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError sync_wait completed abrubtly!",__func__);
		spi_drv->ipc_log_enable = false;
		}
	}
	ret = prepare_notifiers(spi_drv, xfer, offset, payload_len);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError failed prepare write notifier",__func__);
		mutex_unlock(&spi_drv->sleep_lock);
		spi_drv->ipc_log_enable = false;
		return ret;
	}
	num_xfer = 3;

	atomic_set(&spi_drv->client.HBUF_LEN, update_hlen?payload_len:0);
	SPI_CNSS_DBG(spi_drv, "%s: HBUF_LEN = %d, client_state = %d\n",__func__, atomic_read(&spi_drv->client.HBUF_LEN), atomic_read(&spi_drv->client_state));
#ifdef CONFIG_AGGRESSIVE_SLEEP
	if (atomic_read(&spi_drv->client_state) == ASLEEP && update_hlen && (!gpio_get_value(spi_drv->gpio))) {
		mod_timer(&spi_drv->client_sleep_timer, jiffies + msecs_to_jiffies(CLIENT_WAKE_TIME_OUT));
		spi_cnss_wakeup_sequence(spi_drv);
		if (atomic_read(&spi_drv->client_state) == AWAKE) {
			SPI_CNSS_DBG(spi_drv, "%s:reset mod timer to 100msec\n",__func__);
			mod_timer(&spi_drv->client_sleep_timer, jiffies + msecs_to_jiffies(SPI_CLIENT_SLEEP_TIME_MS));
		}
		SPI_CNSS_DBG(spi_drv, "%s: After wakeup sequence client stat = %d\n",__func__, atomic_read(&spi_drv->client_state));
		if (atomic_read(&spi_drv->client_state) == CLIENT_WAKEUP)
			spi_cnss_nop_cmd(spi_drv);
	} else if (update_hlen &&
		(atomic_read(&spi_drv->client_state) != AWAKE || gpio_get_value(spi_drv->gpio) || atomic_read(&spi_drv->context_read_pending))) {
		spi_cnss_nop_cmd(spi_drv);
		SPI_CNSS_DBG(spi_drv, "%s: After nop client stat = %d\n",__func__, atomic_read(&spi_drv->client_state));
	}
#endif
	ret = spi_cnss_multi_transfer(spi_drv, xfer, num_xfer);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError SPI transaction failed\n",__func__);
		spi_drv->ipc_log_enable = false;
	}
	mutex_unlock(&spi_drv->sleep_lock);
	return ret;
}
#endif

/**
 * spi_cnss_prepare_xfer: prepare multi transfer from host to controller
 * @spi_drv: pointer to main spi_cnss struct
 * @usr_pkt: pointer to spi_cnss_packet
 * @cmd: command type
 * return: zero on success, non-zero otherwise
 */
static int spi_cnss_prepare_xfer(struct spi_cnss_priv *spi_drv,
				struct spi_cnss_packet *usr_pkt, enum cmd_type cmd)
{
	u8 *tx_buf = NULL;
	u8 *rx_buf = NULL;
	u8 cmnd;
	int alloc_size = 0;
	int offset = 0, ret, payload_len;//, len = 0;
	u32 addr;
	if (spi_drv->mem_mngr.tx_payload == NULL) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null\n",__func__);
			spi_drv->ipc_log_enable = false;
			return -ENOMEM;
	}
	if (cmd == USER_WRITE) {
		bool peri = false;
		u8 proto_ind = usr_pkt->user_req.proto_ind;
		u8 end_point = usr_pkt->user_req.end_point;
		SPI_CNSS_DBG(spi_drv,"%s: proto_ind = %d; end_point = %d\n",__func__, proto_ind, end_point);
		alloc_size = usr_pkt->user_req.data_len + PROTO_BYTE;
		if (is_peri_cmd(proto_ind)) {
			alloc_size++;
			peri = true;
		}
		if (usr_pkt->user_req.data_len > spi_drv->client.HBUF_SIZE - (peri ? 2 : 1)) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError data_len %d exceeds current HBUF_SIZE %d\n",
					__func__, usr_pkt->user_req.data_len, spi_drv->client.HBUF_SIZE);
            return -EINVAL;
		}
		payload_len = alloc_size;
		alloc_size += ((alloc_size % DATA_WORD_LEN)?
					DATA_WORD_LEN - (alloc_size % DATA_WORD_LEN) : 0);
		alloc_size += ADDR_BYTES + CMD_SIZE;
		alloc_size += ((alloc_size % DATA_WORD_LEN)?
					DATA_WORD_LEN - (alloc_size % DATA_WORD_LEN) : 0);
		tx_buf = spi_drv->mem_mngr.tx_payload;
		memset(tx_buf, 0, spi_drv->client.HBUF_SIZE + TX_PAYLOAD_OVERHEAD);
		cmnd = SPI_WRITE_OPCODE;

		memcpy(tx_buf + offset, &cmnd, sizeof(cmnd));
		offset += sizeof(cmnd);
		addr = cpu_to_be32(spi_drv->client.HBUF_BASE_ADDR);
		memcpy(tx_buf+sizeof(cmnd), &addr, ADDR_BYTES);
		offset += ADDR_BYTES;
		memcpy(tx_buf+offset, &proto_ind, PROTO_BYTE);
		offset += PROTO_BYTE;
		if (peri) {
			memcpy(tx_buf+offset, &usr_pkt->user_req.end_point, PROTO_BYTE);
			offset += PROTO_BYTE;
		}

		memcpy(tx_buf+offset, usr_pkt->user_req.data_buf, usr_pkt->user_req.data_len);
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
		spi_stub_driver_process_incoming_cmd(&tx_buf[5], rx_buf, payload_len);
		ret = 0;
#else
		ret = spi_cnss_build_transfer(spi_drv, tx_buf, rx_buf, payload_len, alloc_size, true);
#endif
		return ret;
	}
	return 0;
}

/**
 * spi_cnss_clear_clen: clear clen after successful read
 * @spi_drv: pointer to main spi_cnss struct
 * return: zero on success, non-zero otherwise
 */
#ifndef CONFIG_SPI_LOOPBACK_ENABLED
static int spi_cnss_clear_clen(struct spi_cnss_priv *spi_drv)
{
	struct spi_transfer xfer[2] = {};
	u8 *txbuf,*txbuf1, offset = 0;
	int ret = 0;
	u32 addr, val = HOST_IRQ;
	u8 cmd = SPI_WRITE_OPCODE;
	SPI_CNSS_DBG(spi_drv,"%s\n",__func__);
	if (spi_drv->mem_mngr.clen_notifier_one == NULL ||
			spi_drv->mem_mngr.clen_notifier_two == NULL) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null\n",__func__);
			spi_drv->ipc_log_enable = false;
			return -ENOMEM;
	}
	txbuf = spi_drv->mem_mngr.clen_notifier_one;
	txbuf1 = spi_drv->mem_mngr.clen_notifier_two;
	addr = cpu_to_be32(spi_drv->client.CBUF_LEN_ADDR);
	txbuf[0] = cmd;
	memcpy(txbuf+sizeof(cmd), &addr, ADDR_BYTES);
	txbuf1[0] = cmd;
	offset += sizeof(cmd);
	addr = cpu_to_be32(spi_drv->client.HCINT_BASE_ADDR);
	memcpy(txbuf1+offset, &addr, ADDR_BYTES);
	offset += ADDR_BYTES;
	memcpy(txbuf1+offset, &val, sizeof(u32));
	spi_cnss_reinit_xfer(xfer, 2);
	xfer[0].tx_buf = txbuf;
	xfer[0].len = NOTIFIER_WRITE_SIZE;
	xfer[0].speed_hz = spi_drv->spi_max_freq;
	xfer[0].cs_change = 1;
	xfer[1].tx_buf = txbuf1;
	xfer[1].len = IRQ_WRITE_SIZE;
	xfer[1].speed_hz = spi_drv->spi_max_freq;

	ret = spi_cnss_multi_transfer(spi_drv,xfer, 2);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi xfer failed to clear clen\n",__func__);
		spi_drv->ipc_log_enable = false;
	}
	return ret;
}
#endif

#ifdef CONFIG_AGGRESSIVE_SLEEP
static void spi_cnss_process_aggressive_sleep(struct spi_cnss_priv *spi_drv)
{
	//SPI_CNSS_DBG(spi_drv,"%s\n",__func__);
	if (!timer_pending(&spi_drv->client_sleep_timer)) {
		if (!atomic_read(&spi_drv->context_read_pending) && atomic_read(&spi_drv->client.CBUF_LEN) == 0 &&
			!gpio_get_value(spi_drv->gpio) && atomic_read(&spi_drv->client_state) == AWAKE && !atomic_read(&spi_drv->write_pending)) {
			SPI_CNSS_DBG(spi_drv, "%s\n",__func__);
			spi_cnss_send_byte_cmd(spi_drv, SLEEP_CMD_BYTE);
		}
	}

}
#endif
/**
 * spi_cnss_send_byte_cmd: send single byte cmd e.g
 * sleep proto byte to controller
 * @spi_drv: pointer to main spi_cnss struct
 * return: zero on success, non-zero otherwise
 */
#ifdef CONFIG_SLEEP
static int spi_cnss_send_byte_cmd(struct spi_cnss_priv *spi_drv, int cmd)
{
	u32 addr;
	u8 *txbuf;
	int ret;
	SPI_CNSS_DBG(spi_drv,"%s",__func__);
	if (atomic_read(&spi_drv->client_state) == ASLEEP) {
		return 1;
	}
#ifdef CONFIG_AGGRESSIVE_SLEEP
	if (!spi_drv->sleep_enabled && (cmd == SLEEP_CMD_BYTE)) {
		SPI_CNSS_DBG(spi_drv,"%s: sleep disabled by app",__func__);
		return -1;
	}
#endif
if (spi_drv->mem_mngr.single_byte_cmd_buf == NULL) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null\n",__func__);
		spi_drv->ipc_log_enable = false;
		return -ENOMEM;
	}
	txbuf = spi_drv->mem_mngr.single_byte_cmd_buf;
	txbuf[0] = SPI_WRITE_OPCODE;
	addr = cpu_to_be32(spi_drv->client.HBUF_BASE_ADDR);
	memcpy(&txbuf[1], &addr, ADDR_BYTES);
	txbuf[CMD_BYTE_OFFSET] = cmd;
	if (cmd == SLEEP_CMD_BYTE) {
		atomic_set(&spi_drv->client_state, ASLEEP);
	}
	ret = spi_cnss_build_transfer(spi_drv, txbuf, NULL, 1, IRQ_WRITE_SIZE, false);
	return ret;
}
#endif

/**
 * spi_cnss_read_len:read len from controller
 * @spi_drv: pointer to main spi_cnss struct
 * return: zero on success, non-zero otherwise
 */
static int spi_cnss_read_len(struct spi_cnss_priv *spi_drv)
{
	struct spi_transfer *xfer;
	u8 index;
	int ret = 0;
	u32 addr;
	SPI_CNSS_DBG(spi_drv,"%s\n",__func__);
	u8 *clen_rx_buf, *clen_tx_buf;
	u32 clen, hlen;

	if (spi_drv->mem_mngr.len_tx_buf == NULL ||
			spi_drv->mem_mngr.len_rx_buf == NULL) {
			ret = -ENOMEM;
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null\n",__func__);
			goto err;
	}
	memset(spi_drv->mem_mngr.len_tx_buf, 0, FREAD_TX_SIZE + (2* FREAD_RX_SIZE));
	memset(spi_drv->mem_mngr.len_rx_buf, 0, FREAD_TX_SIZE + (2* FREAD_RX_SIZE));
	clen_rx_buf = spi_drv->mem_mngr.len_rx_buf;
	clen_tx_buf =  spi_drv->mem_mngr.len_tx_buf;

	xfer = &spi_drv->spi_xfer1;
	spi_cnss_reinit_xfer(xfer, 1);
	xfer->tx_buf = clen_tx_buf;
	xfer->rx_buf = clen_rx_buf;
	clen_tx_buf[0] = SPI_FREAD_OPCODE;
	addr = spi_drv->client.CBUF_LEN_ADDR;
	addr = cpu_to_be32(addr);
	memcpy(&clen_tx_buf[1], &addr, ADDR_BYTES);
	xfer->len = FREAD_TX_SIZE + (2* FREAD_RX_SIZE);
	xfer->speed_hz = spi_drv->spi_max_freq;
	ret = spi_cnss_single_transfer(spi_drv);
	SPI_CNSS_DBG(spi_drv,"%s: spi xfer returned\n",__func__);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi xfer failed to read hlen\n",__func__);
		spi_drv->ipc_log_enable = false;
		goto err;
	}
	index = FREAD_TX_SIZE;
	clen = ((clen_rx_buf[index + 3]) << 24 |
					(clen_rx_buf[index + 2]) << 16 |
					(clen_rx_buf[index + 1]) << 8 |
					clen_rx_buf[index]);
	hlen = ((clen_rx_buf[index + 7]) << 24 |
					(clen_rx_buf[index + 6]) << 16 |
					(clen_rx_buf[index + 5]) << 8 |
					clen_rx_buf[index+4]);
	SPI_CNSS_DBG(spi_drv,"%s: CLEN = %d, HLEN = %d\n",__func__, clen, hlen);
	if (clen > spi_drv->client.CBUF_SIZE ||
		hlen > spi_drv->client.HBUF_SIZE) {
		SPI_CNSS_ERR(spi_drv,"%s: Incorrect clen/hlen from controller \n",__func__);
		return -EINVAL;
	}
	u32 old_hlen = atomic_read(&spi_drv->client.HBUF_LEN);
	atomic_set(&spi_drv->client.CBUF_LEN, clen);
	atomic_set(&spi_drv->client.HBUF_LEN, hlen);
	/* Wake up any writer waiting for HBUF to become free */
	if (old_hlen != 0 && hlen == 0){
		wake_up_interruptible(&spi_drv->hbuf_wq);
	}
err:
	return ret;
}

/**
 * spi_cnss_clear_irq: clear client to host irq
 * @spi_drv: pointer to main spi_cnss struct
 * return: zero on success, non-zero otherwise
 */
static int spi_cnss_clear_irq(struct spi_cnss_priv *spi_drv)
{
	struct spi_transfer *xfer;
	int ret = 0;
	u32 addr;
	bool local_alloc = false;
	SPI_CNSS_DBG(spi_drv,"%s\n",__func__);

	if (!spi_drv->client_irq_buf) {
		spi_drv->client_irq_buf = spi_cnss_kzalloc(spi_drv, IRQ_WRITE_SIZE);
		if (!spi_drv->client_irq_buf) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError mem alloc failed\n",__func__);
		spi_drv->ipc_log_enable = false;
			return -ENOMEM;
		}
		local_alloc = true;
	}
	memset(spi_drv->client_irq_buf, 0, IRQ_WRITE_SIZE);
	spi_drv->client_irq_buf[0] = SPI_WRITE_OPCODE;
	addr = spi_drv->client.CHINT_BASE_ADDR;
	addr = cpu_to_be32(addr);
	memcpy(&spi_drv->client_irq_buf[1], &addr, ADDR_BYTES);

	xfer = &spi_drv->spi_xfer1;
	spi_cnss_reinit_xfer(xfer, 1);
	xfer->tx_buf = spi_drv->client_irq_buf;
	xfer->len = IRQ_WRITE_SIZE;
	xfer->speed_hz = spi_drv->spi_max_freq;

	ret = spi_cnss_single_transfer(spi_drv);
	SPI_CNSS_DBG(spi_drv,"%s spi xfer returned\n",__func__);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi xfer failed to clear clen\n",__func__);
		spi_drv->ipc_log_enable = false;
	}
	if (local_alloc)
		spi_cnss_kfree(spi_drv, (void **)&spi_drv->client_irq_buf);
	return ret;

}

/**
 * spi_cnss_wakeup_client: wake up controller
 * @spi_drv: pointer to main spi_cnss struct
 * return: zero on success, non-zero otherwise
 */
int spi_cnss_wakeup_client(struct spi_cnss_priv *spi_drv, int retry)
{
	int i, ret = 0;
	int sanity_checker = retry/2;
	SPI_CNSS_INFO(spi_drv, "%s atomic_read(&spi_drv->client_state) is :: %d\n",__func__, atomic_read(&spi_drv->client_state));
	if (atomic_read(&spi_drv->client_init) && atomic_read(&spi_drv->client_state) != ASLEEP) {
		SPI_CNSS_ERR(spi_drv,"%s: client is not asleep, bailing\n",__func__);
		return -EIO;
	}
	atomic_set(&spi_drv->client_state, AWAKE_PENDING);
	for (i = 1; i <= retry; i++) {
	//Write NOP and wait for interrupt
		SPI_CNSS_DBG(spi_drv, "%s: writing NOP cmd: try = %d",__func__, i);
		reinit_completion(&spi_drv->wake_wait);
		ret = spi_cnss_nop_cmd(spi_drv);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi write failed = %d\n",__func__, ret);
		spi_drv->ipc_log_enable = false;
			return ret;
		}
		if (atomic_read(&spi_drv->client_state) == AWAKE_PENDING) {
			ret = wait_for_completion_timeout(&spi_drv->wake_wait, msecs_to_jiffies(NOP_XFER_TIMEOUT));
		}
		if (ret >= 0 && atomic_read(&spi_drv->client_state) == AWAKE) {
			SPI_CNSS_DBG(spi_drv, "%s: client awake\n",__func__);
			ret = spi_cnss_nop_cmd(spi_drv);
			break;
		}
		if ((i % sanity_checker == 0) && atomic_read(&spi_drv->client_state) != AWAKE) {
			SPI_CNSS_DBG(spi_drv, "%s: No ack for NOP, reading sanity reg\n",__func__);
			ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_SANITY_REG, SPI_REGISTER_READ);
			if (ret == 0) {
				atomic_set(&spi_drv->client_state, AWAKE);
				break;
			}
		}
	}
	if (atomic_read(&spi_drv->client_state) != AWAKE) {
		ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_SANITY_REG, SPI_REGISTER_READ);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError Controller is in bad state or not powered on: %d\n",__func__, ret);
			atomic_set(&spi_drv->client_state, ASLEEP);
			ret = -EIO;
			spi_drv->ipc_log_enable = false;
		}
	}
	return ret;
}

/**
 * __spi_cnss_read_msg: read client data from controller
 * @spi_drv: pointer to main spi_cnss struct
 * return: zero on success, non-zero otherwise
 */
static int __spi_cnss_read_msg(struct spi_cnss_priv *spi_drv)
{
	int i, read, ret = 0;
	u8 cmd = SPI_FREAD_OPCODE;
	u8 index = FREAD_TX_SIZE;
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
	u8 length = 0;
#endif
	if (!spi_drv) {
		pr_err("%s: spi_drv is null or released\n",__func__);
		return -EINVAL;
	}
	read = atomic_read(&spi_drv->usr_cnt);
	SPI_CNSS_DBG(spi_drv, "%s: active clients = %d\n",__func__, read);
	for (i = 0; i < MAX_DEV; i++) {
		if (spi_drv->user[i].is_active) { /*spi_drv->user[i].fifo_full*/
			spi_drv->user[i].fifo_full =
				(kfifo_len(&spi_drv->user[i].user_fifo) == MAX_CLIENT_PKTS);
			if (spi_drv->user[i].fifo_full) read--;
		}
	}
	SPI_CNSS_DBG(spi_drv, "%s: active clients = %d\n",__func__, read);
	if (read > 0) {
		//fifo available to read
		u8 *tx_buf, *rx_buf;
		struct spi_transfer *xfer;
		u32 addr;
		if (spi_drv->mem_mngr.rx_cmd_buf == NULL ||
				spi_drv->mem_mngr.rx_payload == NULL) {
				SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null\n",__func__);
				spi_drv->ipc_log_enable = false;
				return -ENOMEM;
		}
		rx_buf = spi_drv->mem_mngr.rx_payload;
		memset(rx_buf, 0, spi_drv->client.CBUF_SIZE + FREAD_TX_SIZE);
		tx_buf = spi_drv->mem_mngr.rx_cmd_buf;
		memset(tx_buf, 0, spi_drv->client.CBUF_SIZE + FREAD_TX_SIZE);
		memcpy(tx_buf, &cmd, sizeof(cmd));
		addr = cpu_to_be32(spi_drv->client.CBUF_BASE_ADDR);
		memcpy(tx_buf+sizeof(cmd), &addr, ADDR_BYTES);
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
		length = spi_stub_driver_read(tx_buf, rx_buf);
		SPI_CNSS_INFO(spi_drv,"%s: read complete; length = %d\n", __func__, length);
		goto loop_back;
#endif

		xfer = &spi_drv->spi_xfer1;
		spi_cnss_reinit_xfer(xfer, 1);
		xfer->tx_buf = tx_buf;
		xfer->rx_buf = rx_buf;
		xfer->speed_hz = spi_drv->spi_max_freq;
		xfer->len = FREAD_TX_SIZE + atomic_read(&spi_drv->client.CBUF_LEN);
		//ret = spi_sync(spi_drv->spi, &spi_drv->spi_msg1);
		ret = spi_cnss_single_transfer(spi_drv);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv,"%s: spi transaction failed\n",__func__);
		spi_drv->ipc_log_enable = false;
			return ret;
		}
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
loop_back:
		index = 0;
#endif
		SPI_CNSS_INFO(spi_drv,"%s: data valid, 1st = %x, 2nd = %x\n", __func__, rx_buf[index], rx_buf[index+1]);
		if(is_rx_data_valid(&rx_buf[index])) {
			int usr;
			bool crash_pkt = false;
			if (rx_buf[index] == 0xFF) {
				crash_pkt = true;
				if(spi_drv->reftask_bt != NULL && pid_alive(spi_drv->reftask_bt))
					usr = BT;
				else if(spi_drv->reftask_uwb != NULL && pid_alive(spi_drv->reftask_uwb))
					usr = UWB;
				else {
					SPI_CNSS_ERR(spi_drv, "%s: No active tasks for crash notification\n", __func__);
					return -EINVAL;
				}

			} else if (is_peri_cmd(rx_buf[index])) {
				usr = rx_buf[index + 1];
			} else {
				usr = get_usr(rx_buf[index]);
			}
			if (usr < 0 || usr >= MAX_DEV || !spi_drv->user[usr].is_active) {
				SPI_CNSS_ERR(spi_drv,"%s: Invalid or inactive user:%d. ignore the message\n", __func__, usr);
				spi_cnss_prepare_data_log(spi_drv, "rx_invalid_data",
					(char *)&rx_buf[index], atomic_read(&spi_drv->client.CBUF_LEN), 0, 16);
				ret = spi_cnss_clear_clen(spi_drv);
				if (ret < 0)
					SPI_CNSS_ERR(spi_drv, "%s: spi xfer to clear clen failed\n", __func__);
				atomic_set(&spi_drv->client.CBUF_LEN, 0);
				atomic_set(&spi_drv->read_pending, 0);
				return -EINVAL;
			}
			SPI_CNSS_INFO(spi_drv,"%s: data valid, usr = %d\n", __func__, usr);
			if ((0 <= usr) && (usr < MAX_DEV) && spi_drv->user[usr].fifo_full) {
				SPI_CNSS_INFO(spi_drv,"%s: host buffer full, dont clear CBUF LEN\n", __func__);
				spi_drv->user[usr].read_pending = true;
			} else {
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
				spi_cnss_parse_and_enqueue(spi_drv, rx_buf, length, false);
				atomic_set(&spi_drv->client.CBUF_LEN, 0);
#else
				spi_cnss_parse_and_enqueue(spi_drv, rx_buf, atomic_read(&spi_drv->client.CBUF_LEN), crash_pkt);
				ret = spi_cnss_clear_clen(spi_drv);
				if(ret < 0) {
					SPI_CNSS_ERR(spi_drv,"%s: spi xfer to clear clen failed\n",__func__);
				} else {
					atomic_set(&spi_drv->client.CBUF_LEN, 0);
				}
#endif
				atomic_set(&spi_drv->read_pending, 0);
			}
		} else {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError invalid data\n",__func__);
			ret = spi_cnss_clear_clen(spi_drv);
			if (ret < 0)
				SPI_CNSS_ERR(spi_drv, "%s: spi xfer to clear clen failed\n", __func__);
			atomic_set(&spi_drv->client.CBUF_LEN, 0);
			atomic_set(&spi_drv->read_pending, 0);
		}
	}else {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError No active client, bailing\n",__func__);
		ret = spi_cnss_clear_clen(spi_drv);
		if (ret < 0)
			SPI_CNSS_ERR(spi_drv, "%s: spi xfer to clear clen failed\n", __func__);
		atomic_set(&spi_drv->client.CBUF_LEN, 0);
		atomic_set(&spi_drv->read_pending, 0);
	}
	SPI_CNSS_DBG(spi_drv,"%s: return\n",__func__);
	return ret;
}

/**
 * spi_cnss_read_msg: kthread work function reader thread
 * @work: pointer to kthread work struct contained in spi_cnss driver struct
 */
static void spi_cnss_read_msg(struct kthread_work *work)
{
	struct spi_cnss_priv *spi_drv = container_of(work, struct spi_cnss_priv, read_msg);
	int ret = 0;
	SPI_CNSS_DBG(spi_drv, "%s: Enter\n",__func__);
	if (!atomic_read(&spi_drv->usr_cnt)) {
		SPI_CNSS_ERR(spi_drv,"%s: no user, clear CLEN\n",__func__);
		if (atomic_read(&spi_drv->client.CBUF_LEN) > 0) {
			spi_cnss_clear_clen(spi_drv);
			return;
		}
	}
	mutex_lock(&spi_drv->read_lock);
	if (atomic_read(&spi_drv->client.CBUF_LEN) > 0) {
		atomic_set(&spi_drv->read_pending, 1);
		ret = __spi_cnss_read_msg(spi_drv);
		SPI_CNSS_INFO(spi_drv, "%s:read complete\n",__func__);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError failed\n",__func__);
		spi_drv->ipc_log_enable = false;
		}
	} else {
		SPI_CNSS_DBG(spi_drv, "%s: CBUF LEN is cleared, ignore read request\n",__func__);
	}
	mutex_unlock(&spi_drv->read_lock);
#ifdef CONFIG_AGGRESSIVE_SLEEP
	if (spi_drv->sleep_enabled) {
		usleep_range(2000, 2100);
		spi_cnss_process_aggressive_sleep(spi_drv);

	}
#endif
	SPI_CNSS_DBG(spi_drv, "%s: Exit\n",__func__);
}

/**
 * __spi_cnss_send_msg: process tx queue and send to controller
 * @spi_drv: pointer to main spi_cnss struct
 * @usr: pointer to user request
 * return: zero if success, non-zer otherwise
 */
static int __spi_cnss_send_msg(struct spi_cnss_priv *spi_drv, struct spi_cnss_user **usr)
{
	int ret = 0;
	int len = 0;
	struct spi_cnss_packet *user_pkt,*user_pkt_temp;
	//struct client_info client = spi_drv->client;

	if (list_empty(&spi_drv->tx_list)) {
		SPI_CNSS_ERR(spi_drv,"%s: no tx pending\n",__func__);
		spi_drv->ipc_log_enable = false;
		return -ENODATA;
	}
	mutex_lock(&spi_drv->read_lock);
	len = atomic_read(&spi_drv->client.HBUF_LEN);
	mutex_unlock(&spi_drv->read_lock);
#ifdef CONFIG_AGGRESSIVE_SLEEP
	mod_timer(&spi_drv->client_sleep_timer, jiffies + msecs_to_jiffies(SPI_CLIENT_SLEEP_TIME_MS));
#endif
	if (len != 0) {
		unsigned long xfer_timeout = msecs_to_jiffies(SPI_IRQ_TIMEOUT);
		long t;
		/*
		 * Wait for HBUF to become free (HBUF_LEN == 0).
		 * Condition-based wait avoids missing notifications if IRQ/BH
		 * updated HBUF_LEN before we started waiting.
		 */
		SPI_CNSS_DBG(spi_drv, "%s: waiting for oob (HBUF free)\n", __func__);
		t = wait_event_interruptible_timeout(spi_drv->hbuf_wq,
							atomic_read(&spi_drv->client.HBUF_LEN) == 0,
							xfer_timeout);
		if (t <= 0) {
			/* Timed out or interrupted: validate under lock before failing */
			mutex_lock(&spi_drv->read_lock);
			if (atomic_read(&spi_drv->client.HBUF_LEN) != 0) {
				mutex_unlock(&spi_drv->read_lock);
				SPI_CNSS_ERR(spi_drv, "%s: couldnt get buffer free in time\n", __func__);
				list_for_each_entry_safe(user_pkt, user_pkt_temp, &spi_drv->tx_list, list) {
					*usr = &spi_drv->user[user_pkt->id];
					spi_drv->ipc_log_enable = false;
				}
				return -EBUSY;
			}
			mutex_unlock(&spi_drv->read_lock);
		}
	}
	mutex_lock(&spi_drv->irq_lock);
	len = atomic_read(&spi_drv->client.HBUF_LEN);
	SPI_CNSS_DBG(spi_drv,"%s: Read len again %d\n",__func__, len);
	if ((len == 0) && !atomic_read(&spi_drv->write_pending)) {
		list_for_each_entry_safe(user_pkt, user_pkt_temp, &spi_drv->tx_list, list) {
			SPI_CNSS_DBG(spi_drv,"%s user id = %d\n",__func__, user_pkt->id);
			atomic_set(&spi_drv->write_pending, 1);
			user_id = user_pkt->id;
			ret = spi_cnss_prepare_xfer(spi_drv, user_pkt, USER_WRITE);
			atomic_set(&spi_drv->write_pending, 0);
			*usr = &spi_drv->user[user_id];
		}
	} else {
		SPI_CNSS_ERR(spi_drv,"%s: host buffer not available or write pending, wait for oob\n",__func__);
		ret = -EBUSY;
	}
	mutex_unlock(&spi_drv->irq_lock);
	return ret;
}

/**
 * spi_cnss_send_msg: kthread work function write thread
 * @work: pointer to kthread work struct
 */
static void spi_cnss_send_msg(struct kthread_work *work)
{
	struct spi_cnss_priv *spi_drv = container_of(work, struct spi_cnss_priv, send_msg);
	int ret = 0;
	struct spi_cnss_user *usr = NULL;
	if (!spi_drv) {
		pr_err("%s:SpiCnssError spi_drv is null\n",__func__);
		return;
	}
	SPI_CNSS_DBG(spi_drv, "%s: Enter \n",__func__);
	if (!atomic_read(&spi_drv->client_init)) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi_drv released\n",__func__);
		spi_drv->ipc_log_enable = false;
		return;
	}
	ret = __spi_cnss_send_msg(spi_drv, &usr);
	if (ret == 0) {
		
		SPI_CNSS_DBG(spi_drv, "%s: Sync wait completed\n",__func__);
	} else if (ret < 0) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError failed \n",__func__);
		atomic_set(&spi_drv->write_err_code, ret);
		spi_drv->ipc_log_enable = false;
	}
	if (usr)
		complete(&usr->sync_wait);
	SPI_CNSS_DBG(spi_drv, "%s: Exit\n",__func__);
}

static void spi_cnss_free_allocated_memory(struct spi_cnss_priv *spi_drv)
{
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.len_rx_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.len_tx_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.nop_cmd_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.notifier_one);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.notifier_two);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.register_rx_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.register_tx_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_cmd_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_payload);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.single_byte_cmd_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.tx_payload);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.clen_notifier_one);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.clen_notifier_two);
}

#if 0
static int spi_cnss_reallocate_memory(struct spi_cnss_priv *spi_drv)
{
	int ret = 0;
	SPI_CNSS_ERR(spi_drv, "%s\n",__func__);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.tx_payload);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_payload);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.notifier_one);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.notifier_two);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.single_byte_cmd_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_cmd_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.len_rx_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.len_tx_buf);

	spi_drv->mem_mngr.tx_payload = spi_cnss_kzalloc(spi_drv,
				spi_drv->client.HBUF_SIZE + 3*HLEN_MEM_SIZE);

	if (!spi_drv->mem_mngr.tx_payload) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrortx_payload failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	spi_drv->mem_mngr.rx_payload = spi_cnss_kzalloc(spi_drv, spi_drv->client.CBUF_SIZE + FREAD_TX_SIZE);
	if (!spi_drv->mem_mngr.rx_payload) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorrx_payload failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	spi_drv->mem_mngr.rx_cmd_buf = spi_cnss_kzalloc(spi_drv, spi_drv->client.CBUF_SIZE + FREAD_TX_SIZE);
	if (!spi_drv->mem_mngr.rx_cmd_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorrx_cmd_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	spi_drv->mem_mngr.single_byte_cmd_buf = spi_cnss_kzalloc(spi_drv, SINGLE_BUFFER_SIZE_V2);
	if (!spi_drv->mem_mngr.single_byte_cmd_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorsingle_byte_cmd_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	spi_drv->mem_mngr.len_rx_buf = spi_cnss_kzalloc(spi_drv, FREAD_TX_SIZE + 4*FREAD_RX_SIZE);
	if (!spi_drv->mem_mngr.len_rx_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorlen_rx_byte failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	spi_drv->mem_mngr.len_tx_buf = spi_cnss_kzalloc(spi_drv, FREAD_TX_SIZE + 4*FREAD_RX_SIZE);
	if (!spi_drv->mem_mngr.len_tx_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorlen_tx_byte failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
err:
	if (ret < 0) {
		spi_cnss_free_allocated_memory(spi_drv);
	}
	return ret;
}
#endif
static int spi_cnss_allocate_init_memory(struct spi_cnss_priv *spi_drv)
{
	int ret = 0;
	SPI_CNSS_DBG(spi_drv, "%s\n",__func__);

	spi_drv->mem_mngr.nop_cmd_buf = spi_cnss_kzalloc(spi_drv, NOP_CMD_LEN);
	if (!spi_drv->mem_mngr.nop_cmd_buf) {;
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrornop_cmd_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	spi_drv->mem_mngr.rx_payload = spi_cnss_kzalloc(spi_drv, CONTEXT_BUF_SIZE + FREAD_TX_SIZE);
	if (!spi_drv->mem_mngr.rx_payload) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorrx_payload failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	spi_drv->mem_mngr.register_tx_buf = spi_cnss_kzalloc(spi_drv, REG_TX_SIZE);
	if (!spi_drv->mem_mngr.register_tx_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorregister_tx_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	spi_drv->mem_mngr.register_rx_buf = spi_cnss_kzalloc(spi_drv, REG_RX_SIZE);
	if (!spi_drv->mem_mngr.register_rx_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorregister_rx_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	spi_drv->mem_mngr.rx_cmd_buf = spi_cnss_kzalloc(spi_drv, CONTEXT_BUF_SIZE + FREAD_TX_SIZE);
	if (!spi_drv->mem_mngr.rx_cmd_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorrx_cmd_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
err:
	if (ret < 0) {
		spi_cnss_free_allocated_memory(spi_drv);
	}
	return ret;
}

static int spi_cnss_allocate_memory(struct spi_cnss_priv *spi_drv)
{
	int ret = 0;
	int alloc_size = 0;
	SPI_CNSS_DBG(spi_drv, "%s\n",__func__);

	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.tx_payload);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.single_byte_cmd_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_cmd_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_payload);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.len_tx_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.len_rx_buf);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.notifier_one);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.notifier_two);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.clen_notifier_one);
	spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.clen_notifier_two);

	alloc_size = TX_PAYLOAD_OVERHEAD;

	spi_drv->mem_mngr.tx_payload = spi_cnss_kzalloc(spi_drv, spi_drv->client.HBUF_SIZE + alloc_size);
	if (!spi_drv->mem_mngr.tx_payload) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrortx_payload failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	spi_drv->mem_mngr.rx_payload = spi_cnss_kzalloc(spi_drv, spi_drv->client.CBUF_SIZE + FREAD_TX_SIZE);
	if (!spi_drv->mem_mngr.rx_payload) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorrx_payload failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	
	spi_drv->mem_mngr.notifier_one = spi_cnss_kzalloc(spi_drv, NOTIFIER_WRITE_SIZE);
	if (!spi_drv->mem_mngr.notifier_one) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrornotifier_one failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	spi_drv->mem_mngr.notifier_two = spi_cnss_kzalloc(spi_drv, NOTIFIER_WRITE_SIZE);
	if (!spi_drv->mem_mngr.notifier_two) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrornotifier_two failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	spi_drv->mem_mngr.clen_notifier_one = spi_cnss_kzalloc(spi_drv, NOTIFIER_WRITE_SIZE);
	if (!spi_drv->mem_mngr.clen_notifier_one) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorclen_notifier_one failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	spi_drv->mem_mngr.clen_notifier_two = spi_cnss_kzalloc(spi_drv, NOTIFIER_WRITE_SIZE);
	if (!spi_drv->mem_mngr.clen_notifier_two) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorclen_notifer_two failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	
	/*spi_drv->mem_mngr.nop_cmd_buf = spi_cnss_kzalloc(spi_drv, NOP_CMD_LEN);
	if (!spi_drv->mem_mngr.nop_cmd_buf) {;
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrornop_cmd_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;

	}*/
	alloc_size = NOTIFIER_WRITE_SIZE;
	spi_drv->mem_mngr.single_byte_cmd_buf = spi_cnss_kzalloc(spi_drv, alloc_size);
	if (!spi_drv->mem_mngr.single_byte_cmd_buf) {
		SPI_CNSS_DBG(spi_drv, "%s:single_byte_cmd_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	spi_drv->mem_mngr.rx_cmd_buf = spi_cnss_kzalloc(spi_drv, spi_drv->client.CBUF_SIZE + FREAD_TX_SIZE);
	if (!spi_drv->mem_mngr.rx_cmd_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorrx_cmd_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	alloc_size = 2;
	spi_drv->mem_mngr.len_tx_buf = spi_cnss_kzalloc(spi_drv,(FREAD_TX_SIZE + (alloc_size * FREAD_RX_SIZE)));
	if (!spi_drv->mem_mngr.len_tx_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorlen_tx_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}

	spi_drv->mem_mngr.len_rx_buf = spi_cnss_kzalloc(spi_drv, (FREAD_TX_SIZE + (alloc_size * FREAD_RX_SIZE)));
	if (!spi_drv->mem_mngr.len_rx_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorlen_rx_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;

	}

	/*spi_drv->mem_mngr.register_tx_buf = spi_cnss_kzalloc(spi_drv, REG_TX_SIZE);
	if (!spi_drv->mem_mngr.register_tx_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorregister_tx_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}
	spi_drv->mem_mngr.register_rx_buf = spi_cnss_kzalloc(spi_drv, REG_RX_SIZE);
	if (!spi_drv->mem_mngr.register_rx_buf) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssErrorregister_rx_buf failed\n",__func__);
		ret = -ENOMEM;
		goto err;
	}*/
err:
	if (ret < 0) {
		spi_cnss_free_allocated_memory(spi_drv);
		spi_drv->ipc_log_enable = false;
	}
	return ret;
}

/**
 * spi_cnss_read_context_info: read context info
 * @spi_drv: pointer to main spi_cnss struct
 * @is_irq: false when this function is invoked during controller init
 *          true when IRQ is triggered
 * return: zero if success, non-zer otherwise
 */
static int spi_cnss_read_context_info(struct spi_cnss_priv *spi_drv, bool is_irq)
{
	int ret = 0;
#ifndef CONFIG_SPI_LOOPBACK_ENABLED
	struct spi_transfer *xfer;
#endif
	SPI_CNSS_DBG(spi_drv,"%s\n",__func__);
	if (is_irq) {
		mutex_lock(&spi_drv->read_lock);
		if ((atomic_read(&spi_drv->client_state) == CLIENT_WAKEUP ||
			atomic_read(&spi_drv->client_state) == ASLEEP) && atomic_read(&spi_drv->warm_reset_in_progress) != 1) {
			atomic_set(&spi_drv->client_state, AWAKE);
			spi_cnss_nop_cmd(spi_drv);
		}
		spi_cnss_clear_irq(spi_drv);
		ret = spi_cnss_read_len(spi_drv);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError read len failed, retrying\n",__func__);
			ret = spi_cnss_read_len(spi_drv);
			if (ret < 0) {
				spi_drv->ipc_log_enable = false;
				mutex_unlock(&spi_drv->read_lock);
				SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError read len retry failed\n",__func__);
				return ret;
			}

		}
		if ((ret >= 0) && atomic_read(&spi_drv->state_transition) && gpio_get_value(spi_drv->gpio)) {
			SPI_CNSS_ERR(spi_drv,"%s: IRQ not cleared, retrying",__func__);
			spi_cnss_clear_irq(spi_drv);//if Peri waking up from sleep will misses first clear irq
			ret = spi_cnss_read_len(spi_drv);
			if (ret < 0) {
				atomic_set(&spi_drv->state_transition, 0);
				spi_drv->ipc_log_enable = false;
				mutex_unlock(&spi_drv->read_lock);
				SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError read len retry failed\n",__func__);
				return ret;
			}
			atomic_set(&spi_drv->state_transition, 0);
		}
		//spi_cnss_read_clen(spi_drv);
		//spi_cnss_read_hlen(spi_drv);
		mutex_unlock(&spi_drv->read_lock);
	} else {
		u8 *txbuf,*rxbuf, cmd = 0;
		u32 addr = 0;
		u8 index =0;
		if (spi_drv->mem_mngr.rx_cmd_buf == NULL ||
				spi_drv->mem_mngr.rx_payload == NULL) {
				SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null\n",__func__);
				spi_drv->ipc_log_enable = false;
				return -ENOMEM;
		}

		txbuf = spi_drv->mem_mngr.rx_cmd_buf;
		rxbuf = spi_drv->mem_mngr.rx_payload;
		//memset(txbuf, 0, CONTEXT_BUF_SIZE + FREAD_TX_SIZE);
		//memset(rxbuf, 0, CONTEXT_BUF_SIZE + FREAD_TX_SIZE);
		cmd |= SPI_FREAD_OPCODE;
		memcpy(txbuf, &cmd, sizeof(u8));
		addr |= SPI_CONTEXT_INFO_BASE;
		memcpy(txbuf+sizeof(cmd), &addr, ADDR_BYTES);
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
		spi_stub_driver_process_incoming_cmd(txbuf, rxbuf, 9);
#else
		xfer = &spi_drv->spi_xfer1;
		spi_cnss_reinit_xfer(xfer, 1);
		xfer->tx_buf = txbuf;
		xfer->rx_buf = rxbuf;
		xfer->len = FREAD_TX_SIZE + CONTEXT_INFO_READ_SIZE;
		xfer->speed_hz = spi_drv->spi_max_freq;
		SPI_CNSS_DBG(spi_drv, "%s: calling single transfer\n",__func__);
		ret = spi_cnss_single_transfer(spi_drv);
#endif
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError context info read failed\n",__func__);
			spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_cmd_buf);
			spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_payload);
			txbuf = NULL;
			rxbuf = NULL;
			spi_drv->ipc_log_enable = false;
			return ret;
		}
		SPI_CNSS_DBG(spi_drv, "%s: calling single transfer\n",__func__);
		if (rxbuf != NULL) {
			index = FREAD_TX_SIZE;
			index++;//skip protocol version
			spi_drv->client.buffer_pointer = 0;
			spi_drv->client.buffer_pointer = rxbuf[index+2] << 16 | rxbuf[index+1] << 8 | rxbuf[index];
			index += 3;
			spi_drv->client.HBUF_SIZE = (rxbuf[index+3] << 24 | rxbuf[index+2] << 16 | rxbuf[index+1] << 8 | rxbuf[index]);
			index +=4;
			spi_drv->client.CBUF_SIZE = (rxbuf[index+3] << 24 | rxbuf[index+2] << 16 | rxbuf[index+1] << 8 | rxbuf[index]);

			if (spi_drv->client.HBUF_SIZE == 0 || spi_drv->client.CBUF_SIZE == 0 ||
					spi_drv->client.HBUF_SIZE > SPI_MAX_BUF_SIZE ||
					spi_drv->client.CBUF_SIZE > SPI_MAX_BUF_SIZE) {
				SPI_CNSS_ERR(spi_drv,
					"%s:SpiCnssError invalid context info HBUF_SIZE=%u CBUF_SIZE=%u\n",
					__func__, spi_drv->client.HBUF_SIZE, spi_drv->client.CBUF_SIZE);
				spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_cmd_buf);
				spi_cnss_kfree(spi_drv, (void **)&spi_drv->mem_mngr.rx_payload);
				spi_drv->ipc_log_enable = false;
				return -EINVAL;
			}

			index += 4;
			spi_drv->client.HCINT_BASE_ADDR = (rxbuf[index+3] << 24 | rxbuf[index+2] << 16 | rxbuf[index+1] << 8 | rxbuf[index]);
			index += 4;
			spi_drv->client.CHINT_BASE_ADDR = (rxbuf[index+3] << 24 | rxbuf[index+2] << 16 | rxbuf[index+1] << 8 | rxbuf[index]);

			spi_drv->client.CBUF_LEN_ADDR = spi_drv->client.buffer_pointer;
			spi_drv->client.HBUF_LEN_ADDR = spi_drv->client.buffer_pointer + sizeof(u32);
			spi_drv->client.HBUF_BASE_ADDR = spi_drv->client.HBUF_LEN_ADDR + sizeof(u32);
			spi_drv->client.CBUF_BASE_ADDR = spi_drv->client.HBUF_BASE_ADDR + spi_drv->client.HBUF_SIZE;
			ret = spi_cnss_allocate_memory(spi_drv);
			if (ret < 0) {
				SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi_cnss_allocate_memory failed: %d\n",
					__func__, ret);
				return ret;
			}

			SPI_CNSS_ERR(spi_drv,"%s: HBUF_SIZE = %x, CBUF_SIZE = %x\n", __func__, spi_drv->client.HBUF_SIZE, spi_drv->client.CBUF_SIZE);
			SPI_CNSS_ERR(spi_drv,"%s: buffer_pointer = %x, CBUF_LEN_ADDR = %x, HBUF_LEN_ADDR = %x\n",
				__func__, spi_drv->client.buffer_pointer, spi_drv->client.CBUF_LEN_ADDR,spi_drv->client.HBUF_LEN_ADDR);
			SPI_CNSS_ERR(spi_drv,"%s: HCINT_BASE_ADDR = %x, CHINT_BASE_ADDR = %x, HBUF_BASE_ADDR = %x, CBUF_BASE_ADDR = %x\n",
				__func__, spi_drv->client.HCINT_BASE_ADDR, spi_drv->client.CHINT_BASE_ADDR,spi_drv->client.HBUF_BASE_ADDR, spi_drv->client.CBUF_BASE_ADDR);

#ifndef CONFIG_SPI_LOOPBACK_ENABLED
			ret = spi_cnss_read_context_info(spi_drv, true);
#endif
			atomic_set(&spi_drv->client_init, 1);
			ret = 0;
		}
	}
	return ret;
}
#ifdef CONFIG_AGGRESSIVE_SLEEP
void spi_cnss_sleep_timeout_handler(struct timer_list *t)
{
	struct spi_cnss_priv *spi_drv = from_timer(spi_drv, t, client_sleep_timer);
	SPI_CNSS_DBG(spi_drv, "%s\n",__func__);
	if (atomic_read(&spi_drv->context_read_pending) || atomic_read(&spi_drv->read_pending) || gpio_get_value(spi_drv->gpio) ||
		atomic_read(&spi_drv->client_state) == ASLEEP || atomic_read(&spi_drv->write_pending) ||
		timer_pending(&spi_drv->client_sleep_timer) || atomic_read(&spi_drv->client_state) == RESET) {
		SPI_CNSS_DBG(spi_drv, "%s: read pending or client asleep or resetting.Ignore sleep cmd\n",__func__);
		return;
	}


	queue_work(spi_drv->sleep_wq, &spi_drv->sleep_work);
}

static void spi_cnss_handle_sleep(struct work_struct *work)
{
	struct spi_cnss_priv *spi_drv = container_of(work, struct spi_cnss_priv, sleep_work);

	SPI_CNSS_DBG(spi_drv,"%s\n",__func__);
	mutex_lock(&spi_drv->state_lock);
	if (atomic_read(&spi_drv->context_read_pending) || atomic_read(&spi_drv->read_pending) || gpio_get_value(spi_drv->gpio) ||
		atomic_read(&spi_drv->client_state) == ASLEEP || atomic_read(&spi_drv->write_pending) ||
		timer_pending(&spi_drv->client_sleep_timer) || atomic_read(&spi_drv->client_state) == RESET) {
		SPI_CNSS_DBG(spi_drv, "%s: read pending or client asleep or resetting.Ignore sleep cmd\n",__func__);
		goto unlock;
	}
	spi_cnss_send_byte_cmd(spi_drv, SLEEP_CMD_BYTE);
unlock:
	mutex_unlock(&spi_drv->state_lock);
}
#endif

#if defined(CONFIG_AGGRESSIVE_SLEEP) || defined(CONFIG_SLEEP)
void spi_cnss_wakeup_sequence(struct spi_cnss_priv *spi_drv)
{
	int ret = 0;
	ret = spi_cnss_wakeup_client(spi_drv, NUM_OF_TRIALS_DURING_TRANS);
	if (ret < 0 && (atomic_read(&spi_drv->client_state) == ASLEEP)) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError Failed to wakeup client\n",__func__);
		return;
	}
	if (ret != -1) {
		atomic_set(&spi_drv->context_read_pending, 1);
		spi_cnss_read_context_info(spi_drv, true);
		atomic_set(&spi_drv->context_read_pending, 0);
	}
}
#endif

/**
 * spi_cnss_handle_work: BH processing of IRQ
 * @work: pointer bottom half work struct
 * return: void
 */
static void spi_cnss_handle_work(struct work_struct *work)
{
	struct spi_cnss_priv *spi_drv = container_of(work, struct spi_cnss_priv, bh_work);
	int ret;
	bool none_scheduled = true;

	if (atomic_cmpxchg(&spi_drv->check_resume_wait, TRUE, FALSE) == TRUE) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError In suspend state. Wait for resume\n", __func__);
		ret = wait_for_completion_timeout(&spi_drv->resume_wait, msecs_to_jiffies(CLIENT_WAKE_TIME_OUT));
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError System resume did not happen:\n", __func__);
			return;
		} else if (ret == 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError System resume didn't happen - timeout:\n", __func__);
		} else {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError System resumed\n", __func__);
		}
	}
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
	atomic_set(&spi_drv->client.CBUF_LEN, 275);
	kthread_queue_work(spi_drv->kreader, &spi_drv->read_msg);
	return;
#endif
	mutex_lock(&spi_drv->irq_lock);
	atomic_set(&spi_drv->context_read_pending, 1);
	ret = spi_cnss_read_context_info(spi_drv, true);
	atomic_set(&spi_drv->context_read_pending, 0);
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv,"%s: failed to read context info\n",__func__);
		mutex_unlock(&spi_drv->irq_lock);
		spi_drv->ipc_log_enable = false;
		return;
	}
	if (!atomic_read(&spi_drv->client_init)) {
		SPI_CNSS_ERR(spi_drv,"%s: client is turned off\n",__func__);
		mutex_unlock(&spi_drv->irq_lock);
		spi_drv->ipc_log_enable = false;
		return;
	}
	//check HLEN/CLEN
	if (atomic_read(&spi_drv->client.CBUF_LEN) > 0 && !atomic_read(&spi_drv->read_pending)) {
		SPI_CNSS_INFO(spi_drv, "%s: data available to read\n",__func__);
		none_scheduled = false;
		kthread_queue_work(spi_drv->kreader, &spi_drv->read_msg);
	}
	else if (atomic_read(&spi_drv->read_pending)) {
		SPI_CNSS_INFO(spi_drv,"%s: read pending, read not scheduled\n",__func__);
	}
	mutex_unlock(&spi_drv->irq_lock);
#ifdef CONFIG_AGGRESSIVE_SLEEP
	if (none_scheduled && spi_drv->sleep_enabled) {
		usleep_range(2000, 2200);
		SPI_CNSS_DBG(spi_drv, "%s:None scheduled, send sleep\n",__func__);
		spi_cnss_process_aggressive_sleep(spi_drv);
	}
#endif
}

/* spi_cnss_irq: ISR to handle OOB interrupt */
static irqreturn_t spi_cnss_irq(int irq, void *data)
{
	struct spi_cnss_priv *spi_drv = data;
	//Read HLEN/CLEN and then schedule work
	SPI_CNSS_INFO(spi_drv, "%s\n",__func__);
	if (!gpio_get_value(spi_drv->gpio)) {
		SPI_CNSS_INFO(spi_drv, "%s: stale irq.Igonore it \n",__func__);
		return IRQ_HANDLED;
	}
	if (!atomic_read(&spi_drv->client_init) ||
		atomic_read(&spi_drv->client_state) == AWAKE_PENDING) {
		SPI_CNSS_INFO(spi_drv, "%s: power on ack\n",__func__);
		atomic_set(&spi_drv->client_state, AWAKE);
		atomic_set(&spi_drv->state_transition, 1);
		complete(&spi_drv->wake_wait);
		return IRQ_HANDLED;
	} else if (atomic_read(&spi_drv->client_state) != AWAKE) {
		atomic_set(&spi_drv->client_state, CLIENT_WAKEUP);
		atomic_set(&spi_drv->state_transition, 1);
	} else {
		atomic_set(&spi_drv->state_transition, 0);
	}
	queue_work(spi_drv->bh_work_wq, &spi_drv->bh_work);
	return IRQ_HANDLED;
}
/**
 * spi_cnss_transfer: will schedule write thread
 * @spi_drv: pointer to spi_cnss main struct
 * @usr: pointer to user request struct
 * @len: payload length
 * return: len if success, ETIMEDOUT if tx fails
 */
static int spi_cnss_transfer(struct spi_cnss_priv *spi_drv,
										struct spi_cnss_user *usr, size_t len)
{
	unsigned long timeout = 0, xfer_timeout = 0;
	bool queued = false;
	reinit_completion(&usr->sync_wait);
	queued = kthread_queue_work(spi_drv->kwriter, &spi_drv->send_msg);
	if(queued)
	{
		xfer_timeout = msecs_to_jiffies(XFER_TIMEOUT);
		SPI_CNSS_DBG(spi_drv, "%s: waiting on sync_wait\n",__func__);
		timeout = wait_for_completion_timeout(
				&usr->sync_wait, xfer_timeout);
		if (timeout <= 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError err timeout for sync_wait\n",__func__);
			spi_drv->ipc_log_enable = false;
			return -ETIMEDOUT;
		}
		SPI_CNSS_DBG(spi_drv, "%s: sync_wait complete with len = %lu\n",__func__, len);
		return len;
	}
	else
	{
		SPI_CNSS_ERR(spi_drv, "%s:kwriter busy \n",__func__);
		return -EBUSY;
	}
}

/**
 * spi_cnss_register_xfer: register read/write
 * @spi_drv: pointer to spi_cnss main struct
 * @reg: register address
 * @opcode: read/write
 * return: zero if success, non-zeor otherwise
 */

static int spi_cnss_register_xfer(struct spi_cnss_priv *spi_drv, u8 reg, u8 opcode)
{
	int ret = 0;
	u8 *tx_buf, *rx_buf;
#ifndef CONFIG_SPI_LOOPBACK_ENABLED
	struct spi_transfer *xfer = NULL;
#endif
	if (spi_drv->mem_mngr.register_tx_buf == NULL ||
			spi_drv->mem_mngr.register_rx_buf == NULL) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError buffer is null",__func__);
			spi_drv->ipc_log_enable = false;
			return -ENOMEM;
	}
	tx_buf = spi_drv->mem_mngr.register_tx_buf;
	rx_buf = spi_drv->mem_mngr.register_rx_buf;
	memset(tx_buf, 0, REG_TX_SIZE);
	memset(rx_buf, 0, REG_RX_SIZE);
	tx_buf[0] = opcode;
	tx_buf[1] = reg;

	if (reg == SPI_SLAVE_CONFIG_REG) {
		if (opcode == SPI_REGISTER_WRITE) {
			u32 payload = slave_config;
			payload = cpu_to_be32(payload);
			memcpy(&tx_buf[2], &payload, sizeof(payload));
			//xfer->rx_buf = NULL;
		}
	}

#ifdef CONFIG_SPI_LOOPBACK_ENABLED
	spi_stub_driver_process_incoming_cmd(tx_buf,rx_buf, 8);
#else
	xfer = &spi_drv->spi_xfer1;
	spi_cnss_reinit_xfer(xfer, 1);
	xfer->tx_buf = tx_buf;
	if (reg == SPI_SLAVE_CONFIG_REG &&
		opcode == SPI_REGISTER_WRITE) {
		xfer->rx_buf = NULL;
	} else {
		xfer->rx_buf = rx_buf;
	}
	xfer->len = REG_TX_SIZE;
	xfer->speed_hz = spi_drv->spi_max_freq;
	ret = spi_cnss_single_transfer(spi_drv);
#endif
	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError reg rd/wr failed = %d\n",__func__, ret);
		spi_drv->ipc_log_enable = false;
	} else {
		u8 index = REGISTER_READ_SIZE;
		int val = (rx_buf[index] << 24 | rx_buf[index+1] << 16 | rx_buf[index+2] << 8 | rx_buf[index+3]);
		SPI_CNSS_DBG(spi_drv, "%s: reg = %x", __func__, reg);
		SPI_CNSS_DBG(spi_drv, "%s: value = %x\n",__func__, val);
		if (reg == SPI_SLAVE_CONFIG_REG && opcode == SPI_REGISTER_READ) {
			val = val & 0xF0FFFFFF;
			slave_config |= val;
		}
		else if (reg == SPI_SLAVE_SANITY_REG ) {
			if (val == 0xdeadbeef) {
				atomic_set(&spi_drv->client_state, AWAKE);
				ret = 0;
			} else {
				SPI_CNSS_ERR(spi_drv,"%s: sanity reg val 0x%x is incorrect.Either controller in bad state or not powered on\n",__func__,val);
				ret = -ENODEV;
			}
		}
	}
	return ret;
}

/**
 * spi_cnss_controller_init: controller initialization during uwb on
 * @spi_drv: pointer to spi_cnss main struct
 * return: zero if success, non-zeor otherwise
 */
static int spi_cnss_controller_init(struct spi_cnss_priv *spi_drv, bool is_warm_reset)
{

	int ret = 0;
	SPI_CNSS_DBG(spi_drv, "%s\n",__func__);

#ifdef CONFIG_SPI_LOOPBACK_ENABLED
	atomic_set(&spi_drv->client_state, AWAKE);
	test_drv = spi_drv;
	spi_stub_driver_reg_cb(notification_to_schedule_wq);
#else
        if(!is_warm_reset){
		enable_irq(spi_drv->irq);
	}
	ret = spi_cnss_wakeup_client(spi_drv, NUM_OF_TRIALS_DURING_OPEN);

	if (ret < 0 && gpio_get_value(spi_drv->gpio)) {
		ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_SANITY_REG, SPI_REGISTER_READ);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError Controller is in bad state or not powered on: %d\n",__func__, ret);
			atomic_set(&spi_drv->client_state, ASLEEP);
			return -ENODEV;
		} else {
			atomic_set(&spi_drv->client_state, AWAKE);
		}
	}
#endif
	if (atomic_read(&spi_drv->client_state) == AWAKE) {
		ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_DEVICE_ID_REG, SPI_REGISTER_READ);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError SPI_SLAVE_DEVICE_ID_REG read failed: %d\n",__func__, ret);
			goto error;
		}
		SPI_CNSS_DBG(spi_drv,"%s: slave dev id read\n",__func__);
		ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_STATUS_REG, SPI_REGISTER_READ);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError SPI_SLAVE_STATUS_REG read failed: %d\n",__func__, ret);
			goto error;
		}
		SPI_CNSS_DBG(spi_drv,"%s:status reg read\n",__func__);
		ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_CONFIG_REG, SPI_REGISTER_READ);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError SPI_SLAVE_CONFIG_REG read failed: %d\n",__func__, ret);
			goto error;
		}

		ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_CONFIG_REG, SPI_REGISTER_WRITE);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError SPI_SLAVE_CONFIG_REG write failed: %d\n",__func__, ret);
			goto error;
		}

		ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_CONFIG_REG, SPI_REGISTER_READ);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError SPI_SLAVE_CONFIG_REG read failed: %d\n",__func__, ret);
			goto error;
		}

		SPI_CNSS_DBG(spi_drv,"%s:read slave sanity reg\n",__func__);
		ret = spi_cnss_register_xfer(spi_drv, SPI_SLAVE_SANITY_REG, SPI_REGISTER_READ);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError init failed, bailing out\n",__func__);
			goto error;
		}
		SPI_CNSS_DBG(spi_drv,"%s:slave config written\n",__func__);
		ret = spi_cnss_read_context_info(spi_drv, false);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi_cnss_read_context_info, init failed: %d\n",__func__, ret);
			goto error;
		}
		return ret;
	}
error:
	spi_drv->ipc_log_enable = false;
	return ret;
}

static bool is_rproc_recovery_enabled(struct device *dev)
{
	struct device_node *rproc_node;
	struct rproc *rproc;
	bool recovery_enabled = false;

	rproc_node = of_parse_phandle(dev->of_node, "qcom,rproc", 0);
	if (!rproc_node) {
		dev_err(dev, "qcom,rproc phandle not found\n");
		return false;
	}

	rproc = rproc_get_by_phandle(rproc_node->phandle);
	of_node_put(rproc_node);

	if (IS_ERR_OR_NULL(rproc)) {
		dev_err(dev, "failed to get rproc handle\n");
		return false;
	}

	recovery_enabled = !rproc->recovery_disabled; //mirrors what the sysfs 'recovery' file shows

	rproc_put(rproc);
	return recovery_enabled;
}

static int spi_client_ssr_cb( struct notifier_block *nb, unsigned long event, void *data )
{
	struct qcom_ssr_notify_data *notify_data = data;
	bool is_recovery_enabled = false;

	is_recovery_enabled = is_rproc_recovery_enabled(&spi_drv->spi->dev);

	pr_err("\n sub-system %s, crash :%d, recovery :%d",notify_data->name,notify_data->crashed,is_recovery_enabled);

	if (spi_drv->reftask_bt != NULL) {
		switch( event )
		{
			case QCOM_SSR_BEFORE_POWERUP:
				pr_err("\n ssr event received QCOM_SSR_BEFORE_POWERUP %s \n", __func__);
				break;
			case QCOM_SSR_AFTER_POWERUP:
				pr_err("\n ssr event received QCOM_SSR_AFTER_POWERUP %s \n", __func__);
				break;
			case QCOM_SSR_BEFORE_SHUTDOWN:
				if(is_recovery_enabled)
					send_signal_to_subsystem(BLUETOOTH_SUB,
						(SIGIO_Q6_NOTIFICATION_SIGNAL|SIGIO_Q6_SSR_ON));
				pr_err("\n ssr event received QCOM_SSR_BEFORE_SHUTDOWN %s \n", __func__);
				break;
			case QCOM_SSR_AFTER_SHUTDOWN:
				if(is_recovery_enabled)
					send_signal_to_subsystem(BLUETOOTH_SUB,
						(SIGIO_Q6_NOTIFICATION_SIGNAL|SIGIO_Q6_SSR_COMPLETED));
				pr_err("\n ssr event received QCOM_SSR_AFTER_SHUTDOWN %s \n", __func__);
				break;

			default:
				pr_err("\n ssr unrecognized event received %s \n", __func__);
				break;
		}
	}
	else {
	    pr_err("%s: BT task not registered, cannot send Q6 SSR notification to HAL \n", __func__);
	}
	return NOTIFY_OK;
}

bool zealis_enable(unsigned int retry)
{
	unsigned int i, j,ret = 0;
	for (i = 1; i <= retry; i++)
	{
		smc_enable_subsys(SUBSYS_BT_UWB);
		pr_err("%s : Before wait intr timeout!! ", __func__);

		for (j = 1; j <= retry; j++)
		{
			// Wait for completion within 200 milliseconds.
			ret = wait_for_completion_timeout(&spi_smc_evt_bt_uwb_powered_up, msecs_to_jiffies(ZEALIS_POWER_STATUS_MAX_TIMEOUT_MS));
			pr_err("%s : After wait intr timeout ret= %d ", __func__, ret);
			if (ret == 0)
			{
				SPI_CNSS_ERR(spi_drv, "Zealis Enable retry %d wait retry %d!! ",i, j);
				continue;
			}
			else
			{
				SPI_CNSS_ERR(spi_drv, "Zealis Enable success!! ");
				return true;
			}
		}
		if (i == retry)
		{
			SPI_CNSS_ERR(spi_drv, "Zealis Enable failed after %d retries!! ", retry);
			return false;
		}
		else
		{
			SPI_CNSS_ERR(spi_drv, "Zealis Enable retry %d!! ", i+1);
			continue;
		}
	}
	return false;
}

bool zealis_disable(unsigned int retry){
	unsigned int i,ret = 0;
	for (i = 1; i <= retry; i++)
	{
		smc_disable_subsys(SUBSYS_BT_UWB);
		pr_err("%s : Before wait intr timeout!! ", __func__);

		// Wait for completion within 200 milliseconds.
		ret = wait_for_completion_timeout(&spi_smc_evt_bt_uwb_powered_down, msecs_to_jiffies(ZEALIS_POWER_STATUS_MAX_TIMEOUT_MS));
		pr_err("%s : After wait intr timeout ret = %d ", __func__, ret);
		if (ret == 0)
		{
			SPI_CNSS_ERR(spi_drv, "Zealis disable retry %d failed within %d ms \n", i, ZEALIS_POWER_STATUS_MAX_TIMEOUT_MS);
		}
		else
		{
			SPI_CNSS_ERR(spi_drv, "Zealis disable success!! ");
			return true;
		}
	}
	return false;
}

static int spi_cnss_open(struct inode *inode, struct file *filp)
{
	// struct spi_cnss_priv *spi_drv;
	struct spi_cnss_user *usr;
	// struct cdev *cdev;
	// struct spi_cnss_chrdev *spi_cnss_cdev;
	int rc = 0, ret = 0;
	bool recovery_done = false;
	unsigned long recovery_ret = 0;

	rc = iminor(inode);
	if (rc >= MAX_DEV) {
		pr_err("%s Err spi dev minor:%d\n", __func__, rc);
		return -ENODEV;
	}

	// cdev = inode->i_cdev;
	// spi_cnss_cdev = container_of(cdev, struct spi_cnss_chrdev, c_dev[rc]);
	// if (!spi_cnss_cdev) {
	// pr_err("%s: chrdev is null\n",__func__);
	// return -EINVAL;
	// }
	// spi_drv = container_of(spi_cnss_cdev, struct spi_cnss_priv, chrdev);
	if (!spi_drv) {
		pr_err("%s: spi_cnss is null\n", __func__);
		return -EINVAL;
	}
	SPI_CNSS_ERR(spi_drv, "%s rc =%d PID =%d\n", __func__, rc, current->pid);

	if((rc == UWB_MINOR_DEV_NUM) && (is_uwb_disabled_sku())) {
		SPI_CNSS_ERR(spi_drv, "%s: UWB is disabled on this SKU, denying access\n", __func__);
		return -EACCES;
	}

	mutex_lock(&spi_drv->state_lock);
	// Check for whether user is active or not before registering SSR Notifier
	usr = &spi_drv->user[rc];
	if (usr->is_active) {
		SPI_CNSS_ERR(spi_drv, "%s SpiCnssError spi open without release\n", __func__);
		ret = -EBUSY;
		goto end;
	}
	if (rc == BT_MINOR_DEV_NUM) {
		spi_drv->ssr_nb.notifier_call = spi_client_ssr_cb;
		spi_drv->ssr_handle = qcom_register_ssr_notifier("lpass", &spi_drv->ssr_nb);
		if (IS_ERR(spi_drv->ssr_handle)) {
			ret = PTR_ERR(spi_drv->ssr_handle);
			spi_drv->ssr_handle = NULL;
			spi_drv->ssr_nb.notifier_call = NULL;
			pr_err("%s: register SSR notifier failed, ret :%d\n", __func__, ret);
		}
		else {
			pr_err("SSR notifier registered successfully\n");
		}
	}
	if (!spi_drv->ipc_log_enable) {
		spi_drv->ipc_log_enable = true;
	}
	if (!atomic_read(&spi_drv->client_init) && atomic_read(&spi_drv->usr_cnt) == 0) {
		ret = spi_cnss_allocate_init_memory(spi_drv);
		if (ret < 0) {
			goto unregister_ssr;
		}
	}
	if (!spi_drv->client_irq_buf) {
		spi_drv->client_irq_buf = spi_cnss_kzalloc(spi_drv, IRQ_WRITE_SIZE);
		if (!spi_drv->client_irq_buf) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError client_irq_buf mem alloc failed\n", __func__);
			ret = -ENOMEM;
			goto free_mem_mngr;
		}
	}

	if (!atomic_read(&spi_drv->client_init)) {
			atomic_set(&spi_drv->client_state, ASLEEP);
			atomic_set(&spi_drv->check_resume_wait, FALSE);
			if (atomic_read(&spi_drv->usr_cnt) == 0) {
				spi_smc_bt_uwb_event_nb.notifier_call = qcc_bt_uwb_event_cb;
				spi_smc_bt_uwb_event_nb.priority = 5;
				spi_smc_bt_uwb_notif = smc_register_for_smc_event(QCC_BT_UWB_EVENT, &spi_smc_bt_uwb_event_nb);
				if (IS_ERR(spi_smc_bt_uwb_notif)) {
					ret = PTR_ERR(spi_smc_bt_uwb_notif);
					pr_err("%s: register for QCC_BT_UWB_EVENT notification failed, ret:%d\n", __func__, ret);
					spi_smc_bt_uwb_notif = NULL;
					spi_smc_bt_uwb_event_nb.notifier_call = NULL;
					goto free_irq_buf;
				}
				if ((get_smc_state() != 1))
				{
					SPI_CNSS_ERR(spi_drv, "%s: SMC not ready yet, wait for it to be ready\n", __func__);
					// Wait for completion within 500 milliseconds.
					ret = wait_for_completion_timeout(&spi_smc_evt_powered_up, msecs_to_jiffies(SMC_POWER_STATUS_MAX_TIMEOUT_MS));
					if(ret == 0) {
						SPI_CNSS_ERR(spi_drv, "%s: SMC not ready, timeout\n", __func__);
						ret = -ETIMEDOUT;
						goto unregister_notify;
					}
					SPI_CNSS_INFO(spi_drv, "%s: SMC is ready now\n", __func__);
				}
			enable_zealis:
				if(atomic_read(&smc_ssr_in_progress) || atomic_read(&ssr_in_progress))
					SPI_CNSS_ERR(spi_drv,"SSR in progress, skip zealis_enable");
				else if (!zealis_enable(ZEALIS_ENABLE_WAIT_MAX_RETRY)) {
					pr_err("%s: zealis_enable failed after %d retries\n", __func__, ZEALIS_ENABLE_WAIT_MAX_RETRY);
					if(!recovery_done) {
						recovery_done = true;
						SPI_CNSS_ERR(spi_drv, "%s: zealis_enable failed, triggering SMC recovery\n", __func__);
						smc_recovery_api_for_client();
						SPI_CNSS_DBG(spi_drv, "%s: SMC recovery API returned, waiting for spi_smc_evt_powered_up\n", __func__);
						reinit_completion(&spi_smc_evt_powered_up);
						recovery_ret = wait_for_completion_timeout(&spi_smc_evt_powered_up, msecs_to_jiffies(SMC_RECOVERY_MAX_TIMEOUT_MS));
						if (recovery_ret == 0)
						{
							SPI_CNSS_ERR(spi_drv, "%s: SMC recovery timeout\n", __func__);
							reinit_completion(&spi_smc_evt_powered_up);  // Reset for next attempt
							ret = -ETIMEDOUT;
							goto unregister_notify;
						}else{
							goto enable_zealis;
						}
					}
					SPI_CNSS_ERR(spi_drv, "%s: SMC recovery already done\n", __func__);
					reinit_completion(&spi_smc_evt_powered_up);  // Reset for next attempt
					ret = -ETIMEDOUT;
					goto unregister_notify;
				}
				ret = spi_cnss_controller_init(spi_drv, false);
				if (ret < 0) {
					SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError spi_cnss_controller_init failed\n", __func__);
					disable_irq(spi_drv->irq);
					goto unregister_notify;
				}
			}
	}
	usr->id = rc;
	usr->is_active = true;
	init_waitqueue_head(&usr->readq);
	init_waitqueue_head(&usr->readwq);
	init_completion(&usr->sync_wait);
	INIT_KFIFO(usr->user_fifo);
	filp->private_data = usr;
	atomic_inc(&spi_drv->usr_cnt);
	mutex_unlock(&spi_drv->state_lock);
	return ret;

	unregister_notify:
		if ((spi_smc_bt_uwb_notif != NULL) && (spi_smc_bt_uwb_event_nb.notifier_call != NULL)) {
			smc_unregister_for_smc_event(spi_smc_bt_uwb_notif, &spi_smc_bt_uwb_event_nb);
			spi_smc_bt_uwb_notif = NULL;
			spi_smc_bt_uwb_event_nb.notifier_call = NULL;
		}
		if ((spi_drv->ssr_handle != NULL) && (rc == BT_MINOR_DEV_NUM)) {
			qcom_unregister_ssr_notifier(spi_drv->ssr_handle, &spi_drv->ssr_nb);
			pr_err("%s: unregistering SSR notifier\n", __func__);
			spi_drv->ssr_handle = NULL;
			spi_drv->ssr_nb.notifier_call = NULL;
		}
		atomic_set(&spi_drv->client_init, 0);
	free_irq_buf:
		if (spi_drv->client_irq_buf != NULL)
			spi_cnss_kfree(spi_drv, (void **)&spi_drv->client_irq_buf);
	free_mem_mngr:
		spi_cnss_free_allocated_memory(spi_drv);
	unregister_ssr: // new failure path to handle unregistering ssr notifier handle
		if ((spi_drv->ssr_handle != NULL) && (rc == BT_MINOR_DEV_NUM)) {
			qcom_unregister_ssr_notifier(spi_drv->ssr_handle, &spi_drv->ssr_nb);
			pr_err("%s: unregistering SSR notifier\n", __func__);
			spi_drv->ssr_handle = NULL;
			spi_drv->ssr_nb.notifier_call = NULL;
		}
	end:
		mutex_unlock(&spi_drv->state_lock);
		return ret;
}

static ssize_t spi_cnss_write(struct file *filp, const char __user *buf, size_t len, loff_t *f_pos)
{
	struct spi_cnss_priv *spi_drv;
	struct spi_cnss_user *usr;
	struct spi_usr_request *user_req;
	struct spi_cnss_packet user_pkt;
	void *data_buf = NULL;
	int ret,rc;
	int err_code = 0;
	int length_check = 0;

	if (!filp || !buf || !len | !filp->private_data) {
		pr_err("%s: Null pointer\n", __func__);
		return -EINVAL;
	}
	usr = filp->private_data;
        if (!usr){
                pr_err("%s: usr is null\n",__func__);
                return -EINVAL;
        }
	spi_drv = container_of(usr, struct spi_cnss_priv, user[usr->id]);
	if (!spi_drv) {
		pr_err("%s: spi_drv is null\n",__func__);
		ret = -ENODEV;
		goto end;
	}
	if (!atomic_read(&spi_drv->client_init)) {
		pr_err("%s: controller is not initialized\n",__func__);
		return -EINVAL;
	}
	user_req = &user_pkt.user_req;
	atomic_set(&spi_drv->write_err_code, 0);
	rc = usr->id;
	user_pkt.id = rc;
	SPI_CNSS_DBG(spi_drv, "%s PID =%d\n", __func__, current->pid);
	if (len != sizeof(struct spi_usr_request)) {
		SPI_CNSS_ERR(spi_drv, "%sInvalid write request length: %lu, expected: %lu\n",
								__func__, len, sizeof(struct spi_usr_request));
		spi_drv->ipc_log_enable = false;
		return -EINVAL;
	}
	if (copy_from_user(user_req, buf, len)) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError copy_from_user err\n",__func__);
		spi_drv->ipc_log_enable = false;
		return -EFAULT;
	}
	length_check = is_peri_cmd(user_req->proto_ind)?2:1;//2 bytes  for peri and 1 for uci
	if (user_req->data_len > (spi_drv->client.HBUF_SIZE - length_check)) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError invalid payload length: %d\n",__func__, user_req->data_len);
		return -EINVAL;
	}
	SPI_CNSS_DBG(spi_drv,"%s command = %d, len = %d, user bit = %d \n",
				__func__, user_req->cmd, user_req->data_len, user_req->reserved[0]);
	spi_drv->sleep_enabled = (user_req->reserved[0] & SPI_SLEEP_CMD_BIT);
	if (spi_drv->ipc_log_enable) {
		spi_drv->ipc_log_enable = !(user_req->reserved[0] & SPI_CNSS_IPC_LOG_BIT);
	}
	if (user_req->cmd == USER_WRITE) {
		data_buf = spi_cnss_kzalloc(spi_drv, user_req->data_len);
		if (!data_buf) {
			SPI_CNSS_ERR(spi_drv,"%s: buffer alloc failed\n",__func__);
			spi_drv->ipc_log_enable = false;
			return -ENOMEM;
		}
		if (copy_from_user(data_buf, user_req->data_buf, user_req->data_len)) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError data buffer copy failed\n",__func__);
			spi_drv->ipc_log_enable = false;
			spi_cnss_kfree(spi_drv,(void**)&data_buf);
			return -EFAULT;
		}
		user_req->data_buf = data_buf;
		spi_cnss_prepare_data_log(spi_drv, "spi write", (char *)data_buf,
								user_req->data_len, 0, user_req->data_len);

		if (user_req->data_len >= 4) {
			u8 *payload = (u8 *)data_buf;
			if (payload[0] == 0xf0 && payload[1] == 0xff && payload[3] == 0x05) {
				SPI_CNSS_ERR(spi_drv, "[DEBUG] %s: Tx HCI_PERI_EDL_PATCH_GETVER cmd(len=%d): %*ph\n",
					__func__, user_req->data_len, 5, payload);
			}
		}
	} else if (user_req->cmd == SRESET) {
		ret = spi_cnss_soft_reset(spi_drv);
		goto end;
	} else {
		SPI_CNSS_ERR(spi_drv,"%s: command not handled\n",__func__);
		return -EINVAL;
	}
#ifdef CONFIG_SLEEP
		{
			int pm_try;
			for (pm_try = 1; pm_try <= NUM_OF_TRIALS_PM_GET_SYNC; pm_try++) {
				ret = pm_runtime_get_sync(spi_drv->dev);
				if (ret >= 0)
					break;
				SPI_CNSS_ERR(spi_drv,
					"%s:SpiCnssError Err pm get sync, with err = %d, try = %d\n",
					__func__, ret, pm_try);
				pm_runtime_put_noidle(spi_drv->dev);
				pm_runtime_set_suspended(spi_drv->dev);
				if (pm_try < NUM_OF_TRIALS_PM_GET_SYNC)
					msleep(PM_GET_SYNC_RETRY_DELAY_MS);
			}
			if (ret < 0) {
				SPI_CNSS_ERR(spi_drv,
					"%s:SpiCnssError pm get sync failed after %d tries, err = %d\n",
					__func__, NUM_OF_TRIALS_PM_GET_SYNC, ret);
				spi_cnss_kfree(spi_drv, (void **)&data_buf);
				return ret;
			}
		}
#endif

	mutex_lock(&spi_drv->queue_lock);
	list_add_tail(&user_pkt.list, &spi_drv->tx_list);
	ret = spi_cnss_transfer(spi_drv, &spi_drv->user[rc], len);
	err_code = atomic_read(&spi_drv->write_err_code);
	if ((ret != -ETIMEDOUT) && (err_code < 0)) {
		ret = err_code;
		SPI_CNSS_ERR(spi_drv,"%s: Write Failure=%d\n",__func__, ret);
		spi_drv->ipc_log_enable = false;
	}
	if (data_buf) {
		spi_cnss_kfree(spi_drv, (void **)&data_buf);
	}
	list_del(&user_pkt.list);
	mutex_unlock(&spi_drv->queue_lock);
end:
#ifdef CONFIG_SLEEP
	if (spi_drv) {
		pm_runtime_mark_last_busy(spi_drv->dev);
		pm_runtime_put_autosuspend(spi_drv->dev);
	}
#endif
	return ret;
}

static ssize_t spi_cnss_read(struct file *filp, char __user *buf, size_t count, loff_t *ppos)
{
	struct spi_cnss_user *usr;
	struct spi_cnss_priv *spi_drv;
	struct spi_client_request cp;
	int ret;
	struct spi_client_request tmp_pkt;
#ifdef CONFIG_SLEEP
	int status;
#endif

	if (!filp || !filp->private_data) {
		pr_err("%s Err Null pointer\n", __func__);
		return -EINVAL;
	}
	usr = filp->private_data;
	spi_drv = container_of(usr, struct spi_cnss_priv, user[usr->id]);
	if (!spi_drv) {
		pr_err("%s: spi_drv is null\n",__func__);
		return -EINVAL;
	}
	if (!atomic_read(&spi_drv->client_init)) {
		pr_err("%s: controller is not initialized\n",__func__);
		return -EINVAL;
	}
	if (copy_from_user(&cp, buf, sizeof(struct spi_client_request)) != 0) {
		SPI_CNSS_ERR(spi_drv,"%s: copy from user failed\n",__func__);
		spi_drv->ipc_log_enable = false;
		return -EFAULT;
	}
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
	if (!atomic_read(&usr->rx_avail))
		queue_work(spi_drv->bh_work_wq, &spi_drv->bh_work);
#endif
	if (spi_drv->ipc_log_enable) {
		spi_drv->ipc_log_enable = !(cp.reserved[0] & SPI_CNSS_IPC_LOG_BIT);
	}

	ret = wait_event_interruptible(usr->readq, atomic_read(&usr->rx_avail));

	if (ret < 0) {
		SPI_CNSS_ERR(spi_drv,"%s: Err wait interrupt ret=%d\n",__func__, ret);
		spi_drv->ipc_log_enable = false;
	}
	mutex_lock(&spi_drv->read_lock);
	if (atomic_read(&usr->rx_avail) > 0) {
		atomic_dec(&usr->rx_avail);
		SPI_CNSS_DBG(spi_drv,"%s: data available to read\n",__func__);
		ret = kfifo_get(&usr->user_fifo, &tmp_pkt);
		mutex_unlock(&spi_drv->read_lock);
		if (!ret) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError fifo is empty (?)\n",__func__);
			return -EAGAIN;
		}
		cp.data_len = tmp_pkt.data_len;
		cp.proto_ind = tmp_pkt.proto_ind;
		cp.end_point = tmp_pkt.end_point;
		cp.flow_id = tmp_pkt.flow_id;
		SPI_CNSS_DBG(spi_drv,"%s: data_len = %d, proto_ind= %x, endpoint= %d, flow_id= %d spi cnss ipc= %d\n",
					__func__, cp.data_len, cp.proto_ind, cp.end_point, cp.flow_id, spi_drv->ipc_log_enable);
		ret = copy_to_user(buf, &cp, sizeof(struct spi_client_request));
		if (ret) {
			SPI_CNSS_ERR(spi_drv,"%s: copy to user cp failed\n",__func__);
			spi_drv->ipc_log_enable = false;
			ret = -EAGAIN;
			goto free_tmp_pkt;
		}
		ret = copy_to_user(cp.data_buf, (void *)&tmp_pkt.data_buf[tmp_pkt.flow_id], cp.data_len);
		if (ret) {
			SPI_CNSS_ERR(spi_drv,"%s: copy to user databuf failed\n",__func__);
			spi_drv->ipc_log_enable = false;
			ret = -EAGAIN;
			goto free_tmp_pkt;
		}
		spi_cnss_prepare_data_log(spi_drv, "spi read", (char *)&tmp_pkt.data_buf[tmp_pkt.flow_id],
					cp.data_len, 0, cp.data_len);
		SPI_CNSS_DBG(spi_drv, "%s: fifo size = %d\n",__func__, kfifo_len(&usr->user_fifo));
		if (usr->fifo_full == true) {
#ifdef CONFIG_SLEEP
			{
				int pm_try;

				for (pm_try = 1; pm_try <= NUM_OF_TRIALS_PM_GET_SYNC; pm_try++) {
					status = pm_runtime_get_sync(spi_drv->dev);
					if (status >= 0)
						break;
					SPI_CNSS_ERR(spi_drv,
						"%s:SpiCnssError Err pm get sync, with err = %d, try = %d\n",
						__func__, status, pm_try);
					pm_runtime_put_noidle(spi_drv->dev);
					pm_runtime_set_suspended(spi_drv->dev);
					if (pm_try < NUM_OF_TRIALS_PM_GET_SYNC)
						msleep(PM_GET_SYNC_RETRY_DELAY_MS);
				}
				if (status < 0) {
					SPI_CNSS_ERR(spi_drv,
						"%s:SpiCnssError pm get sync failed after %d tries, err = %d\n",
						__func__, NUM_OF_TRIALS_PM_GET_SYNC, status);
					ret = status;
					goto free_tmp_pkt;
				}
			}
#endif
			SPI_CNSS_DBG(spi_drv, "%s: read pending\n",__func__);
			usr->read_pending = false;
			kthread_queue_work(spi_drv->kreader, &spi_drv->read_msg);
#ifdef CONFIG_SLEEP
			pm_runtime_mark_last_busy(spi_drv->dev);
			pm_runtime_put_autosuspend(spi_drv->dev);
#endif
		}
		ret = (sizeof(struct spi_client_request) - ret);
	} else {
		mutex_unlock(&spi_drv->read_lock);
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError No client packet avaiable, spurious read request",__func__);
		spi_drv->ipc_log_enable = false;
		return -EINVAL;
	}

	free_tmp_pkt:
		spi_cnss_kfree(spi_drv, (void **)&tmp_pkt.data_buf);
	return ret;
}

static __poll_t spi_cnss_poll(struct file *filp, poll_table *wait)
{
	struct spi_cnss_priv *spi_drv;
	struct spi_cnss_user *usr;
	__poll_t mask = 0;

	if (!filp || !filp->private_data) {
		pr_err("%s Err Null pointer\n", __func__);
		return -EINVAL;
	}
	usr = filp->private_data;
	if (!usr) {
		pr_err("%s: private data is null\n",__func__);
		return -EINVAL;
	}
	spi_drv = container_of(usr, struct spi_cnss_priv, user[usr->id]);
	if (!spi_drv) {
		pr_err("%s: spi drv is null\n",__func__);
		return -EINVAL;
	}
	if (!atomic_read(&spi_drv->client_init)) {
		pr_err("%s: controller is not initialized\n",__func__);
		return -EINVAL;
	}
	SPI_CNSS_DBG(spi_drv, "%s PID =%d\n", __func__, current->pid);
	poll_wait(filp, &usr->readwq, wait);
	SPI_CNSS_DBG(spi_drv, "%s: after poll wait", __func__);
	if (atomic_read(&usr->rx_avail)) {
		mask = (POLLIN|POLLRDNORM);
		SPI_CNSS_DBG(spi_drv,"%s: rx data available", __func__);
	}
	return mask;
}

static void spi_cnss_drain_user_fifo(struct spi_cnss_priv *spi_drv, struct spi_cnss_user *usr)
{
	struct spi_client_request pkt;

	while (kfifo_get(&usr->user_fifo, &pkt)) {
		if (pkt.data_buf)
			spi_cnss_kfree(spi_drv, (void **)&pkt.data_buf);
	}
}

static int spi_cnss_release(struct inode *inode, struct file *filp)
{
	struct spi_cnss_user *usr;
	//struct spi_cnss_priv *spi_drv = NULL;
	int rc = 0;
	int ret = 0;

	rc = iminor(inode);
	SPI_CNSS_ERR(spi_drv, "%s rc =%d PID =%d\n", __func__, rc, current->pid);

	if (!filp || !filp->private_data) {
		pr_err("%s Err Null pointer\n", __func__);
		return -EINVAL;
	}
	usr = filp->private_data;
	if (!usr) {
		pr_err("%s: private data is null\n",__func__);
		return -EINVAL;
	}
		spi_drv = container_of(usr, struct spi_cnss_priv, user[usr->id]);
	if (!spi_drv) {
		pr_err("%s: driver data is null\n",__func__);
		return -EINVAL;
	}
	SPI_CNSS_ERR(spi_drv, "%s rc =%d PID =%d\n", __func__, rc, current->pid);

	if (rc == BT_MINOR_DEV_NUM) {
		if(get_sub_state() == SSR_ON_BT) {
			send_signal_to_subsystem(UWB_SUB, BT_SSR_COMPLETED);
			update_sub_state(SUB_STATE_IDLE);
		}
		// Cancel any pending BT signal handler work before releasing resources
		cancel_work_sync(&spi_drv->bt_wq);
		mutex_lock(&spi_drv->state_lock);
		if ((spi_drv->ssr_handle != NULL) && (spi_drv->ssr_nb.notifier_call != NULL)) {
			qcom_unregister_ssr_notifier(spi_drv->ssr_handle, &spi_drv->ssr_nb);
			spi_drv->ssr_handle = NULL;
			spi_drv->ssr_nb.notifier_call = NULL;
		}
		spi_drv->reftask_bt = NULL;
		mutex_unlock(&spi_drv->state_lock);
		if(get_grant_pending_state() == BT_WAITING_FOR_GRANT) {
			set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
			SPI_CNSS_ERR(spi_drv,"%s: Release BT waiting for grant \n",__func__);
		}
		else if (get_grant_state() == BT_HAS_GRANT) {
			set_grant_state(NO_GRANT_FOR_ANY_SS);
			SPI_CNSS_ERR(spi_drv,"%s: Release BT access grant \n",__func__);
		}
	}
	if (rc == UWB_MINOR_DEV_NUM) {

		if(get_sub_state() == SSR_ON_UWB) {
			send_signal_to_subsystem(BLUETOOTH_SUB,
				(SIGIO_NOTIFICATION_SIGNAL|UWB_SSR_COMPLETED));
			update_sub_state(SUB_STATE_IDLE);
		}
		// Cancel any pending UWB signal handler work before releasing resources
		cancel_work_sync(&spi_drv->uwb_wq);
		spi_drv->reftask_uwb = NULL;
		if(get_grant_pending_state() == UWB_WAITING_FOR_GRANT) {
			set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
			SPI_CNSS_ERR(spi_drv,"%s: Release UWB waiting for grant \n",__func__);
		}
		else if (get_grant_state() == UWB_HAS_GRANT) {
			set_grant_state(NO_GRANT_FOR_ANY_SS);
			SPI_CNSS_ERR(spi_drv,"%s: Release UWB access grant \n",__func__);
		}
	}

	mutex_lock(&spi_drv->state_lock);
	if (atomic_read(&spi_drv->write_pending) || atomic_read(&spi_drv->read_pending) || atomic_read(&spi_drv->context_read_pending)) {
		SPI_CNSS_ERR(spi_drv,"%s: spi transfer in progress write_pending=%d read_pending=%d context_read_pending=%d\n",
			__func__,
			atomic_read(&spi_drv->write_pending),
			atomic_read(&spi_drv->read_pending),
			atomic_read(&spi_drv->context_read_pending));
		usleep_range(500000, 1000000);
	}

	usr->is_active = false;
	atomic_dec(&spi_drv->usr_cnt);
	spi_cnss_drain_user_fifo(spi_drv, usr); // free pending data_buf allocations
	SPI_CNSS_DBG(spi_drv, "%s usr_cnt = %d\n", __func__, atomic_read(&spi_drv->usr_cnt));
	if (atomic_read(&spi_drv->usr_cnt) == 0) {
#ifdef CONFIG_SLEEP
		if (atomic_read(&spi_drv->client_state) == ASLEEP) {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError Client asleep. Waking it up\n",__func__);
			spi_cnss_wakeup_sequence(spi_drv);
			if (atomic_read(&spi_drv->client_state) != ASLEEP) {
				SPI_CNSS_DBG(spi_drv, "%s: wakeup client success\n",__func__);
			} else {
				SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError Failed to wakeup client\n",__func__);
			}
		}
		disable_irq(spi_drv->irq);
		// Wait for 100 msec before sending reset cmd byte.
		msleep(100);
		atomic_set(&spi_drv->client_state, RESET);
		SPI_CNSS_DBG(spi_drv, "%s:Sending RESET_CMD_BYTE\n",__func__);
		ret = spi_cnss_send_byte_cmd(spi_drv, RESET_CMD_BYTE);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv,"%s: failed to send reset indication cmd\n",__func__);
			atomic_set(&spi_drv->client_state, AWAKE);
		}
		// Wait for 100 msec after sending reset cmd byte.
		msleep(100);
		ret = pm_runtime_suspend(spi_drv->dev);
		SPI_CNSS_DBG(spi_drv, "%s: pm_runtime_suspend status = %d\n",__func__,ret);
#endif
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError Before fifo size = %d\n",__func__, kfifo_len(&usr->user_fifo));
		kfifo_free(&usr->user_fifo);
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError After fifo size = %d\n",__func__, kfifo_len(&usr->user_fifo));

		atomic_set(&spi_drv->client_init, 0);
		kthread_flush_work(&spi_drv->send_msg);
		kthread_flush_work(&spi_drv->read_msg);
		spi_cnss_kfree(spi_drv, (void **)&spi_drv->client_irq_buf);
		spi_cnss_free_allocated_memory(spi_drv);
		spi_drv->sleep_enabled = false;
		atomic_set(&usr->rx_avail, 0);
#ifdef CONFIG_AGGRESSIVE_SLEEP
		del_timer_sync(&spi_drv->client_sleep_timer);
#endif
                if (isFmdEnabled)
			SPI_CNSS_DBG(spi_drv,"FMD is Enabled, skip zealis_disable");
		else if(atomic_read(&smc_ssr_in_progress) || atomic_read(&ssr_in_progress))
			SPI_CNSS_ERR(spi_drv,"SSR in progress, skip zealis_disable");
		else if(!zealis_disable(ZEALIS_DISABLE_WAIT_MAX_RETRY)){
				SPI_CNSS_ERR(spi_drv, "Zealis disable failed after %d retries!! ", ZEALIS_DISABLE_WAIT_MAX_RETRY);
		}

		if((spi_smc_bt_uwb_notif != NULL) && (spi_smc_bt_uwb_event_nb.notifier_call != NULL)) {
			smc_unregister_for_smc_event(spi_smc_bt_uwb_notif, &spi_smc_bt_uwb_event_nb);
			spi_smc_bt_uwb_notif = NULL;
			spi_smc_bt_uwb_event_nb.notifier_call = NULL;
		}
	}
	SPI_CNSS_ERR(spi_drv,"%s: memory alloc = %d\n",__func__, atomic_read(&spi_drv->spi_alloc_cnt));
#ifdef CONFIG_SPI_LOOPBACK_ENABLED
	spi_stub_driver_unreg_cb();
#endif
	mutex_unlock(&spi_drv->state_lock);
	if (atomic_read(&spi_drv->usr_cnt) == 0) {
		cancel_work_sync(&spi_drv->bh_work);
		cancel_work_sync(&spi_drv->sleep_work);
	}
	return 0;
}

int STREAM_TO_UINT32 (struct sk_buff *skb)
{
	return (skb->data[0] | (skb->data[1] << 8) |
		(skb->data[2] << 16) | (skb->data[3] << 24));
}

static void bt_signal_handler(struct work_struct *w_arg)
{
	struct kernel_siginfo siginfo;
	int rc = 0;

	if (spi_drv->reftask_bt == NULL || !pid_alive(spi_drv->reftask_bt)) {
		pr_err("%s: Failed to send , BT PID Deregistered \n", __func__);
		return;
	}
	memset(&siginfo, 0, sizeof(siginfo));
	siginfo.si_signo = SIGIO;
	siginfo.si_code = SI_QUEUE;
	siginfo.si_int =  spi_drv->wrkq_signal_state;

	rc = send_sig_info(siginfo.si_signo, &siginfo,  spi_drv->reftask_bt);

	if (rc < 0)
		pr_err("%s: failed (%d) to send SIG to HAL(%d)\n", __func__,
				rc,  spi_drv->reftask_bt->pid);
	else
		pr_err("%s: Signal to BT HAL (PID-%d) succesfull\n", __func__,
				 spi_drv->reftask_bt->pid);
}

static void uwb_signal_handler(struct work_struct *w_arg)
{
	struct kernel_siginfo siginfo;
	int rc = 0;

	if (spi_drv->reftask_uwb == NULL || !pid_alive(spi_drv->reftask_uwb)) {
		pr_err("%s: Failed to send SIG, UWB PID Deregistered \n", __func__);
		return;
	}
	memset(&siginfo, 0, sizeof(siginfo));
	siginfo.si_signo =  SIGIO;
	siginfo.si_code = SI_QUEUE;
	siginfo.si_int = spi_drv->wrkq_signal_state;
	rc = send_sig_info(siginfo.si_signo, &siginfo, spi_drv->reftask_uwb);
	if (rc < 0)
		pr_err("%s: failed (%d) to send SIG to HAL(%d)\n", __func__,
				rc, spi_drv->reftask_uwb->pid);
	else
		pr_err("%s: Signal to UWB HAL (PID-%d) succesfull\n", __func__,
				spi_drv->reftask_uwb->pid);
}

int access_ctrl(enum plt_access_grant_state  request)
{
	enum grant_states grant_state = get_grant_state();
	enum grant_states grant_pending = get_grant_pending_state();
	int current_ssr_state = get_sub_state();

	if (current_ssr_state != SUB_STATE_IDLE &&
		(request == BT_ACCESS_REQ || request == UWB_ACCESS_REQ)) {
		pr_err("%s: not allowing this request as %s\n", __func__,
			ConvertSsrStatusToString(current_ssr_state));
		return (int)ACCESS_DISALLOWED;
	}

	if ((grant_state == NO_GRANT_FOR_ANY_SS &&
		grant_pending != NO_OTHER_CLIENT_WAITING_FOR_GRANT)) {
		pr_err("%s: access ctrl gone for toss, reseting it back", __func__ );
		grant_pending = NO_OTHER_CLIENT_WAITING_FOR_GRANT;
		set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
	}

	if (request == BT_ACCESS_REQ && grant_state == NO_GRANT_FOR_ANY_SS) {
		set_grant_state(BT_HAS_GRANT);
		return ACCESS_GRANTED;
	} else if (request == UWB_ACCESS_REQ && grant_state == NO_GRANT_FOR_ANY_SS) {
		set_grant_state(UWB_HAS_GRANT);
		return ACCESS_GRANTED;
	} else if (request == BT_ACCESS_REQ && grant_state == UWB_HAS_GRANT) {
		set_grant_pending_state(BT_WAITING_FOR_GRANT);
		return ACCESS_DENIED;
	} else if (request == UWB_ACCESS_REQ && grant_state == BT_HAS_GRANT) {
		set_grant_pending_state(UWB_WAITING_FOR_GRANT);
		return ACCESS_DENIED;
	} else if (request == BT_RELEASE_ACCESS && grant_state == BT_HAS_GRANT) {
		if (grant_pending == UWB_WAITING_FOR_GRANT) {
			if (! spi_drv->reftask_uwb) {
				pr_err("%s: UWB service got killed\n", 	__func__);
			} else {
				send_signal_to_subsystem(UWB_SUB, SIGIO_SOC_ACCESS_SIGNAL|(ACCESS_GRANTED + 1));
				set_grant_state(UWB_HAS_GRANT);
			}
		} else {
			set_grant_state(NO_GRANT_FOR_ANY_SS);
		}
		set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
		return ACCESS_RELEASED;
	} else if (request == UWB_RELEASE_ACCESS && grant_state == UWB_HAS_GRANT) {
		if (grant_pending == BT_WAITING_FOR_GRANT) {
			if (! spi_drv->reftask_bt) {
				pr_err("%s: BT service got killed\n", __func__);
			} else {
				send_signal_to_subsystem(BLUETOOTH_SUB, SIGIO_SOC_ACCESS_SIGNAL|(ACCESS_GRANTED+1));
				set_grant_state(BT_HAS_GRANT);
			}
		} else {
			set_grant_state(NO_GRANT_FOR_ANY_SS);
		}
		set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
		return ACCESS_RELEASED;
	} else {
		pr_err("%s: unhandled event", __func__);
	}
	return ACCESS_DISALLOWED;
}

/* User space communication handlers*/
void send_signal_to_subsystem(int SubSystemType, int state)
{
	 spi_drv->wrkq_signal_state = state;

	if (SubSystemType == BLUETOOTH_SUB)
		queue_work( spi_drv->workq, & spi_drv->bt_wq);
	else
		queue_work( spi_drv->workq, & spi_drv->uwb_wq);
}

int power_enable (enum SubSystem SubSystemType)
{
	int ret = 1;

	switch (get_pwr_state()) {
	case IDLE:
		//ret = power_regulators(PLATFORM_CORE, POWER_ENABLE);
		if (SubSystemType == BLUETOOTH_SUB) {
			//ret = power_regulators(BT_CORE, POWER_ENABLE);
			update_pwr_state(BT_ON);
		} else {
			//ret = power_regulators(UWB_CORE, POWER_ENABLE);
			update_pwr_state(UWB_ON);
		}
		break;
	case BT_ON:
		if (SubSystemType == BLUETOOTH_SUB) {
			pr_err("%s: BT Regulators already Voted-On\n",
				__func__);
			return 0;
		}
		//ret = power_regulators(UWB_CORE, POWER_ENABLE);
		update_pwr_state(ALL_CLIENTS_ON);
		break;
	case UWB_ON:
		if (SubSystemType == UWB_SUB) {
			pr_err("%s: UWB Regulators already Voted-On\n",
				__func__);
			return 0;
		}
		//ret = power_regulators(BT_CORE, POWER_ENABLE);
		update_pwr_state(ALL_CLIENTS_ON);
		break;
	case ALL_CLIENTS_ON:
		pr_err("%s: Both BT and UWB Regulators already Voted-On\n",
			__func__);
		return 0;
	}
	return ret;
}

int btpower_on(enum plt_access_grant_state  client)
{
	int ret = 0;
	int current_ssr_state = get_sub_state();
	//int retention_mode_state = get_retenion_mode_state();

	// if (retention_mode_state == UWB_IN_RETENTION ||
	//     retention_mode_state == BT_IN_RETENTION) {
	// 	ret = platform_regulators_pwr(POWER_DISABLE_RETENTION);
	// 	if (ret < 0)
	// 		return ret;
	// 	if (retention_mode_state == BT_IN_RETENTION)
	// 		set_retenion_mode_state(BT_OUT_OF_RETENTION);
	// 	else
	// 		set_retenion_mode_state(UWB_OUT_OF_RETENTION);
	// }

	/* No Point in going further if SSR is on any subsystem */
	if (current_ssr_state != SUB_STATE_IDLE) {
		pr_err("%s: %s not allowing to power on\n", __func__,
			ConvertSsrStatusToString(current_ssr_state));
		return -1;
	}

	ret = power_enable(client == POWER_ON_BT ? BLUETOOTH_SUB : UWB_SUB);

	/* Return current state machine to clients */
	if (!ret) {
		ret = (int)get_pwr_state();
	}
	return ret;
}
int power_disable (enum SubSystem SubSystemType)
{
	int ret = 0;
	//int ret_mode_state = get_retenion_mode_state();
	enum grant_states grant_state = get_grant_state();
	enum grant_states grant_pending = get_grant_pending_state();

	switch (get_pwr_state()) {
	case IDLE:
		pr_err("%s: both BT and UWB regulators already voted-Off\n", __func__);
		return 0;
	case ALL_CLIENTS_ON:
		if (SubSystemType == BLUETOOTH_SUB) {
			//ret = power_regulators(BT_CORE, POWER_DISABLE);
			update_pwr_state(UWB_ON);
			//if (ret_mode_state == BOTH_CLIENTS_IN_RETENTION)
			//	set_retenion_mode_state(UWB_IN_RETENTION);
			//else if (ret_mode_state == BT_IN_RETENTION)
			//	set_retenion_mode_state(RETENTION_IDLE);
			if(get_sub_state() == SSR_ON_BT) {
				send_signal_to_subsystem(UWB_SUB, BT_SSR_COMPLETED);
			}
			if (grant_state == BT_HAS_GRANT) {
				if (grant_pending == UWB_WAITING_FOR_GRANT) {
					send_signal_to_subsystem(UWB, SIGIO_SOC_ACCESS_SIGNAL|(ACCESS_GRANTED + 1));
					set_grant_state(UWB_HAS_GRANT);
				} else {
					set_grant_state(NO_GRANT_FOR_ANY_SS);
				}
			}
			if (grant_pending == BT_WAITING_FOR_GRANT)
				set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
		} else {
			//ret  = power_regulators(UWB_CORE, POWER_DISABLE);
			update_pwr_state(BT_ON);
			//if (ret_mode_state == BOTH_CLIENTS_IN_RETENTION)
			//	set_retenion_mode_state(BT_IN_RETENTION);
			//else if (ret_mode_state == UWB_IN_RETENTION)
			//	set_retenion_mode_state(RETENTION_IDLE);
			if(get_sub_state() == SSR_ON_UWB) {
				send_signal_to_subsystem(BLUETOOTH_SUB,
					(SIGIO_NOTIFICATION_SIGNAL|SIGIO_UWB_SSR_COMPLETED));
			}
			if (grant_state == UWB_HAS_GRANT) {
				if (grant_pending == BT_WAITING_FOR_GRANT) {
					send_signal_to_subsystem(BLUETOOTH_SUB, SIGIO_SOC_ACCESS_SIGNAL|(ACCESS_GRANTED + 1));
					set_grant_state(BT_HAS_GRANT);
				} else {
					set_grant_state(NO_GRANT_FOR_ANY_SS);
				}
			}
			if (grant_pending == UWB_WAITING_FOR_GRANT)
				set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
		}
		break;
	case UWB_ON:
		if (SubSystemType == BLUETOOTH_SUB) {
			pr_err("%s: BT Regulator already Voted-Off\n", __func__);
			return 0;
		}
		//ret = power_regulators(UWB_CORE, POWER_DISABLE);
		//ret = power_regulators(PLATFORM_CORE, POWER_DISABLE);
		update_pwr_state(IDLE);
		update_sub_state(SUB_STATE_IDLE);
		//set_retenion_mode_state(RETENTION_IDLE);
		set_grant_state(NO_GRANT_FOR_ANY_SS);
		set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
		break;
	case BT_ON:
		if (SubSystemType == UWB_SUB) {
			pr_err("%s: UWB Regulator already Voted-Off\n", __func__);
			return 0;
		}
		//ret = power_regulators(BT_CORE, POWER_DISABLE);
		//ret = power_regulators(PLATFORM_CORE, POWER_DISABLE);
		update_pwr_state(IDLE);
		update_sub_state(SUB_STATE_IDLE);
		//set_retenion_mode_state(RETENTION_IDLE);
		set_grant_state(NO_GRANT_FOR_ANY_SS);
		set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);
		break;
	}
	return ret;
}

static int client_state_notified(int SubSystemType)
{
	if (get_sub_state() != SUB_STATE_IDLE) {
		pr_err("%s: SSR is already running on other Sub-system\n", __func__);
		return -1;
	}

    //send_signal_to_subsystem(BLUETOOTH_SUB, SIGIO_NOTIFICATION_SIGNAL|UWB_SSR_COMPLETED);

	if (SubSystemType == BLUETOOTH_SUB) {
		update_sub_state(SSR_ON_BT);
		if (! spi_drv->reftask_uwb) {
			pr_err("%s: UWB PID is not register to send signal\n",
				__func__);
			return -1;
		}
		send_signal_to_subsystem(UWB_SUB, SSR_ON_BT);
	} else {
		update_sub_state(SSR_ON_UWB);
		if (! spi_drv->reftask_bt) {
			pr_err("%s: BT PID is not register to send signal\n",
				__func__);
			return -1;
		}
		send_signal_to_subsystem(BLUETOOTH_SUB,
			(SIGIO_NOTIFICATION_SIGNAL|SSR_ON_UWB));
	}


	return 0;
}

static void register_client(int client, int cmd)
{

    if (cmd == REG_BT_PID)
    {
		spi_drv->reftask_bt = get_current();
		pr_info("%s: Registering BT Service(PID-%d) with Power driver\n", __func__,  spi_drv->reftask_bt->tgid);
		return;
	} else if (cmd == REG_UWB_PID) {
		spi_drv->reftask_uwb = get_current();
		pr_info("%s: Registering UWB Service(PID-%d) with Power driver\n",
			__func__,  spi_drv->reftask_uwb->tgid);
		return;
	}

	if (client == BLUETOOTH_SUB)
		client_state_notified(BLUETOOTH_SUB);
	else
		client_state_notified(UWB_SUB);
}
int btpower_off(enum plt_access_grant_state  client)
{
	return power_disable((client == POWER_OFF_BT) ? BLUETOOTH_SUB : UWB_SUB);
}

static void access_req(struct work_struct *work)
{
	struct sk_buff *skb;
	int request;
        int ret = 0;

	while (1) {
		mutex_lock(& spi_drv->access_ctrl_mtx);
		if (!(skb = skb_dequeue(& spi_drv->rxq))) {
			mutex_unlock(& spi_drv->access_ctrl_mtx);
			break;
		}
		request = STREAM_TO_UINT32(skb);
		skb_pull(skb, sizeof(uint32_t));
		mutex_unlock(& spi_drv->access_ctrl_mtx);
		pr_err("%s: Start %s %s, state access %s pending %s\n",
			__func__,
			ConvertPowerStatusToString(get_pwr_state()),
			ConvertSsrStatusToString(get_sub_state()),
			//ConvertRetentionModeToString(get_retenion_mode_state()),
			ConvertGrantToString(get_grant_state()),
			ConvertGrantToString(get_grant_pending_state()));
		if (request == POWER_ON_BT || request == POWER_ON_UWB)
			ret = btpower_on((enum plt_access_grant_state )request);
		else if (request == POWER_OFF_UWB || request == POWER_OFF_BT)
			ret = btpower_off((enum plt_access_grant_state )request);
		// else if (request == POWER_ON_BT_RETENION || request == POWER_ON_UWB_RETENION)
		//	ret = btpower_retenion(request);
		else if (request >= BT_ACCESS_REQ && request <= UWB_RELEASE_ACCESS) {
			ret = access_ctrl(request);
			pr_info("%s: grant status %s", __func__, ConvertGrantRetToString((int)ret));
		}
		pr_info("%s: Completed %s %s, state access %s pending %s\n", __func__,
			ConvertPowerStatusToString(get_pwr_state()),
			ConvertSsrStatusToString(get_sub_state()),
			//ConvertRetentionModeToString(get_retenion_mode_state()),
			ConvertGrantToString(get_grant_state()),
			ConvertGrantToString(get_grant_pending_state()));
		spi_drv->wait_status[request] = ret;
		wake_up_interruptible(& spi_drv->rsp_wait_q[request]);
		kfree_skb(skb); //freeing the sk_buff de-queued using skb_dequeue
	}
}


static inline void update_pwr_state(int state)
{
	mutex_lock(&spi_drv->acces_grant_state.state_machine_lock);
	 spi_drv->acces_grant_state.power_state = state;
	mutex_unlock(& spi_drv->acces_grant_state.state_machine_lock);
}

static inline int get_pwr_state(void)
{
	int state;
	mutex_lock(&spi_drv->acces_grant_state.state_machine_lock);
	state = (int)spi_drv->acces_grant_state.power_state;
	mutex_unlock(&spi_drv->acces_grant_state.state_machine_lock);
	return state;
}

// static inline void set_retenion_mode_state(int state)
// {
// 	mutex_lock(& spi_drv->acces_grant_state.state_machine_lock);
// 	 spi_drv->acces_grant_state.retention_mode = state;
// 	mutex_unlock(& spi_drv->acces_grant_state.state_machine_lock);
// }

// static inline int get_retenion_mode_state(void)
// {
// 	int state;
// 	mutex_lock(& spi_drv->acces_grant_state.state_machine_lock);
// 	state = (int) spi_drv->acces_grant_state.retention_mode;
// 	mutex_unlock(& spi_drv->acces_grant_state.state_machine_lock);
// 	return state;
// }

static inline void set_grant_pending_state(enum grant_states state)
{
	mutex_lock(& spi_drv->acces_grant_state.state_machine_lock);
	 spi_drv->acces_grant_state.grant_pending = state;
	mutex_unlock(& spi_drv->acces_grant_state.state_machine_lock);
}

static inline enum grant_states get_grant_pending_state(void)
{
	enum grant_states state;
	mutex_lock(& spi_drv->acces_grant_state.state_machine_lock);
	state =  spi_drv->acces_grant_state.grant_pending;
	mutex_unlock(& spi_drv->acces_grant_state.state_machine_lock);
	return state;
}

static inline void set_grant_state(enum grant_states state)
{
	mutex_lock(& spi_drv->acces_grant_state.state_machine_lock);
	 spi_drv->acces_grant_state.grant_state = state;
	mutex_unlock(& spi_drv->acces_grant_state.state_machine_lock);
}

static inline enum grant_states get_grant_state(void)
{
	enum grant_states state;
	mutex_lock(& spi_drv->acces_grant_state.state_machine_lock);
	state =  spi_drv->acces_grant_state.grant_state;
	mutex_unlock(& spi_drv->acces_grant_state.state_machine_lock);
	return state;
}

static int get_sub_state(void)
{
	return (int) spi_drv->sub_state;
}

static void update_sub_state(int state)
{
	 spi_drv->sub_state = state;
}


static int schedule_client_voting(enum plt_access_grant_state  request)
{
	struct sk_buff *skb;
	wait_queue_head_t *rsp_wait_q;
	int *status;
	int ret = 0;
	uint32_t req = (uint32_t)request;

	mutex_lock(&spi_drv->access_ctrl_mtx);
	skb = alloc_skb(sizeof(uint32_t), GFP_KERNEL);

	if (!skb) {
		pr_err("%s: Unable to create skbuff\n", __func__);
		mutex_unlock(&spi_drv->access_ctrl_mtx);
		return -1;
	}

	rsp_wait_q = &spi_drv->rsp_wait_q[(u8)request];
	status = &spi_drv->wait_status[(u8)request];
	*status = PWR_WAITING_RSP;
	skb_put_data(skb, &req, sizeof(uint32_t));
	skb_queue_tail(&spi_drv->rxq, skb);
	queue_work(system_highpri_wq, &spi_drv->wq_access_voting);
	mutex_unlock(&spi_drv->access_ctrl_mtx);
	ret = wait_event_interruptible_timeout(*rsp_wait_q, (*status) != PWR_WAITING_RSP,
					       msecs_to_jiffies(BTPOWER_CONFIG_MAX_TIMEOUT));
	pr_err("%s: %d", __func__, *status);
	if (ret == 0) {
		pr_err("%s: failed to vote %d due to timeout", __func__, request);
		ret = -ETIMEDOUT;
	} else {
		ret = *status;
	}

	return ret;
}

static int process_access_req(unsigned int cmd, int req)
{
	int ret = -1;

	pr_info("%s: by %s: request type %s\n", __func__,
		cmd == BT_CMD_ACCESS_CTRL ? "BT_CMD_ACCESS_CTRL" : "UWB_CMD_ACCESS_CTRL",
		req == 1 ? "Request" : "Release");
	if (cmd == BT_CMD_ACCESS_CTRL && req == 1)
		ret = schedule_client_voting(BT_ACCESS_REQ);
	else if (cmd == BT_CMD_ACCESS_CTRL && req == 2)
		ret = schedule_client_voting(BT_RELEASE_ACCESS);
	else if (cmd == UWB_CMD_ACCESS_CTRL && req == 1)
		ret = schedule_client_voting(UWB_ACCESS_REQ);
	else if (cmd == UWB_CMD_ACCESS_CTRL && req == 2)
		ret = schedule_client_voting(UWB_RELEASE_ACCESS);
	else
		pr_err("%s: unhandled command %04x req %02x", __func__, cmd, req);

	return ret;
}
int handle_client_request(unsigned int cmd, int arg)
{
	int ret = -1;

	pr_info("%s: Start of %s cmd request to %s.\n",
		__func__,
		(cmd == BT_CMD_PWR_CTRL ? "BT_CMD_PWR_CTRL" : "UWB_CMD_PWR_CTRL"),
		ConvertClientReqToString(arg));

	if (cmd == BT_CMD_PWR_CTRL) {
		switch ((int)arg) {
		case POWER_DISABLE:
			ret = schedule_client_voting(POWER_OFF_BT);
			break;
		case POWER_ENABLE:
			ret = schedule_client_voting(POWER_ON_BT);
			break;
		// case POWER_RETENTION:
		// 	ret = schedule_client_voting(POWER_ON_BT_RETENION);
		// 	break;
		}
	} else if (cmd == UWB_CMD_PWR_CTRL) {
		switch ((int)arg) {
		case POWER_DISABLE:
			ret = schedule_client_voting(POWER_OFF_UWB);
			break;
		case POWER_ENABLE:
			ret = schedule_client_voting(POWER_ON_UWB);
			break;
		// case POWER_RETENTION:
		// 	ret = schedule_client_voting(POWER_ON_UWB_RETENION);
		// 	break;
		}
	}


	return ret;
}
static void trigger_warm_reset(void)
{
	int ret = -1;
	ret = spi_cnss_controller_init(spi_drv, true);
	if (ret < 0) {
		pr_err("%s: controller init failed with error %d\n", __func__, ret);
	}
	if (atomic_read(&spi_drv->client.CBUF_LEN) != (u32)-1 && atomic_read(&spi_drv->client.CBUF_LEN) > 0){
		queue_work(spi_drv->bh_work_wq, &spi_drv->bh_work);
	}else{
		pr_err("%s: CLEN is less than 0 , don't read data\n", __func__);
	}
}

static int process_spi_warm_reset(struct file *file){

	struct spi_cnss_user *usr;
	struct spi_cnss_priv *spi_drv = NULL;
	int ret = -1;
	pr_err("%s \n", __func__);

	if (!file || !file->private_data) {
		pr_err("%s Err Null pointer\n", __func__);
		return -EINVAL;
	}
	usr = file->private_data;
	if (!usr) {
		pr_err("%s: private data is null\n",__func__);
		return -EINVAL;
	}
	spi_drv = container_of(usr, struct spi_cnss_priv, user[usr->id]);
	if (!spi_drv) {
		pr_err("%s: driver data is null\n",__func__);
		return -EINVAL;
	}

	SPI_CNSS_DBG(spi_drv, "%s PID =%d\n", __func__, current->pid);
	mutex_lock(&spi_drv->irq_lock);
	ret = spi_cnss_controller_init(spi_drv, true);
	mutex_unlock(&spi_drv->irq_lock);
	if (ret < 0) {
		pr_err("%s: controller init failed with error %d\n", __func__, ret);
		return ret;
	}
	if (atomic_read(&spi_drv->client.CBUF_LEN) != (u32)-1 && atomic_read(&spi_drv->client.CBUF_LEN) > 0){
		queue_work(spi_drv->bh_work_wq, &spi_drv->bh_work);
	}else{
		pr_err("%s: CLEN is less than 0 , don't read data\n", __func__);
	}

	return ret;
}

int perform_fmd_operation(void)
{
    int ret = 0;
    switch ((enum FmdOperation) fmdStruct.fmdOperation) {
        case UPDATE_SOC_VER: {
            if (fmdStruct.socFwVer == SOC_VERSION_1_0) {
                pr_info("%s: UPDATE_SOC_VER :: SOC_VERSION_1_0\n",
                    __func__);
            } else if (fmdStruct.socFwVer == SOC_VERSION_2_0) {
                pr_info("%s: UPDATE_SOC_VER :: SOC_VERSION_2_0\n",
                    __func__);
            } else if (fmdStruct.socFwVer == OTHER_FMD_SUPPORTED_BT_SOC) {
                pr_info("%s: UPDATE_SOC_VER :: OTHER_FMD_SUPPORTED_BT_SOC\n",
                    __func__);
            }else {
                pr_err("%s: Invalid SOC VERSION sent = %d\n",
                    __func__, fmdStruct.socFwVer);
                return -EINVAL;
            }
            break;
        }
        case ENABLE_FMD: {
            pr_info("%s: ENABLE_FMD\n", __func__);
            isFmdEnabled = true;
            break;
        }
        case DISABLE_FMD: {
            pr_info("%s: DISABLE_FMD\n", __func__);
            isFmdEnabled = false;
            break;
        }
        default: {
            pr_err("%s: invalid fmd operation received = %d\n",
                __func__, fmdStruct.fmdOperation);
            ret = -EINVAL;
            break;
        }
    }
    return ret;
}

char* GetUwbTransportCrashReason(int8_t reason)
{
  for(size_t i =0; i < (sizeof(UwbTransErrCodeMap)/sizeof(UwbTransportErrorCodeMap)); i++)
    if (UwbTransErrCodeMap[i].reason == reason)
      return UwbTransErrCodeMap[i].reasonstr;

  return CRASH_REASON_NOT_FOUND;
}

char* GetUwbSecondaryCrashReason(enum UwbSecondaryReasonCode reason)
{
  for(size_t i =0; i < (sizeof(uwbSecReasonMap)/sizeof(UwbSecondaryReasonMap)); i++)
    if (uwbSecReasonMap[i].reason == reason)
      return uwbSecReasonMap[i].reasonstr;

  return CRASH_REASON_NOT_FOUND;
}

char* GetUwbPrimaryCrashReason(enum UwbPrimaryReasonCode reason)
{
  for(size_t i =0; i < (sizeof(uwbPriReasonMap)/sizeof(UwbPrimaryReasonMap)); i++)
    if (uwbPriReasonMap[i].reason == reason)
      return uwbPriReasonMap[i].reasonstr;

  return CRASH_REASON_NOT_FOUND;
}

const char *GetSourceSubsystemString(uint32_t source_subsystem)
{
	switch (source_subsystem) {
	case PERI_SS:
		return "Peri SS";
	case BT_SS:
		return "BT SS";
	case UWB_SS:
		return "UWB SS";
	default:
		return "Unknown Subsystem";
	}
}

static int  kernel_panic(char* arg)
{
    int ret = 0;
    pr_info("%s\n", __func__);

    if (copy_from_user(&CrashInfo, (char *)arg, sizeof(CrashInfo))) {
	pr_err("%s: failed copy to panic reason from Transport\n",
		__func__);
	memset(&CrashInfo, 0, sizeof(CrashInfo));
	strscpy(CrashInfo. PrimaryReason,
		default_crash_reason, strlen(default_crash_reason));
	strscpy(CrashInfo. SecondaryReason,
		default_crash_reason, strlen(default_crash_reason));
	ret = -EFAULT;
    }
    pr_err("%s: kernel panic Primary reason = %s, Secondary reason = %s\n",
	    __func__, CrashInfo.PrimaryReason, CrashInfo.SecondaryReason);
    panic("%s: kernel panic Primary reason = %s, Secondary reason = %s\n",
	    __func__, CrashInfo.PrimaryReason, CrashInfo.SecondaryReason);
    return ret;
}

static long bt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	int ret = 0;
	int chipset_version = 0;

	if (!spi_drv) {
		pr_err("%s: BTPower Probing Pending.Try Again\n", __func__);
		return -EAGAIN;
	}

	switch (cmd) {
    case BT_CMD_SLIM_TEST:
#if (defined CONFIG_BT_SLIM)
		if (!spi_drv->slim_dev) {
			pr_err("%s: slim_dev is null\n", __func__);
			return -EINVAL;
		}
		ret = btfm_slim_hw_init(
			spi_drv->slim_dev->platform_data
		);
#endif
		break;
	case BT_CMD_PWR_CTRL:
	case UWB_CMD_PWR_CTRL: {
		ret = handle_client_request(cmd, (int)arg);
		break;
	}
	case BT_CMD_REGISTRATION:
		register_client(BLUETOOTH_SUB, (int)arg);
		break;
	case UWB_CMD_REGISTRATION:
		register_client(UWB_SUB, (int)arg);
		break;
	case BT_CMD_ACCESS_CTRL:
	case UWB_CMD_ACCESS_CTRL: {
		ret = process_access_req(cmd, (int)arg);
		break;
	}
	case BT_CMD_CHIPSET_VERS:
		chipset_version = (int)arg;
		pr_warn("%s: unified Current SOC Version : %x\n", __func__,
			chipset_version);
		if (chipset_version) {
			soc_id = chipset_version;
		} else {
			pr_err("%s: got invalid soc version\n", __func__);
			soc_id = 0;
		}
		break;
	case BT_CMD_GET_CHIPSET_ID:
		if (copy_to_user((void __user *)arg, spi_drv->bt_compatible,
		    MAX_PROP_SIZE)) {
			pr_err("%s: copy to user failed\n", __func__);
			ret = -EFAULT;
		}
		break;
	case BT_CMD_CHECK_SW_CTRL:
      break;
	case BT_CMD_GETVAL_POWER_SRCS:
		break;
	case BT_CMD_SET_IPA_TCS_INFO:
		pr_info("%s: BT_CMD_SET_IPA_TCS_INFO\n", __func__);
	//	enable_ipa_vreg(spi_drv);
		break;

	case BT_CMD_KERNEL_PANIC:
		pr_err("%s: BT_CMD_KERNEL_PANIC\n", __func__);
		ret = kernel_panic((char *)arg);
		break;

	case UWB_CMD_KERNEL_PANIC:
		pr_err("%s: UWB_CMD_KERNEL_PANIC\n", __func__);
		ret = kernel_panic((char *)arg);
		break;

	case SPI_WARM_RESET:{
		atomic_set(&spi_drv->warm_reset_in_progress, 1);
		atomic_set(&spi_drv->client_state, ASLEEP);
		ret = process_spi_warm_reset(file);
		atomic_set(&spi_drv->warm_reset_in_progress, 0);
		break;
	}
        case BT_CMD_FMD_OPERATION: {
               pr_info("%s: BT_CMD_FMD_OPERATION\n", __func__);
               if (copy_from_user(&fmdStruct, (char *)arg, sizeof(fmdStruct))) {
                   pr_err("%s: copy to user failed\n", __func__);
                   ret = -EFAULT;
                   break;
               }
               ret = perform_fmd_operation();
               break;
        }
	default:
		return -ENOIOCTLCMD;
	}
	return ret;
}
static struct file_operations spi_cnss_fops = {
	.owner   = THIS_MODULE,
	.open    = spi_cnss_open,
	.read    = spi_cnss_read,
	.write   = spi_cnss_write,
	.poll    = spi_cnss_poll,
	.release = spi_cnss_release,

	.unlocked_ioctl = bt_ioctl,
	.compat_ioctl = bt_ioctl,
};

/**
 * spi_cnss_create_chrdev: allocate 2 char devices
 * @spi_drv: pointer to spi_cnss main struct
 * return: zero if success, non-zeor otherwise
 */
static int spi_cnss_create_chrdev(struct spi_cnss_priv *spi_drv)
{
	int ret = 0, i, j;

	pr_info("%s PID =%d\n", __func__, current->pid);

	ret = alloc_chrdev_region(&spi_drv->chrdev.spidev, 0, MAX_DEV,"spicnssdev");
	if (ret < 0) {
		pr_err("%s ret: %d\n", __func__, ret);
		return ret;
	}
	spi_cnss_cdev_major = MAJOR(spi_drv->chrdev.spidev);
	spi_drv->chrdev.spi_cnss_class = class_create("spicnssdev");
	if (IS_ERR(spi_drv->chrdev.spi_cnss_class)) {
		SPI_CNSS_ERR(spi_drv, "%s err: %ld\n", __func__, PTR_ERR(spi_drv->chrdev.spi_cnss_class));
		ret = PTR_ERR(spi_drv->chrdev.spi_cnss_class);
		goto error_class_create;
	}
	for (i = 0; i < MAX_DEV; i++) {
		cdev_init(&spi_drv->chrdev.c_dev[i], &spi_cnss_fops);
		spi_drv->chrdev.c_dev[i].owner = THIS_MODULE;
		spi_drv->chrdev.major = spi_cnss_cdev_major;
		spi_drv->chrdev.minor = i;
		ret = cdev_add(&spi_drv->chrdev.c_dev[i], MKDEV(spi_cnss_cdev_major,i), 1);
		if (ret < 0) {
			printk("%d",ret);
			SPI_CNSS_ERR(spi_drv, "%s ret: %d\n", __func__, ret);
			goto error_device_add;
		}
		if (i == UWB_MINOR_DEV_NUM) {
			spi_drv->chrdev.class_dev = device_create(spi_drv->chrdev.spi_cnss_class, NULL,
								MKDEV(spi_cnss_cdev_major,i),
								NULL, "spiuwb");
		} else {
			spi_drv->chrdev.class_dev = device_create(spi_drv->chrdev.spi_cnss_class, NULL,
								MKDEV(spi_cnss_cdev_major,i),
								NULL, "spibt");
		}
		if (IS_ERR(spi_drv->chrdev.class_dev)) {
			ret = PTR_ERR(spi_drv->chrdev.class_dev);
			SPI_CNSS_ERR(spi_drv, "%s ret: %d\n", __func__, ret);
			goto error_device_create;
		}
	}
	return 0;
error_device_create:
	for (j = 0; j < i; j++) { // destroy the ones which are succeeded
        device_destroy(spi_drv->chrdev.spi_cnss_class, MKDEV(spi_cnss_cdev_major, j));
	}
error_device_add:
	class_destroy(spi_drv->chrdev.spi_cnss_class);
	for (j = 0; j < i; j++) { // delete the ones which are succeeded
		cdev_del(&spi_drv->chrdev.c_dev[j]);
	}
error_class_create:
	unregister_chrdev_region(MKDEV(spi_cnss_cdev_major, 0), MINORMASK);
	return ret;
}
static int spi_cnss_probe(struct spi_device *spi)
{
	//struct spi_cnss_priv *spi_drv;
	int ret = 0;
	struct device_node *node;
	struct device_node *bt_node = NULL;
	struct device *dev = &spi->dev;
	const char *bt_compatible;
	int i;
	int itr;

	spi_drv = devm_kzalloc(&spi->dev, sizeof(*spi_drv), GFP_KERNEL);
	if (!spi_drv) {
		pr_err("%s No Memory\n", __func__);
		return -ENOMEM;
	}

	spi_drv->spi = spi;
	spi_drv->dev = &spi->dev;
	node = spi_drv->spi->dev.of_node;
	spi_drv->ipc_log_enable = true;
	SPI_CNSS_DBG(spi_drv, "%s PID =%d\n", __func__, current->pid);
	spi_drv->gpio = of_get_named_gpio(node, "qcom,irq-gpio", 0);
	SPI_CNSS_DBG(spi_drv, "%s: gpio = %d\n",__func__, spi_drv->gpio);
	gpio_direction_input(spi_drv->gpio);
	spi_drv->irq = gpio_to_irq(spi_drv->gpio);
	SPI_CNSS_DBG(spi_drv, "%s: irq = %d\n",__func__, spi_drv->irq);
	irq_set_status_flags(spi_drv->irq, IRQ_NOAUTOEN);
	if (dev != NULL) {
		SPI_CNSS_DBG(spi_drv, "%s: device name = %s\n",__func__,dev_name(dev));
	}
	ret = devm_request_irq(dev, spi_drv->irq, spi_cnss_irq,
				/*IRQF_TRIGGER_HIGH*/IRQF_TRIGGER_RISING, dev_name(dev), spi_drv);
	if (ret) {
		dev_err(dev, "IRQ request failed %d\n", ret);
		return ret;
	}

	if (of_property_read_u32(node , "spi-max-freq",
					&spi_drv->spi_max_freq)) {
		SPI_CNSS_ERR(spi_drv, "SPI max freq not specified\n");
		spi_drv->spi_max_freq = 10000000;
	}
	SPI_CNSS_DBG(spi_drv, "%s: spi-max-freq = %d\n",__func__, spi_drv->spi_max_freq);

	// Locate the node by name
	bt_node = of_find_node_by_name(NULL, "bt_qcc6100");
	if (!bt_node) {
		printk("Target node not found\n");
		return -ENODEV;
	}

	// Read the compatible property
	bt_compatible = of_get_property(bt_node, "compatible", NULL);
	if (!bt_compatible) {
		printk("bt_compatible property not found\n");
		return -EINVAL;
	}
	memcpy(&spi_drv->bt_compatible, bt_compatible, MAX_PROP_SIZE);
	ret = spi_cnss_create_chrdev(spi_drv);
	if (ret) {
		goto probe_err;
	}
	atomic_set(&spi_drv->usr_cnt, 0);
	atomic_set(&spi_drv->client_init, 0);
	init_waitqueue_head(&spi_drv->readq);
	INIT_LIST_HEAD(&spi_drv->tx_list);
	INIT_LIST_HEAD(&spi_drv->rx_list);

	INIT_WORK(&spi_drv->uwb_wq, uwb_signal_handler);
	INIT_WORK(&spi_drv->bt_wq, bt_signal_handler);
	INIT_WORK(&spi_drv->wq_access_voting, access_req);
	for (itr = 0; itr < MAX_GRANT_REQ; itr++) {
		init_waitqueue_head(& spi_drv->rsp_wait_q[itr]);
	}

	mutex_init(&spi_drv->queue_lock);
	mutex_init(&spi_drv->xfer_lock);
	mutex_init(&spi_drv->state_lock);
	mutex_init(&spi_drv->read_lock);
	mutex_init(&spi_drv->irq_lock);
	mutex_init(&spi_drv->mem_lock);
	mutex_init(&spi_drv->sleep_lock);
	init_waitqueue_head(&spi_drv->hbuf_wq);
	spi_message_init(&spi_drv->spi_msg1);
	spi_message_add_tail(&spi_drv->spi_xfer1, &spi_drv->spi_msg1);
	 spi_drv->workq = alloc_workqueue("workq", WQ_HIGHPRI, WQ_DFL_ACTIVE);
	if (!spi_drv->workq) {
		pr_err("%s: Failed to creat the Work Queue (workq)\n",
			__func__);
		ret = -ENOMEM;
        goto err_workq;  // chrdev teardown
	}

	skb_queue_head_init(& spi_drv->rxq);
	mutex_init(&spi_drv->access_ctrl_mtx);
	mutex_init(&spi_drv->acces_grant_state.state_machine_lock);
	spi_drv->acces_grant_state.power_state = IDLE;
	//spi_drv->acces_grant_state.retention_mode = RETENTION_IDLE;
	spi_drv->acces_grant_state.grant_state = NO_GRANT_FOR_ANY_SS;
	spi_drv->acces_grant_state.grant_pending = NO_OTHER_CLIENT_WAITING_FOR_GRANT;
	spi_drv->kwriter = kthread_create_worker(0, "kthread_spi_cnss_writer");
	if (IS_ERR(spi_drv->kwriter)) {
		SPI_CNSS_ERR(spi_drv, "%s failed to create writer worker thread",__func__);
		ret = PTR_ERR(spi_drv->kwriter);
        goto err_kwriter; // destroys workq + chrdev
	}
	kthread_init_work(&spi_drv->send_msg, spi_cnss_send_msg);

	spi_drv->kreader = kthread_create_worker(0, "kthread_spi_cnss_reader");
	if (IS_ERR(spi_drv->kreader)) {
		SPI_CNSS_ERR(spi_drv, "%s failed to create reader worker thread",__func__);
		ret = PTR_ERR(spi_drv->kreader);
        goto err_kreader; // destroys kwriter + workq + chrdev
	}
	kthread_init_work(&spi_drv->read_msg, spi_cnss_read_msg);

	init_completion(&spi_drv->sync_wait);
	init_completion(&spi_drv->wake_wait);
	init_completion(&spi_drv->buff_wait);
	init_completion(&spi_drv->resume_wait);
	atomic_set(&spi_drv->check_resume_wait, FALSE);
	// init struct completion
	init_completion(&spi_smc_evt_bt_uwb_powered_up);
	init_completion(&spi_smc_evt_bt_uwb_powered_down);
	//init_completion(&spi_smc_evt_powered_up);

	atomic_set(&spi_drv->client_state, ASLEEP);

	spi_drv->bh_work_wq = alloc_workqueue("%s", WQ_UNBOUND|WQ_HIGHPRI, 1, dev_name(dev));
	if (!spi_drv->bh_work_wq) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError falied to alloc workqueue", __func__);
		ret = -ENOMEM;
		goto err_bh_work_wq; // destroys kreader + kwriter + workq + chrdev
	}

	INIT_WORK(&spi_drv->bh_work,spi_cnss_handle_work);
	spi_drv->ipc = ipc_log_context_create(15, dev_name(dev), 0);
	if (!spi_drv->ipc && IS_ENABLED(CONFIG_IPC_LOGGING)) {
		dev_err(dev, "Error creating IPC logs\n");
	}
#ifdef CONFIG_AGGRESSIVE_SLEEP
	spi_drv->sleep_wq = alloc_workqueue("spi_sleep_wq",WQ_UNBOUND|WQ_HIGHPRI, 0);
	if (!spi_drv->sleep_wq) {
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError falied to alloc spi sleep workqueue", __func__);
		ret = -ENOMEM;
		goto err_sleep_wq; // destroys bh_work_wq + kreader + kwriter + workq + chrdev
	}
	INIT_WORK(&spi_drv->sleep_work, spi_cnss_handle_sleep);
	timer_setup(&spi_drv->client_sleep_timer, spi_cnss_sleep_timeout_handler, 0);
#endif
	for (i = 0; i < MAX_DEV; i++) {
		spi_drv->user[i].is_active = false;
	}
	dev_dbg(dev, "SPI CNSS driver probe successful\n");
	spi_set_drvdata(spi, spi_drv);
	SPI_CNSS_INFO(spi_drv, "%s: probe successful\n", __func__);
#ifdef CONFIG_SLEEP
	pm_runtime_enable(spi_drv->dev);
	pm_runtime_set_autosuspend_delay(spi_drv->dev, SPI_AUTOSUSPEND_DELAY);
	pm_runtime_use_autosuspend(spi_drv->dev);
#endif
	return 0;

#ifdef CONFIG_AGGRESSIVE_SLEEP
	err_sleep_wq:
		destroy_workqueue(spi_drv->bh_work_wq);
#endif
	err_bh_work_wq:
		kthread_destroy_worker(spi_drv->kreader);
	err_kreader:
		kthread_destroy_worker(spi_drv->kwriter);
	err_kwriter:
		destroy_workqueue(spi_drv->workq);
	err_workq:
		for (i = 0; i < MAX_DEV; i++) {
			device_destroy(spi_drv->chrdev.spi_cnss_class, MKDEV(spi_cnss_cdev_major, i));
			cdev_del(&spi_drv->chrdev.c_dev[i]);
		}
		class_destroy(spi_drv->chrdev.spi_cnss_class);
		unregister_chrdev_region(MKDEV(spi_cnss_cdev_major, 0), MINORMASK);
	probe_err:
		SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError probe failed with err = %d\n", __func__, ret);
		return ret;
}

static void spi_cnss_remove(struct spi_device *spi)
{
	struct spi_cnss_priv *spi_drv;
	int i;

	spi_drv = spi_get_drvdata(spi);
	pr_err("%s: unregistering SMC and Q6 SSR notifier\n", __func__);
	if ((spi_drv->ssr_handle != NULL) && (spi_drv->ssr_nb.notifier_call != NULL)) {
		qcom_unregister_ssr_notifier(spi_drv->ssr_handle, &spi_drv->ssr_nb);
		spi_drv->ssr_handle = NULL;
		spi_drv->ssr_nb.notifier_call = NULL;
	}

	if ((spi_smc_bt_uwb_notif != NULL) && (spi_smc_bt_uwb_event_nb.notifier_call != NULL)) {
		smc_unregister_for_smc_event(spi_smc_bt_uwb_notif, &spi_smc_bt_uwb_event_nb);
		spi_smc_bt_uwb_notif = NULL;
		spi_smc_bt_uwb_event_nb.notifier_call = NULL;
	}

	SPI_CNSS_DBG(spi_drv, "%s PID =%d\n", __func__, current->pid);
#ifdef CONFIG_SLEEP
	pm_runtime_disable(spi_drv->dev);
#endif
	destroy_workqueue(spi_drv->bh_work_wq);
#ifdef CONFIG_AGGRESSIVE_SLEEP
	destroy_workqueue(spi_drv->sleep_wq);
#endif
	kthread_destroy_worker(spi_drv->kwriter);
	kthread_destroy_worker(spi_drv->kreader);
	// Drain the active user FIFO
	for (i = 0; i < MAX_DEV; i++)
        spi_cnss_drain_user_fifo(spi_drv, &spi_drv->user[i]);
	for (i = 0; i < MAX_DEV; i++) {
		device_destroy(spi_drv->chrdev.spi_cnss_class, MKDEV(spi_cnss_cdev_major, i));
		cdev_del(&spi_drv->chrdev.c_dev[i]);
	}
	class_destroy(spi_drv->chrdev.spi_cnss_class);
	unregister_chrdev_region(MKDEV(spi_cnss_cdev_major, 0), MINORMASK);
	destroy_workqueue(spi_drv->workq);
	cancel_work_sync(&spi_drv->wq_access_voting); // Stop any in-flight access_req work and purge the skb queue.
	skb_queue_purge(&spi_drv->rxq); // Purge calls kfree_skb() on every remaining sk_buff in the queue
	// Reinitialize completion objects for clean state
	reinit_completion(&spi_smc_evt_bt_uwb_powered_up);
	reinit_completion(&spi_smc_evt_bt_uwb_powered_down);
	reinit_completion(&spi_smc_evt_powered_up);
	atomic_set(&smc_ssr_in_progress, 0);
	ipc_log_context_destroy(spi_drv->ipc); // Frees the memory and resources associated with a logging context.
	devm_kfree(&spi->dev, spi_drv);
	spi_set_drvdata(spi, NULL);
}

static void spi_cnss_shutdown(struct spi_device *spi)
{
	spi_cnss_remove(spi);
	pr_err("%s PID =%d\n", __func__, current->pid);
}
#ifdef CONFIG_SLEEP
static bool spi_cnss_client_sleep(struct spi_cnss_priv *spi_drv)
{
	bool status = false;

	if (!atomic_read(&spi_drv->read_pending) && atomic_read(&spi_drv->client.CBUF_LEN) == 0 && !atomic_read(&spi_drv->write_pending)
		&& atomic_read(&spi_drv->client_state) == AWAKE && !gpio_get_value(spi_drv->gpio)
		&& !atomic_read(&spi_drv->context_read_pending) && atomic_read(&spi_drv->client_state) != RESET) {
		status = true;
	}
	SPI_CNSS_DBG(spi_drv,"%s status:%d\n",__func__, status);
	return status;
}
#endif
static int spi_cnss_runtime_suspend(struct device *dev)
{
#ifdef CONFIG_SLEEP
	int ret = 0;
	struct spi_device *spi = to_spi_device(dev);
	struct spi_cnss_priv *spi_drv;

        if (!spi) {
                pr_err("%s: spi is null\n",__func__);
                return 0;
        }
        spi_drv = spi_get_drvdata(spi);
	if (!spi_drv) {
		pr_err("%s: spi_drv is null\n",__func__);
		return 0;
	}
	SPI_CNSS_DBG(spi_drv,"%s\n",__func__);
	if (spi_cnss_client_sleep(spi_drv)) {
		SPI_CNSS_ERR(spi_drv,"%s: putting client to sleep\n",__func__);
		ret = spi_cnss_send_byte_cmd(spi_drv, SLEEP_CMD_BYTE);
		if (ret < 0) {
			SPI_CNSS_ERR(spi_drv,"%s: failed to send sleep cmd\n",__func__);
			atomic_set(&spi_drv->client_state, AWAKE);
		}
	} else if ((atomic_read(&spi_drv->client_state) == ASLEEP) || (atomic_read(&spi_drv->client_state) == RESET)) {
		SPI_CNSS_DBG(spi_drv,"%s:client asleep or getting reset\n",__func__);
		return 0;
	} else {
		SPI_CNSS_INFO(spi_drv,"%s: read/write pending or client asleep, returning busy\n",__func__);
		return -EBUSY;
	}
#endif
	SPI_CNSS_ERR(spi_drv, "%s PID=%d\n", __func__, current->pid);
	return 0;
}

static int spi_cnss_runtime_resume(struct device *dev)
{
        struct spi_device *spi = to_spi_device(dev);
        struct spi_cnss_priv *spi_drv;

        if (!spi) {
                pr_err("%s: spi is null\n",__func__);
                return 0;
        }
        spi_drv  = spi_get_drvdata(spi);
#ifdef CONFIG_SLEEP
	//int ret = 0;

	if (!spi_drv) {
		pr_err("%s: spi_drv is null\n",__func__);
		return 0;
	}
	if (atomic_read(&spi_drv->usr_cnt) == 0) {
		pr_err("%s: no active clients\n",__func__);
		return 0;
	}
	if (atomic_read(&spi_drv->client_state) == AWAKE) {
		SPI_CNSS_DBG(spi_drv, "%s: client already awake, no wakeup needed\n",__func__);
		return 0;
	}

	if (atomic_read(&spi_drv->client_state) == ASLEEP) {
		spi_cnss_wakeup_sequence(spi_drv);
		if (atomic_read(&spi_drv->client_state) == AWAKE) {
			SPI_CNSS_DBG(spi_drv, "%s: wakeup client success\n",__func__);
			return 0;
		}
		else {
			SPI_CNSS_ERR(spi_drv, "%s:SpiCnssError Failed to wakeup client\n",__func__);
			spi_drv->ipc_log_enable = false;
			return -1;
		}
	}
	return 0;
#endif
	SPI_CNSS_ERR(spi_drv, "%s PID=%d\n", __func__, current->pid);
	return 0;
}

static int spi_cnss_suspend(struct device *dev)
{
	int ret = 0;
#ifdef CONFIG_SLEEP
	struct spi_device *spi = to_spi_device(dev);
	struct spi_cnss_priv *spi_drv;

        if (!spi) {
                pr_err("%s: spi is null\n",__func__);
                return 0;
        }
        spi_drv  = spi_get_drvdata(spi);
	if (!spi_drv) {
		pr_err("%s: spi_drv is null\n",__func__);
		return 0;
	}

	SPI_CNSS_ERR(spi_drv, "%s\n", __func__);
	if (!pm_runtime_status_suspended(spi_drv->dev)) {
		ret = spi_cnss_runtime_suspend(dev);
		if (ret != 0)
			SPI_CNSS_ERR(spi_drv, "%s runtime suspend failed\n", __func__);
	}
	if (ret == 0 && atomic_read(&spi_drv->usr_cnt) > 0) {
		atomic_set(&spi_drv->check_resume_wait, TRUE);
		reinit_completion(&spi_drv->resume_wait);
	}
#endif
	return ret;
}

static int spi_cnss_resume(struct device *dev)
{
#ifdef CONFIG_SLEEP
	struct spi_device *spi = to_spi_device(dev);
	struct spi_cnss_priv *spi_drv;

        if (!spi) {
                pr_err("%s: spi is null\n",__func__);
                return 0;
        }
        spi_drv  = spi_get_drvdata(spi);
	if (!spi_drv) {
		pr_err("%s: spi_drv is null\n",__func__);
		return 0;
	}
	SPI_CNSS_ERR(spi_drv, "%s \n", __func__);
	if (atomic_read(&spi_drv->usr_cnt) == 0) {
		SPI_CNSS_INFO(spi_drv, "%s: no active clients\n",__func__);
		return 0;
	}
	complete(&spi_drv->resume_wait);
	return 0;
#endif
	SPI_CNSS_ERR(spi_drv, "%s PID=%d\n", __func__, current->pid);
	return 0;
}

static const struct dev_pm_ops spi_cnss_pm = {
	SET_RUNTIME_PM_OPS(spi_cnss_runtime_suspend,
			   spi_cnss_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(spi_cnss_suspend,
				spi_cnss_resume)
};
static const struct of_device_id spi_cnss_of_match[] = {
	{.compatible = "qcom,spi-cnss", },
	{}
};
static struct spi_driver spi_cnss_driver = {
	.driver = {
			.name = "spi-cnss",
			.of_match_table = spi_cnss_of_match,
			.pm = &spi_cnss_pm,
	},
	.probe = spi_cnss_probe,
	.remove = spi_cnss_remove,
	.shutdown =  spi_cnss_shutdown,
};

/**
 * spi_smc_state_event_cb(): callback function is called by smc_client_driver
 */
static int spi_smc_state_event_cb(struct notifier_block *this, unsigned long event, void *data)
{
	pr_err("%s, Entry\n", __func__);
	switch (event)
	{
	case QCOM_SMC_BEFORE_POWERUP:
		pr_err("%s, SMC about to start (prepare stage)\n", __func__);
		break;
	case QCOM_SMC_AFTER_POWERUP:
		atomic_set(&smc_ssr_in_progress, 0);
		pr_err("%s, SMC is running (start stage)\n", __func__);
		complete(&spi_smc_evt_powered_up);
		break;
	case QCOM_SMC_RAM_DUMP: {
		pr_err("%s, SMC RAM dump available\n", __func__);
		break;
		}

	case QCOM_SMC_BEFORE_SHUTDOWN:
		reinit_completion(&spi_smc_evt_powered_up);
		atomic_set(&smc_ssr_in_progress, 1);
		send_signal_to_subsystem(BLUETOOTH_SUB, (SIGIO_SMC_NOTIFICATION_SIGNAL | SIGIO_SMC_SSR_ON));
		send_signal_to_subsystem(UWB_SUB, (SIGIO_SMC_NOTIFICATION_SIGNAL | SIGIO_SMC_SSR_ON));
		pr_err("%s, SMC crashed or shutting down (stop stage)\n", __func__);
		break;
	case QCOM_SMC_AFTER_SHUTDOWN:
		pr_err("%s, SMC is down (unprepare stage)\n", __func__);
		break;
	default:
		pr_err("%s, Invalid event : %lu\n", __func__, event);
		break;
	}
		return NOTIFY_DONE;
	}

static void spi_them_smc_register(void)
{
	int ret = 0;

	spi_smc_them_nb.notifier_call = spi_smc_state_event_cb;

	init_completion(&spi_smc_evt_powered_up);

	/* Register for SMC themisto events */
	spi_smc_them_notif = smc_register_for_smc_event(SMC_STATE_EVENT,
						    &spi_smc_them_nb);
	if (IS_ERR_OR_NULL(spi_smc_them_notif)) {
		ret = PTR_ERR(spi_smc_them_notif);
		pr_err("Failed to register smc notifier, err = %d\n", ret);
	}
}

static void spi_them_smc_unregister(void)
{
	if (spi_smc_them_notif) {
		smc_unregister_for_smc_event(spi_smc_them_notif, &spi_smc_them_nb);
		spi_smc_them_nb.notifier_call = NULL;
		spi_smc_them_notif = NULL;
	}
}

static int __init my_spi_init(void)
{
	int ret;

	ret = spi_register_driver(&spi_cnss_driver);
	if (ret) {
		pr_err("spi_register_driver failed: %d\n", ret);
		return ret;
	}
	spi_them_smc_register();
	return 0;
}

static void __exit my_spi_exit(void)
{
	spi_them_smc_unregister();
	spi_unregister_driver(&spi_cnss_driver);
}

module_init(my_spi_init);
module_exit(my_spi_exit);
MODULE_DESCRIPTION("spi cnss driver");
MODULE_LICENSE("GPL v2");
