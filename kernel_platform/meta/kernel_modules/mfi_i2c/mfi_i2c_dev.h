/* SPDX-License-Identifier: GPL+ */

#ifndef __MFI_I2C_DEV_H__
#define __MFI_I2C_DEV_H__

#define MFI_DEV_NAME "mfi-i2c"
#define MFI_DEV_MAJOR 0   // Indicate to use dynamic major
#define MFI_DEV_MINOR 0   // Currently assuming there is only one instance of device

#define CHL_RESP_LEN 64         // The challenge response data length
#define MAX_ASSC_CERT_LEN 609   // The max accessory certificate data length

/* Use the magic number for joystick. Do not expect overlap would happen here */
#define IOCTL_MAGIC_NUM 'j'

/* ioctl used to get the certificate serial no */
#define GET_CERT_SERNO _IOR(IOCTL_MAGIC_NUM, 1, uint32_t)

/* ioctl used to get the accessory certificate */
#define GET_CERT _IOR(IOCTL_MAGIC_NUM, 2, struct acc_cert)

/* ioctl used to pass the challenge data and start the challenge */
#define START_CHL _IOW(IOCTL_MAGIC_NUM, 3, uint32_t)

/* ioctl used to get the challenge response */
#define GET_CHL_RESP _IOR(IOCTL_MAGIC_NUM, 4, struct chl_resp)

struct acc_cert {
	uint16_t len;
	uint8_t cert[MAX_ASSC_CERT_LEN];
};

struct chl_resp {
	int8_t result;              // 0: generated successfully, -1: error, -2: not done yet
	uint8_t resp[CHL_RESP_LEN]; // response always has 64 bytes
};

#endif // __MFI_I2C_DEV_H__
