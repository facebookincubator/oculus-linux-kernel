/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#ifndef __AMS_TSL2521_FLICKER_H
#define __AMS_TSL2521_FLICKER_H

#define FLICKER_NUM_SAMPLES_DEFAULT  511
#define FLICKER_MODE_DEFAULT         3

void ams_tsl2521_remove_flicker(struct ams_chip *chip);
int ams_tsl2521_init_flicker(struct ams_chip *chip);
int tsl2521_flicker_recover(struct ams_chip *chip);

#endif /* __AMS_TSL2521_ALS_H */
