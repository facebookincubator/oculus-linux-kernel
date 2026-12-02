/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#ifndef __AMSI2C_H
#define __AMSI2C_H

int ams_i2c_blk_read(struct i2c_client *client, u8 reg, u8 *val, int size);
int ams_i2c_read(struct i2c_client *client, u8 reg, u8 *val);
int ams_i2c_blk_read_direct(struct i2c_client *client, u8 reg, u8 *val, int size);
int ams_i2c_write_direct(struct i2c_client *client, u8 reg, u8 val);
int ams_i2c_write(struct i2c_client *client, u8 *shadow, u8 reg, u8 val);
int ams_i2c_reg_blk_write(struct i2c_client *client, u8 reg, u8 *val, int size);
int ams_i2c_ram_blk_write(struct i2c_client *client, u8 reg, u8 *val, int size);
int ams_i2c_ram_blk_read(struct i2c_client *client, u8 reg, u8 *val, int size);
int ams_i2c_modify(struct i2c_client *client, u8 *shadow, u8 reg, u8 mask, u8 val);
void ams_i2c_set_field(struct i2c_client *client, u8* shadow, u8 reg, u8 pos, u8 nbits, u8 val);
void ams_i2c_get_field(struct i2c_client *client, u8 reg, u8 pos, u8 nbits, u8* val);


#endif /* __AMSI2C_H */
