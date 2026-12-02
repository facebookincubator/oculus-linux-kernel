/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#include <linux/kernel.h>
#include <linux/i2c.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/irq.h>
#include <linux/mutex.h>
#include <linux/unistd.h>
#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include <linux/input.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/pm.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/kthread.h>
#include <linux/freezer.h>
#include <linux/gpio/consumer.h>
#include <linux/time.h>
#include <linux/ktime.h>
#include <linux/math64.h>

#include "ams_tsl2521_reg.h"
#include "ams_tsl2521.h"
#include "ams_i2c.h"
#include "ams_tsl2521_als.h"
#include "ams_tsl2521_fifo.h"
#include "ams_tsl2521_flicker.h"

#ifdef CONFIG_OF
#include <linux/of_device.h>
#endif

#undef TEST
#undef DEBUG

#ifdef TEST
static u8 refcnt;
#endif

#define TSL2521_MODCLK_PERIOD_NS  1389
#define MAX_INIT_RETRIES  5

#define TSL2521_WR_REG(reg, val) do {                                    \
    int _ret = ams_i2c_write(chip->client, chip->shadow, (reg), (val));  \
    if (_ret < 0) {                                                      \
        dev_err(&chip->client->dev,                                      \
                "%s: write reg 0x%02X failed: %d\n",                     \
                __func__, (reg), _ret);                                  \
        return _ret;                                                     \
    }                                                                    \
} while (0)

#define TSL2521_MOD_REG(reg, mask, val) do {                             \
    int _ret = ams_i2c_modify(chip->client, chip->shadow, (reg),         \
                              (mask), (val));                            \
    if (_ret < 0) {                                                      \
        dev_err(&chip->client->dev,                                      \
                "%s: modify reg 0x%02X failed: %d\n",                    \
                __func__, (reg), _ret);                                  \
        return _ret;                                                     \
    }                                                                    \
} while (0)

/*
 * ID, REVID, AUXID
 */
struct device_ids {
    uint8_t device;
    uint8_t rev;
    uint8_t aux;
};

static struct device_ids const dev_ids[] = {
    { .device = 0x5c,.rev = 0x10,.aux = 0x02 },
    { .device = 0x5c,.rev = 0x11,.aux = 0x02 },
};

static char const *dev_names[] = {
    "tsl2521",
    "tsl2521",
};

static struct i2c_device_id tsl2521_idtable[] = {
    { "tsl2521", 0 },
    {}
};
MODULE_DEVICE_TABLE(i2c, tsl2521_idtable);

#define STR1_MAX (16)
#define STR2_MAX (256)


static int tsl2521_smux_init(struct ams_chip *chip)
{
    /*
     *  The sequencer has 4 steps. Sequence steps are performed
     *  in order beginning with step 0. A sequence round is
     *  step0, step1, step2, step3.
     *
     *  Only steps 0 and 1 are used in this driver.
     *  ALS data is collected in step 0.
     *
     *        /-----------------------Sequence Round-----------------------\
     *             step0          step1          step2          step3
     *             ALS            UNUSED        UNUSED         UNUSED
     *        -------------------------------------------------------------
     *        |              |              |              |              |
     *  mod0  |   clear      |     n/a      |     n/a      |     n/a      |
     *        |              |              |              |              |
     *        -------------------------------------------------------------
     *        |              |              |              |              |
     *  mod1  |    ir        |     n/a      |     n/a      |     n/a      |
     *        |              |              |              |              |
     *        -------------------------------------------------------------
     *        |              |              |              |              |
     *  mod2  |    n/a       |     n/a      |     n/a      |     n/a      |
     *        |              |              |              |              |
     *        -------------------------------------------------------------
     *
     * Photodiode Filter Assignment
     * pd0 = IR
     * pd1 = CLEAR
     * pd2 = CLEAR
     * pd3 = CLEAR
     * pd4 = CLEAR
     * pd5 = IR
     *
     * Assign the Clear photodiodes to modulator 0.
     * Assign the IR photodiodes to modulator 1.
     *
     */

    /* -------------- */
    /* --- Step 0 --- */
    /* -------------- */
    /* pd0->M1, pd1->M0, pd2->M0, pd3->M0 */
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP0_MOD_PHDX_SMUX_L, 0x56);

    /* pd4->M0, pd5->M1 */
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP0_MOD_PHDX_SMUX_H, 0x09);

    /* -------------- */
    /* --- Step 1 --- */
    /* -------------- */
    /* Flicker step: same routing as step 0 */
    /* pd0->M1, pd1->M0, pd2->M0, pd3->M0 */
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP1_MOD_PHDX_SMUX_L, 0x56);

    /* pd4->M0, pd5->M1; high nibble is the AGC pattern, set by set_agc_mode() */
    TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP1_MOD_PHDX_SMUX_H, 0x0F, 0x09);

    /* -------------- */
    /* --- Step 2 --- */
    /* -------------- */
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP2_MOD_PHDX_SMUX_L, 0);
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP2_MOD_PHDX_SMUX_H, 0x10);

    /* -------------- */
    /* --- Step 3 --- */
    /* -------------- */
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP3_MOD_PHDX_SMUX_L, 0);
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP3_MOD_PHDX_SMUX_H, 0);

    /* Do not write ALS data to fifo */
    TSL2521_WR_REG(TSL2521_REG_MOD_FIFO_DATA_CFG0, 0x0F);
    TSL2521_WR_REG(TSL2521_REG_MOD_FIFO_DATA_CFG1, 0x0F);
    TSL2521_WR_REG(TSL2521_REG_MOD_FIFO_DATA_CFG2, 0x0F);

    TSL2521_WR_REG(TSL2521_REG_CFG1, 0x60);
    TSL2521_WR_REG(TSL2521_REG_TRIGGER_MODE, 0x0);
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_RESIDUAL_1_AND_WAIT, 0x0f);
    /* Residual measurement off for flicker */
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_RESIDUAL_0, 0x00);

    /* RESERVED_3 must be 0x3; residual auto-recalib and Nth-iteration enables */
    TSL2521_WR_REG(TSL2521_REG_MOD_CALIB_CFG2, 0xF3);

    /* Max modulator gain 4096x, AGC predict gain reduction 4 */
    TSL2521_WR_REG(TSL2521_REG_CFG8, 0xD4);

    /* ALS scale 4, AGC saturation double step down */
    TSL2521_WR_REG(TSL2521_REG_MEAS_MODE0, 0x44);

    /* LOWPOWER_IDLE */
    TSL2521_WR_REG(TSL2521_REG_CFG0, 0x20);

    /* Seed per-step modulator gains */
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP0_MOD_GAINX_L, 0x88);
    TSL2521_WR_REG(TSL2521_REG_MEAS_SEQR_STEP1_MOD_GAINX_L, 0x88);

    /* MOD_GAIN_SELECT, bits [5:4]; must be set before the sequencer runs */
    TSL2521_MOD_REG(TSL2521_REG_MOD_GAIN_H, 0x30, 0x30);

    return 0;
}

static int tsl2521_sequencer_init(struct ams_chip *chip)
{
    /* Assign ALS to sequencer step 0 */
    TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_ALS_FD_1,
                    TSL2521_MASK_MEASUREMENT_SEQUENCER_ALS_PATTERN,
                    0x01);

    /* Assign Flicker to sequencer step 1 */
    TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_FD_0,
                    TSL2521_MASK_MEASUREMENT_SEQUENCER_MOD0_FD_PATTERN,
                    0x02);

    return 0;
}

static int tsl2521_set_sample_time(struct ams_chip *chip, uint16_t time)
{
    chip->sample_time = time;

    TSL2521_WR_REG(TSL2521_REG_SAMPLE_TIME0,
                   (uint8_t)((uint16_t)time & 0x00FF));
    TSL2521_WR_REG(TSL2521_REG_SAMPLE_TIME1,
                   (uint8_t)(((uint16_t)time & 0x0700) >> 8));

    return 0;
}

static int tsl2521_set_wait_time(struct ams_chip *chip, uint8_t time)
{
    chip->wait_time = time;

    TSL2521_WR_REG(TSL2521_REG_WTIME, time);

    return 0;
}

static int tsl2521_set_agc_enable(struct ams_chip *chip, uint8_t on_off)
{
    /* Enable / Disable AGC */
    uint8_t reg_value;

    if (on_off) {
        reg_value = TSL2521_MASK_MOD_CALIB_NTH_ITERATION_AGC_ENABLE;
    }
    else {
        reg_value = 0;
    }

    TSL2521_MOD_REG(TSL2521_REG_MOD_CALIB_CFG2,
                    TSL2521_MASK_MOD_CALIB_NTH_ITERATION_AGC_ENABLE,
                    reg_value);

    return 0;
}

static int tsl2521_set_agc_mode(struct ams_chip *chip, uint8_t mode)
{
    uint8_t on_off;
    chip->agc_mode = mode;

    switch (mode) {
    case 1:
        /* Turn on Saturation AGC */
        TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP1_MOD_PHDX_SMUX_H,
                        TSL2521_MASK_MEASUREMENT_SEQUENCER_AGC_ASAT_PATTERN,
                        0xF0);

        /* Turn off Predict AGC */
        TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP2_MOD_PHDX_SMUX_H,
                        TSL2521_MASK_MEASUREMENT_SEQUENCER_AGC_PREDICT_PATTERN,
                        0x00);

        on_off = 1;
        break;

    case 2:
        /* Turn on Predict AGC */
        TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP2_MOD_PHDX_SMUX_H,
                        TSL2521_MASK_MEASUREMENT_SEQUENCER_AGC_PREDICT_PATTERN,
                        0xF0);

        /* Turn off Saturation AGC */
        TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP1_MOD_PHDX_SMUX_H,
                        TSL2521_MASK_MEASUREMENT_SEQUENCER_AGC_ASAT_PATTERN,
                        0x00);
        on_off = 1;
        break;

    case 3:
        /* Turn on both Saturation AGC and Predict AGC */
        TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP1_MOD_PHDX_SMUX_H,
                        TSL2521_MASK_MEASUREMENT_SEQUENCER_AGC_ASAT_PATTERN,
                        0xF0);

        TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP2_MOD_PHDX_SMUX_H,
                        TSL2521_MASK_MEASUREMENT_SEQUENCER_AGC_PREDICT_PATTERN,
                        0xF0);
        on_off = 1;
        break;

    case 0:
    default:
        /* Disable all AGC */
        TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP1_MOD_PHDX_SMUX_H,
                        TSL2521_MASK_MEASUREMENT_SEQUENCER_AGC_ASAT_PATTERN,
                        0x00);

        TSL2521_MOD_REG(TSL2521_REG_MEAS_SEQR_STEP2_MOD_PHDX_SMUX_H,
                        TSL2521_MASK_MEASUREMENT_SEQUENCER_AGC_PREDICT_PATTERN,
                        0x00);

        on_off = 0;
        break;


    }

    /* Set for every iteration */
    TSL2521_MOD_REG(TSL2521_REG_MOD_CALIB_CFG0,
                    TSL2521_MASK_MOD_CALIB_NTH_ITERATION,
                    1);


    return tsl2521_set_agc_enable(chip, on_off);
}

static int tsl2521_set_agc_num_samples(struct ams_chip *chip, uint16_t num_samples)
{
    chip->agc_num_samples = num_samples;

    TSL2521_WR_REG(TSL2521_REG_AGC_NR_SAMPLES_LO,
                   (uint8_t)((uint16_t)num_samples & 0x00FF));
    TSL2521_WR_REG(TSL2521_REG_AGC_NR_SAMPLES_HI,
                   (uint8_t)(((uint16_t)num_samples & 0x0700) >> 8));

    return 0;
}

void tsl2521_clear_sai(struct ams_chip *chip)
{
    ams_i2c_modify(chip->client, chip->shadow,
                   TSL2521_REG_CONTROL,
                   TSL2521_MASK_CLEAR_SAI_ACTIVE,
                   TSL2521_MASK_CLEAR_SAI_ACTIVE);
}

/*  Time base correction  */

#define TSL2521_VSYNC_LSBS_PER_MS   360
#define TSL2521_VSYNC_MAX_PERIOD_MS 90
#define TSL2521_VSYNC_NUM_SAMPLES   9
#define TSL2521_VSYNC_MAX_PLAUSIBLE_PPM 100000
#define TSL2521_SW_VSYNC_TRIGGER    (1 << 0)

static void tsl2521_sort_s32(int32_t *v, int n)
{
    int i, j;

    for (i = 1; i < n; i++) {
        int32_t key = v[i];

        for (j = i - 1; j >= 0 && v[j] > key; j--) {
            v[j + 1] = v[j];
        }
        v[j + 1] = key;
    }
}

int tsl2521_time_base_correction(struct ams_chip *chip, uint32_t vsync_period_ms)
{
    uint8_t saved_enable = 0;
    uint8_t saved_trigger = 0;
    uint32_t target;
    uint16_t count;
    ktime_t t0, t1;
    s64 host_ns, sensor_ns;
    int32_t samples[TSL2521_VSYNC_NUM_SAMPLES];
    int32_t err_ppm;
    int valid = 0;
    int ret;
    int i;

    if (!vsync_period_ms || vsync_period_ms > TSL2521_VSYNC_MAX_PERIOD_MS) {
        return -EINVAL;
    }

    target = vsync_period_ms * TSL2521_VSYNC_LSBS_PER_MS;

    /* Restoring an unread (zero) state would leave the sensor disabled. */
    if (ams_i2c_read(chip->client, TSL2521_REG_ENABLE, &saved_enable) < 0 ||
        ams_i2c_read(chip->client, TSL2521_REG_TRIGGER_MODE, &saved_trigger) < 0) {
        dev_err(&chip->client->dev,
                "time_base: failed to save ENABLE/TRIGGER_MODE state\n");
        return -EIO;
    }

    ams_i2c_write(chip->client, chip->shadow, TSL2521_REG_ENABLE, 0x00);

    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_VSYNC_PERIOD_TARGET_L, (uint8_t)(target & 0xFF));
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_VSYNC_PERIOD_TARGET_H, (uint8_t)((target >> 8) & 0x7F));
    ams_i2c_write(chip->client, chip->shadow, TSL2521_REG_VSYNC_CFG, 0x04);
    ams_i2c_write(chip->client, chip->shadow, TSL2521_REG_TRIGGER_MODE, 0x05);

    ams_i2c_write(chip->client, chip->shadow, TSL2521_REG_VSYNC_CONTROL, 0x00);

    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_ENABLE, TSL2521_MASK_PON);

    for (i = 0; i < TSL2521_VSYNC_NUM_SAMPLES; i++) {
        ams_i2c_write(chip->client, chip->shadow, TSL2521_REG_VSYNC_CONTROL,
                      TSL2521_SW_VSYNC_TRIGGER);
        t0 = ktime_get();

        usleep_range(vsync_period_ms * 1000, vsync_period_ms * 1000 + 500);

        ams_i2c_write(chip->client, chip->shadow, TSL2521_REG_VSYNC_CONTROL,
                      TSL2521_SW_VSYNC_TRIGGER);
        t1 = ktime_get();

        /* On failure the shadow still holds the previous sample's count. */
        ret = ams_i2c_blk_read(chip->client, TSL2521_REG_VSYNC_PERIOD_L,
                               &chip->shadow[TSL2521_REG_VSYNC_PERIOD_L], 2);
        if (ret < 2) {
            dev_warn(&chip->client->dev,
                     "time_base: discarding sample %d (period read failed, %d)\n",
                     i, ret);
            continue;
        }

        count = (uint16_t)chip->shadow[TSL2521_REG_VSYNC_PERIOD_L] |
                ((uint16_t)chip->shadow[TSL2521_REG_VSYNC_PERIOD_H] << 8);

        host_ns = ktime_to_ns(ktime_sub(t1, t0));
        if (host_ns <= 0 || count == 0 || count == 0xFFFF) {
            dev_warn(&chip->client->dev,
                     "time_base: discarding sample %d (count=%u host_ns=%lld)\n",
                     i, count, host_ns);
            continue;
        }

        sensor_ns = (s64)count * TSL2521_MODCLK_PERIOD_NS;
        err_ppm = (int32_t)div64_s64((sensor_ns - host_ns) * 1000000LL, host_ns);

        if (err_ppm > TSL2521_VSYNC_MAX_PLAUSIBLE_PPM ||
            err_ppm < -TSL2521_VSYNC_MAX_PLAUSIBLE_PPM) {
            dev_warn(&chip->client->dev,
                     "time_base: rejecting implausible sample %d (%dppm)\n",
                     i, err_ppm);
            continue;
        }

        samples[valid++] = err_ppm;
    }

    ams_i2c_write(chip->client, chip->shadow, TSL2521_REG_ENABLE, 0x00);
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_TRIGGER_MODE, saved_trigger);
    ams_i2c_write(chip->client, chip->shadow, TSL2521_REG_ENABLE, saved_enable);

    if (valid < 3) {
        dev_err(&chip->client->dev, "time_base: only %d/%d usable samples\n",
                valid, TSL2521_VSYNC_NUM_SAMPLES);
        return -EIO;
    }

    tsl2521_sort_s32(samples, valid);
    chip->time_base_err_ppm = samples[valid / 2];

    dev_info(&chip->client->dev,
             "time_base: %d/%d samples, spread %d..%d, median err=%dppm\n",
             valid, TSL2521_VSYNC_NUM_SAMPLES, samples[0], samples[valid - 1],
             chip->time_base_err_ppm);

    return 0;
}

/*  Attributes  */

static ssize_t all_regs_show(struct device *dev, struct device_attribute *attr,
                             char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    uint8_t i;
    uint8_t j;
    int len = 0;
    uint8_t byte = 0;

    AMS_MUTEX_LOCK(&chip->lock);
    for (i = 0x80; i >= 0x80; i += 8) {
        len += scnprintf(buf + len, PAGE_SIZE - len, "0x%02X: ", i);
        for (j = 0; j < 8; ++j) {
            byte = i2c_smbus_read_byte_data(chip->client, i + j);
            len += scnprintf(buf + len, PAGE_SIZE - len, "0x%02x\t\t", byte);
        }
        len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
    }
    AMS_MUTEX_UNLOCK(&chip->lock);
    return len;
}


static ssize_t attribute_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count);
static ssize_t attribute_show(struct device *dev, struct device_attribute *attr,
                              char *buf);
#define AMS_ATTR(name)                                          \
    DEVICE_ATTR(name, 0644, attribute_show, attribute_store)

static ssize_t chip_id_show(struct device *dev, struct device_attribute *attr,
                            char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    uint8_t id, rev, aux;
    int len = 0;

    AMS_MUTEX_LOCK(&chip->lock);
    ams_i2c_read(chip->client, TSL2521_REG_ID, &id);
    ams_i2c_read(chip->client, TSL2521_REG_REVID, &rev);
    ams_i2c_read(chip->client, TSL2521_REG_AUXID, &aux);
    AMS_MUTEX_UNLOCK(&chip->lock);

    len = snprintf(buf, PAGE_SIZE, "0x%02x 0x%02x 0x%02x\n", id, rev, aux);
    return len;
}

static ssize_t als_enable_store(struct device *dev, struct device_attribute *attr,
                                const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    uint32_t enable;

    AMS_MUTEX_LOCK(&chip->lock);
    if (kstrtou32(buf, 0, &enable) == 0) {
        if (enable) {
            ams_i2c_modify(chip->client, chip->shadow,
                           TSL2521_REG_ENABLE, 0x2, 0x2);
            ams_i2c_modify(chip->client, chip->shadow,
                           TSL2521_REG_INTENAB, TSL2521_MASK_AIEN, TSL2521_MASK_AIEN);
            ams_i2c_modify(chip->client, chip->shadow,
                           TSL2521_REG_INTENAB, TSL2521_MASK_SIEN, TSL2521_MASK_SIEN);
        } else {
            ams_i2c_modify(chip->client, chip->shadow,
                           TSL2521_REG_INTENAB, TSL2521_MASK_AIEN, 0x00);
            ams_i2c_modify(chip->client, chip->shadow,
                           TSL2521_REG_INTENAB, TSL2521_MASK_SIEN, 0x00);
            ams_i2c_modify(chip->client, chip->shadow,
                           TSL2521_REG_ENABLE, 0x02, 0x00);
        }
    }
    AMS_MUTEX_UNLOCK(&chip->lock);
    return count;
}

static ssize_t als_enable_show(struct device *dev, struct device_attribute *attr,
                               char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%d\n",
                   (chip->shadow[TSL2521_REG_ENABLE] & 0x2) ? 1 : 0);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return ret;
}

static ssize_t als_data_show(struct device *dev, struct device_attribute *attr,
                             char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_channels channels = {0};
    int lux;
    int len = 0;

    AMS_MUTEX_LOCK(&chip->lock);
    if (!(chip->shadow[TSL2521_REG_ENABLE] & 0x2)) {
        AMS_MUTEX_UNLOCK(&chip->lock);
        return snprintf(buf, PAGE_SIZE, "clear:0 ir:0 clear_gain:0 ir_gain:0 lux:0 (ALS disabled)\n");
    }
    read_als_data(chip, &channels);
    lux = compute_lux(chip, &channels);
    AMS_MUTEX_UNLOCK(&chip->lock);

    len = snprintf(buf, PAGE_SIZE, "clear:%d ir:%d clear_gain:%d ir_gain:%d lux:%d\n",
                   channels.clear, channels.ir,
                   channels.clear_gain, channels.ir_gain, lux);
    return len;
}

static DEVICE_ATTR_RO(all_regs);
static DEVICE_ATTR_RO(chip_id);
static DEVICE_ATTR_RW(als_enable);
static DEVICE_ATTR_RO(als_data);
static AMS_ATTR(clear_channel);
static AMS_ATTR(ir_channel);
static AMS_ATTR(flicker_channel);

static struct attribute *dbg_attrs[] = {
    &dev_attr_all_regs.attr,
    &dev_attr_chip_id.attr,
    &dev_attr_als_enable.attr,
    &dev_attr_als_data.attr,
    NULL,
};

static struct attribute *mux_attrs[] = {
    &dev_attr_clear_channel.attr,
    &dev_attr_ir_channel.attr,
    &dev_attr_flicker_channel.attr,
    NULL,
};

static ssize_t attribute_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count)
{
    uint32_t i;
    uint32_t channel;
    struct ams_chip *chip = dev_get_drvdata(dev);

    for (i = 0; i < (sizeof(mux_attrs) / sizeof(struct attribute *) - 1); ++i) {
        if (!strncmp(attr->attr.name, mux_attrs[i]->name, strlen(attr->attr.name))) {
            AMS_MUTEX_LOCK(&chip->lock);
            if (kstrtou32(buf, 0, &channel) == 0 && channel <= 2) {
                chip->channels[i] = channel;
            }
            AMS_MUTEX_UNLOCK(&chip->lock);
            return count;
        }
    }

    return count;
}

static ssize_t attribute_show(struct device *dev, struct device_attribute *attr,
                              char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    int ret = 0;
    uint32_t i;

    for (i = 0; i < (sizeof(mux_attrs) / sizeof(struct attribute *) - 1); ++i) {
        if (!strncmp(attr->attr.name, mux_attrs[i]->name, strlen(attr->attr.name))) {
            AMS_MUTEX_LOCK(&chip->lock);
            ret = snprintf(buf, PAGE_SIZE, "%d\n", chip->channels[i]);
            AMS_MUTEX_UNLOCK(&chip->lock);
            return ret;
        }
    }
    return ret;
}

static const struct attribute_group mux_attrs_group = {
    .name = "mux",
    .attrs = mux_attrs,
};

static const struct attribute_group dbg_attrs_group = {
    .name = "dbg",
    .attrs = dbg_attrs,
};

static const struct attribute_group *groups[] = {
    &mux_attrs_group,
    &dbg_attrs_group,
    NULL,
};

/*  IRQ Handling    */
static uint8_t get_status(struct ams_chip *chip)
{
    ams_i2c_read(chip->client, TSL2521_REG_STATUS,
                 &chip->shadow[TSL2521_REG_STATUS]);
    return chip->shadow[TSL2521_REG_STATUS];
}

static void irq_callback(struct ams_chip *chip, struct feature_callbacks *callbacks, uint8_t status)
{
    if (callbacks) {
        if (callbacks->irq) {
            callbacks->irq(chip, status);
        }
    }
}

#define TSL2521_VALID_INT_MASK (TSL2521_MASK_AINT | TSL2521_MASK_FINT | TSL2521_MASK_SINT | TSL2521_MASK_MINT)

static int irq_handler(struct ams_chip *chip)
{
    uint8_t status;

    AMS_MUTEX_LOCK(&chip->lock);
    status = get_status(chip);
    if (!(status & TSL2521_VALID_INT_MASK)) {
        AMS_MUTEX_UNLOCK(&chip->lock);
        return 0;
    }

    irq_callback(chip, chip->als, status);
    irq_callback(chip, chip->fifo, status);
    irq_callback(chip, chip->flicker, status);

    ams_i2c_write_direct(chip->client, TSL2521_REG_STATUS, status);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return 1;
}

static irqreturn_t tsl2521_irq(int irq, void *handle)
{
    struct ams_chip *chip = handle;
    struct device *dev = &chip->client->dev;

    if (chip->in_suspend) {
        dev_info(dev, "%s: in suspend\n", __func__);
        chip->irq_pending = 1;
    }
    else if (irq_handler(chip)) {
        return IRQ_HANDLED;
    }

    return IRQ_NONE;
}

static int poll_irq_thread(void *context)
{
    struct ams_chip *chip = (struct ams_chip *)context;
    int us_sleep = 0;

    AMS_MUTEX_LOCK(&chip->lock);
    // Poll period is interpreted in units of 100 usec
    us_sleep = chip->platform_data->poll_period * 100;
    dev_info(&chip->client->dev, "Starting tsl2521 irq polling thread, period: %u us\n", us_sleep);
    AMS_MUTEX_UNLOCK(&chip->lock);
    while (!kthread_should_stop()) {
        (void)irq_handler(chip);
        usleep_range(us_sleep, us_sleep + us_sleep / 10);
    }
    return 0;
}

static int init_irq(struct ams_chip *chip)
{
    unsigned long default_irq_trigger;
    int ret;

    if (chip->platform_data->poll_period == 0) {
        /*** Use Interrupt I/O instead of polled ***/
        /***** Setup GPIO IRQ handler *****/
        if (chip->client->irq <= 0) {
            dev_err(&chip->client->dev, "No IRQ defined in DT (client->irq=%d)\n",
                    chip->client->irq);
            return -1;
        }
        default_irq_trigger =
            irqd_get_trigger_type(irq_get_irq_data(chip->client->irq));
        if (default_irq_trigger == IRQ_TYPE_NONE) {
            dev_warn(&chip->client->dev,
                     "%s: DT trigger type is NONE, forcing IRQ_TYPE_LEVEL_LOW\n",
                     __func__);
            default_irq_trigger = IRQ_TYPE_LEVEL_LOW;
        }
        ams_i2c_write_direct(chip->client, TSL2521_REG_INTENAB, 0x00);
        ams_i2c_write_direct(chip->client, TSL2521_REG_STATUS, 0xFF);
        ams_i2c_write_direct(chip->client, TSL2521_REG_STATUS, 0x00);
        ret = devm_request_threaded_irq(&chip->client->dev, chip->client->irq,
                                        NULL, &tsl2521_irq,
                                        default_irq_trigger |
                                        IRQF_SHARED |
                                        IRQF_ONESHOT,
                                        dev_name(&chip->client->dev), chip);
        if (ret) {
            dev_err(&chip->client->dev, "Failed to request irq %d (ret=%d)\n",
                    chip->client->irq, ret);
            return -1;
        }
        ams_i2c_write_direct(chip->client, TSL2521_REG_STATUS, 0x00);
    }
    else {
        /*** Use Polled I/O instead of interrupt ***/
        chip->poll_irq = kthread_run(poll_irq_thread,
                                     (void *)chip,
                                     "irq_poll");
        if (IS_ERR(chip->poll_irq)) {
            dev_err(&chip->client->dev, "Error starting IRQ polling thread.\n");
            return -1;
        }
    }

    return 0;
}

/*  Device Initialization   */
static int get_id(struct ams_chip *chip, struct device_ids *ids)
{
    ams_i2c_read(chip->client, TSL2521_REG_AUXID, &ids->aux);
    ams_i2c_read(chip->client, TSL2521_REG_REVID, &ids->rev);
    ams_i2c_read(chip->client, TSL2521_REG_ID, &ids->device);

    return 0;
}

#ifdef CONFIG_OF
#define PROPERTY_READ_u32(name, value, pdata)                   \
    if (!of_property_read_u32(pdata->of_node, #name, &value))   \
        pdata->parameters.name = value;

static int init_device_tree(struct tsl2521_i2c_platform_data *pdata)
{   /* Read from device tree overlay */
    uint32_t val;

    if (!pdata->of_node) {
        return 0;
    }

    if (!of_property_read_u32(pdata->of_node, "poll_x100us_period", &val)) {
        pdata->poll_period = val;
    }


    return 0;
}

static int init_device_tree_general(struct ams_chip *chip)
{
    struct device_node *node = of_get_child_by_name(chip->platform_data->of_node, "general");
    uint32_t val;
    if (node) {
        if (!of_property_read_u32(node, "sample_time", &val)) {
            chip->sample_time = (uint16_t)val;
        }

        if (!of_property_read_u32(node, "wait_time", &val)) {
            chip->wait_time = (uint8_t)val;
        }

        if (!of_property_read_u32(node, "agc_mode", &val)) {
            chip->agc_mode = (uint8_t)val;
        }

        if (!of_property_read_u32(node, "agc_num_samples", &val)) {
            chip->agc_num_samples = (uint16_t)val;
        }

        return 1;
    }

    return 0;
}

static const struct of_device_id of_match[] = {
    { .compatible = "ams,tsl2521" },
    {}
};
MODULE_DEVICE_TABLE(of, of_match);
#endif

static int compare_ids(const struct device_ids *expected, struct device_ids *actual)
{
    if ((expected->device == actual->device)
        && (expected->rev == actual->rev)) {
        return 0;
    }

    return 1;
}

static int ams_tsl2521_init_general(struct ams_chip *chip)
{
    int ret;

    if (chip->input) {

        ret = tsl2521_smux_init(chip);
        if (ret < 0)
            return ret;

        ret = tsl2521_sequencer_init(chip);
        if (ret < 0)
            return ret;

        if (init_device_tree_general(chip)) {
            ret = tsl2521_set_sample_time(chip, chip->sample_time);
            if (ret < 0)
                return ret;
            chip->sampling_rate = (1000*1000*1000)/((chip->sample_time+1)*TSL2521_MODCLK_PERIOD_NS);
            ret = tsl2521_set_wait_time(chip, chip->wait_time);
            if (ret < 0)
                return ret;
            ret = tsl2521_set_agc_num_samples(chip, chip->agc_num_samples);
            if (ret < 0)
                return ret;
            ret = tsl2521_set_agc_mode(chip, chip->agc_mode);
            if (ret < 0)
                return ret;
            return 0;
        }
    }
    return -ENODEV;
}

/* Registers written once by init; a mask of 0x00 compares all bits.
 * Registers the hardware or feature drivers change at runtime are excluded. */
static const struct tsl2521_verify_reg {
    uint8_t reg;
    uint8_t mask;
} tsl2521_verify_regs[] = {
    { TSL2521_REG_ENABLE,                       0x01 },
    { TSL2521_REG_CFG0,                         0x00 },
    { TSL2521_REG_CFG1,                         0x00 },
    { TSL2521_REG_CFG8,                         0x00 },
    { TSL2521_REG_MEAS_MODE0,
      (uint8_t)~TSL2521_MASK_MEASUREMENT_SEQUENCER_SINGLE_SHOT },
    { TSL2521_REG_TRIGGER_MODE,                 0x00 },
    { TSL2521_REG_WTIME,                        0x00 },
    { TSL2521_REG_SAMPLE_TIME0,                 0x00 },
    { TSL2521_REG_SAMPLE_TIME1,                 0x00 },
    { TSL2521_REG_AGC_NR_SAMPLES_LO,            0x00 },
    { TSL2521_REG_AGC_NR_SAMPLES_HI,            0x00 },
    { TSL2521_REG_MOD_CALIB_CFG0,               0x00 },
    { TSL2521_REG_MOD_CALIB_CFG2,               0x00 },
    { TSL2521_REG_MOD_GAIN_H,                   0x30 },
    { TSL2521_REG_MEAS_SEQR_RESIDUAL_0,         0x00 },
    { TSL2521_REG_MEAS_SEQR_RESIDUAL_1_AND_WAIT, 0x00 },
    { TSL2521_REG_MEAS_SEQR_STEP0_MOD_PHDX_SMUX_L, 0x00 },
    { TSL2521_REG_MEAS_SEQR_STEP0_MOD_PHDX_SMUX_H, 0x00 },
    { TSL2521_REG_MEAS_SEQR_STEP1_MOD_PHDX_SMUX_L, 0x00 },
    { TSL2521_REG_MEAS_SEQR_STEP1_MOD_PHDX_SMUX_H, 0x0F },
    { TSL2521_REG_MEAS_SEQR_STEP2_MOD_PHDX_SMUX_L, 0x00 },
    { TSL2521_REG_MEAS_SEQR_STEP2_MOD_PHDX_SMUX_H, 0x0F },
    { TSL2521_REG_MEAS_SEQR_STEP3_MOD_PHDX_SMUX_L, 0x00 },
    { TSL2521_REG_MEAS_SEQR_STEP3_MOD_PHDX_SMUX_H, 0x00 },
    { TSL2521_REG_MEAS_SEQR_ALS_FD_1,
      TSL2521_MASK_MEASUREMENT_SEQUENCER_ALS_PATTERN },
    { TSL2521_REG_MEAS_SEQR_FD_0,
      TSL2521_MASK_MEASUREMENT_SEQUENCER_MOD0_FD_PATTERN },
};

static int tsl2521_config_reg_check(struct ams_chip *chip)
{
    struct device *dev = &chip->client->dev;
    int mismatches = 0;
    int i;

    for (i = 0; i < ARRAY_SIZE(tsl2521_verify_regs); i++) {
        const struct tsl2521_verify_reg *v = &tsl2521_verify_regs[i];
        uint8_t mask = v->mask ? v->mask : 0xFF;
        uint8_t hw = 0;
        int ret;

        ret = ams_i2c_read(chip->client, v->reg, &hw);
        if (ret < 0) {
            dev_err(dev, "%s: read reg 0x%02X failed: %d\n",
                    __func__, v->reg, ret);
            return ret;
        }

        if ((hw & mask) != (chip->shadow[v->reg] & mask)) {
            dev_warn(dev, "%s: reg 0x%02X mismatch: hw=0x%02X expected=0x%02X\n",
                     __func__, v->reg, hw, chip->shadow[v->reg]);
            mismatches++;
        }
    }

    return mismatches;
}

/* Returns 0 if the core configuration still matches the shadow, 1 if it was
 * lost and restored by re-initialization, or a negative error. */
int tsl2521_verify_and_reinit(struct ams_chip *chip)
{
    struct device *dev = &chip->client->dev;
    int ret;

    ret = tsl2521_config_reg_check(chip);
    if (ret < 0)
        return ret;
    if (ret == 0)
        return 0;

    dev_warn(dev, "%s: core config lost, re-initializing\n", __func__);

    /* PON first, then wait out tWAKEUP in case the chip lost power. */
    ret = ams_i2c_modify(chip->client, chip->shadow,
                         TSL2521_REG_ENABLE, 0x01, 0x01);
    if (ret < 0) {
        dev_err(dev, "%s: cannot set PON: %d\n", __func__, ret);
        return ret;
    }
    msleep(3);

    ret = ams_tsl2521_init_general(chip);
    if (ret < 0) {
        dev_err(dev, "%s: re-init failed: %d\n", __func__, ret);
        return ret;
    }

    ret = tsl2521_flicker_recover(chip);
    if (ret < 0) {
        dev_err(dev, "%s: flicker recovery failed: %d\n", __func__, ret);
        return ret;
    }

    ret = tsl2521_config_reg_check(chip);
    if (ret < 0)
        return ret;
    if (ret > 0) {
        dev_err(dev, "%s: %d registers still wrong after re-init\n",
                __func__, ret);
        return -EIO;
    }

    return 1;
}

static int init_features(struct ams_chip *chip)
{

    if (ams_tsl2521_init_als(chip)) {
        return -ENODEV;
    }
    if (ams_tsl2521_init_fifo(chip)) {
        goto fifo_failed;
    }
    if (ams_tsl2521_init_flicker(chip)) {
        goto flicker_failed;
    }
    if (init_irq(chip)) {
        goto irq_failed;
    }
    return 0;

irq_failed:
    ams_tsl2521_remove_flicker(chip);
flicker_failed:
    ams_tsl2521_remove_fifo(chip);
fifo_failed:
    ams_tsl2521_remove_als(chip);
    return -ENODEV;
}

static void remove_features(struct ams_chip *chip)
{
    ams_tsl2521_remove_fifo(chip);
    ams_tsl2521_remove_flicker(chip);
    ams_tsl2521_remove_als(chip);
}

static int init_input_device(struct ams_chip *chip)
{
    chip->input = devm_input_allocate_device(&chip->client->dev);
    chip->input->name = "tsl2521";
    chip->input->id.bustype = BUS_I2C;
    input_set_drvdata(chip->input, chip);
    if (input_register_device(chip->input)) {
        dev_err(&chip->client->dev, "%s: Can't register input device '%s'\n", __func__, chip->platform_data->name);
        return -ENODEV;
    }
    if (sysfs_create_groups(&chip->client->dev.kobj, groups)) {
        dev_err(&chip->client->dev, "Error creating syfs attribute group.\n");
    }
    return 0;
}

static void power_device(struct ams_chip *chip, uint8_t power)
{   /* Set PON bit */
    if (power) {
        ams_i2c_modify(chip->client, chip->shadow,
                       TSL2521_REG_ENABLE, 0x01, 0x01);
    }
    else {
        ams_i2c_modify(chip->client, chip->shadow,
                       TSL2521_REG_ENABLE, 0x01, 0x00);
    }
}

static int validate_device(struct ams_chip *chip)
{
    //Verify chip IDs and determine device type
    struct device *dev = &chip->client->dev;
    struct device_ids ids;
    int i;
    int retry;

    if (!i2c_check_functionality(chip->client->adapter, I2C_FUNC_SMBUS_BYTE_DATA)) {
        dev_err(dev, "%s: i2c smbus byte data unsupported\n", __func__);
        return -EOPNOTSUPP;
    }

    /* requires PON=1 to access registers reliably after power-up.
     * Set PON first, then delay for chip to become ready (datasheet tWAKEUP ~2.7ms),
     * then retry reading ID a few times to avoid read failures when probe
     * happens too early during boot. */
    ams_i2c_modify(chip->client, chip->shadow,
                   TSL2521_REG_ENABLE, 0x01, 0x01);
    msleep(3);

    for (retry = 0; retry < 3; retry++) {
        get_id(chip, &ids);
        dev_info(dev, "%s: try%d device id:%02x revid:%02x aux:%02x\n",
                __func__, retry, ids.device, ids.rev, ids.aux);
        for (i = 0; i < ARRAY_SIZE(dev_ids); i++) {
            if (!compare_ids(&dev_ids[i], &ids)) {
                dev_info(dev, "%s: '%s revid_2: 0x%x' detected\n", __func__,
                         dev_names[i], ids.aux);
                chip->device_index = i;
                dev_info(&chip->client->dev, "%s: SUCCESS\n", __func__);
                return 0;
            }
        }
        /* All-zero or all-0xFF read means I2C/regulator is not ready yet */
        if (ids.device == 0x00 || ids.device == 0xFF) {
            msleep(5);
            continue;
        }
        break;
    }

    dev_err(dev, "%s: chip ID not supported (id=%02x)\n",
            __func__, ids.device);
    /* Return -EPROBE_DEFER so the kernel retries probe later.
     * Suitable for the case where regulator/i2c-bus is not ready at boot.
     * Note: if the chip is genuinely absent or the ID truly mismatches,
     *       the kernel will keep retrying; correct DTS configuration is
     *       required to avoid this. */
    return -EPROBE_DEFER;

}

static int get_platform_data(struct ams_chip *chip)
{   /* Get platform data and initialize */
    struct device *dev = &chip->client->dev;
    struct tsl2521_i2c_platform_data *platform_data = dev->platform_data;

#ifdef CONFIG_OF
    if (!platform_data) {
        platform_data = devm_kzalloc(dev, sizeof(struct tsl2521_i2c_platform_data),
                                     GFP_KERNEL);
        if (!platform_data) {
            dev_info(dev, "still no platform data\n");
            return -ENOMEM;
        }
        if (of_match_device(of_match, &chip->client->dev)) {
            platform_data->of_node = chip->client->dev.of_node;
            init_device_tree(platform_data);
        }
    }
#endif
    chip->platform_data = platform_data;

    return 0;
}

/*  Linux Driver API    */
/* Delayed init work: actual hardware initialization runs in workqueue
 * context after I2C bus has stabilized, so probe() returns immediately
 * without blocking the kernel boot process. */
static void delayed_init_work(struct work_struct *work)
{
    struct ams_chip *chip = container_of(work, struct ams_chip,
                                         delayed_init.work);
    struct device *dev = &chip->client->dev;
    int ret;

    if (chip->driver_remove)
        return;

    dev_info(dev, "delayed init starting\n");

    AMS_MUTEX_LOCK(&chip->lock);
    ret = validate_device(chip);
    if (ret < 0)
        goto retry;

    if (!chip->input) {
        /* One-time registrations; not safe to repeat on retries. */
        if (get_platform_data(chip)) {
            AMS_MUTEX_UNLOCK(&chip->lock);
            dev_err(dev, "delayed init failed\n");
            return;
        }
        power_device(chip, 1);
        if (init_input_device(chip)) {
            AMS_MUTEX_UNLOCK(&chip->lock);
            dev_err(dev, "delayed init failed\n");
            return;
        }
    }

    ret = ams_tsl2521_init_general(chip);
    if (ret < 0)
        goto retry;

    if (init_features(chip)) {
        AMS_MUTEX_UNLOCK(&chip->lock);
        dev_err(dev, "delayed init failed\n");
        return;
    }
    chip->init_retry_count = 0;
    AMS_MUTEX_UNLOCK(&chip->lock);
    dev_info(dev, "delayed init success\n");
    return;

retry:
    AMS_MUTEX_UNLOCK(&chip->lock);
    if (chip->init_retry_count < MAX_INIT_RETRIES) {
        chip->init_retry_count++;
        dev_warn(dev, "Init failed (%d), retry %d/%d in 1s\n",
                 ret, chip->init_retry_count, MAX_INIT_RETRIES);
        schedule_delayed_work(&chip->delayed_init, msecs_to_jiffies(1000));
        return;
    }
    dev_err(dev, "Init failed after %d retries: %d\n",
            MAX_INIT_RETRIES, ret);
}

static int device_probe(struct i2c_client *client)
{
    struct ams_chip *chip;
    struct device *dev = &client->dev;

    dev_info(dev, "Probe (deferred init)\n");

    chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
    if (!chip) {
        return -ENOMEM;
    }
    mutex_init(&chip->lock);
    chip->client = client;
    chip->driver_remove = false;

    /* Set clientdata early so device_remove can cancel delayed work */
    i2c_set_clientdata(client, chip);

    INIT_DELAYED_WORK(&chip->delayed_init, delayed_init_work);
    schedule_delayed_work(&chip->delayed_init, msecs_to_jiffies(10000));

    return 0;
}

static int device_suspend(struct device *dev)
{
    struct ams_chip *chip = dev_get_drvdata(dev);

    if (!chip || !chip->platform_data)
        return 0;

    dev_info(dev, "%s\n", __func__);
    cancel_delayed_work_sync(&chip->delayed_init);
    AMS_MUTEX_LOCK(&chip->lock);
    chip->in_suspend = 1;
    /* Blocks if work is active */
    ams_tsl2521_remove_fifo(chip);
    if (chip->wake_irq)
        irq_set_irq_wake(chip->client->irq, 1);
    else if (chip->powered)
        dev_info(dev, "powering off\n");
    AMS_MUTEX_UNLOCK(&chip->lock);

    return 0;
}

static int device_resume(struct device *dev)
{
    struct ams_chip *chip = dev_get_drvdata(dev);

    if (!chip || !chip->platform_data)
        return 0;

    dev_info(dev, "%s\n", __func__);
    AMS_MUTEX_LOCK(&chip->lock);
    if (chip->wake_irq)
        irq_set_irq_wake(chip->client->irq, 0);
    /*
     * tsl2521_irq() ignores all interrupts while in_suspend is set. The level IRQ
     * stays asserted, so an interrupt that came during suspend comes again.
     */
    chip->in_suspend = 0;
    chip->irq_pending = 0;
    AMS_MUTEX_UNLOCK(&chip->lock);

    return 0;
}

static void device_remove(struct i2c_client *client)
{
    struct ams_chip *chip = i2c_get_clientdata(client);

    if (!chip)
        return;

    cancel_delayed_work_sync(&chip->delayed_init);
    chip->driver_remove = true;

    if (!chip->platform_data)
        goto out;

    wake_up_all(&chip->fifo_wait);
    if (chip->gpiod_interrupt)
        devm_free_irq(&client->dev, client->irq, chip);
    if (chip->platform_data->poll_period != 0)
        (void)kthread_stop(chip->poll_irq);
    if (chip->platform_data->platform_teardown)
        chip->platform_data->platform_teardown(&client->dev);
    sysfs_remove_groups(&chip->client->dev.kobj, groups);
    remove_features(chip);
out:
    i2c_set_clientdata(client, NULL);
}

static const struct dev_pm_ops pm_ops = {
    .suspend = device_suspend,
    .resume = device_resume,
};

static struct i2c_driver ams_driver = {
    .driver = {
        .name = "tsl2521",
        .pm = &pm_ops,
#ifdef CONFIG_OF
        .of_match_table = of_match_ptr(of_match),
#endif
    },
    .id_table = tsl2521_idtable,
    .probe = device_probe,
    .remove = device_remove,
};

module_i2c_driver(ams_driver);

#if IS_ENABLED(CONFIG_SENSORS_TSL2521_KUNIT_TEST)
#include "ams_tsl2521_test.c"
#endif

MODULE_AUTHOR("AMS AOS Software<cs.americas@ams.com>");
MODULE_DESCRIPTION("AMS sensor driver");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.5");
