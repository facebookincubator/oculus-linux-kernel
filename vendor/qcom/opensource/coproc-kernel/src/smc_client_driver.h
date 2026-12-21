/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef SMC_CLIENT_DRIVER_H
#define SMC_CLIENT_DRIVER_H

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/kfifo.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/devinfo.h>
#include <linux/pinctrl/machine.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/soc/qcom/qcom_aoss.h>
#include "smc_uclient_driver.h"
#include "smc_minidump.h"

#define NUM_GPIOS			4
#define NUM_REGS			7
#define INVALID_GPIO		-1
#define SMC_INTF_N_FILES	2
#define KBUFFER_SIZE 10

/* LDO Voltages and current Load - as per vienna-regulator.dtsi */

// VDD_1p8_AON
#define SMC_L13_MIN_UV	1800000
#define SMC_L13_MAX_UV	2000000
#define SMC_L13_LOAD_UA 300000
#define SMC_L13_RET_UV	1800000

// VDD_2G_PA
#define SMC_L18_MIN_UV	1800000
#define SMC_L18_MAX_UV	2000000
#define SMC_L18_LOAD_UA 1200000
#define SMC_L18_RET_UV	1800000

// VDD_1P25_RFA
#define SMC_L27_MIN_UV	1250000
#define SMC_L27_MAX_UV	2000000
#define SMC_L27_LOAD_UA 1200000
#define SMC_L27_RET_UV	1250000

// VDD_Px_1p2
#define SMC_L29_MIN_UV	1200000
#define SMC_L29_MAX_UV	1900000
#define SMC_L29_LOAD_UA 300000
#define SMC_L29_RET_UV	1200000

// S1 (SWITCH_HV)
#define SMC_S1_MIN_UV	320000
#define SMC_S1_MAX_UV	1904000
#define SMC_S1_LOAD_UA	6000000
#define SMC_S1_RET_UV	1816000

// S7 (PMU_IN)
#define SMC_S7_MIN_UV	850000
#define SMC_S7_MAX_UV	960000
#define SMC_S7_LOAD_UA	6000000
#define SMC_S7_RET_UV	516000

// S11 (VDD_12_RFA)
#define SMC_S11_MIN_UV	510000
#define SMC_S11_MAX_UV	1372000
#define SMC_S11_LOAD_UA 6000000
#define SMC_S11_RET_UV	1216000

#define QMP_MSG_MAX_LEN   64
#define QMP_MSG_FMT       "{class: wlan_pdc, ss: rf, res: s7a.v, upval: %u}"

#define EVENT_SIZE 2
#define FIFO_SIZE 32
extern struct device *dev_ret;
extern struct smc_notif_info *smc_handle;
extern char dev_kbuf[KBUFFER_SIZE];

struct smc_clk_data {
	struct clk *clk;  /* clock regulator handle */
	const char *name; /* clock name */
	bool rf_clk_is_enabled;  /* is this rf_clock enabled? */
	bool slp_clk_is_enabled;  /* is this slp_clock enabled? */
};

struct qcom_smc {
	struct device *dev;
	struct class *class;
	unsigned int smc_gpios[NUM_GPIOS];
	unsigned int smc_regs[NUM_REGS];
	int status_irq;
	struct work_struct smc_up_notify_workq;
	struct work_struct smc_down_notify_workq;
	struct delayed_work smc_up_timeout_dwork;
	struct workqueue_struct *smc_wq;
	bool is_smc_ssr;
	atomic_t recovery;
	atomic_t client_recovery;
	atomic_t coredump;
	atomic_t smc_state;
	atomic_t smc_up_retries;
	atomic_t irq_masked;
	uint32_t g_cpr_ol_voltage;
	struct regulator *SWITCH_HV;
	struct regulator *VDD_12_RFA;
	struct regulator *VDD_1P25_RFA;
	struct regulator *VDD_Px_1p2;
	struct regulator *VDD_2G_PA;
	struct regulator *VDD_1p8_AON;
	struct regulator *PMU_IN;
	struct smc_clk_data *rf_clk_2, *slp_clk_2;
	struct nvmem_cell *nvmem_cell;
	/* bt_xo_cal config*/
	struct nvmem_cell *nvmem_cell_bt_xo_cal;
	struct regulator *wcal_pbs;

	struct qmp *aoss_qmp; /* Handle for AOP communication */
};

struct smc_notif_info {
	enum smc_event_group_type event_group;
	struct srcu_notifier_head smc_notif_rcvr_list;
	struct list_head list;
};

enum smc_gpio_index {
	SMC2AP,
	AP2SMC,
	PGOOD,
	RESETB,
};

/*
 * enum smc_reg_index - Logical indices for SMC-managed regulators.
 * Use these indices to reference regulators in the regulator_info array,
 * state tracking, and all power management operations.
 */
enum smc_reg_index {
	SMC_L13,
	SMC_L18,
	SMC_L27,
	SMC_L29,
	SMC_S1,
	SMC_S7,
	SMC_S11,
	SMC_REG_MAX
};

/*
 * struct regulator_config - Configuration parameters for each SMC-managed regulator.
 * @name:         Human-readable regulator name (matches hardware label)
 * @min_uV:       Minimum voltage (microvolts) to set on enable
 * @max_uV:       Maximum voltage (microvolts) to set on enable
 * @load_uA:      Load current (microamps) to set on enable
 * @retention_uV: Retention voltage (microvolts) to set before disable (if supported)
 * @flags:        Reserved for future features (e.g., always-on, special handling)
 */

struct regulator_config {
	const char *name;
	int min_uV;
	int max_uV;
	int load_uA;
	int retention_uV;
	int flags;
};

/*
 * regulator_info[] - Table of regulator configuration for all SMC-managed rails.
 * Indexed by smc_reg_index enum. Used for voltage, load, and retention settings.
 */
extern const struct regulator_config regulator_info[SMC_REG_MAX];

/*API to register to receive events and notification received by vienna from SMC */
void *smc_register_for_smc_event(enum smc_event_group_type event, struct notifier_block *nb);

/* API to unregister to receive events and notification received by vienna from SMC*/
int smc_unregister_for_smc_event(void *smc_handle, struct notifier_block *nb);

/* Asynchronus call to trigger enable/disable QCC subsys*/
int smc_enable_subsys(enum qcc_subsys_type subsys);
int smc_disable_subsys(enum qcc_subsys_type subsys);
int smc_smc_subsys_induce_bug(enum qcc_subsys_type subsys);

/**
 * get_smc_state - Read SMC state from atomic variable
 *
 * Returns: 1 if SMC state is "running", 0 otherwise or on error
 */
int get_smc_state(void);
int get_smc_version_info(SmcVersionInfo_t *SmcVersion);

/* Synchronus call*/
int smc_time_sync(void);

int reset_smc_subsystem(void);

int smc_recovery_api_for_client(void);

#endif /* SMC_CLIENT_DRIVER_H */
