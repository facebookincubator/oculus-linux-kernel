/* SPDX-License-Identifier: GPL+ */

#ifndef __MFI_I2C_COMMON_H__
#define __MFI_I2C_COMMON_H__

// MFi register addresses
#define DEV_VER 0x00
#define AUTH_REV 0x01
#define AUTH_PROTO_MAJOR_VER 0x02
#define AUTH_PROTO_MINOR_VER 0x03
#define DEV_ID 0X04
#define ERR_CODE 0x05
#define AUTH_CTL_STAT 0x10
#define CHL_RESP_DATA_LEN 0x11
#define CHL_RESP_DATA 0x12
#define CHL_DATA_LEN 0x20
#define CHL_DATA 0x21
#define ACC_CERT_DATA_LEN 0x30
#define ACC_CERT_DATA1 0x31
#define ACC_CERT_DATA2 0x32
#define ACC_CERT_DATA3 0x33
#define ACC_CERT_DATA4 0x34
#define ACC_CERT_DATA5 0x35
#define SELF_TEST_STAT 0x40
#define DEV_CERT_SERNO 0x4E
#define SLEEP 0x60

// Some special values of MFi registers
#define CHL_RESP_READY 0x10
#define CHL_RESP_GEN_ERR 0x80

#define MAX_CHALLENGE_RETRIES 20

#define WAIT_CP_ACK_US 500

int mfi_read(u8 reg, void *buffer, unsigned int len);
int mfi_write(u8 reg, const void *buffer, unsigned int len);

int mfi_dev_init(struct device *dev);
void mfi_dev_remove(void);

#endif // __MFI_I2C_COMMON_H__
