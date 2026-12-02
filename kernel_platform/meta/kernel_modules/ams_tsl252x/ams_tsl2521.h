/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

/*! \file
* \brief Device driver for monitoring ambient light intensity in (lux)
* and flicker frequency in the AMS TSL2521.
*/

#ifndef __TSL2521_H
#define __TSL2521_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/wait.h>

#ifdef AMS_MUTEX_DEBUG
#define AMS_MUTEX_LOCK(m) { \
        printk(KERN_INFO "%s: Mutex Lock\n", __func__); \
        mutex_lock(m); \
    }
#define AMS_MUTEX_UNLOCK(m) { \
        printk(KERN_INFO "%s: Mutex Unlock\n", __func__); \
        mutex_unlock(m); \
    }
#else
#define AMS_MUTEX_LOCK(m) { \
        mutex_lock(m); \
    }
#define AMS_MUTEX_UNLOCK(m) { \
        mutex_unlock(m); \
    }
#endif

/* Default Params */

#define COEF_SCALE_DEFAULT 1000
#define DGF_DEFAULT        898


// fraction out of 10
#define TENTH_FRACTION_OF_VAL(v, x) ({ \
  int __frac = v; \
  if (((x) > 0) && ((x) < 10)) __frac = (__frac*(x)) / 10 ; \
  __frac; \
})


#define MAX_REGS 256
struct device;

enum tsl2521_pwr_state {
    POWER_ON,
    POWER_OFF,
    POWER_STANDBY,
};

#define INTEGRATION_CYCLE 1390
#define AW_TIME_MS(p)  ((((p) * 1000) + (INTEGRATION_CYCLE - 1)) / INTEGRATION_CYCLE)
#define ALS_PERSIST(p) (((p) & 0xf) << 0)

// lux
#define INDOOR_LUX_TRIGGER    6000
#define OUTDOOR_LUX_TRIGGER    10000
#define TSL2521_MAX_LUX        0xffff
#define TSL2521_MAX_ALS_VALUE    0xffff
#define TSL2521_MIN_ALS_VALUE    10

enum tsl2521_modulator_id {
    TSL2521_MOD_0=0x1,
    TSL2521_MOD_1=0x2,
    TSL2521_MOD_2=0x4,
    TSL2521_MOD_ALL=0x7,
};

struct tsl2521_parameters {
    /* Common */
    u8 single_input;
};


struct ams_chip {
    struct mutex lock;
    struct i2c_client *client;
    struct gpio_desc *gpiod_interrupt;
    struct tsl2521_parameters params;
    struct tsl2521_i2c_platform_data *platform_data;
    struct input_dev *input;
    struct feature_callbacks *als;
    struct feature_callbacks *flicker;
    struct feature_callbacks *fifo;
    wait_queue_head_t fifo_wait;
    uint32_t scaled_modulator_clock;
    uint32_t frequency;
    uint32_t sampling_rate;
    int32_t  time_base_err_ppm;
    uint16_t sample_time;
    uint8_t  wait_time;
    uint8_t  agc_mode;
    uint16_t agc_num_samples;
    uint16_t flicker_num_samples;
    uint8_t shadow[MAX_REGS];
    uint8_t channel_config;
    uint8_t channels[7];
    int in_suspend;
    int wake_irq;
    int irq_pending;
    bool powered;
    bool amsIndoorMode;
    bool in_calib;
    bool agc_disable;
    bool use_residuals;
    bool driver_remove;
    bool saturated;
    struct delayed_work delayed_init;
    struct task_struct *poll_irq;
    int brightness;
    uint8_t device_index;
    int init_retry_count;
};

struct feature_callbacks {
    void (*irq)(struct ams_chip *chip, uint8_t status);
    void (*fifo)(struct ams_chip *chip, uint8_t *data, int size);
};

// Must match definition in ../arch file
struct tsl2521_i2c_platform_data {
    /* The following callback for power events received and handled by
       the driver.  Currently only for SUSPEND and RESUME */
    int (*platform_power)(struct device *dev, enum tsl2521_pwr_state state);
    int (*platform_init)(void);
    void (*platform_teardown)(struct device *dev);

    char const *name;
    struct tsl2521_parameters parameters;
    bool als_can_wake;
    int poll_period;
#ifdef CONFIG_OF
      struct device_node  *of_node;
#endif
};

int tsl2521_time_base_correction(struct ams_chip *chip, uint32_t vsync_period_ms);
int tsl2521_verify_and_reinit(struct ams_chip *chip);

#endif /* __TSL2521_H */
