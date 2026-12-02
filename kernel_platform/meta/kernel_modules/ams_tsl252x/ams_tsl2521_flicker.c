/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
 *
 * Flicker detection driver for TSL2521.
 *
 * NOTE: FFT and frequency detection are NOT implemented in kernel due to
 * licensing restrictions (original FFT code from ARM CMSIS DSP is Apache 2.0,
 * incompatible with GPLv2). All modes now provide raw FIFO data to user space.
 * User space is responsible for FFT processing and frequency detection.
*/

#include <linux/input.h>
#include <linux/i2c.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/time.h>
#include "ams_tsl2521.h"
#include "ams_tsl2521_reg.h"
#include "ams_i2c.h"
#include "ams_tsl2521_flicker.h"
#include "ams_tsl2521_fifo.h"

void tsl2521_clear_sai(struct ams_chip *chip);

#ifdef CONFIG_QUALCOMM_AP
#include <linux/sensors.h>
static struct sensors_classdev flicker_cdev = {
    .name = "tsl2521-flicker",
    .vendor = "AMS",
    .enabled = 0,
    .sensors_enable = NULL,
};
#endif

#define FLICKER_VALUE ABS_MISC
#define FIFO_DEPTH  ABS_VOLUME
/* FD_NR_SAMPLES = 0x7FF -> 2048 samples, 4096 bytes per batch */
#define MAX_NUM_FLICKER_SAMPLES 2048
#define MAX_NUM_FLICKER_SAMPLE_BYTES (MAX_NUM_FLICKER_SAMPLES * 2)

enum flicker_mode {
    SOFTWARE_RAW=1,
    SOFTWARE_FFT=2,
    SOFTWARE_HZ=3
};

struct flicker_chip {
    struct feature_callbacks callbacks;
    struct work_struct work;
    struct input_dev *input;
    uint16_t gain;
    uint16_t rate;
    uint16_t time;
    bool enabled;
    enum flicker_mode mode;
    int status;
    struct ams_chip *chip;
    wait_queue_head_t raw_wait;
    bool data_ready;
#ifdef CONFIG_QUALCOMM_AP
    struct sensors_classdev cdev;
#endif
};

static struct flicker_chip *get_flicker_chip(struct ams_chip *chip)
{
    return container_of(chip->flicker, struct flicker_chip, callbacks);
}

static void report_flicker(struct ams_chip *chip, int type, int value)
{
    struct flicker_chip *flicker = get_flicker_chip(chip);

    if (flicker->input) {
        input_report_abs(flicker->input, type, value);
        input_sync(flicker->input);
    }
}

static int set_flicker_num_samples(struct ams_chip *chip, uint16_t num_samples)
{
    int ret;

    chip->flicker_num_samples = num_samples;

    ret = ams_i2c_write(chip->client, chip->shadow,
                        TSL2521_REG_FD_NR_SAMPLES0,
                        (uint8_t)((uint16_t)num_samples & 0x00FF));
    if (ret < 0)
        return ret;

    return ams_i2c_modify(chip->client, chip->shadow,
                          TSL2521_REG_FD_NR_SAMPLES1,
                          TSL2521_MASK_FD_NR_SAMPLES_HI,
                          (uint8_t)(((uint16_t)num_samples & 0x0700) >> 8));
}

static void get_flicker_num_samples(struct ams_chip *chip)
{
    ams_i2c_blk_read(chip->client, TSL2521_REG_FD_NR_SAMPLES0,
                     &chip->shadow[TSL2521_REG_FD_NR_SAMPLES0], 2);

    chip->flicker_num_samples = 0;
    chip->flicker_num_samples = (uint16_t)(*(uint8_t *)&chip->shadow[TSL2521_REG_FD_NR_SAMPLES1] & 0x07) << 8;
    chip->flicker_num_samples |= (uint16_t)*(uint8_t *)&chip->shadow[TSL2521_REG_FD_NR_SAMPLES0];
}

static int configure_flicker(struct ams_chip *chip)
{
    int ret;

    ret = set_flicker_num_samples(chip, chip->flicker_num_samples);
    if (ret < 0)
        return ret;

    return ams_i2c_modify(chip->client, chip->shadow,
                          TSL2521_REG_MEAS_MODE0,
                          TSL2521_MASK_MEASUREMENT_SEQUENCER_SINGLE_SHOT,
                          TSL2521_MASK_MEASUREMENT_SEQUENCER_SINGLE_SHOT);
}

static int enable_flicker(struct ams_chip *chip, uint8_t enable)
{
    struct flicker_chip *flicker = get_flicker_chip(chip);
    int ret;

    if (!flicker) {
        dev_err(&chip->client->dev, "enable_flicker: chip->flicker is null, return!!!\n");
        return -ENODEV;
    } else {
        dev_info(&chip->client->dev, "enable_flicker: enabled = %d\n", enable);
    }
    flicker->status = -1;
    if (enable) {
        ret = configure_flicker(chip);
        if (ret < 0) {
            dev_err(&chip->client->dev,
                    "enable_flicker: configure failed: %d\n", ret);
            return ret;
        }
        ams_tsl2521_fifo_reset(chip);
        ams_tsl2521_enable_fifo(chip, FIFO_FLICKER);
        ret = ams_i2c_modify(chip->client, chip->shadow,
                             TSL2521_REG_ENABLE, TSL2521_MASK_FDEN, TSL2521_MASK_FDEN);
        if (!ret)
            ret = ams_i2c_modify(chip->client, chip->shadow,
                                 TSL2521_REG_INTENAB, TSL2521_MASK_FIEN, TSL2521_MASK_FIEN);
        if (!ret)
            ret = ams_i2c_modify(chip->client, chip->shadow,
                                 TSL2521_REG_INTENAB, TSL2521_MASK_SIEN, TSL2521_MASK_SIEN);
        if (ret < 0) {
            dev_err(&chip->client->dev,
                    "enable_flicker: failed to set enable bits: %d\n", ret);
            return ret;
        }

        flicker->enabled = 1;
    } else {
        ams_i2c_modify(chip->client, chip->shadow,
                       TSL2521_REG_INTENAB, TSL2521_MASK_FIEN, 0x00);
        ams_i2c_modify(chip->client, chip->shadow,
                       TSL2521_REG_INTENAB, TSL2521_MASK_SIEN, 0x00);
        ams_i2c_modify(chip->client, chip->shadow,
                       TSL2521_REG_ENABLE, TSL2521_MASK_FDEN, 0x00);
        ams_tsl2521_enable_fifo(chip, FIFO_OFF);

        flicker->enabled = 0;
        flicker->data_ready = false;
        chip->frequency = 0;
        wake_up_interruptible(&flicker->raw_wait);
    }

    return 0;
}

/* Re-apply the flicker enable sequence after a core re-init reset the FIFO
 * routing and enable bits. */
int tsl2521_flicker_recover(struct ams_chip *chip)
{
    struct flicker_chip *flicker;

    if (!chip->flicker)
        return 0;

    flicker = get_flicker_chip(chip);
    if (!flicker->enabled)
        return 0;

    dev_info(&chip->client->dev, "%s: re-applying flicker config after reinit\n",
             __func__);
    return enable_flicker(chip, 1);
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
    enable_flicker(chip, (uint8_t)enable);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return count;
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
                           char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct flicker_chip *flicker = get_flicker_chip(chip);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%d\n", flicker->enabled);
    AMS_MUTEX_UNLOCK(&chip->lock);

    return ret;
}

static ssize_t raw_read(struct file *fp, struct kobject *kobj,
                        struct bin_attribute *attr, char *buf, loff_t off, size_t size)
{
    struct device *dev = kobj_to_dev(kobj);
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct flicker_chip *flicker = get_flicker_chip(chip);
    int read;
    int res;

    dev_info(&chip->client->dev, "raw_read: enter, enabled=%d, data_ready=%d\n",
             flicker->enabled, flicker->data_ready);

    res = wait_event_interruptible(flicker->raw_wait, flicker->data_ready);
    if (res) {
        dev_info(&chip->client->dev, "raw_read: interrupted (res=%d)\n", res);
        return res;
    }

    dev_info(&chip->client->dev, "raw_read: woke up, enabled=%d, data_ready=%d\n",
             flicker->enabled, flicker->data_ready);

    AMS_MUTEX_LOCK(&chip->lock);
    flicker->data_ready = false;
    read = ams_tsl2521_read_fifo(chip, (uint16_t *)buf, size);

    if (flicker->enabled) {
        if (read > 0) {
            ams_tsl2521_fifo_reset(chip);
        }
        ams_i2c_modify(chip->client, chip->shadow,
                       TSL2521_REG_ENABLE, TSL2521_MASK_FDEN, TSL2521_MASK_FDEN);
    }
    AMS_MUTEX_UNLOCK(&chip->lock);

    dev_info(&chip->client->dev, "raw_read: done, read=%d bytes\n", read);

    return read;
}

static ssize_t frequency_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    int ret = 0;
    struct ams_chip *chip = dev_get_drvdata(dev);

    AMS_MUTEX_LOCK(&chip->lock);
    dev_info(&chip->client->dev, "frequency_show : %d\n", chip->frequency);
    ret = snprintf(buf, PAGE_SIZE, "%d\n", chip->frequency);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return ret;
}

static ssize_t frequency_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    uint32_t freq;

    AMS_MUTEX_LOCK(&chip->lock);
    if (kstrtou32(buf, 0, &freq)) {
        AMS_MUTEX_UNLOCK(&chip->lock);
        return count;
    }
    chip->frequency = freq;
    dev_info(&chip->client->dev, "frequency_store : %d\n", chip->frequency);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return count;
}

static ssize_t flicker_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct flicker_chip *flicker = get_flicker_chip(chip);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%d\n", flicker->status);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return ret;
}

static ssize_t flicker_status_store(struct device *dev, struct device_attribute *attr,
                                    const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct flicker_chip *flicker = get_flicker_chip(chip);
    uint32_t status;

    AMS_MUTEX_LOCK(&chip->lock);
    if (kstrtou32(buf, 0, &status)) {
        AMS_MUTEX_UNLOCK(&chip->lock);
        return count;
    }
    flicker->status = status;
    AMS_MUTEX_UNLOCK(&chip->lock);
    return count;
}

static ssize_t sampling_rate_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%d\n", chip->sampling_rate);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return ret;
}

static ssize_t time_base_err_show(struct device *dev,
                                  struct device_attribute *attr, char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    int ret;

    AMS_MUTEX_LOCK(&chip->lock);
    ret = snprintf(buf, PAGE_SIZE, "%d\n", chip->time_base_err_ppm);
    AMS_MUTEX_UNLOCK(&chip->lock);
    return ret;
}

static ssize_t calibrate_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct flicker_chip *flicker = get_flicker_chip(chip);
    uint32_t period_ms;
    int ret;

    if (kstrtou32(buf, 0, &period_ms)) {
        return -EINVAL;
    }

    AMS_MUTEX_LOCK(&chip->lock);
    if (flicker->enabled) {
        AMS_MUTEX_UNLOCK(&chip->lock);
        return -EBUSY;
    }
    ret = tsl2521_time_base_correction(chip, period_ms);
    AMS_MUTEX_UNLOCK(&chip->lock);

    return ret ? ret : count;
}

static DEVICE_ATTR_RO(time_base_err);
static DEVICE_ATTR_WO(calibrate);

static ssize_t config_show(struct device *dev, struct device_attribute *attr,
                           char *buf);
static ssize_t config_store(struct device *dev, struct device_attribute *attr,
                            const char *buf, size_t count);
#define FLICKER_CFG_ATTR(name)                          \
    DEVICE_ATTR(name, 0644, config_show, config_store)

static FLICKER_CFG_ATTR(num_samples);
static FLICKER_CFG_ATTR(mode);
static DEVICE_ATTR_RW(enable);
static BIN_ATTR_RO(raw, PAGE_SIZE);
static struct device_attribute dev_attr_frequency = __ATTR(frequency, 0664, frequency_show, frequency_store);
static struct device_attribute dev_attr_flicker_status = __ATTR(flicker_status, 0664, flicker_status_show, flicker_status_store);
static DEVICE_ATTR_RO(sampling_rate);

static struct attribute *config_attrs[] = {
    &dev_attr_num_samples.attr,
    &dev_attr_mode.attr,
    &dev_attr_enable.attr,
    NULL,
};

enum flicker_config {
    NUM_FD_SAMPLES_CFG=0,
    MODE_CFG,
};

static ssize_t config_show(struct device *dev, struct device_attribute *attr,
                           char *buf)
{
    struct ams_chip *chip = dev_get_drvdata(dev);
    struct flicker_chip *flicker = get_flicker_chip(chip);
    int ret = 0;
    uint32_t i;

    for (i = 0; i < (sizeof(config_attrs) / sizeof(struct attribute *) - 1); ++i) {
        if (!strncmp(attr->attr.name, config_attrs[i]->name, strlen(attr->attr.name))) {
            AMS_MUTEX_LOCK(&chip->lock);
            switch (i) {
            case NUM_FD_SAMPLES_CFG:
                get_flicker_num_samples(chip);
                ret = snprintf(buf, PAGE_SIZE, "%d\n", chip->flicker_num_samples);
                break;
            case MODE_CFG:
                ret = snprintf(buf, PAGE_SIZE, "%d\n", flicker->mode);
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
    struct flicker_chip *flicker = get_flicker_chip(chip);
    uint32_t i = 0;
    int data;

    (void)sscanf(buf, "%d", (int*)&data);
    for (i = 0; i < (sizeof(config_attrs) / sizeof(struct attribute *) - 1); ++i) {
        if (!strncmp(attr->attr.name, config_attrs[i]->name, strlen(attr->attr.name))) {
            AMS_MUTEX_LOCK(&chip->lock);
            switch (i) {
            case NUM_FD_SAMPLES_CFG:
                set_flicker_num_samples(chip, (uint16_t)data);
                break;
            case MODE_CFG:
                if (data >= 1 && data <= 3) {
                    flicker->mode = data;
                }
                break;
            default:
                break;
            }
            AMS_MUTEX_UNLOCK(&chip->lock);
            return count;
        }
    }
    return count;
}

static const struct attribute_group config_group = {
    .name = "flicker_config",
    .attrs = config_attrs,
};

static struct attribute *data_attrs[] = {
    &dev_attr_frequency.attr,
    &dev_attr_flicker_status.attr,
    &dev_attr_sampling_rate.attr,
    &dev_attr_time_base_err.attr,
    &dev_attr_calibrate.attr,
    NULL,
};

static struct bin_attribute *data_bin_attrs[] = {
    &bin_attr_raw,
    NULL,
};

static struct attribute_group data_group = {
    .name = "flicker_data",
    .attrs = data_attrs,
    .bin_attrs = data_bin_attrs,
};

static const struct attribute_group *flicker_groups[] = {
    &config_group,
    &data_group,
    NULL,
};

static void flicker_work_cb(struct work_struct *work)
{
    struct ams_chip *chip = NULL;
    struct flicker_chip *flicker = NULL;
    static uint8_t report_depth_index = 0;
    int num_samples = 0;

    if (work) {
        flicker = container_of(work, struct flicker_chip, work);
    }
    if (!flicker || !flicker->chip) {
        return;
    }
    chip = flicker->chip;
    num_samples = chip->flicker_num_samples + 1;

    if (!flicker->enabled) {
        dev_info(&chip->client->dev, "flicker_work_cb: skip, flicker disabled\n");
        return;
    }
    if (flicker->input) {
        report_depth_index++;
        report_flicker(chip, FIFO_DEPTH, ((uint32_t)report_depth_index << 24) | num_samples);
        flicker->data_ready = true;
        wake_up_interruptible(&flicker->raw_wait);
        wake_up_interruptible(&chip->fifo_wait);
    }
}

static void flicker_fifo(struct ams_chip *chip, uint8_t *data, int size)
{
    struct flicker_chip *flicker = get_flicker_chip(chip);
    int num_samples = chip->flicker_num_samples + 1;
    int num_samples_bytes = num_samples << 1;

    if (!flicker->enabled) {
        return;
    }
    if (flicker->data_ready) {
        return;
    }
    if (size >= num_samples_bytes) {
        schedule_work(&flicker->work);
    } else {
        ams_i2c_modify(chip->client, chip->shadow,
                       TSL2521_REG_ENABLE, TSL2521_MASK_FDEN, TSL2521_MASK_FDEN);
    }
}

static int flicker_open(struct input_dev *input)
{
    struct ams_chip *chip = dev_get_drvdata(&input->dev);

    report_flicker(chip, FIFO_DEPTH, 0);
    report_flicker(chip, FLICKER_VALUE, 0);
    dev_info(&chip->client->dev, "opening flicker\n");
    enable_flicker(chip, 1);

    return 0;
}

static void flicker_close(struct input_dev *input)
{
    struct ams_chip *chip = dev_get_drvdata(&input->dev);
    struct flicker_chip *flicker = get_flicker_chip(chip);

    cancel_work_sync(&flicker->work);
    dev_info(&chip->client->dev, "closing flicker\n");
    enable_flicker(chip, 0);
}

#ifdef CONFIG_QUALCOMM_AP
static int flicker_set_enable(struct sensors_classdev *sensors_cdev, unsigned int enable)
{
    struct flicker_chip *flicker = container_of(sensors_cdev, struct flicker_chip, cdev);

    if (enable) {
        flicker->input->open(flicker->input);
    } else {
        flicker->input->close(flicker->input);
    }

    return 0;
}
#endif

static int init_flicker_input(struct ams_chip *chip)
{
    struct flicker_chip *flicker = get_flicker_chip(chip);

    flicker->input = devm_input_allocate_device(&chip->client->dev);
    if (!flicker->input) {
        return -ENODEV;
    }
    flicker->input->name = "flicker";
    flicker->input->id.bustype = BUS_I2C;
    set_bit(EV_ABS, flicker->input->evbit);
    set_bit(FLICKER_VALUE, flicker->input->absbit);
    set_bit(FIFO_DEPTH, flicker->input->absbit);
    input_set_abs_params(flicker->input, FLICKER_VALUE, 0, 65535, 0, 0);
    input_set_abs_params(flicker->input, FIFO_DEPTH, 0, 65535, 0, 0);
    flicker->input->open = flicker_open;
    flicker->input->close = flicker_close;
    input_set_drvdata(flicker->input, chip);
    if (input_register_device(flicker->input)) {
        dev_err(&chip->client->dev, "%s: Can't register input device '%s'\n", __func__, flicker->input->name);
        return -ENODEV;
    }
    if (sysfs_create_groups(&chip->client->dev.kobj, flicker_groups)) {
        dev_err(&chip->client->dev, "Error creating sysfs attribute group.\n");
    }
#ifdef CONFIG_QUALCOMM_AP
    flicker->cdev = flicker_cdev;
    flicker->cdev.sensors_enable = flicker_set_enable;
    if (sensors_classdev_register(&flicker->input->dev, &flicker->cdev)) {
        dev_err(&chip->client->dev, "sensors class register failed\n");
        return -ENODEV;
    }
#endif
    return 0;
}

static int init_flicker_device_tree(struct ams_chip *chip)
{
    struct device_node *node = of_get_child_by_name(chip->platform_data->of_node, "flicker");
    struct flicker_chip *flicker = get_flicker_chip(chip);
    int value = 0;

    if (node) {
        if (!of_property_read_u32(node, "num_samples", &value)) {
            chip->flicker_num_samples = value;
        } else {
            chip->flicker_num_samples = FLICKER_NUM_SAMPLES_DEFAULT;
            dev_warn(&chip->client->dev, "Device tree flicker node num_samples not found! Use default value\n");
        }

        if (!of_property_read_u32(node, "mode", &value)) {
            flicker->mode = value;
        } else {
            flicker->mode = FLICKER_MODE_DEFAULT;
            dev_warn(&chip->client->dev, "Device tree flicker node mode not found! Use default value\n");
        }
    } else {
        chip->flicker_num_samples = FLICKER_NUM_SAMPLES_DEFAULT;
        flicker->mode = FLICKER_MODE_DEFAULT;
        dev_warn(&chip->client->dev, "Device tree flicker node not found! Use default value\n");
    }

    return 1;
}

void ams_tsl2521_remove_flicker(struct ams_chip *chip)
{
    struct flicker_chip *flicker = get_flicker_chip(chip);

    cancel_work_sync(&flicker->work);
    if (flicker->input) {
        sysfs_remove_groups(&chip->client->dev.kobj, flicker_groups);
    }
}

int ams_tsl2521_init_flicker(struct ams_chip *chip)
{
    struct flicker_chip *flicker;
    int ret;

    flicker = devm_kzalloc(&chip->client->dev, sizeof(struct flicker_chip), GFP_KERNEL);
    if (!flicker) {
        return -ENOMEM;
    }
    flicker->chip = chip;
    flicker->data_ready = false;
    init_waitqueue_head(&flicker->raw_wait);
    INIT_WORK(&flicker->work, flicker_work_cb);
    flicker->callbacks.fifo = flicker_fifo;
    chip->flicker = &flicker->callbacks;

    init_flicker_device_tree(chip);

    ret = init_flicker_input(chip);
    if (ret < 0) {
        return ret;
    }

    dev_info(&chip->client->dev, "flicker init done (mode=%d, num_samples=%d, sampling_rate=%d)\n",
             flicker->mode, chip->flicker_num_samples, chip->sampling_rate);
    dev_info(&chip->client->dev, "NOTE: FFT/frequency detection runs in user space\n");

    return 0;
}
