/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#ifndef __AMS_TSL2521_ALS_H
#define __AMS_TSL2521_ALS_H


#define ALS_NUM_SAMPLES_DEFAULT     99
#define ALS_PERSIST_DEFAULT         1
#define ALS_CHANNELS_DEFAULT        2

#define GENERAL_SAMPLE_TIME_DEFAULT     359
#define GENERAL_WAIT_TIME_DEFAULT       0
#define GENERAL_AGC_MODE_DEFAULT        3
#define GENERAL_AGC_NUM_SAMPLES_DEFAULT 19

struct als_channels {
    int32_t clear;
    uint8_t clear_gain;
    int32_t ir;
    uint8_t ir_gain;
};

void ams_tsl2521_remove_als(struct ams_chip *chip);
int ams_tsl2521_init_als(struct ams_chip *chip);
void read_als_data(struct ams_chip *chip, struct als_channels *channels);
int compute_lux(struct ams_chip *chip, struct als_channels *channels);

#endif /* __AMS_TSL2521_ALS_H */
