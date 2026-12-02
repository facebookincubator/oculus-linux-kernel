/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#include <linux/input.h>
#include <linux/i2c.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/math64.h>
#include "ams_tsl2521.h"
#include "ams_tsl2521_reg.h"
#include "ams_i2c.h"
#include "ams_tsl2521_als.h"
#include "ams_tsl2521_coeff.h"
#include "qmath.h"
//#include <asm/div64.h>

#define MOD_CLOCK  1389			//nano second

static void config_als(struct ams_chip *chip);

#ifdef CONFIG_QUALCOMM_AP
#include <linux/sensors.h>
static struct sensors_classdev als_sensors_cdev = {
    .name = "tsl2521-als",
    .vendor = "AMS",
    .enabled = 0,
    .sensors_enable = NULL,
};
#endif

struct coefficient{
    int32_t clear;
    int32_t ir;
    int32_t dgf;
};

struct als_chip {
    struct feature_callbacks callbacks;
    struct input_dev *input;
    struct ams_chip *chip;
    struct als_channels raw_data;
    int lux;
    uint16_t num_samples;
    uint8_t channel_disable;
    uint8_t channels;
    uint8_t persist;
    uint8_t valid;
    struct coefficient coefA;
    struct coefficient coefB;
    struct coefficient coefC;
    uint32_t ir_clear_ratio_a;
    uint32_t ir_clear_ratio_b;
    uint32_t ir_clear_ratio_scale;
    uint32_t coefficient_q_bits;
    bool enabled;
    bool auto_gain;
    uint32_t scalar_k_clear;
    uint32_t scalar_k_ir;
    uint32_t ratio_clear_ir;
#ifdef CONFIG_QUALCOMM_AP
    struct sensors_classdev cdev;
#endif
};
#define MOD_GAIN_TBL_SCALE    10    /* have to scale because lowest gain is 0.5 */

/* ERS v0.2 s6.3.3.4: DFG 7.4977 * COEF_A 0.1579 = 1.183886, in Q16 */
#define TSL2521_DFG_COEF_A_Q16  77588
static uint16_t mod_gain_tbl_x10[14] ={ 5,  /* 0.5*10 */
                                    10,
                                    20,
                                    40,
                                    80,
                                    160,
                                    320,
                                    640,
                                    1280,
                                    2560,
                                    5120,
                                    10240,
                                    20480,
                                    40960 };

static struct als_chip *get_als_chip(struct ams_chip *chip)
{
    return container_of(chip->als, struct als_chip, callbacks);
}


static void set_als_thresh(struct ams_chip *chip, uint32_t low, uint32_t high)
{
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_AILT0, (uint8_t)(low & 0x000000FF));
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_AILT1, (uint8_t)(low & 0x0000FF00) >> 8);
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_AILT2, (uint8_t)(low & 0x00FF0000) >> 8);
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_AIHT0, (uint8_t)(high & 0x000000FF));
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_AIHT1, (uint8_t)(high & 0x0000FF00) >> 8);
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_AIHT2, (uint8_t)(high & 0x00FF0000) >> 8);
}

static void set_als_num_samples(struct ams_chip *chip, uint16_t num_samples)
{
    struct als_chip *als = get_als_chip(chip);

    als->num_samples = num_samples;

    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_ALS_NR_SAMPLES0, (uint8_t)((uint16_t)num_samples & 0x00FF));
    ams_i2c_write(chip->client, chip->shadow,
                  TSL2521_REG_ALS_NR_SAMPLES1, (uint8_t)(((uint16_t)num_samples & 0x0700) >> 8));
}

static void get_als_num_samples(struct ams_chip *chip)
{
    struct als_chip *als = get_als_chip(chip);

    ams_i2c_read(chip->client, TSL2521_REG_ALS_NR_SAMPLES0, &chip->shadow[TSL2521_REG_ALS_NR_SAMPLES0]);
    ams_i2c_read(chip->client, TSL2521_REG_ALS_NR_SAMPLES1, &chip->shadow[TSL2521_REG_ALS_NR_SAMPLES1]);
    als->num_samples = 0;
    als->num_samples = (uint16_t)(*(uint8_t *)&chip->shadow[TSL2521_REG_ALS_NR_SAMPLES1] & 0x03) << 8;
    als->num_samples |= (uint16_t)*(uint8_t *)&chip->shadow[TSL2521_REG_ALS_NR_SAMPLES0];
}

static void set_als_persistence(struct ams_chip *chip, uint8_t persistence)
{
    struct als_chip *als = get_als_chip(chip);

    ams_i2c_modify(chip->client, chip->shadow,
                   TSL2521_REG_CFG5, TSL2521_MASK_APERS, persistence);
    als->persist = persistence;
}

static int enable_als(struct ams_chip *chip, uint8_t enable)
{
    struct als_chip *als = get_als_chip(chip);
    struct device *dev = &chip->client->dev;
    int ret;

    if (enable) {
        ret = tsl2521_verify_and_reinit(chip);
        if (ret < 0) {
            dev_err(dev, "%s: register check failed: %d\n", __func__, ret);
            goto out_disabled;
        }
        if (ret > 0)
            config_als(chip);

        ret = ams_i2c_modify(chip->client, chip->shadow,
                             TSL2521_REG_ENABLE, 0x2, 0x2);
        if (!ret)
            ret = ams_i2c_modify(chip->client, chip->shadow,
                                 TSL2521_REG_INTENAB,
                                 TSL2521_MASK_AIEN, TSL2521_MASK_AIEN);
        if (!ret)
            ret = ams_i2c_modify(chip->client, chip->shadow,
                                 TSL2521_REG_INTENAB,
                                 TSL2521_MASK_SIEN, TSL2521_MASK_SIEN);
        if (ret < 0) {
            dev_err(dev, "%s: failed to write enable bits: %d\n",
                    __func__, ret);
            goto out_disabled;
        }

        {
            uint8_t reg_enable = 0;
            uint8_t reg_intenab = 0;
            bool confirmed = true;

            if (ams_i2c_read(chip->client, TSL2521_REG_ENABLE,
                             &reg_enable) < 0 ||
                !(reg_enable & 0x2)) {
                confirmed = false;
            }
            if (ams_i2c_read(chip->client, TSL2521_REG_INTENAB,
                             &reg_intenab) < 0 ||
                (reg_intenab & (TSL2521_MASK_AIEN | TSL2521_MASK_SIEN)) !=
                    (TSL2521_MASK_AIEN | TSL2521_MASK_SIEN)) {
                confirmed = false;
            }
            if (!confirmed) {
                dev_err(dev,
                        "%s: enable bits not confirmed (ENABLE=%02X INTENAB=%02X), disabling\n",
                        __func__, reg_enable, reg_intenab);
                ams_i2c_modify(chip->client, chip->shadow,
                               TSL2521_REG_INTENAB,
                               TSL2521_MASK_AIEN, 0x00);
                ams_i2c_modify(chip->client, chip->shadow,
                               TSL2521_REG_ENABLE, 0x02, 0x00);
                ret = -EIO;
                goto out_disabled;
            }
        }
    } else {
        int ret2;

        ret = ams_i2c_modify(chip->client, chip->shadow,
                             TSL2521_REG_INTENAB, TSL2521_MASK_AIEN, 0x00);
        if (ret < 0)
            dev_err(dev, "%s: failed to clear AIEN: %d\n", __func__, ret);
        ret2 = ams_i2c_modify(chip->client, chip->shadow,
                              TSL2521_REG_ENABLE, 0x02, 0x00);
        if (ret2 < 0) {
            dev_err(dev, "%s: failed to clear AEN: %d\n", __func__, ret2);
            if (ret >= 0)
                ret = ret2;
        }
        if (ret < 0) {
            /* Leave als->enabled set so the next open retries the disable. */
            als->valid = 0;
            return ret;
        }
    }

    als->enabled = enable;
    als->valid = 0;
    return 0;

out_disabled:
    als->enabled = 0;
    als->valid = 0;
    return ret;
}


void read_als_data(struct ams_chip *chip, struct als_channels *channels)
{
    /* Using the default values on TSL2521S the ALS data is 20-bit wide --
     * 16bit integration data + 4bit residuals. Since the ALS_DATA registers
     * are only 16bit wide the 4bit residuals are only visible if the
     * highest 4 bits of the "normal" integration bits are 0. In this case
     * the "normal" integration bits get shifted by 4 to the left and the
     * residual bits are shown in the 4 lowest bits. Additionally, the
     * ALS_DATA0_SCALED_STATUS bit and the ALS_DATA1_SCALED_STATUS bit
     * gets set to 1 to indicate that for a 20 bit wide result 4 zero
     * bits have to be added on the high side of the word. Otherwise the
     * 4 additional bits need to be added on the low side. That means
     * in the latter case the scaling has to be done on the host side
     * by shifting the result by 4 to the left to always get the same
     * 20bit range.
     *
     * Therefore, to have the right information to interpret the ALS_DATA
     * results correctly, ALS_STATUS needs to be read first and the ALS_DATA
     * registers immediately afterwards. It is recommended to do this in one
     * I2C block read including the ALS_STATUS2 register since the latter
     * contains the ALS_DATA0_GAIN_STATUS and the ALS_DATA1_GAIN_STATUS
     * fields that are necessary for the lux equation as well. Doing it
     * this way it is guaranteed by design that all ALS_DATA results are
     * from the same integration cycle.
     *
     */
    ams_i2c_blk_read(chip->client, TSL2521_REG_ALS_STATUS,
                     &chip->shadow[TSL2521_REG_ALS_STATUS], 8);

    chip->saturated = false;

    /* Clear */
    uint16_t data = (chip->shadow[TSL2521_REG_DATAH0] << 8) | chip->shadow[TSL2521_REG_DATAL0];
    /* check saturation */
    if((data == 0xFFFF) || (data == 0xFFFE)){
        chip->saturated = true;
    }
    channels->clear = data;

    if (!(chip->shadow[TSL2521_REG_ALS_STATUS] &
          TSL2521_MASK_ALS_DATA0_SCALED_STATUS)) {
        /*dev_info(&chip->client->dev, "clear scaled\n");*/
        channels->clear = channels->clear << 4;
    }
    channels->clear_gain = (*(uint16_t *)&chip->shadow[TSL2521_REG_ALS_STATUS2] & 0x0F);

    /* Ir */
    data = (chip->shadow[TSL2521_REG_DATAH1] << 8) | chip->shadow[TSL2521_REG_DATAL1];
    /* check saturation */
    if((data == 0xFFFF) || (data == 0xFFFE)){
        chip->saturated = true;
    }
    channels->ir = data;

    if (!(chip->shadow[TSL2521_REG_ALS_STATUS] &
          TSL2521_MASK_ALS_DATA1_SCALED_STATUS)) {
        /*dev_info(&chip->client->dev, "clear scaled\n");*/
        channels->ir = channels->ir << 4;
    }
    channels->ir_gain = ((*(uint16_t *)&chip->shadow[TSL2521_REG_ALS_STATUS2] & 0xF0) >> 4);

    /*dev_info(&chip->client->dev, "clear_data: %08x, ir_data: %08x \n", channels->clear, channels->ir);*/

}

/* -----------------------------------------------------
 *     Residual Bits      |          Gain              |
 * =====================================================
 *          4             |       0.5x up to 128x      |
 * -----------------------------------------------------
 *          3             |           256x             |
 * -----------------------------------------------------
 *          2             |           512x             |
 * -----------------------------------------------------
 *          1             |          1024x             |
 * -----------------------------------------------------
 *          0             |          2048x             |
 * -----------------------------------------------------
 */

static uint32_t get_atime_ms(struct ams_chip *chip)
{
    uint32_t als_integration_time;
    struct als_chip *als = get_als_chip(chip);

    als_integration_time = (als->num_samples+1) * (chip->sample_time+1) * MOD_CLOCK;

    /* return value in ms */
    return (als_integration_time/1000000);
}

int compute_lux(struct ams_chip *chip, struct als_channels *channels)
{
    struct als_chip *als = get_als_chip(chip);
    int lux = 0;
    int32_t again, atime;
    int32_t clear_data;
    int64_t q_var4;

    if ((chip == NULL) || (channels == NULL))
        return -1;

    /* ALS_STATUS2 gain code is 4 bits; the table has only 14 entries */
    if (channels->clear_gain >=
        (sizeof(mod_gain_tbl_x10) / sizeof(mod_gain_tbl_x10[0]))) {
        dev_err(&chip->client->dev, "compute_lux: invalid gain code %d\n",
                channels->clear_gain);
        return -1;
    }

    clear_data = (int32_t)channels->clear;

    /* Clear channel only, so always the clear gain */
    again = mod_gain_tbl_x10[channels->clear_gain];

    if (als->ratio_clear_ir) {
        int32_t ir_data = (int32_t)channels->ir;
        int32_t ir_gain;

        if (channels->ir_gain >=
            (sizeof(mod_gain_tbl_x10) / sizeof(mod_gain_tbl_x10[0]))) {
            dev_err(&chip->client->dev,
                    "compute_lux: invalid ir gain code %d\n", channels->ir_gain);
            return -1;
        }
        ir_gain = mod_gain_tbl_x10[channels->ir_gain];

        if (ir_gain && channels->clear_gain != channels->ir_gain)
            ir_data = (int32_t)((int64_t)ir_data * again / ir_gain);

        clear_data -= (int32_t)((int64_t)als->ratio_clear_ir * ir_data / 1000);
    }

    if (clear_data <= 0)
        return 0;

    atime = get_atime_ms(chip);
    if (atime == 0)
        atime = 1;

    /* Lux = DFG * COEF_A * CLEAR / (AGain * ATime) */
    q_var4 = ((int64_t)clear_data * TSL2521_DFG_COEF_A_Q16) >> 16;
    lux = (int32_t)((q_var4 * MOD_GAIN_TBL_SCALE) / ((int64_t)again * atime));

    if (als->scalar_k_clear && als->scalar_k_clear != 1000) {
        lux = (int32_t)((int64_t)lux * als->scalar_k_clear / 1000);
    }

    dev_info(&chip->client->dev,
             "compute_lux: clear=%d gain_x10=%d atime=%dms -> lux=%d\n",
             clear_data, again, atime, lux);

    return lux;
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
                            const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    uint32_t enable;

    AMS_MUTEX_LOCK(&chip->lock);
    if (kstrtou32(buf, 0, &enable)) {
        dev_err(&chip->client->dev, "kstrtou32() error.\n");
        AMS_MUTEX_UNLOCK(&chip->lock);
        return count;
    }
    if (enable_als(chip, (uint8_t)enable) < 0) {
        AMS_MUTEX_UNLOCK(&chip->lock);
        return -EIO;
    }
    AMS_MUTEX_UNLOCK(&chip->lock);
    return count;
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
                           char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%d\n", als->enabled);
    AMS_MUTEX_UNLOCK(&chip->lock);

    return ret;
}

static ssize_t data_show(struct device *dev, struct device_attribute *attr,
                         char *buf);
#define ALS_DATA_ATTR(name)                     \
    DEVICE_ATTR(name, 0644, data_show, NULL)

static ALS_DATA_ATTR(ch0);
static ALS_DATA_ATTR(ch1);
static ALS_DATA_ATTR(valid);
static ALS_DATA_ATTR(lux);

static ssize_t coef_show(struct device *dev, struct device_attribute *attr,
                         char *buf);

#define ALS_COEF_ATTR(name)                     \
    DEVICE_ATTR(name, 0644, coef_show, NULL)

static ALS_COEF_ATTR(clear);
static ALS_COEF_ATTR(ir);
static ALS_COEF_ATTR(dgf);
static ALS_COEF_ATTR(scale);

static ssize_t config_show(struct device *dev, struct device_attribute *attr,
                           char *buf);
static ssize_t config_store(struct device *dev, struct device_attribute *attr,
                            const char *buf, size_t count);
#define ALS_CFG_ATTR(name)                              \
    DEVICE_ATTR(name, 0644, config_show, config_store)

static ALS_CFG_ATTR(num_samples);
static ALS_CFG_ATTR(persist);
static ALS_CFG_ATTR(channels);

static DEVICE_ATTR_RW(enable);

static ssize_t scalar_k_clear_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%u\n", als->scalar_k_clear);
    AMS_MUTEX_UNLOCK(&chip->lock);
    dev_info(&chip->client->dev, "scalar_k_clear_show -> %u\n", als->scalar_k_clear);
    return ret;
}

static ssize_t scalar_k_clear_store(struct device *dev, struct device_attribute *attr,
                                    const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    uint32_t val;

    if (kstrtou32(buf, 0, &val))
        return -EINVAL;

    AMS_MUTEX_LOCK(&chip->lock);
    als->scalar_k_clear = val;
    AMS_MUTEX_UNLOCK(&chip->lock);
    dev_info(&chip->client->dev, "scalar_k_clear_store -> %u\n", val);
    return count;
}

static struct device_attribute dev_attr_scalar_k_clear = __ATTR(scalar_k_clear, 0664, scalar_k_clear_show, scalar_k_clear_store);

static ssize_t scalar_k_ir_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%u\n", als->scalar_k_ir);
    AMS_MUTEX_UNLOCK(&chip->lock);
    dev_info(&chip->client->dev, "scalar_k_ir_show -> %u\n", als->scalar_k_ir);
    return ret;
}

static ssize_t scalar_k_ir_store(struct device *dev, struct device_attribute *attr,
                                 const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    uint32_t val;

    if (kstrtou32(buf, 0, &val))
        return -EINVAL;

    AMS_MUTEX_LOCK(&chip->lock);
    als->scalar_k_ir = val;
    AMS_MUTEX_UNLOCK(&chip->lock);
    dev_info(&chip->client->dev, "scalar_k_ir_store -> %u\n", val);
    return count;
}

static struct device_attribute dev_attr_scalar_k_ir = __ATTR(scalar_k_ir, 0664, scalar_k_ir_show, scalar_k_ir_store);

static ssize_t ratio_clear_ir_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%u\n", als->ratio_clear_ir);
    AMS_MUTEX_UNLOCK(&chip->lock);
    dev_info(&chip->client->dev, "ratio_clear_ir_show -> %u\n", als->ratio_clear_ir);
    return ret;
}

static ssize_t ratio_clear_ir_store(struct device *dev, struct device_attribute *attr,
                                    const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    uint32_t val;

    if (kstrtou32(buf, 0, &val))
        return -EINVAL;

    AMS_MUTEX_LOCK(&chip->lock);
    als->ratio_clear_ir = val;
    AMS_MUTEX_UNLOCK(&chip->lock);
    dev_info(&chip->client->dev, "ratio_clear_ir_store -> %u\n", val);
    return count;
}

static struct device_attribute dev_attr_ratio_clear_ir = __ATTR(ratio_clear_ir, 0664, ratio_clear_ir_show, ratio_clear_ir_store);

static struct attribute *config_attrs[] = {
    &dev_attr_num_samples.attr,
    &dev_attr_persist.attr,
    &dev_attr_channels.attr,
    &dev_attr_enable.attr,
    &dev_attr_scalar_k_clear.attr,
    &dev_attr_scalar_k_ir.attr,
    &dev_attr_ratio_clear_ir.attr,
    NULL,
};

enum als_config {
    NUM_SAMPLES_CFG=0,
    PERSIST_CFG,
    CHANNELS_CFG
};

static ssize_t config_show(struct device *dev, struct device_attribute *attr,
                           char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    int ret = 0;
    uint32_t i;

    for (i = 0; i < (sizeof(config_attrs) / sizeof(struct attribute *) - 1); ++i) {
        if (!strncmp(attr->attr.name, config_attrs[i]->name, strlen(attr->attr.name))) {
            AMS_MUTEX_LOCK(&chip->lock);
            switch (i) {
            case NUM_SAMPLES_CFG:
                get_als_num_samples(chip);
                ret = snprintf(buf, PAGE_SIZE, "%d\n", als->num_samples);
                break;
            case PERSIST_CFG:
                ret = snprintf(buf, PAGE_SIZE, "%d\n", als->persist);
                break;
            case CHANNELS_CFG:
                ret = snprintf(buf, PAGE_SIZE, "%d\n", als->channels);
                break;
            default:
                ret = snprintf(buf, PAGE_SIZE, "not found\n");
                break;
            }
            AMS_MUTEX_UNLOCK(&chip->lock);
            return ret;
        }
    }
    return ret;
}

static ssize_t config_store(struct device *dev, struct device_attribute *attr,
                            const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    uint32_t i = 0;
    uint32_t data;

    if (!kstrtou32(buf, 0, &data)) {
        for (i = 0; i < (sizeof(config_attrs) / sizeof(struct attribute *) - 1); ++i) {
            if (!strncmp(attr->attr.name, config_attrs[i]->name, strlen(attr->attr.name))) {
                AMS_MUTEX_LOCK(&chip->lock);
                switch (i) {
                case NUM_SAMPLES_CFG:
                    set_als_num_samples(chip, data);
                    break;
                case PERSIST_CFG:
                    set_als_persistence(chip, (uint8_t )data);
                    break;
                case CHANNELS_CFG:
                    als->channels = data;
                    break;
                default:
                    break;
                }
                AMS_MUTEX_UNLOCK(&chip->lock);
                return count;
            }
        }
    }
    return count;
}

static struct attribute *data_attrs[] = {
    &dev_attr_ch0.attr,
    &dev_attr_ch1.attr,
    &dev_attr_valid.attr,
    &dev_attr_lux.attr,
    NULL,
};

static ssize_t data_show(struct device *dev, struct device_attribute *attr,
                         char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    int ret = 0;
    uint32_t i;

    for (i = 0; i < (sizeof(data_attrs) / sizeof(struct attribute *) - 1); ++i) {
        if (!strncmp(attr->attr.name, data_attrs[i]->name, strlen(attr->attr.name))) {
            AMS_MUTEX_LOCK(&chip->lock);
            if (i == 0) {
                ret = snprintf(buf, PAGE_SIZE, "clear: %d, clear_gain: %d\n", als->raw_data.clear, mod_gain_tbl_x10[als->raw_data.clear_gain]);
            }
            if (i == 1) {
                int32_t ir_val = als->raw_data.ir;
                if (als->scalar_k_ir && als->scalar_k_ir != 1000) {
                    ir_val = (int32_t)((int64_t)ir_val * als->scalar_k_ir / 1000);
                }
                ret = snprintf(buf, PAGE_SIZE, "ir: %d, ir_gain: %d\n", ir_val, mod_gain_tbl_x10[als->raw_data.ir_gain]);
            }
            if (i == 2) { //show valid
                ret = snprintf(buf, PAGE_SIZE, "%d\n", als->valid);
            }
            if (i == 3) { //show lux
                ret = snprintf(buf, PAGE_SIZE, "%d\n", als->lux);
            }
            AMS_MUTEX_UNLOCK(&chip->lock);
            return ret;
        }
    }
    return ret;
}

static struct attribute *coef_attrs[] = {
    &dev_attr_clear.attr,
    &dev_attr_ir.attr,
    &dev_attr_dgf.attr,
    &dev_attr_scale.attr,
    NULL,
};

enum ams_coefs {
    COEF_CLEAR=0,
    COEF_IR,
    COEF_DGF,
    COEF_SCALE,
};

static ssize_t coef_show(struct device *dev, struct device_attribute *attr,
                         char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct als_chip *als = get_als_chip(chip);
    int ret = 0;
    uint32_t i;

    for (i = 0; i < (sizeof(coef_attrs) / sizeof(struct attribute *) - 1); ++i) {
        if (!strncmp(attr->attr.name, coef_attrs[i]->name, strlen(attr->attr.name))) {
            AMS_MUTEX_LOCK(&chip->lock);
            switch (i) {
            case COEF_CLEAR:
                ret = snprintf(buf, PAGE_SIZE, "%d, %d, %d\n", als->coefA.clear, als->coefB.clear, als->coefC.clear);
                break;
            case COEF_IR:
                ret = snprintf(buf, PAGE_SIZE, "%d, %d, %d\n", als->coefA.ir, als->coefB.ir, als->coefC.ir);
                break;
            case COEF_DGF:
                ret = snprintf(buf, PAGE_SIZE, "%d, %d, %d\n", als->coefA.dgf, als->coefB.dgf, als->coefC.dgf);
                break;
            case COEF_SCALE:
                ret = snprintf(buf, PAGE_SIZE, "%d\n", als->coefficient_q_bits);
                break;
            default:
                ret = snprintf(buf, PAGE_SIZE, "not found\n");
                break;
            }
            AMS_MUTEX_UNLOCK(&chip->lock);
            return ret;

        }
    }
    return ret;
}


static const struct attribute_group config_group = {
    .name = "als_config",
    .attrs = config_attrs,
};

static const struct attribute_group data_group = {
    .name = "als_data",
    .attrs = data_attrs,
};

static const struct attribute_group coef_group = {
    .name = "als_coefficients",
    .attrs = coef_attrs,
};

static const struct attribute_group *als_groups[] = {
    &config_group,
    &data_group,
    &coef_group,
    NULL,
};

static void report_als(struct ams_chip *chip, uint64_t value)
{
    struct als_chip *als = get_als_chip(chip);

    if (als->input) {
        input_report_abs(als->input, ABS_MISC, value);
        input_sync(als->input);
    }
}

static void als_irq(struct ams_chip *chip, uint8_t status)
{
    uint8_t als_status = 0;
    struct als_chip *als = get_als_chip(chip);

    if (status & TSL2521_MASK_AINT) {
        ams_i2c_read(chip->client, TSL2521_REG_STATUS2,
                     &chip->shadow[TSL2521_REG_STATUS2]);
        als_status = chip->shadow[TSL2521_REG_STATUS2];
        if (status & TSL2521_MASK_MINT) {
            if (als_status & 0x13) { //Als digital saturation || mod0 analog saturation || mod1 analog saturation
                report_als(chip, (als_status & 0x10) * -1);
                als->valid = 0;
                return;
            }
        }
        if (als_status & 0x40) {    //ALS Valid
            read_als_data(chip, &als->raw_data);
            if(!chip->saturated){
                als->valid = 1;
                als->lux = compute_lux(chip, &als->raw_data);
                report_als(chip, als->lux);
            }else{
                report_als(chip, -1); //Invalid
                als->valid = 0;
            }
        } else {
            dev_info(&chip->client->dev, "ALS not valid %x\n", als_status);
            read_als_data(chip, &als->raw_data);
            report_als(chip, -1); //Invalid
            als->valid = 0;
        }
    }
}

static void config_als(struct ams_chip *chip)
{
    struct als_chip *als = get_als_chip(chip);

    set_als_thresh(chip, 0x000000, 0xFFFFFF);
    set_als_persistence(chip, als->persist);
    set_als_num_samples(chip, als->num_samples);
}

static int als_open(struct input_dev *input)
{
    struct ams_chip *chip = dev_get_drvdata(&input->dev);
    int ret;

    dev_info(&chip->client->dev, "opening ALS\n");
    AMS_MUTEX_LOCK(&chip->lock);
    config_als(chip);
    ret = enable_als(chip, 1);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return ret;
}

static void als_close(struct input_dev *input)
{
    struct ams_chip *chip = dev_get_drvdata(&input->dev);

    AMS_MUTEX_LOCK(&chip->lock);
    ams_i2c_modify(chip->client, chip->shadow,
                   TSL2521_REG_INTENAB, TSL2521_MASK_AIEN, 0);
    dev_info(&chip->client->dev, "closing ALS\n");
    enable_als(chip, 0);
    AMS_MUTEX_UNLOCK(&chip->lock);
}

#ifdef CONFIG_QUALCOMM_AP
static int als_set_enable(struct sensors_classdev *sensors_cdev, unsigned int enable)
{
    struct als_chip *als = container_of(sensors_cdev, struct als_chip, cdev);

    if (enable) {
        return als->input->open(als->input);
    } else {
        als->input->close(als->input);
    }

    return 0;
}
#endif

static int init_als_input(struct ams_chip *chip)
{
    struct als_chip *als = get_als_chip(chip);

    als->input = devm_input_allocate_device(&chip->client->dev);
    if (!als->input) {
        return -ENODEV;
    }
    als->input->name = "als";
    als->input->id.bustype = BUS_I2C;
    set_bit(EV_ABS, als->input->evbit);
    set_bit(ABS_MISC, als->input->absbit);
    input_set_abs_params(als->input, ABS_MISC, 0, 65535, 0, 0);
    als->input->open = als_open;
    als->input->close = als_close;
    input_set_drvdata(als->input, chip);
    if (input_register_device(als->input)) {
        dev_err(&chip->client->dev, "%s: Can't register input device '%s'\n", __func__, als->input->name);
        return -ENODEV;
    }
    if (sysfs_create_groups(&chip->client->dev.kobj, als_groups)) {
        dev_err(&chip->client->dev, "Error creating sysfs attribute group.\n");
    }
#ifdef CONFIG_QUALCOMM_AP
    als->cdev = als_sensors_cdev;
    als->cdev.sensors_enable = als_set_enable;
    if (sensors_classdev_register(&als->input->dev, &als->cdev)) {
        dev_err(&chip->client->dev, "sensors class register failed.\n");
        return -ENODEV;
    }
#endif
    return 0;
}

#define READ_ALS_PROPERTY(name, default_val)            \
    if (!of_property_read_s32(node, #name, &value)) {   \
        als->name = value;                              \
    } else {                                            \
        als->name = default_val;                        \
    }

#define READ_ALS_COEFA(name, default_val)                       \
    if (!of_property_read_s32(node_coefA, #name, &value)) {     \
        als->coefA.name = value;                                \
    } else {                                                    \
        als->coefA.name = default_val;                          \
    }

#define READ_ALS_COEFB(name, default_val)                       \
    if (!of_property_read_s32(node_coefB, #name, &value)) {     \
        als->coefB.name = value;                                \
    } else {                                                    \
        als->coefB.name = default_val;                          \
    }

#define READ_ALS_COEFC(name, default_val)                       \
    if (!of_property_read_s32(node_coefC, #name, &value)) {     \
        als->coefC.name = value;                                \
    } else {                                                    \
        als->coefC.name = default_val;                          \
    }
static int init_device_tree(struct ams_chip *chip)
{
    struct device_node *node  = of_get_child_by_name(chip->platform_data->of_node, "als");
    struct als_chip *als = get_als_chip(chip);
    int value = 0;
    struct device_node *node_coefA, *node_coefB, *node_coefC;

    if (node) { // Configuration
        READ_ALS_PROPERTY(num_samples, ALS_NUM_SAMPLES_DEFAULT)
        READ_ALS_PROPERTY(persist, ALS_PERSIST_DEFAULT)
        READ_ALS_PROPERTY(channels, ALS_CHANNELS_DEFAULT)
        READ_ALS_PROPERTY(ir_clear_ratio_a, IR_DIV_CLEARA)
        READ_ALS_PROPERTY(ir_clear_ratio_b, IR_DIV_CLEARB)
        READ_ALS_PROPERTY(ir_clear_ratio_scale, IR_CLEAR_RATIO_SCALE)
        READ_ALS_PROPERTY(coefficient_q_bits, Q_LUX_FRAC_BITS)
        node_coefA = of_get_child_by_name(node, "coefficientA");
        node_coefB = of_get_child_by_name(node, "coefficientB");
        node_coefC = of_get_child_by_name(node, "coefficientC");
        if (node_coefA) { // CoefficientA
            READ_ALS_COEFA(clear, Q_COEFA_CLEAR)
            READ_ALS_COEFA(ir, Q_COEFA_IR)
            READ_ALS_COEFA(dgf, Q_COEFA_DGF)
            dev_info(&chip->client->dev, "%s: %d %d %d\n", __func__, als->coefA.clear, als->coefA.ir, als->coefA.dgf);
        }else{
             als->coefA.clear = Q_COEFA_CLEAR;
             als->coefA.ir = Q_COEFA_IR;
             als->coefA.dgf = Q_COEFA_DGF;
        }
        if (node_coefB){
            READ_ALS_COEFB(clear, Q_COEFB_CLEAR)
            READ_ALS_COEFB(ir, Q_COEFB_IR)
            READ_ALS_COEFB(dgf, Q_COEFB_DGF)
            dev_info(&chip->client->dev, "%s: %d %d %d\n", __func__, als->coefB.clear, als->coefB.ir, als->coefB.dgf);
        }else{
             als->coefB.clear = Q_COEFB_CLEAR;
             als->coefB.ir = Q_COEFB_IR;
             als->coefB.dgf = Q_COEFB_DGF;
        }
        if (node_coefC){
            READ_ALS_COEFC(clear, Q_COEFC_CLEAR)
            READ_ALS_COEFC(ir, Q_COEFC_IR)
            READ_ALS_COEFC(dgf, Q_COEFC_DGF)
            dev_info(&chip->client->dev, "%s: %d %d %d\n", __func__, als->coefC.clear, als->coefC.ir, als->coefC.dgf);
        }else{
             als->coefC.clear = Q_COEFC_CLEAR;
             als->coefC.ir = Q_COEFC_IR;
             als->coefC.dgf = Q_COEFC_DGF;
        }
        return 1;
    }
    return 0;
}

void ams_tsl2521_remove_als(struct ams_chip *chip)
{
    struct als_chip *als = get_als_chip(chip);

    if (als->input) {
        sysfs_remove_groups(&chip->client->dev.kobj, als_groups);
        input_unregister_device(als->input);
    }
}

int ams_tsl2521_init_als(struct ams_chip *chip)
{
    static struct als_chip als = { {0} };

    if (chip->input) {
        als.chip = chip;
        chip->als = &als.callbacks;
        als.valid = 0;
        if (init_device_tree(chip)) {
            als.callbacks.irq = als_irq;
            if (init_als_input(chip)) {
                return -ENODEV;
            }
        }
        return 0;
    }
    return -ENODEV;
}
