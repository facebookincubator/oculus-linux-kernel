/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#include <linux/i2c.h>
#include <linux/delay.h>

int ams_i2c_blk_read(struct i2c_client *client, u8 reg, u8 *val, int size)
{
    s32 ret;

    ret =  i2c_smbus_read_i2c_block_data(client, reg, size, val);
    if (ret < 0)
        dev_err(&client->dev, "%s: failed at address %x (%d bytes)\n",
                __func__, reg, size);

    return ret;
}

int ams_i2c_read(struct i2c_client *client, u8 reg, u8 *val)
{
    return ams_i2c_blk_read(client, reg, val, 1);
}

int ams_i2c_blk_read_direct(struct i2c_client *client, u8 reg, u8 *val,
                            int size)
{
    s32 ret;

    ret =  i2c_smbus_read_i2c_block_data(client, reg, size, val);
    if (ret < 0)
        dev_err(&client->dev, "%s: failed at address %x (%d bytes)\n",
                __func__, reg, size);

    return ret;
}

int ams_i2c_write_direct(struct i2c_client *client, u8 reg, u8 val)
{
    int ret;

    ret = i2c_smbus_write_byte_data(client, reg, val);
    if (ret < 0) {
        mdelay(3);
        ret = i2c_smbus_write_byte_data(client, reg, val);
        if (ret < 0) {
            dev_err(&client->dev, "%s: failed to write register %x err= %d\n",
                    __func__,reg, ret);
        }
    }

    return ret;
}

int ams_i2c_write(struct i2c_client *client, u8 *shadow, u8 reg, u8 val)
{
    int ret;

    ret = i2c_smbus_write_byte_data(client, reg, val);
    if (ret < 0) {
        mdelay(3);
        ret = i2c_smbus_write_byte_data(client, reg, val);
        if (ret < 0) {
            dev_err(&client->dev, "%s: failed to write register %x err= %d\n",
                    __func__, reg, ret);
            return ret;
        }
    }

    shadow[reg] = val;

    return ret;
}

int ams_i2c_reg_blk_write(struct i2c_client *client,  u8 reg, u8 *val,
                          int size)
{
    s32 ret;

    ret =  i2c_smbus_write_i2c_block_data(client, reg, size, val);
    if (ret < 0) {
        dev_err(&client->dev, "%s: failed 2X at address %x (%d bytes)\n",
                __func__, reg, size);
    }

    return ret;
}

int ams_i2c_ram_blk_write(struct i2c_client *client,  u8 reg, u8 *val,
                          int size)
{
    s32 ret = 0;
    int i;
    int bsize = 0;
    int breg = reg;
    int validx = 0;
    int maxblocksize = 32;

    for(i = 0; i < size; i+=maxblocksize) {
        if ((size - i) >= maxblocksize) {
            bsize = maxblocksize;
        }
        else {
            bsize = size -i;
        }

        ret =  i2c_smbus_write_i2c_block_data(client, breg, bsize, &val[validx]);
        if (ret < 0) {
            dev_err(&client->dev, "%s: failed at address %x (%d bytes)\n",
                    __func__, reg, size);
        }
        breg += bsize;
        validx += bsize;
    }

    return ret;
}

int ams_i2c_ram_blk_read(struct i2c_client *client, u8 reg, u8 *val, int size)
{
    s32 ret = 0;
    int i;
    int bsize = 0;
    int breg = reg;
    int validx = 0;
    int maxblocksize = 32;

    for(i = 0; i < size; i+=maxblocksize) {
        if ((size - i) >= maxblocksize) {
            bsize = maxblocksize;
        }
        else {
            bsize = size -i;
        }

        ret =  i2c_smbus_read_i2c_block_data(client, breg,
                                             bsize, &val[validx]);
        if (ret < 0)
            ret =  i2c_smbus_read_i2c_block_data(client, breg,
                                                 bsize, &val[validx]);
        if (ret < 0)
            dev_err(&client->dev, "%s: failed 2X at address %x (%d bytes)\n",
                    __func__, reg, size);

        ret =  i2c_smbus_write_i2c_block_data(client, breg,
                                              bsize, &val[validx]);
        if (ret < 0) {
            dev_err(&client->dev, "%s: failed at address %x (%d bytes)\n",
                    __func__, reg, size);
        }
        breg += bsize;
        validx += bsize;
    }

    return ret;
}

int ams_i2c_modify(struct i2c_client *client, u8 *shadow, u8 reg, u8 mask, u8 val)
{
    int ret;
    u8 temp;

    ret = ams_i2c_read(client, reg, &temp);
    if (ret < 0)
        return ret;

    temp &= ~mask;
    temp |= val;

    return ams_i2c_write(client, shadow, reg, temp);
}


void ams_i2c_set_field(struct i2c_client *client, u8* shadow, u8 reg, u8 pos,
                       u8 nbits, u8 val)
{
    u8 tmp;
    u8 mask = (1 << nbits) - 1;

    ams_i2c_read(client, reg, &tmp);
    tmp &= ~(mask << pos);
    tmp |= (val << pos);
    ams_i2c_write(client, shadow, reg, tmp);
}


void ams_i2c_get_field(struct i2c_client *client, u8 reg, u8 pos, u8 nbits,
                       u8* val)
{
    u8 tmp;
    u8 mask = (1 << nbits) - 1;

    ams_i2c_read(client, reg, &tmp);
    tmp &= mask << pos;
    *val = tmp >> pos;
}
