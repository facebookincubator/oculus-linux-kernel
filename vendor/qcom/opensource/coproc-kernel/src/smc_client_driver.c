/* SPDX-License-Identifier: GPL-2.0-only */
/*
* Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
*/

#define pr_fmt(msg) "smc-client-dev:" msg
#include "smc_client_driver.h"
#define SMC_CLIENT "smc_client_dev"
#define SMC_UP_TIMEOUT_MS 10000
#define SMC_UP_MAX_RETRIES 3

static LIST_HEAD(smc_notify_list);
static DEFINE_SPINLOCK(notif_lock);
static DEFINE_MUTEX(notif_add_lock);
static DEFINE_MUTEX(smc_notifier_lock);
static DECLARE_WAIT_QUEUE_HEAD(mywait);
static DEFINE_KFIFO(event_fifo, char, FIFO_SIZE);
static DEFINE_MUTEX(kbuf_lock);

static struct cdev smc_cdev;
static struct class *smc_class;
struct device *dev_ret;
static dev_t smc_dev;
static struct platform_device *smc_pdev;
struct smc_notif_info *smc_handle;

char dev_kbuf[KBUFFER_SIZE] = {0};

static SmcVersionInfo_t smc_version_info_cache;
static bool smc_version_info_valid = false;

struct qcom_smc *qcom_smc_dev = NULL;

const struct regulator_config regulator_info[SMC_REG_MAX] = {
    [SMC_L13] = { "L13", SMC_L13_MIN_UV, SMC_L13_MAX_UV, SMC_L13_LOAD_UA, SMC_L13_RET_UV, 0 },
    [SMC_L18] = { "L18", SMC_L18_MIN_UV, SMC_L18_MAX_UV, SMC_L18_LOAD_UA, SMC_L18_RET_UV, 0 },
    [SMC_L27] = { "L27", SMC_L27_MIN_UV, SMC_L27_MAX_UV, SMC_L27_LOAD_UA, SMC_L27_RET_UV, 0 },
    [SMC_L29] = { "L29", SMC_L29_MIN_UV, SMC_L29_MAX_UV, SMC_L29_LOAD_UA, SMC_L29_RET_UV, 0 },
    [SMC_S1]  = { "S1",  SMC_S1_MIN_UV,  SMC_S1_MAX_UV,  SMC_S1_LOAD_UA,  SMC_S1_RET_UV,  0 },
    [SMC_S7]  = { "S7",  SMC_S7_MIN_UV,  SMC_S7_MAX_UV,  SMC_S7_LOAD_UA,  SMC_S7_RET_UV,  0 },
    [SMC_S11] = { "S11", SMC_S11_MIN_UV, SMC_S11_MAX_UV, SMC_S11_LOAD_UA, SMC_S11_RET_UV, 0 }
};

const struct md_ss_region smc_md_ss_regions[NUM_OF_REGIONS_COUNT] =
{
  {
    /* SMC_SMC*/
      "SMC_SMC",
      0,
      MD_REGION_VALID,
      0xB81C0000,
      0x20000,
  },
  {
    /* SMC_TME*/
      "SMC_TME",
      1,
      MD_REGION_VALID,
      0xB81E0000,
      0x8000,
  },
  {
    /* SMC_PERI*/
      "SMC_PERI",
      2,
      MD_REGION_VALID,
      0xB81E8000,
      0x200,
  },
  {
    /* SMC_BT*/
      "SMC_BT",
      3,
      MD_REGION_VALID,
      0xB81E8200,
      0x200,
  },
  {
    /* SMC_UWB*/
      "SMC_UWB",
      4,
      MD_REGION_VALID,
      0xB81E8400,
      0x200,
  },
  {
    /* SMC_WLAN_PBL*/
      "SMC_WLAN_PBL",
      5,
      MD_REGION_VALID,
      0xB81E8600,
      0x100,
  },
  {
    /* SMC_WLAN_MM*/
      "SMC_WLAN_MM",
      6,
      MD_REGION_VALID,
      0xB81E8700,
      0x300,
  },
};

static void smc_up_timeout_work(struct work_struct *work);
static int smc_notify_aop_voltage(uint32_t cpr_ol_vol);

static inline int is_smc_device_ready(void)
{
	if(!qcom_smc_dev) {
		pr_err("SMC device not initialized, operation aborted\n");
		return -ENODEV;
	}
	return 0;
}

static int smc_char_open(struct inode *inode, struct file *file)
{
	if (is_smc_device_ready()) return -ENODEV;
	return 0;
}

ssize_t smc_char_read(struct file *filp, char __user *ubuff, size_t count, loff_t *offset)
{
	char event[EVENT_SIZE] = {0};
	int ret = 0;

	if (!ubuff || !offset)
		return -EINVAL;

	if (is_smc_device_ready())
		return -ENODEV;

	if (count < EVENT_SIZE)
		return -EINVAL;

	mutex_lock(&kbuf_lock);
	if (kfifo_len(&event_fifo) >= EVENT_SIZE) {
		ret = kfifo_out(&event_fifo, event, EVENT_SIZE);
		if (ret != EVENT_SIZE) {
			pr_err("SMC: not enough data in FIFO\n");
			mutex_unlock(&kbuf_lock);
			return -EAGAIN;
		}
		mutex_unlock(&kbuf_lock);
		if (copy_to_user(ubuff, event, EVENT_SIZE)) {
			pr_err("copy_to_user failed\n");
			return -EFAULT;
		}
		pr_debug("Sent %d bytes to user\n", EVENT_SIZE);
		return EVENT_SIZE;
	} else {
		mutex_unlock(&kbuf_lock);
		return 0; // No event available
	}
}

static int dt_parse_clk_info(struct device *dev,struct smc_clk_data **clk_data, int index)
{
	int ret = -EPROBE_DEFER;
	struct smc_clk_data *clk = NULL;
	struct device_node *np = dev->of_node;
	*clk_data = NULL;

	if (of_parse_phandle(np, "clocks", 0)) {
		clk = devm_kzalloc(dev, sizeof(*clk), GFP_KERNEL);
		if (!clk) {
			ret = -ENOMEM;
			pr_err("%s: Failed to allocate memory for clk", __func__);
			goto err;
		}
		/* Allocated 20 bytes size buffer for clock name string */
		clk->name = devm_kzalloc(dev, 20, GFP_KERNEL);
		if (!clk->name) {
			ret = -ENOMEM;
			pr_err("%s: Failed to allocate memory for clock name", __func__);
			goto err_free_clk;
		}
		/* Parse clock name from node */
		ret = of_property_read_string_index(np, "clock-names", index, (const char **)&(clk->name));
		if (ret < 0) {
			pr_err("%s: reading \"clock-names\" failed", __func__);
			goto err_free_name;
		}
		pr_debug("%s: Clock name parsed: %s", __func__, clk->name);

		clk->clk = devm_clk_get(dev, clk->name);
		if (IS_ERR(clk->clk)) {
			ret = PTR_ERR(clk->clk);
			pr_err("%s: failed to get %s, ret (%d)", __func__, clk->name, ret);
			clk->clk = NULL;
			goto err_free_name;
		}
		*clk_data = clk;
	} else {
		pr_err("%s: clocks is not provided in device tree", __func__);
		return ret;
	}
	return 0;
	err_free_name:
		devm_kfree(dev, clk->name);
	err_free_clk:
		devm_kfree(dev, clk);
	err:
		return ret;
}
static int rf_clk_enable(struct smc_clk_data *clk)
{
	int rc = 0;
	pr_debug("%s: %s", __func__, clk->name);
	/*check if rf_clk is enalbed already*/
	if (clk->rf_clk_is_enabled) {
		pr_err("%s: %s already enabled\n", __func__, clk->name);
		return 0;
	}
	/* Get the clock handle for vreg */
	if (!clk->clk) {
		pr_err("%s: error - node",
				__func__);
		return -EINVAL;
	}
	rc = clk_prepare_enable(clk->clk);
	if (rc) {
		pr_err("%s: failed to enable %s, rc(%d)",
						__func__, clk->name, rc);
			return rc;
	}
	clk->rf_clk_is_enabled = true;
	return rc;
}
static int slp_clk_enable(struct smc_clk_data *clk)
{
	int rc = 0;
	pr_debug("%s: %s", __func__, clk->name);
	/*check if slp_clk is enalbed already*/
	if (clk->slp_clk_is_enabled) {
		pr_err("%s: %s already enabled\n", __func__, clk->name);
		return 0;
	}
	/* Get the clock handle for vreg */
	if (!clk->clk) {
		pr_err("%s: error - node:",
				__func__);
		return -EINVAL;
	}
	rc = clk_prepare_enable(clk->clk);
	if (rc) {
		pr_err("%s: failed to enable %s, rc(%d)",
						__func__, clk->name, rc);
			return rc;
	}
	clk->slp_clk_is_enabled = true;
	return rc;
}

static int rf_clk_disable(struct smc_clk_data *clk)
{
	int rc = 0;
	pr_debug("%s: %s", __func__, clk->name);
	/*check if rf_clk is disabled already*/
	if (!clk->rf_clk_is_enabled) {
		pr_err("%s: %s already disabled\n", __func__, clk->name);
		return 0;
	}
	/* Get the clock handle for vreg */
	if (!clk->clk ) {
		pr_err("%s: error - node",
				__func__);
		return -EINVAL;
	}
	clk_disable_unprepare(clk->clk);
	clk->rf_clk_is_enabled = false;
	return rc;
}

/**
 * smc_enable_regulator - Configure and enable a regulator using its config index.
 * @reg: Regulator handle
 * @reg_id: Index into regulator_info array
 * Returns 0 on success or negative error code.
 */

int smc_enable_regulator(struct regulator *reg, int reg_id)
{
	const struct regulator_config *cfg = NULL;
	int ret = 0;

	if (!reg) {
		pr_err("Regulator handle is NULL for id %d\n", reg_id);
		return -EINVAL;
	}

	if (qcom_smc_dev->smc_regs[reg_id]) {
		pr_debug("%s Already enabled regulator for id: %d", __func__, reg_id);
		return 0;
	}

	cfg = &regulator_info[reg_id];

	ret = regulator_set_voltage(reg, cfg->min_uV, cfg->max_uV);
	if (ret) {
		pr_err("Failed to set voltage for %s: %d\n", cfg->name, ret);
		return ret;
	}

	/* Skip initial load for L18/L27 to let default init-mode(NPM) apply*/

	if (cfg->load_uA > 0) {
		if (reg_id != SMC_L18 && reg_id != SMC_L27) {
			ret = regulator_set_load(reg, cfg->load_uA);
			if (ret)
				pr_err("Failed to set load for %s: %d\n", cfg->name, ret);
		} else {
			pr_err("%s skip intial load vote for %s to retain NPM mode", __func__, cfg->name);
		}
	}

	ret = regulator_enable(reg);
	if (ret) {
		pr_err("Failed to enable %s: %d\n", cfg->name, ret);
		return ret;
	}

	qcom_smc_dev->smc_regs[reg_id] = 1; // Mark as enabled
	pr_info("%s Enabled %s regulator", __func__, cfg->name);

	return 0;
}

/**
 * smc_disable_regulator - Set retention voltage (if any) and disable a regulator.
 * @reg: Regulator handle
 * @reg_id: Index into regulator_info array
 * Returns 0 on success or negative error code.
 */

int smc_disable_regulator(struct regulator *reg, int reg_id)
{
	const struct regulator_config *cfg = NULL;
	int ret = 0;

	if (!reg) {
		pr_err("Regulator handle is NULL for id %d\n", reg_id);
		return -EINVAL;
	}
	if (!qcom_smc_dev->smc_regs[reg_id]) {
		pr_debug("%s Already disabled regulator for id %d", __func__, reg_id);
		return 0;
	}

	cfg = &regulator_info[reg_id];

	/* Keep NPM/HPM mode for L18/L27 by not clearing the load vote.
	 * Other regulators continue to clear load to 0 (LPM) during disable.
	 */
	if (cfg->load_uA > 0) {
		if (reg_id != SMC_L18 && reg_id != SMC_L27) {
			ret = regulator_set_load(reg, 0);
			if (ret)
				pr_err("Failed to remove load for %s: %d\n", cfg->name, ret);
		} else {
			pr_err("%s Keeping load vote for %s to retain NPM mode", __func__, cfg->name);
		}
	}

	/* Set retention and Max voltage if specified */
	if (cfg->retention_uV > 0) {
		if (reg_id == SMC_S7 && qcom_smc_dev->g_cpr_ol_voltage > 0) {
			uint32_t max = qcom_smc_dev->g_cpr_ol_voltage;
			ret = regulator_set_voltage(reg, cfg->retention_uV, max);
			pr_err("Set S7 Max voltage to [%d --> %d] uV (CPR_OL=max) for %s: ret=%d\n",
				cfg->max_uV, max, cfg->name, ret);
			/* Notify AOP about the max voltage change for S7 */
			smc_notify_aop_voltage(qcom_smc_dev->g_cpr_ol_voltage);
		} else {
			ret = regulator_set_voltage(reg, cfg->retention_uV, cfg->max_uV);
		}
		if (ret)
			pr_err("Failed to set retention voltage for %s: %d\n", cfg->name, ret);
	}

	ret = regulator_disable(reg);
	if (ret) {
		pr_err("Failed to disable %s: %d\n", cfg->name, ret);
		return ret;
	}

	qcom_smc_dev->smc_regs[reg_id] = 0; // Mark as disabled
	pr_info("%s Disabled %s regulator", __func__, cfg->name);

	return 0;
}

static void smc_unmask_status_irq(void)
{
	if (atomic_cmpxchg(&qcom_smc_dev->irq_masked, 1, 0) == 1) {
		enable_irq(qcom_smc_dev->status_irq);
		pr_err("SMC2AP irq unmasked\n");
	}
}

/**
 * setup_smc_power_vote - Enable SMC power rails, clocks, and GPIOs in required sequence.
 * Returns 0 on success or negative error code.
 */
int setup_smc_power_vote(void)
{
	int ret = 0;

	if (is_smc_device_ready())
		return -ENODEV;

	/* Fresh bringup attempt: clear state + (re)arm the timeout after RESETB */
	atomic_set(&qcom_smc_dev->smc_state, 0);
	cancel_delayed_work_sync(&qcom_smc_dev->smc_up_timeout_dwork);

	// Enable sleep clock
	if (qcom_smc_dev->slp_clk_2) {
		ret = slp_clk_enable(qcom_smc_dev->slp_clk_2);
		if (ret) {
			pr_err("%s: Failed to enable SLP clock 2: %d\n", __func__, ret);
			return ret;
		}
	}

	// Enable regulators to bringup the co-processor SMC
	ret = smc_enable_regulator(qcom_smc_dev->VDD_12_RFA, SMC_S11);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->VDD_1P25_RFA, SMC_L27);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->SWITCH_HV, SMC_S1);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->PMU_IN, SMC_S7);
	if (ret) return ret;

	// Toggle PGOOD GPIO
	gpio_set_value(qcom_smc_dev->smc_gpios[PGOOD], 0);
	msleep(5);
	gpio_set_value(qcom_smc_dev->smc_gpios[PGOOD], 1);
	pr_info("%s: PGOOD signal set to high\n", __func__);
	msleep(10);

	// Continue enabling regulators
	ret = smc_enable_regulator(qcom_smc_dev->VDD_2G_PA, SMC_L18);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->VDD_Px_1p2, SMC_L29);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->VDD_1p8_AON, SMC_L13);
	if (ret) return ret;

	// Enable RF clock
	if (qcom_smc_dev->rf_clk_2) {
		ret = rf_clk_enable(qcom_smc_dev->rf_clk_2);
		if (ret) {
			pr_err("%s: Failed to enable RF clock 2: %d\n", __func__, ret);
			return ret;
		}
	}

	// Toggle RESETB GPIO
	gpio_set_value(qcom_smc_dev->smc_gpios[RESETB], 0);
	msleep(5);
	smc_unmask_status_irq();
	gpio_set_value(qcom_smc_dev->smc_gpios[RESETB], 1);
	pr_info("%s: RESETB signal set to high\n", __func__);

	/*
	 * Debug aid: if we don't observe the expected SMC2AP 0->1 interrupt
	 * (smc_up_notify_work) within time of releasing RESETB, force a BUG
	 * to capture state in automated runs.
	 */
	ret = schedule_delayed_work(&qcom_smc_dev->smc_up_timeout_dwork, msecs_to_jiffies(SMC_UP_TIMEOUT_MS));
	pr_err("smc_up_timeout_dwork on Boot path: %s\n", ret ? "scheduled" : "already pending");
	msleep(10);

	return 0;
}

/**
 * setup_smc_power_unvote - Disable SMC power rails and clocks in required sequence.
 * Returns 0 on success or negative error code.
 */
int setup_smc_power_unvote(void)
{
	int ret = 0;

	if (is_smc_device_ready())
		return -ENODEV;

	smc_disable_regulator(qcom_smc_dev->VDD_1p8_AON, SMC_L13);
	smc_disable_regulator(qcom_smc_dev->VDD_2G_PA, SMC_L18);
	smc_disable_regulator(qcom_smc_dev->VDD_Px_1p2, SMC_L29);

	// Disable RF clock
	if (qcom_smc_dev->rf_clk_2) {
		ret = rf_clk_disable(qcom_smc_dev->rf_clk_2);
		if (ret) {
			pr_err("%s: Failed to disable RF_CLK_2: %d\n", __func__, ret);
			return ret;
		}
	}

	smc_disable_regulator(qcom_smc_dev->VDD_1P25_RFA, SMC_L27);
	smc_disable_regulator(qcom_smc_dev->VDD_12_RFA, SMC_S11);
	smc_disable_regulator(qcom_smc_dev->SWITCH_HV, SMC_S1);
	smc_disable_regulator(qcom_smc_dev->PMU_IN, SMC_S7);

	return ret;
}

int smc_prepare_fmd_entry(void)
{
	int ret = 0;
	pr_info("%s\n", __func__);
	if (is_smc_device_ready())
		return -ENODEV;

	// Enable sleep clock
	if (qcom_smc_dev->slp_clk_2) {
		ret = slp_clk_enable(qcom_smc_dev->slp_clk_2);
		if (ret) {
			pr_err("%s: Failed to enable SLP clock 2: %d\n", __func__, ret);
			return ret;
		}
	}

	// Enable regulators
	ret = smc_enable_regulator(qcom_smc_dev->VDD_12_RFA, SMC_S11);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->VDD_1P25_RFA, SMC_L27);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->SWITCH_HV, SMC_S1);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->PMU_IN, SMC_S7);
	if (ret) return ret;

	ret = smc_enable_regulator(qcom_smc_dev->VDD_2G_PA, SMC_L18);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->VDD_Px_1p2, SMC_L29);
	if (ret) return ret;
	ret = smc_enable_regulator(qcom_smc_dev->VDD_1p8_AON, SMC_L13);
	if (ret) return ret;

	// Enable RF clock
	if (qcom_smc_dev->rf_clk_2) {
		ret = rf_clk_enable(qcom_smc_dev->rf_clk_2);
		if (ret) {
			pr_err("%s: Failed to enable RF clock 2: %d\n", __func__, ret);
			return ret;
		}
	}

	return ret;
}

int smc_enter_fmd(void)
{
	int ret = 0;
	unsigned char sdam_bit = 1;

	ret = nvmem_cell_write(qcom_smc_dev->nvmem_cell, &sdam_bit, sizeof(sdam_bit));
	if (ret < 0) {
		pr_err("%s: SDAM BIT of FMD Write Failed %d\n", __func__, ret);
		return ret;
	}
	pr_info("%s:  SDAM BIT of FMD Write Success %d\n", __func__, ret);

	u8 *buf;
	size_t len;

	buf = nvmem_cell_read(qcom_smc_dev->nvmem_cell, &len);
	if (IS_ERR(buf)) {
		dev_err(qcom_smc_dev->dev, "Failed to read fmd_set: %ld\n", PTR_ERR(buf));
	} else {
		dev_info(qcom_smc_dev->dev, "fmd_set : %u\n", buf[0]);
		pr_info("%s: Read SDAM BIT of FMD : %d\n", __func__, buf[0]);
		kfree(buf);
	}

	return 0;
}

static int smc_bt_xo_cal_parse_nvmem_cells(struct platform_device *pdev,struct qcom_smc *smcdata)
{
	struct device *devi = &pdev->dev;
	int ret = 0;

	smcdata->nvmem_cell_bt_xo_cal = devm_nvmem_cell_get(devi, "xo_calib_data");

	if (IS_ERR(smcdata->nvmem_cell_bt_xo_cal)) {
		ret = PTR_ERR(smcdata->nvmem_cell_bt_xo_cal);
		pr_err("%s: Failed to get xo_calib_data nvmem-cells %d\n", __func__, ret);
	}
	pr_debug("%s: Got xo_calib_data nvmem-cells %d\n", __func__, ret);

	smcdata->wcal_pbs = devm_regulator_get_optional(devi, "wcal-pbs");

	if (IS_ERR(smcdata->wcal_pbs)) {
		ret = PTR_ERR(smcdata->wcal_pbs);
		pr_err("%s: Failed to get xo_calib_data wcal_pbs %d\n", __func__, ret);
	}

	pr_debug("%s: Got xo_calib_data nvmem-cells & wcal-pbs %d\n", __func__, ret);


	if (ret >= 0) {
		u8 *buf;
		size_t len;

		dev_info(&pdev->dev, "Got xo_calib_data nvmem_cell\n");
		buf = nvmem_cell_read(smcdata->nvmem_cell_bt_xo_cal, &len);
		if (IS_ERR(buf)) {
			dev_err(&pdev->dev, "Failed to read xo_calib_data: %ld\n",
				PTR_ERR(buf));
		} else {
			dev_info(&pdev->dev, "xo_calib_data: %u\n", buf[0]);
			kfree(buf);
		}
	}
	return ret;
}

int send_bt_xo_cal_to_pmic(struct smc_ui_data *ui_obj_msg)
{
	int ret = 0;
	int xo_cal_data_size = 1;
	char* xo_cal_data = (char*)kzalloc(xo_cal_data_size, GFP_KERNEL);

	if (copy_from_user(xo_cal_data, ui_obj_msg->buffer, xo_cal_data_size)) {
		pr_err("Failed to copy version info from user\n");
		return -EFAULT;
	}
	ret = nvmem_cell_write(qcom_smc_dev->nvmem_cell_bt_xo_cal, xo_cal_data, 1);
	if (ret < 0) {
		pr_err("%s: xo_calib_data Write Failed %d\n", __func__, ret);
		return ret;
	}
	pr_debug("%s: xo_calib_data Write Success %d\n", __func__, ret);

	/* Enable/disable regulator to trigger PBS sequence */
	ret = regulator_enable(qcom_smc_dev->wcal_pbs);
	if (ret) {
		pr_err("Fail to enable wcal_pbs: %d\n", ret);
		return ret;
	}

	ret = regulator_disable(qcom_smc_dev->wcal_pbs);
	if (ret) {
		pr_err("Fail to disable wcal_pbs: %d\n", ret);
		return ret;
	}

	u8 *buf;
	size_t len;

	buf = nvmem_cell_read(qcom_smc_dev->nvmem_cell_bt_xo_cal, &len);
	if (IS_ERR(buf)) {
		dev_err(qcom_smc_dev->dev, "Failed to read xo_calib_data: %ld\n", PTR_ERR(buf));
	} else {
		dev_info(qcom_smc_dev->dev, "xo_calib_data : %u\n", buf[0]);
		pr_debug("%s: Read xo_calib_data : %d\n", __func__, buf[0]);
		kfree(buf);
	}

	return 0;
}

/* To Provide the srcu head for registered group */
static struct smc_notif_info *_notif_find_group(
					const enum smc_event_group_type event_group)
{
	struct smc_notif_info *smc_notify;
	unsigned long flags;

	spin_lock_irqsave(&notif_lock, flags);
	list_for_each_entry(smc_notify, &smc_notify_list, list)
		if (smc_notify->event_group == event_group) {
			spin_unlock_irqrestore(&notif_lock, flags);
			return smc_notify;
		}
	spin_unlock_irqrestore(&notif_lock, flags);
	return NULL;
}

/* To register the group with srcu notifier list */
void *smc_notif_add_group(const enum smc_event_group_type event_group)
{
	struct smc_notif_info *smc_notify = NULL;
	unsigned long flags;

	mutex_lock(&notif_add_lock);
	smc_notify = kzalloc(sizeof(struct smc_notif_info), GFP_KERNEL);
	if (!smc_notify) {
		mutex_unlock(&notif_add_lock);
		return ERR_PTR(-EINVAL);
	}
	smc_notify->event_group = event_group;
	srcu_init_notifier_head(&smc_notify->smc_notif_rcvr_list);
	INIT_LIST_HEAD(&smc_notify->list);
	spin_lock_irqsave(&notif_lock, flags);
	list_add_tail(&smc_notify->list, &smc_notify_list);
	spin_unlock_irqrestore(&notif_lock, flags);
	mutex_unlock(&notif_add_lock);
	return smc_notify;
}

/* Expose API to client to register for smc events */
void *smc_register_for_smc_event(enum smc_event_group_type event_group,
				struct notifier_block *nb)
{
	int ret = 0;
	struct smc_notif_info *smc_notify = NULL;

	mutex_lock(&smc_notifier_lock);

	smc_notify = _notif_find_group(event_group);
	if (!smc_notify) {
		/* Possible first time reference to this event group. Add it. */
		smc_notify = (struct smc_notif_info *)smc_notif_add_group(event_group);
		if (!smc_notify) {
			mutex_unlock(&smc_notifier_lock);
			return ERR_PTR(-EINVAL);
		}
	}

	ret = srcu_notifier_chain_register(&smc_notify->smc_notif_rcvr_list, nb);
	if (ret < 0) {
		mutex_unlock(&smc_notifier_lock);
		return ERR_PTR(ret);
	}

	pr_info("Registered group:%d, notifier:%p, ret=%d, task:%s\n",
			smc_notify->event_group, nb, ret, current->comm);

	mutex_unlock(&smc_notifier_lock);
	return smc_notify;
}
EXPORT_SYMBOL(smc_register_for_smc_event);

/* Expose API to client to unregister for smc events */
int smc_unregister_for_smc_event(void *smc_notif_handle,
				struct notifier_block *nb)
{
	int ret = 0;
	struct smc_notif_info *smc_notify = (struct smc_notif_info *)smc_notif_handle;

	if (!smc_notify)
		return -EINVAL;

	mutex_lock(&smc_notifier_lock);

	ret = srcu_notifier_chain_unregister(&smc_notify->smc_notif_rcvr_list, nb);
	pr_info("Un-registered group:%d, notifier:%p, ret=%d, task:%s\n",
			smc_notify->event_group, nb, ret, current->comm);

	mutex_unlock(&smc_notifier_lock);
	return ret;
}
EXPORT_SYMBOL(smc_unregister_for_smc_event);


/* To setup the kernel buffer and unblock the userspace poll*/
void setup_kbuf_and_notify_poll(enum smc_event_group_type group, char event)
{
	char buf[EVENT_SIZE] = {0};

	buf[0] = (char)group;
	buf[1] = event;

	mutex_lock(&kbuf_lock);
	if (kfifo_avail(&event_fifo) >= EVENT_SIZE) {
		kfifo_in(&event_fifo, buf, EVENT_SIZE);
		wake_up_interruptible(&mywait);
	} else {
		pr_err("SMC: Event FIFO full, dropping event\n");
	}
	mutex_unlock(&kbuf_lock);
}

int smc_control_subsys(enum qcc_subsys_type subsys, char action)
{
	enum smc_event_group_type group;
	pr_info("Enter smc_control_subsys: %d, action:%d", subsys, action);

	switch (subsys) {
	case SUBSYS_BT_UWB:
		group = QCC_BT_UWB_EVENT;
		break;
	case SUBSYS_WLAN:
		group = QCC_WLAN_EVENT;
		break;
	case SUBSYS_GNSS:
		group = QCC_GNSS_EVENT;
		break;
	default:
		pr_err("Unknown subsys type: %d", subsys);
		return -EINVAL;
	}

	setup_kbuf_and_notify_poll(group, action);
	return 0;
}

int smc_enable_subsys(enum qcc_subsys_type subsys)
{
	return smc_control_subsys(subsys, (char)ENABLE_SUBSYS);
}
EXPORT_SYMBOL(smc_enable_subsys);

int smc_disable_subsys(enum qcc_subsys_type subsys)
{
	return smc_control_subsys(subsys, (char)DISABLE_SUBSYS);
}
EXPORT_SYMBOL(smc_disable_subsys);

int smc_smc_subsys_induce_bug(enum qcc_subsys_type subsys)
{
	return smc_control_subsys(subsys, (char)TECH_IP_INDUCE_BUG);
}
EXPORT_SYMBOL(smc_smc_subsys_induce_bug);

void smc_induce_bug(void)
{
	pr_debug("induce bug on smc");
	setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)SMC_INDUCE_BUG);
}

int smc_time_sync(void) {
	pr_info("smc_time_sync");
	setup_kbuf_and_notify_poll((char)SMC_TIME_SYNC_EVENT, (char)TIME_SYNC_INIT);
	return 0;
}
EXPORT_SYMBOL(smc_time_sync);

int get_smc_state(void)
{
	if (!qcom_smc_dev) {
		pr_err("%s: SMC device not initialized, reporting offline state\n", __func__);
		return 0;
	}

	return atomic_read(&qcom_smc_dev->smc_state);
}
EXPORT_SYMBOL(get_smc_state);

int get_smc_version_info(SmcVersionInfo_t *SmcVersion)
{
	if (!smc_version_info_valid) {
		pr_err("Version info not yet available\n");
		return -ENODATA;
	}
	if (!SmcVersion) {
		pr_err("Invalid pointer passed to smc_version_info\n");
		return -EINVAL;
	}

	SmcVersion->hw_otp_info = smc_version_info_cache.hw_otp_info;

	strscpy(SmcVersion->fw_versions.smc_fw,
					smc_version_info_cache.fw_versions.smc_fw, SMC_BUILD_SIZE);
	strscpy(SmcVersion->fw_versions.smc_rampatch,
					smc_version_info_cache.fw_versions.smc_rampatch, SMC_BUILD_SIZE);
	strscpy(SmcVersion->fw_versions.bt_uwb,
					smc_version_info_cache.fw_versions.bt_uwb, BT_UWB_IMG_VER_MAX_LEN);
	strscpy(SmcVersion->fw_versions.wlan,
					smc_version_info_cache.fw_versions.wlan, WLAN_IMG_VER_MAX_LEN);

	return 0;
}
EXPORT_SYMBOL(get_smc_version_info);

static int notify_event_to_group(enum smc_event_group_type gp, uint32_t event, void *event_data)
{
	struct smc_notif_info *gn = NULL;
	int ret = 0;

	gn = _notif_find_group(gp);
	if (gn) {
		ret = srcu_notifier_call_chain(&gn->smc_notif_rcvr_list, event, event_data);
		switch (ret) {
		case NOTIFY_DONE:
			pr_debug("Notification done, no interest");
			break;
		case NOTIFY_OK:
			pr_debug("Notification processed successfully");
			break;
		case NOTIFY_BAD:
			pr_debug("Notification processing failed.");
			break;
		case NOTIFY_STOP:
			pr_debug("Notification stopped.");
			break;
		default:
			pr_err("Unexpected return value: %d", ret);
			break;
		}
	} else {
		pr_err("Requested group[%d] is not registered", gp);
	}
	return ret;
}

int smc_power_up(void)
{
	int ret = 0;

	pr_debug("Enabling SMC2AP irq");
	smc_unmask_status_irq();

	pr_debug("Setting SMC2AP_STATUS IRQ#%d wakeup capable\n", qcom_smc_dev->status_irq);
	ret = irq_set_irq_wake(qcom_smc_dev->status_irq, true);
	if (ret < 0) {
		dev_err(qcom_smc_dev->dev,
			"%s: SMC2AP_STATUS IRQ#%d set wakeup capable failed, err=%d",
			__func__, qcom_smc_dev->status_irq, ret);
		return ret;
	}

	pr_debug("Notifying SMC_BEFORE_POWERUP");
	notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_BEFORE_POWERUP, NULL);
	setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_BEFORE_POWERUP);

	ret = setup_smc_power_vote();
	if (ret)
		pr_err("%s Failed to enable the regulators\n", __func__);

	return ret;
}

int smc_shutdown(void)
{
	int ret = 0;
	enum smc_shutdown_reason reason = SMC_SHUTDOWN_GRACEFUL;

	pr_debug("Notifying SMC_BEFORE_SHUTDOWN");
	atomic_set(&qcom_smc_dev->smc_state, 0);
	notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_BEFORE_SHUTDOWN, &reason);
	setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_BEFORE_SHUTDOWN);

	pr_debug("Setting SMC2AP_STATUS IRQ#%d wakeup capable false\n", qcom_smc_dev->status_irq);
	ret = irq_set_irq_wake(qcom_smc_dev->status_irq, false);
	if (ret < 0) {
		dev_err(qcom_smc_dev->dev,
			"%s: SMC2AP_STATUS IRQ#%d set wakeup capable false failed, err=%d",
			__func__, qcom_smc_dev->status_irq, ret);
		return ret;
	}

	cancel_delayed_work_sync(&qcom_smc_dev->smc_up_timeout_dwork);

	// unregister SMC2AP irq handler
	pr_debug("Disabling SMC2AP irq");
	if (atomic_cmpxchg(&qcom_smc_dev->irq_masked, 0, 1) == 0)
		disable_irq(qcom_smc_dev->status_irq);

	// Set PGOOD signal to low
	pr_info("Setting PGOOD signal to low");
	gpio_set_value(qcom_smc_dev->smc_gpios[PGOOD], 0);
	msleep(250);
	//TODO disable rf_clk
	/*if (qcom_smc_dev->rf_clk_2) {
		ret = rf_clk_disable(qcom_smc_dev->rf_clk_2);
		if (ret) {
			pr_err("%s Failed to disable RF_CLK_2: %d", __func__, ret);
		} else {
			pr_debug("%s disabled RF_CLK_2", __func__);
		}
	}*/

	pr_debug("Notifying SMC_AFTER_SHUTDOWN");
	notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_AFTER_SHUTDOWN, &reason);
	setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_AFTER_SHUTDOWN);

	return ret;
}


/*
 * smc_ssr_powerup()
 *
 * Unified SSR bring-up sequence that:
 *  - Enables the same rails/clocks as setup_smc_power_vote() (duplicated here),
 *    but DOES NOT toggle PGOOD/RESETB inside that sequence.
 *  - Applies the PGOOD/RESETB sleep timings used by reset_smc_subsystem().
 *  - Ensures SMC_BEFORE_POWERUP is notified BEFORE releasing RESETB.
 *
 * Hardcoded delays as requested.
 */

int smc_ssr_powerup(void)
{
    int ret = 0;

    if (!qcom_smc_dev) {
        pr_err("%s: Dev Node not initialized\n", __func__);
        return -ENODEV;
    }
    gpio_set_value(qcom_smc_dev->smc_gpios[PGOOD], 0);
    gpio_set_value(qcom_smc_dev->smc_gpios[RESETB], 0);

    /*
     * On retry path, keep Themisto resources down longer before re-sequencing
     * power. HW team observed that after an earlier stuck image / abrupt drop,
     * PMU HW may still be tearing resources down during retry after image
     * download. Use the updated 2200 ms retry recipe for retries, while
     * preserving the original 250 ms delay for the initial reset sequence.
     */
    if (atomic_read(&qcom_smc_dev->smc_up_retries) > 0) {
        pr_err("%s: retry power sequence: holding SMC RESETB low for 2200 ms\n", __func__);
        msleep(2200);
    } else {
        msleep(250);
    }
    /* Sleep clock */
    if (qcom_smc_dev->slp_clk_2) {
        ret = slp_clk_enable(qcom_smc_dev->slp_clk_2);
        if (ret) {
            pr_err("%s: Failed to enable SLP clock 2: %d\n", __func__, ret);
            return ret;
        }
    }
    /* Regulators: phase 1 */
    ret = smc_enable_regulator(qcom_smc_dev->VDD_12_RFA, SMC_S11);
    if (ret) return ret;
    ret = smc_enable_regulator(qcom_smc_dev->VDD_1P25_RFA, SMC_L27);
    if (ret) return ret;
    ret = smc_enable_regulator(qcom_smc_dev->SWITCH_HV, SMC_S1);
    if (ret) return ret;
    ret = smc_enable_regulator(qcom_smc_dev->PMU_IN, SMC_S7);
    if (ret) return ret;
    /* We keep PGOOD low until we apply the reset-path timing below */
    /* Regulators: phase 2 */
    ret = smc_enable_regulator(qcom_smc_dev->VDD_2G_PA, SMC_L18);
    if (ret) return ret;
    ret = smc_enable_regulator(qcom_smc_dev->VDD_Px_1p2, SMC_L29);
    if (ret) return ret;
    ret = smc_enable_regulator(qcom_smc_dev->VDD_1p8_AON, SMC_L13);
    if (ret) return ret;
    /* RF clock */
    if (qcom_smc_dev->rf_clk_2) {
        ret = rf_clk_enable(qcom_smc_dev->rf_clk_2);
        if (ret) {
            pr_err("%s: Failed to enable RF clock 2: %d\n", __func__, ret);
            return ret;
        }
    }
    /* Bring PGOOD high and allow rails/interfaces to settle */
    gpio_set_value(qcom_smc_dev->smc_gpios[PGOOD], 1);
    pr_info("%s: PGOOD signal set to high\n", __func__);
    msleep(100);                  /* From reset_smc_subsystem */
    /* BEFORE_POWERUP notify so HAL can wake host UART and vote its clock */
    setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_BEFORE_POWERUP);
    notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_BEFORE_POWERUP, NULL);
    /* Allow UART resume time */
    msleep(50);
    smc_unmask_status_irq();
    gpio_set_value(qcom_smc_dev->smc_gpios[RESETB], 1);
    pr_info("%s: RESETB signal set to high\n", __func__);
    msleep(10);

	return 0;
}

int smc_recovery_api_for_client(void)
{
	int ret = 0, recovery_enabled = 0;

	pr_info("%s received smc recovery from client", __func__);
	if (!qcom_smc_dev) {
		pr_err("%s Dev Node not initialized, SMC reset cannot be done", __func__);
		return -ENODEV;
	}

	recovery_enabled = atomic_read(&qcom_smc_dev->recovery);
	if (!recovery_enabled) {
		pr_err("%s: recovery not enabled, triggering BUG for client request\n", __func__);
		BUG_ON(!recovery_enabled);
		return ret;
	}

	if (qcom_smc_dev->is_smc_ssr) {
		pr_info("%s smc SSR is in progress...skip client request", __func__);
		return ret;
	}

	if(atomic_read(&qcom_smc_dev->client_recovery)) {
		pr_info("%s smc recovery from clients is already triggered and it is in progress...", __func__);
		return ret;
	}

	atomic_set(&qcom_smc_dev->client_recovery, 1);
	gpio_set_value(qcom_smc_dev->smc_gpios[PGOOD], 0);
	gpio_set_value(qcom_smc_dev->smc_gpios[RESETB], 0);

	return ret;
}
EXPORT_SYMBOL(smc_recovery_api_for_client);

int reset_smc_subsystem(void)
{
	int ret = 0;

	if (!qcom_smc_dev) {
		pr_err("%s Dev Node not initialized, SMC reset cannot be done", __func__);
		return -ENODEV;
	}
	gpio_set_value(qcom_smc_dev->smc_gpios[PGOOD], 0);
	gpio_set_value(qcom_smc_dev->smc_gpios[RESETB], 0);
	msleep(250);
	// Set PGOOD signal to high
	gpio_set_value(qcom_smc_dev->smc_gpios[PGOOD], 1);
	pr_info("%s PGOOD signal set to high", __func__);
	msleep(100);

	// Notify SMC_BEFORE_POWERUP to clients and to turn ON UART clock vote and
	//Notify HAL to send dummy wake(0x55) to ensure Host UART is active.
	setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_BEFORE_POWERUP);
	notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_BEFORE_POWERUP, NULL);
	msleep(50); // to allow UART to resume.

	// Set RESETB signal to high
	smc_unmask_status_irq();
	gpio_set_value(qcom_smc_dev->smc_gpios[RESETB], 1);
	pr_info("%s RESETB signal set to high", __func__);
	return ret;
}
EXPORT_SYMBOL(reset_smc_subsystem);

int handleVersion(struct smc_ui_data *ui_obj_msg)
{
	SmcVersionInfo_t version_info;

	if (copy_from_user(&version_info, ui_obj_msg->buffer, sizeof(version_info))) {
		pr_err("Failed to copy version info from user\n");
		return -EFAULT;
	}

	smc_version_info_cache.hw_otp_info = version_info.hw_otp_info;

	strscpy(smc_version_info_cache.fw_versions.smc_fw,
					version_info.fw_versions.smc_fw, SMC_BUILD_SIZE);
	strscpy(smc_version_info_cache.fw_versions.smc_rampatch,
					version_info.fw_versions.smc_rampatch, SMC_BUILD_SIZE);
	strscpy(smc_version_info_cache.fw_versions.bt_uwb,
					version_info.fw_versions.bt_uwb, BT_UWB_IMG_VER_MAX_LEN);
	strscpy(smc_version_info_cache.fw_versions.wlan,
					version_info.fw_versions.wlan, WLAN_IMG_VER_MAX_LEN);

	smc_version_info_valid = true; // set the flag to true

	pr_info("Received SMC Version Info:\n");
	pr_info("HW Version: %u.%u\n", version_info.hw_otp_info.hw.major, version_info.hw_otp_info.hw.minor);
	pr_info("OTP Version: %u.%u\n", version_info.hw_otp_info.otp.high, version_info.hw_otp_info.otp.low);
	pr_info("Feature Config: %u\n", version_info.hw_otp_info.feature_config);
	pr_info("SMC FW: %s\n", version_info.fw_versions.smc_fw);
	pr_info("Rampatch: %s\n", version_info.fw_versions.smc_rampatch);
	pr_info("BT/UWB: %s\n", version_info.fw_versions.bt_uwb);
	pr_info("WLAN: %s\n", version_info.fw_versions.wlan);

	return 0;
}

int handleDbgInfo(struct smc_ui_data *ui_obj_msg)
{
	Smcdbginfo_t dbg_info;

	if (copy_from_user(&dbg_info, ui_obj_msg->buffer, sizeof(dbg_info))) {
		pr_err("Failed to copy debug info from user\n");
		return -EFAULT;
	}
	pr_info("Received SMC Sleep Time Stats:\n");
	pr_info("Active Time Total        : %llu us\n", dbg_info.activeTimeTotalUs);
	pr_info("PG Deep Sleep Time Total : %llu us\n", dbg_info.pgdsTimeTotalUs);
	pr_info("CG Deep Sleep Time Total : %llu us\n", dbg_info.cgdsTimeTotalUs);
	pr_info("CG Light Sleep Time Total: %llu us\n", dbg_info.cglsTimeTotalUs);
	pr_info("Shallow Sleep Time Total : %llu us\n", dbg_info.shallowSlpTimeTotalUs);
	pr_info("Last Sleep End Time      : %llu us\n", dbg_info.lastSlpEndTimeUs);

	return 0;
}

static int smc_notify_aop_voltage(u32 voltage_uv)
{
    u32 voltage_mv = voltage_uv / 1000; /* Convert uV to mV (floor) */
    char buf[QMP_MSG_MAX_LEN] = {0};
    int n = 0;
    size_t send_len = 0;
    int ret = 0;

    if (!qcom_smc_dev || !qcom_smc_dev->aoss_qmp)
        return -ENODEV;

    /*
     * Format string into buf. snprintf() returns the number of chars
     * that *would* have been written (excluding the NULL), so we can
     * detect truncation if n >= sizeof(buf).
     */
    n = snprintf(buf, sizeof(buf), QMP_MSG_FMT, voltage_mv);
    if (n < 0) {
		pr_err("QMP message: encoding/format error\n");
        return n;
	}

    if (n >= sizeof(buf)) {
        /* Message would have been truncated; report as too large. */
        pr_err("QMP message truncated: need %d, have %zu\n", n + 1, sizeof(buf));
        return -EMSGSIZE;
    }

    /*
     * qmp_send expects the NULL to be included in the length.
     * Some AOP/QMP paths also require 4-byte alignment of the length.
     */
    send_len = (size_t)n + 1;                /* include NULL */
    send_len = ALIGN(send_len, 4);           /* pad to 4 bytes if needed */

    if (send_len > sizeof(buf)) {
        pr_err("QMP padded length %zu exceeds buffer %zu\n", send_len, sizeof(buf));
        return -EMSGSIZE;
    }

    /* Zero the padding region (if any) to keep the payload deterministic. */
    if (send_len > (size_t)n + 1)
        memset(buf + n + 1, 0, send_len - (n + 1));

    pr_debug("Sending QMP msg: %s (len=%zu)\n", buf, send_len);

    ret = qmp_send(qcom_smc_dev->aoss_qmp, buf, send_len);
    if (ret)
        pr_err("Failed to send QMP message: %d\n", ret);

    return ret;
}

static int handle_smc_cmd_cpr_ol(struct smc_ui_data *ui_obj_msg)
{
    u32 mv = 0;         /* input is expected in mV */
    u32 uv = 0;         /* output in uV */
    u64 uv64 = 0;       /* for overflow-safe multiply */
    const void __user *uptr = NULL;

    if (!ui_obj_msg || !ui_obj_msg->buffer) {
        pr_err("SMC_POWER_CPR_OL: invalid ui_obj_msg or buffer NULL\n");
        return -EINVAL;
    }

    /* Expect exactly one 32-bit word from userspace */
    if (ui_obj_msg->num_of_words != 1) {
        pr_err("SMC_POWER_CPR_OL: invalid payload: num_of_words=%u\n",
               ui_obj_msg->num_of_words);
        return -EINVAL;
    }

    uptr = (const void __user *)ui_obj_msg->buffer;

    /* copy_from_user returns number of bytes not copied; non-zero => error */
    if (copy_from_user(&mv, uptr, sizeof(mv))) {
        pr_err("SMC_POWER_CPR_OL: copy_from_user failed\n");
        return -EFAULT;
    }

    /*
     * Convert mV -> uV using 64-bit to avoid overflow, then clamp to u32.
     */
    uv64 = (u64)mv * 1000ULL;
    if (uv64 > U32_MAX)
        uv = U32_MAX;
    else
        uv = (u32)uv64;

    /* Clamp to S7 rail's allowed range */
    if (uv < (u32)SMC_S7_RET_UV) {
        pr_info("SMC_POWER_CPR_OL: received %u uV below rention %u uV, clamping\n", uv, (u32)SMC_S7_RET_UV);
        uv = (u32)SMC_S7_RET_UV;
    } else if (uv > (u32)SMC_S7_MAX_UV) {
        pr_info("SMC_POWER_CPR_OL: received %u uV above max %u uV, clamping\n", uv, (u32)SMC_S7_MAX_UV);
        uv = (u32)SMC_S7_MAX_UV;
    }

    /* WRITE_ONCE to avoid torn stores */
    WRITE_ONCE(qcom_smc_dev->g_cpr_ol_voltage, uv);

    pr_debug("SMC_POWER_CPR_OL: set S7 CPR_OL max_uV to %u uV\n", uv);
    return 0;
}

static int handle_smc_cmd(struct smc_ui_data *ui_obj_msg) {
	int ret = 0;

	switch (ui_obj_msg->event) {
	case SMC_POWER_VOTE:
		setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_BEFORE_POWERUP);
		notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_BEFORE_POWERUP, NULL);
		ret = setup_smc_power_vote();
		if (ret)
			pr_err("%s Failed to enable the regulators\n", __func__);
		break;
	case SMC_POWER_CPR_OL:
		ret = handle_smc_cmd_cpr_ol(ui_obj_msg);
		break;
	case SMC_POWER_UNVOTE:
		ret = setup_smc_power_unvote();
		if (ret)
			pr_err("%s Failed to disable the regulators\n", __func__);
		break;

	case SMC_RESET:
		if (qcom_smc_dev->is_smc_ssr) {
			/* Triggered when SMC_RESET is received after the 1->0 SSR/crash path.
			 * In the coredump-enabled flow, HAL issues this after RAMDUMP_END.
			 */
			pr_err("%s: SMC_RESET received for SSR flow, using smc_ssr_powerup\n", __func__);
			ret = smc_ssr_powerup();
		} else {
			ret = reset_smc_subsystem();
		}
		if (ret)
			pr_err("%s Failed to reset SMC\n", __func__);
		break;

	case SMC_SHUTDOWN:
		ret = smc_shutdown();
		if (ret)
			pr_err("%s Failed to shutdown SMC\n", __func__);
		break;

	case SMC_POWER_UP:
		ret = smc_power_up();
		if (ret)
			pr_err("%s Failed to power up SMC\n", __func__);
		break;

	case SMC_PREPARE_FMD_ENTRY:
		ret = smc_prepare_fmd_entry();
		if (ret)
			pr_err("%s Failed to prepare FMD entry\n", __func__);
		break;

	case SMC_ENTER_FMD:
		ret = smc_enter_fmd();
		if (ret)
			pr_err("%s Failed to enter FMD\n", __func__);
		break;

	case SMC_GET_VERSION:
		ret = handleVersion(ui_obj_msg);
		if (ret)
			pr_err("%s Failed to get Version Info\n", __func__);
		break;

	case SMC_BT_XO_CAL:
		ret = send_bt_xo_cal_to_pmic(ui_obj_msg);
		if (ret)
			pr_err("%s Failed to write XO CAL VAL\n", __func__);
		break;
	case SMC_DBG_INFO:
		ret = handleDbgInfo(ui_obj_msg);
		if (ret)
			pr_err("%s Failed to get debug Info\n", __func__);
		break;

	default:
		pr_err("Undefined SMC event: %d\n", ui_obj_msg->event);
		ret = -EINVAL;
	}

	return ret;
}

static long smc_char_common_ioctl(unsigned int ui_smc_client_cmd, struct smc_ui_data *ui_obj_msg) {
	int ret = 0;

	pr_info("Received ui_smc_client_cmd: %d", ui_smc_client_cmd);

	switch (ui_smc_client_cmd) {
	case SEND_QCC_SUBSYS_EVENT:
		pr_err("Rxd SMC event: %d", ui_obj_msg->event);
		ret = notify_event_to_group(ui_obj_msg->cmd, ui_obj_msg->event, NULL);
		break;

	case SEND_SMC_CMD:
		ret = handle_smc_cmd(ui_obj_msg);
		break;

	default:
		pr_err("Undefined IOCTL Command: %d\n", ui_smc_client_cmd);
		ret = -ENOIOCTLCMD;
	}

	return ret;
}

static long smc_char_ioctl(struct file *filp, unsigned int ui_smc_client_cmd, unsigned long arg) {
	struct smc_ui_data ui_obj_msg = {0};

	if (!qcom_smc_dev || !smc_pdev || !filp) {
		pr_err("smc_client_driver is not initialized");
		return -EINVAL;
	}
	if (arg != 0) {
		if (copy_from_user(&ui_obj_msg, (void __user *)arg, sizeof(ui_obj_msg))) {
			pr_err("copy_from_user failed");
			return -EFAULT;
		}
	}
	return smc_char_common_ioctl(_IOC_NR(ui_smc_client_cmd), &ui_obj_msg);
}

#ifdef CONFIG_COMPAT
static long compat_smc_char_ioctl(struct file *filp, unsigned int ui_smc_client_cmd, unsigned long arg) {
	struct compat_smc_ui_data compat_ui_obj_msg = {0};
	struct smc_ui_data ui_obj_msg = {0};

	if (!qcom_smc_dev || !smc_pdev || !filp) {
		pr_err("smc_client_driver is not initialized");
		return -EINVAL;
	}
	if (arg != 0) {
		if (copy_from_user(&compat_ui_obj_msg, compat_ptr(arg), sizeof(compat_ui_obj_msg))) {
			pr_err("copy_from_user failed");
			return -EFAULT;
		}

		// Convert compat structure to native structure
		ui_obj_msg.cmd = compat_ui_obj_msg.cmd;
		ui_obj_msg.event = compat_ui_obj_msg.event;
		ui_obj_msg.num_of_words = compat_ui_obj_msg.num_of_words;
		ui_obj_msg.buffer = compat_ptr(compat_ui_obj_msg.buffer); // Convert 32-bit pointer to 64-bit
	}

	return smc_char_common_ioctl(_IOC_NR(ui_smc_client_cmd), &ui_obj_msg);
}
#endif

static void smc_up_notify_work(struct work_struct *work)
{
	struct qcom_smc *smc = container_of(work, struct qcom_smc, smc_up_notify_workq);

	/* We got the expected 0->1, cancel the bringup timeout */
	cancel_delayed_work_sync(&smc->smc_up_timeout_dwork);
	pr_err("SMC services are up and running: irq smc_state changed 0->1");
	pr_err("got the expected 0->1, cancel the bringup timeout");
	atomic_set(&smc->smc_state, 1);

	/*
	 * SMC is up; clear recovery mode and reset the retry counter
	 * so subsequent bring-ups start from a clean state.
	 */
	atomic_set(&smc->smc_up_retries, 0);
	smc->is_smc_ssr = false;

	setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_AFTER_POWERUP);
	atomic_set(&qcom_smc_dev->client_recovery, 0);
	return;
}

static void smc_up_timeout_work(struct work_struct *work)
{
	struct qcom_smc *smc = container_of(to_delayed_work(work),
					    struct qcom_smc, smc_up_timeout_dwork);
	int queued = 0;

	/*
	 * If SMC is still not marked up, then we never received the 0->1
	 * interrupt (or the up path didn't run).
	 *
	 * Retry the SMC bring-up sequence up to SMC_UP_MAX_RETRIES times
	 * using the SSR-style power-up path with recovery enabled. Only
	 * after exhausting all retries do we induce a BUG for dumps.
	 */
	if (!atomic_read(&smc->smc_state)) {
		int retries = 0;

		pr_err("SMC bringup timeout: no SMC2AP 0->1 irq within %dms \n", SMC_UP_TIMEOUT_MS);
		retries = atomic_read(&smc->smc_up_retries);
		if (retries < SMC_UP_MAX_RETRIES) {
			/* Enable recovery to allow smc_down_notify_work path */
			atomic_set(&smc->recovery, 1);
			atomic_inc(&smc->smc_up_retries);
			pr_err("SMC bringup retry %d/%d via SSR path\n", retries + 1, SMC_UP_MAX_RETRIES);
			/*
			 * Perform smc_ssr_powerup. This will toggle
			 * PGOOD/RESETB and re-attempt SMC boot. The
			 * SMC2AP 0->1 interrupt should cancel this
			 * timeout via smc_up_notify_work().
			 */
			smc_ssr_powerup();
			/*
			 * Re-arm timeout for the next attempt in case
			 * SMC still does not come up.
			 */
			queued = schedule_delayed_work(&smc->smc_up_timeout_dwork, msecs_to_jiffies(SMC_UP_TIMEOUT_MS));
			pr_err("smc_up_timeout_dwork on Retry loop: %s\n", queued ? "scheduled" : "already pending");
		} else {
			/*
			 * All retries exhausted. Restore recovery flag
			 * to its default (0) before forcing a BUG to
			 * collect dumps for debug.
			 */
			pr_err("SMC bringup failed after %d retries, inducing BUG\n", SMC_UP_MAX_RETRIES);
			atomic_set(&smc->recovery, 0);
			if(atomic_read(&qcom_smc_dev->client_recovery))
				atomic_set(&qcom_smc_dev->client_recovery, 0);
			BUG();
		}
	}
}

static void smc_down_notify_work(struct work_struct *work)
{
	enum smc_shutdown_reason reason = SMC_SHUTDOWN_CRASH;
	int queued = 0;

	pr_err("SMC got unexpected reset: irq smc_state changed 1->0");
	BUG_ON(!atomic_read(&qcom_smc_dev->recovery));
	atomic_set(&qcom_smc_dev->smc_state, 0);
	qcom_smc_dev->is_smc_ssr = true;
	pr_err("Restarting SMC subsystem as it's recovery is enabled.");

	/* notifying SMC shutdown events to user and kernel space clients*/
	notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_BEFORE_SHUTDOWN, &reason);
	setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_BEFORE_SHUTDOWN);
	notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_AFTER_SHUTDOWN, &reason);
	setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_AFTER_SHUTDOWN);

	cancel_delayed_work_sync(&qcom_smc_dev->smc_up_timeout_dwork);
	queued = schedule_delayed_work(&qcom_smc_dev->smc_up_timeout_dwork, msecs_to_jiffies(SMC_UP_TIMEOUT_MS));
	pr_err("smc_up_timeout_dwork on SSR path: %s\n", queued ? "scheduled" : "already pending");

	if (atomic_read(&qcom_smc_dev->coredump) && !atomic_read(&qcom_smc_dev->client_recovery)) {
		setup_kbuf_and_notify_poll((char)SMC_STATE_EVENT, (char)QCOM_SMC_RAM_DUMP);
		notify_event_to_group(SMC_STATE_EVENT, QCOM_SMC_RAM_DUMP, NULL);
		pr_err("Notify client to Collect DUMP as it's coredump is enabled.");
	} else {
		smc_ssr_powerup();
	}
	return;
}

static irqreturn_t smc_status_change_irq_hndlr(int irq, void *dev_id)
{
	bool value;
	struct qcom_smc *smcdata = (struct qcom_smc *)dev_id;

	value = gpio_get_value(smcdata->smc_gpios[SMC2AP]);
	if (value)
		queue_work(qcom_smc_dev->smc_wq, &qcom_smc_dev->smc_up_notify_workq);
	else if (!value)
		queue_work(qcom_smc_dev->smc_wq, &qcom_smc_dev->smc_down_notify_workq);
	else
		dev_err(smcdata->dev, "status irq: unknown status");
	return IRQ_HANDLED;
}

/*
 * smc_dt_parse_gpio() - called in probe to parse GPIO'S.
 * Return: 0 on success. Error code on failure.
 */
static int smc_dt_parse_gpio(struct platform_device *pdev, struct qcom_smc *smcdata)
{
	int i = 0, val = 0;
	struct pinctrl *smc_pinctrl;
	struct pinctrl_state *st;

	for (i = 0; i < NUM_GPIOS; i++)
		smcdata->smc_gpios[i] = INVALID_GPIO;

	val = of_get_named_gpio(pdev->dev.of_node, "qcom,smc2ap-status-gpio", 0);
	if (val >= 0)
		smcdata->smc_gpios[SMC2AP] = val;
	else {
		dev_err(&pdev->dev, "smc2ap status gpio not found, error=%d\n", val);
		return -EPROBE_DEFER;
	}

	val = of_get_named_gpio(pdev->dev.of_node, "qcom,ap2smc-status-gpio", 0);
	if (val >= 0)
		smcdata->smc_gpios[AP2SMC] = val;
	else {
		dev_err(&pdev->dev, "ap2smc status gpio not found, error=%d\n", val);
		return -EPROBE_DEFER;
	}

	val = of_get_named_gpio(pdev->dev.of_node, "qcom,pgood-gpio", 0);
	if (val >= 0)
		smcdata->smc_gpios[PGOOD] = val;
	else {
		dev_err(&pdev->dev, "pgood gpio not found, error=%d\n", val);
		return -EPROBE_DEFER;
	}

	val = of_get_named_gpio(pdev->dev.of_node, "qcom,resetb-gpio", 0);
	if (val >= 0)
		smcdata->smc_gpios[RESETB] = val;
	else {
		dev_err(&pdev->dev, "resetb gpio not found, error=%d\n", val);
		return -EPROBE_DEFER;
	}

	smc_pinctrl = devm_pinctrl_get(&pdev->dev);
	if (IS_ERR(smc_pinctrl)) {
		val = PTR_ERR(smc_pinctrl);
		dev_err(&pdev->dev, "%s: devm_pinctrl_get failed, err=%d\n", __func__, val);
		return val;
	}

	/* Lookup and select the 'default' state */
	st = pinctrl_lookup_state(smc_pinctrl, "default");
	if (IS_ERR(st)) {
		val = PTR_ERR(st);
		dev_err(&pdev->dev, "Failed to get 'default' pinctrl state, err=%d\n", val);
		return val;
	}

	val = pinctrl_select_state(smc_pinctrl, st);
	if (val) {
		dev_err(&pdev->dev, "Failed to select 'default' pinctrl state, err=%d\n", val);
		return val;
	}

	return 0;
}

/*
 * setup_smc_gpios() - called in probe to configure
 * input/output GPIO.
 * Return: 0 on success. Error code on failure.
 */
static int setup_smc_gpios(struct platform_device *pdev, struct qcom_smc *smcdata)
{
	int ret = -1, irq = 0, i = 0;

	if (gpio_request(smcdata->smc_gpios[SMC2AP], "SMC2AP_STATUS")) {
		dev_err(&pdev->dev,
			"%s Failed to configure SMC2AP_STATUS gpio",
				__func__);
		goto err;
	}
	gpio_direction_input(smcdata->smc_gpios[SMC2AP]);
	/* SMC2AP STATUS IRQ */
	irq = gpio_to_irq(smcdata->smc_gpios[SMC2AP]);
	if (irq < 0) {
		dev_err(&pdev->dev,
		"%s: bad SMC2AP_STATUS IRQ resource, err = %d",
			__func__, irq);
		goto err;
	}
	smcdata->status_irq = irq;
	ret = devm_request_threaded_irq(smcdata->dev, smcdata->status_irq,
		NULL, smc_status_change_irq_hndlr,
		IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
		"smc2ap_status", smcdata);
	if (ret < 0) {
		dev_err(smcdata->dev,
			"%s: SMC2AP_STATUS IRQ#%d re registration failed, err=%d",
			__func__, smcdata->status_irq, ret);
		goto err;
	}
	ret = irq_set_irq_wake(smcdata->status_irq, true);
	if (ret < 0) {
		dev_err(smcdata->dev,
			"%s: SMC2AP_STATUS IRQ#%d set wakeup capable failed, err=%d",
			__func__, smcdata->status_irq, ret);
		goto err;
	}
	pr_err("SMC2AP_STATUS IRQ#%d set wakeup capable\n", smcdata->status_irq);
	/* AP2SMC STATUS IRQ */
	if (gpio_request(smcdata->smc_gpios[AP2SMC], "AP2SMC_STATUS")) {
		dev_err(&pdev->dev,
			"%s: Failed to configure AP2SMC_STATUS gpio",
				__func__);
		goto err;
	}
	/*
	 * Put status gpio in default high state which will
	 * make transition to low on any sudden reset case of msm
	 */
	gpio_direction_output(smcdata->smc_gpios[AP2SMC], 1);

	/* Inform to SMC that AP is up */
	gpio_set_value(smcdata->smc_gpios[AP2SMC], 1);

	/* Log the GPIO value after setting it */
	ret = gpio_get_value(smcdata->smc_gpios[AP2SMC]);
	dev_err(&pdev->dev, "%s: [A2T] AP2SMC GPIO state: %d", __func__, ret);

	/* PGOOD SIGNAL GPIO */
	if (gpio_request(smcdata->smc_gpios[PGOOD], "PGOOD_SIGNAL")) {
		dev_err(&pdev->dev,
			"%s Failed to configure PGOOD_SIGNAL gpio",
				__func__);
		goto err;
	}
	/*
	 * Put PGOOD gpio in default LOW state
	 */
	gpio_direction_output(smcdata->smc_gpios[PGOOD], 0);

	/* RESETB SIGNAL GPIO */
	if (gpio_request(smcdata->smc_gpios[RESETB], "RESETB_SIGNAL")) {
		dev_err(&pdev->dev,
			"%s Failed to configure RESETB_SIGNAL gpio",
				__func__);
		goto err;
	}
	/*
	 * Put RESETB gpio in default LOW state
	 */
	gpio_direction_output(smcdata->smc_gpios[RESETB], 0);
	return 0;
err:
	for (i = 0; i < NUM_GPIOS; ++i) {
		if (gpio_is_valid(smcdata->smc_gpios[i]))
			gpio_free(smcdata->smc_gpios[i]);
	}
	return ret;
}

static int smc_dt_parse_reg_info(struct platform_device *pdev,struct qcom_smc *smcdata)
{
	int ret = 0;

	smcdata->SWITCH_HV = devm_regulator_get(&pdev->dev, "SWITCH_HV");
	if (IS_ERR(smcdata->SWITCH_HV)) {
		ret = PTR_ERR(smcdata->SWITCH_HV);
		dev_err(&pdev->dev, "Failed to get SWITCH_HV regulator: %d\n", ret);
		return ret;
	}

	smcdata->VDD_12_RFA = devm_regulator_get(&pdev->dev, "VDD_12_RFA");
	if (IS_ERR(smcdata->VDD_12_RFA)) {
		ret = PTR_ERR(smcdata->VDD_12_RFA);
		dev_err(&pdev->dev, "Failed to get VDD_12_RFA regulator: %d\n", ret);
		return ret;
	}
	smcdata->VDD_1P25_RFA = devm_regulator_get(&pdev->dev, "VDD_1P25_RFA");
	if (IS_ERR(smcdata->VDD_1P25_RFA)) {
		ret = PTR_ERR(smcdata->VDD_1P25_RFA);
		dev_err(&pdev->dev, "Failed to get VDD_1P25_RFA regulator: %d\n", ret);
		return ret;
	}

	smcdata->VDD_2G_PA = devm_regulator_get(&pdev->dev, "VDD_2G_PA");
	if (IS_ERR(smcdata->VDD_2G_PA)) {
		ret = PTR_ERR(smcdata->VDD_2G_PA);
		dev_err(&pdev->dev, "Failed to get VDD_2G_PA regulator: %d\n", ret);
		return ret;
	}

	smcdata->VDD_Px_1p2 = devm_regulator_get(&pdev->dev, "VDD_Px_1p2");
	if (IS_ERR(smcdata->VDD_Px_1p2)) {
		ret = PTR_ERR(smcdata->VDD_Px_1p2);
		dev_err(&pdev->dev, "Failed to get VDD_Px_1p2 regulator: %d\n", ret);
		return ret;
	}
	smcdata->VDD_1p8_AON = devm_regulator_get(&pdev->dev, "VDD_1p8_AON");
	if (IS_ERR(smcdata->VDD_1p8_AON)) {
		ret = PTR_ERR(smcdata->VDD_1p8_AON);
		dev_err(&pdev->dev, "Failed to get VDD_1p8_AON regulator: %d\n", ret);
		return ret;
	}

	smcdata->PMU_IN = devm_regulator_get(&pdev->dev, "PMU_IN");
	if (IS_ERR(smcdata->PMU_IN)) {
		ret = PTR_ERR(smcdata->PMU_IN);
		dev_err(&pdev->dev, "Failed to get PMU_IN regulator: %d\n", ret);
		return ret;
	}
	return ret;
}

static int smc_dt_parse_nvmem_cells(struct platform_device *pdev,struct qcom_smc *smcdata)
{
	struct device *devi = &pdev->dev;
	int ret = 0;

	smcdata->nvmem_cell = devm_nvmem_cell_get(devi, "fmd_set");

	if (IS_ERR(smcdata->nvmem_cell)) {
		ret = PTR_ERR(smcdata->nvmem_cell);
		pr_err("%s: Failed to get FMD nvmem-cells %d\n", __func__, ret);
	}
	pr_info("%s: Got FMD nvmem-cells %d\n", __func__, ret);

	if (ret >= 0) {
		u8 *buf;
		size_t len;

		dev_info(&pdev->dev, "Got fmd_set nvmem_cell\n");
		buf = nvmem_cell_read(smcdata->nvmem_cell, &len);
		if (IS_ERR(buf)) {
			dev_err(&pdev->dev, "Failed to read fmd_set: %ld\n",
				PTR_ERR(buf));
		} else {
			dev_info(&pdev->dev, "fmd_set: %u\n", buf[0]);
			kfree(buf);
		}
	}
	return ret;
}

/* Expose the state of the remote processor via sysfs */
static ssize_t smc_state_show(const struct class *class,
					const struct class_attribute *attr,
					char *buf)
{
	int state = 0;
	if (is_smc_device_ready())
		return sysfs_emit(buf, "unavailable\n");
	state = atomic_read(&qcom_smc_dev->smc_state);
	return sysfs_emit(buf, "%s\n", state ? "running" : "offline");
}

/* To configure remote processor smc_state */
static ssize_t smc_state_store(const struct class *class,
				const struct class_attribute *attr,
				const char *buf, size_t count)
{
	int state = 0, ret = 0;
	if (is_smc_device_ready())
		return -ENODEV;

	if (sysfs_streq(buf, "start")) {
		state = atomic_read(&qcom_smc_dev->smc_state);
		if (state) {
			pr_err("smc is already power UP");
		} else {
			setup_kbuf_and_notify_poll((char)SMC_CMD, (char)SMC_POWER_VOTE);
			pr_err("send event to HAL to bringup the SMC");
		}
	} else {
		pr_err("Unrecognised option: %s", buf);
		ret = -EINVAL;
	}
	return ret ? ret : count;
}
static CLASS_ATTR_RW(smc_state);

static ssize_t recovery_show(const struct class *class, const struct class_attribute *attr,
				char *buf)
{
	if (is_smc_device_ready())
		return sysfs_emit(buf, "unavailable\n");
	return sysfs_emit(buf, "%s\n", atomic_read(&qcom_smc_dev->recovery) ? "enabled" : "disabled");
}
static ssize_t recovery_store(const struct class *class, const struct class_attribute *attr,
				 const char *buf, size_t count)
{
	if (is_smc_device_ready())
		return -ENODEV;
	if (sysfs_streq(buf, "enabled"))
		atomic_set(&qcom_smc_dev->recovery, 1);
	else if (sysfs_streq(buf, "disabled"))
		atomic_set(&qcom_smc_dev->recovery, 0);
	return count;
}
static CLASS_ATTR_RW(recovery);

static ssize_t coredump_show(const struct class *class, const struct class_attribute *attr,
				char *buf)
{
	if (is_smc_device_ready())
		return sysfs_emit(buf, "unavailable\n");
	return sysfs_emit(buf, "%s\n", atomic_read(&qcom_smc_dev->coredump) ? "enabled" : "disabled");
}
static ssize_t coredump_store(const struct class *class, const struct class_attribute *attr,
				 const char *buf, size_t count)
{
	if (is_smc_device_ready())
		return -ENODEV;
	if (sysfs_streq(buf, "enabled"))
		atomic_set(&qcom_smc_dev->coredump, 1);
	else if (sysfs_streq(buf, "disabled"))
		atomic_set(&qcom_smc_dev->coredump, 0);
	return count;
}
static CLASS_ATTR_RW(coredump);

static struct attribute *smc_pdev_class_attrs[] = {
	&class_attr_smc_state.attr,
	&class_attr_recovery.attr,
	&class_attr_coredump.attr,
	NULL,
};
ATTRIBUTE_GROUPS(smc_pdev_class);
struct class smc_client_class = {
	.name		= "coproc",
	.class_groups = smc_pdev_class_groups,
};

static unsigned int smc_char_poll(struct file *filp, struct poll_table_struct *poll_tab)
{
	__poll_t mask = 0;

	if (is_smc_device_ready())
		return mask;

	poll_wait(filp, &mywait, poll_tab);
	mutex_lock(&kbuf_lock);
	if (!kfifo_is_empty(&event_fifo))
		mask |= (POLLIN | POLLRDNORM);
	mutex_unlock(&kbuf_lock);
	return mask;
}

static ssize_t smc_char_write(struct file *filp, const char __user *ubuff,
                                             size_t count, loff_t *offset)
{
    char cmd = '\0';

    if (copy_from_user(&cmd, ubuff, 1)) {
        pr_err("%s copy from user failed\n", __func__);
        return -EFAULT;
    }

    switch (cmd) {
    case 'c':
        pr_info("%s: user‑space request to induce big on smc (cmd='c')\n", __func__);
        smc_induce_bug();
        break;
    case 'd':
        pr_info("%s: user‑space request to smc debug info (cmd='d')\n", __func__);
        setup_kbuf_and_notify_poll((char)SMC_HC_DBG_INFO, (char)SMC_HOSTCOMM_DBG_INFO_DATA);
        break;

    default:
        pr_err("%s: unknown command '%c'\n", __func__, cmd);
        return -EINVAL;
    }

    return count;
}

static const struct file_operations fops = {
	.owner			= THIS_MODULE,
	.open			= smc_char_open,
	.read			= smc_char_read,
	.write			= smc_char_write,
	.poll			= smc_char_poll,
	.unlocked_ioctl		= smc_char_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl		= compat_smc_char_ioctl,
#endif
};

static int read_glob_tab(struct md_global_toc **md_gtoc_out)
{
	size_t size = 0;
	struct md_global_toc *md_gtoc = NULL;
	int status = 0;

	md_gtoc = qcom_smem_get(QCOM_SMEM_HOST_ANY, SBL_MINIDUMP_SMEM_ID, &size);
	if (IS_ERR_OR_NULL(md_gtoc)) {
		pr_err("%s: SMC SMEM not initialized\n", __func__);
		status = -EINVAL;
		goto err_ret;
	}

	if (size < sizeof(*md_gtoc) || !md_gtoc->md_toc_init) {
		pr_err("%s: smc_global_toc init failed \n", __func__);
		pr_err("%s: size=%zu, expected %zu\n", __func__, size, sizeof(*md_gtoc));
		status = -EINVAL;
		goto err_ret;
	}

	*md_gtoc_out = md_gtoc;
	return 0;

	err_ret:
	return status;
}

static int populate_minidump_table(struct device *dev, struct md_ss_toc **ss_toc_out)
{
	// populate SMC_MD_TOC with smc md regions
	phys_addr_t smc_smem_phys_base = SMC_MD_TOC_Base_Addr;
	void __iomem *smc_smem_base_virt_ptr = NULL;
	size_t regions_byte_size = sizeof(struct md_ss_region) * NUM_OF_REGIONS_COUNT;
	struct md_ss_toc *ss_toc = *ss_toc_out;
	int status = 0;

	smc_smem_base_virt_ptr = devm_ioremap(dev, smc_smem_phys_base, regions_byte_size);
	if (!smc_smem_base_virt_ptr) {
		pr_err("%s: Failed to ioremap physical address \n", __func__);
		pr_err("%s: Add 0x%llx, size %zu\n", __func__, (uint64_t)smc_smem_phys_base, regions_byte_size);
		status = -ENOMEM;
		goto err_ret;
	}

	memcpy_toio(smc_smem_base_virt_ptr, smc_md_ss_regions, regions_byte_size);

	ss_toc->md_ss_toc_init           = MD_REGION_INIT;
	ss_toc->md_ss_enable_status      = MD_SS_ENABLED;
	ss_toc->encryption_required      = MD_SS_ENCR_NOTREQ;
	ss_toc->encryption_status        = MD_SS_ENCR_DONE;
	ss_toc->ss_region_count          = NUM_OF_REGIONS_COUNT;
	ss_toc->md_ss_smem_regions_baseptr = (__u64)smc_smem_phys_base;

	return status;

	err_ret:
	return status;
}

static int smc_minidump_enable(struct device *dev)
{
	struct md_global_toc *md_gtoc = NULL;
	struct md_ss_toc *ss_toc = NULL;
	int status =0;

	if (!qcom_smem_is_available())
	{
		pr_err("%s: smc smem not available\n", __func__);
		status = -ENODEV;
		goto err_ret;
	}

	pr_info("%s: smc_minidump_enable initialized\n", __func__);

	status = read_glob_tab(&md_gtoc);
	if(status < 0) {
		pr_err("%s: Failed to read global table\n", __func__);
		goto err_ret;
	}

	ss_toc = &md_gtoc->md_ss_toc[MD_SS_SMC];

	status = populate_minidump_table(dev, &ss_toc);
	if(status < 0) {
		pr_err("%s: Failed to populate minidump table\n", __func__);
		goto err_ret;
	}

	pr_info("%s: smc minidump success\n", __func__);
	return status;

	err_ret:
	pr_err("%s: Failed to enable smc minidump\n", __func__);
	return status;
}

static int smc_client_driver_probe(struct platform_device *pdev)
{
	int ret;
	struct qcom_smc *qcom_smc_t;

	qcom_smc_t = kzalloc(sizeof(*qcom_smc_t), GFP_KERNEL);
	if (!qcom_smc_t)
		return -ENOMEM;

	qcom_smc_t->dev = &pdev->dev;
	atomic_set(&qcom_smc_t->smc_state, 0);
	atomic_set(&qcom_smc_t->coredump, 0);
	atomic_set(&qcom_smc_t->recovery, 0);
	atomic_set(&qcom_smc_t->client_recovery, 0);
	atomic_set(&qcom_smc_t->smc_up_retries, 0);
	atomic_set(&qcom_smc_t->irq_masked, 0);
	qcom_smc_t->is_smc_ssr = false;
	smc_pdev = pdev;

	if ((ret = smc_dt_parse_gpio(pdev, qcom_smc_t)) ||
		(ret = setup_smc_gpios(pdev, qcom_smc_t)) ||
		(ret = dt_parse_clk_info(&pdev->dev, &qcom_smc_t->slp_clk_2, 1)) ||
		(ret = dt_parse_clk_info(&pdev->dev, &qcom_smc_t->rf_clk_2, 0)) ||
		(ret = smc_dt_parse_reg_info(pdev, qcom_smc_t)) ||
		(ret = smc_dt_parse_nvmem_cells(pdev, qcom_smc_t)) ||
		(ret = smc_bt_xo_cal_parse_nvmem_cells(pdev, qcom_smc_t)))
	goto free_smc_dev;


	qcom_smc_t->smc_wq = create_singlethread_workqueue("smc-work-queue");
	/* initialize CPR OL voltage to 0 (unset) */
	qcom_smc_t->g_cpr_ol_voltage = 0;
	if (!qcom_smc_t->smc_wq) {
		ret = -ENOMEM;
		goto free_smc_dev;
	}

	INIT_WORK(&qcom_smc_t->smc_up_notify_workq, smc_up_notify_work);
	INIT_WORK(&qcom_smc_t->smc_down_notify_workq, smc_down_notify_work);
	INIT_DELAYED_WORK(&qcom_smc_t->smc_up_timeout_dwork, smc_up_timeout_work);

	qcom_smc_dev = qcom_smc_t;
	/* create device once driver is initialized*/
	dev_ret = device_create(smc_class, NULL, smc_dev, NULL, SMC_CLIENT);
	if (IS_ERR(dev_ret)) {
		ret = PTR_ERR(dev_ret);
		goto destroy_workqueue;
	}

	ret = smc_minidump_enable(&pdev->dev);
	if (ret < 0) {
		pr_err("%s: Failed to enable smc minidump: %d\n", __func__, ret);
	}

	/* Get the QMP handle defined by qcom,qmp in DT */
        qcom_smc_t->aoss_qmp = qmp_get(&pdev->dev);
        if (IS_ERR(qcom_smc_t->aoss_qmp)) {
          pr_warn("Failed to get AOSS QMP handle, voltage notifications will be disabled\n");
          qcom_smc_t->aoss_qmp = NULL;
        }

	pr_info("%s completed\n", __func__);

	return 0;
destroy_workqueue:
	destroy_workqueue(qcom_smc_t->smc_wq);
free_smc_dev:
	kfree(qcom_smc_t);
	return ret;
}

static void smc_client_driver_remove(struct platform_device *pdev)
{
	int i = 0;

	if (!qcom_smc_dev)
		return;

	cancel_delayed_work_sync(&qcom_smc_dev->smc_up_timeout_dwork);

	for (i = 0; i < NUM_GPIOS; ++i) {
		if (gpio_is_valid(qcom_smc_dev->smc_gpios[i])) {
			gpio_set_value(qcom_smc_dev->smc_gpios[i], 0);
			gpio_free(qcom_smc_dev->smc_gpios[i]);
		}
	}

	if (qcom_smc_dev->smc_wq)
		destroy_workqueue(qcom_smc_dev->smc_wq);

	if (dev_ret)
		device_destroy(smc_class, smc_dev);

	if (smc_class)
		class_destroy(smc_class);

	if (qcom_smc_dev->aoss_qmp)
        qmp_put(qcom_smc_dev->aoss_qmp);

	kfree(qcom_smc_dev);
	qcom_smc_dev = NULL;
}

static const struct of_device_id smc_client_match_table[] = {
	{.compatible = "qcom,smc-client-dev"},
	{}
};
MODULE_DEVICE_TABLE(of, smc_client_match_table);

static struct platform_driver smc_client_driver = {
	.probe = smc_client_driver_probe,
	.remove = smc_client_driver_remove,
	.driver = {
		.name = "qcom-smc-client-dev",
		.of_match_table = smc_client_match_table,
	},
};

static int __init init_smc_client_driver(void)
{
	int ret;
	ret = alloc_chrdev_region(&smc_dev, 0, 1, SMC_CLIENT);
	if (ret < 0) {
		pr_err("Device allocation failed: %d\n", ret);
		return ret;
	}

	cdev_init(&smc_cdev, &fops);
	ret = cdev_add(&smc_cdev, smc_dev, 1);
	if (ret < 0) {
		pr_err("Device registration failed\n");
		goto unregister_chrdev;
	}
	smc_class = class_create(SMC_CLIENT);
	if (IS_ERR(smc_class)) {
		ret = PTR_ERR(smc_class);
		goto del_cdev;
	}
	ret = class_register(&smc_client_class);
	if (ret) {
		pr_err("Unable to register class");
		goto del_class;
	}
	ret = platform_driver_register(&smc_client_driver);
	if (ret) {
		pr_err("Failed to register platform driver\n");
		goto unreg_class;
	}

	return 0;
unreg_class:
	class_unregister(&smc_client_class);
del_class:
	class_destroy(smc_class);
del_cdev:
	cdev_del(&smc_cdev);
unregister_chrdev:
	unregister_chrdev_region(smc_dev, 1);
	return ret;
}

static void __exit exit_smc_client_driver(void)
{
	platform_driver_unregister(&smc_client_driver);
	cdev_del(&smc_cdev);
	unregister_chrdev_region(smc_dev, 1);
}


module_init(init_smc_client_driver);
module_exit(exit_smc_client_driver);
MODULE_LICENSE("GPL v2");
