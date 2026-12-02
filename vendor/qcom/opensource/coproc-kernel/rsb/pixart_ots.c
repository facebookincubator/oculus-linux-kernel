/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2016, The Linux Foundation. All rights reserved.
 */

#include "pixart_platform.h"
#include "pixart_ots.h"

/**
 * ots_write_read - Writes a value to a register and verifies it by reading back
 * @client: I2C client handle
 * @address: Register address to write to
 * @wdata: Value to write
 *
 * This function writes a value to a register and reads it back to confirm
 * the write was successful. It retries up to 3 times if the read value
 * does not match the written value.
 */
static void ots_write_read(struct i2c_client *client, u8 address, u8 wdata)
{
	u8 read_value;
	int retry = 3;

	do {
		write_data(client, address, wdata);
		usleep_range(1000, 2000);  // Delay between write and read
		read_value = read_data(client, address);
	} while (read_value != wdata && --retry > 0);

	if (retry == 0)
		dev_err(&client->dev, "Register 0x%02x write verification failed\n", address);
}

/**
 * ots_sensor_init - Initializes the PAT9401 sensor with recommended settings
 * @client: I2C client handle
 *
 * This function verifies the sensor ID and applies recommended configuration:
 * - Switches to bank 0
 * - Performs a software reset
 * - Disables write protection
 * - Sets X-axis resolution
 * - Enables sleep mode
 * - Re-enables write protection
 *
 * Returns true if sensor ID is valid and initialization succeeds.
 */
bool ots_sensor_init(struct i2c_client *client)
{
	u8 sensor_pid = 0;
	bool read_id_ok = false;

	// Read sensor product ID (should be 0x31)
	sensor_pid = read_data(client, PIXART_PAT9401_PRODUCT_ID1_REG);
	dev_dbg(&client->dev, "Sensor PID: 0x%02x\n", sensor_pid);

	if (sensor_pid == PIXART_PAT9401_SENSOR_ID) {
		read_id_ok = true;
		// Switch to bank 0
		write_data(client, PIXART_PAT9401_SELECT_BANK_REG, PIXART_PAT9401_BANK0);

		// Perform software reset
		write_data(client, PIXART_PAT9401_CONFIG_REG, PIXART_PAT9401_RESET);
		usleep_range(RESET_DELAY_US, RESET_DELAY_US + 1);  // Reset delay

		// Apply recommended configuration
		ots_write_read(client, PIXART_PAT9401_WRITE_PROTECT_REG, PIXART_PAT9401_DISABLE_WRITE_PROTECT); //Disable write protect
		ots_write_read(client, PIXART_PAT9401_SET_CPI_RES_X_LO_REG, 0x0F); // Set X-axis resolution
		ots_write_read(client, PIXART_PAT9401_CONFIG_SLEEP3_REG, PIXART_PAT9401_CONFIG_SLEEP3); // Enable sleep-3 mode
		ots_write_read(client, PIXART_PAT9401_CONFIG_MOTION_INTERVAL, PIXART_PAT9401_MOTION_INETRVAL_DATA); // Set Motion Interrupt interval frequency
		ots_write_read(client, PIXART_PAT9401_WRITE_PROTECT_REG, PIXART_PAT9401_ENABLE_WRITE_PROTECT); //Enable write protect
	}

	return read_id_ok;
}

/**
 * ots_sensor_enter_power_down - Puts the OTS sensor into power-down mode
 * @client: Pointer to the I2C client structure
 *
 * This function disables write protection, enables the sensor's power-down
 * mode by writing to the appropriate register, and then re-enables write
 * protection. It helps reduce power consumption when the sensor is not in use.
 */

void ots_sensor_enter_power_down(struct i2c_client *client)
{
    // Disable write protection
    ots_write_read(client, PIXART_PAT9401_WRITE_PROTECT_REG, PIXART_PAT9401_DISABLE_WRITE_PROTECT);

    // Enable power-down mode
    ots_write_read(client, PIXART_PAT9401_PD_CONFIG_REG, PIXART_PAT9401_PD_CONFIG_ENABLE_DATA);

    // Re-enable write protection
    ots_write_read(client, PIXART_PAT9401_WRITE_PROTECT_REG, PIXART_PAT9401_ENABLE_WRITE_PROTECT);

	dev_dbg(&client->dev, "Sensor is now in power-down mode");
}
