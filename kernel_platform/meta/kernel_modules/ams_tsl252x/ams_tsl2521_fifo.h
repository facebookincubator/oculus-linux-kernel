/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#ifndef __AMS_TSL2521_FIFO_H
#define __AMS_TSL2521_FIFO_H
enum fifo_map {
    FIFO_OFF=0,
    FIFO_0_CH,
    FIFO_1_CH,
    FIFO_2_CH,
    FIFO_FLICKER,
};

/* Values used in bit mask */
enum fifo_mode {
    COMPRESSION_NONE=0,
    COMPRESSION_ON=1,
    DIFFERENCE_ON=2,
};

void ams_tsl2521_enable_fifo(struct ams_chip *chip, enum fifo_map map);
ssize_t ams_tsl2521_read_fifo(struct ams_chip *chip, uint16_t *buf, int size);
void ams_tsl2521_fifo_reset(struct ams_chip *chip);
void ams_tsl2521_remove_fifo(struct ams_chip *chip);
int ams_tsl2521_init_fifo(struct ams_chip *chip);

#endif /* __AMS_TMD3702_ALS_H */
