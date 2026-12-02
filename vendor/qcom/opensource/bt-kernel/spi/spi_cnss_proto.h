/* SPDX-License-Identifier: GPL-2.0-only */
/*
 *  Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __LINUX_SPI_CNSS_PROTO_H
#define __LINUX_SPI_CNSS_PROTO_H

#include <linux/cdev.h>
#include <linux/types.h>
#include <linux/spi/spi.h>
#include <linux/kthread.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/kfifo.h>
#include <linux/timer.h>
#include <linux/ipc_logging.h>
#include "spi_cnss.h"

#define MAX_DEV 2
#define MAX_INIT_RETRY 2
#define ZEALIS_ENABLE_WAIT_MAX_RETRY 2
#define ZEALIS_DISABLE_WAIT_MAX_RETRY 2
#define DEVICE_NAME_MAX_LEN 64
#define DATA_WORD_LEN 4
#define XFER_TIMEOUT 500
#define MAX_CLIENT_PKTS 32
#define SPI_IRQ_TIMEOUT 300
#define NOP_XFER_TIMEOUT 150
#define SPI_AUTOSUSPEND_DELAY 300 //XFER_TIMEOUT + 50
#define CLIENT_WAKE_TIME_OUT 350 //NOP_XFER_TIMEOUT*2 + 50
#define SPI_CLIENT_SLEEP_TIME_MS 100

#define SPI_WRITE_OPCODE    (0x02)
#define SPI_FREAD_OPCODE    (0x0B)
#define SPI_REGISTER_READ   (0x81)
#define SPI_REGISTER_WRITE  (0x82)
#define NOP_CMD_LEN 100

//Registers
#define SPI_SLAVE_SANITY_REG    (0x00)
#define SPI_SLAVE_DEVICE_ID_REG (0x04)
#define SPI_SLAVE_STATUS_REG    (0x08)
#define SPI_SLAVE_CONFIG_REG    (0x0C)

#define SPI_CONTEXT_INFO_BASE 0x00000000

#define UCI_REQ   0x21
#define UCI_DATA  0x22
#define PERI_CMD  0x31
#define PERI_DATA 0x32
#define PERI_EVT  0x34
#define BT_CMD    0x01
#define BT_DATA   0x02
#define BT_EVT    0x04
#define FW_CRASH_EVT  0xFF


#define BT_CMD_SLIM_TEST            0xbfac
#define BT_CMD_PWR_CTRL             0xbfad
#define BT_CMD_CHIPSET_VERS         0xbfae
#define BT_CMD_GET_CHIPSET_ID       0xbfaf
#define BT_CMD_CHECK_SW_CTRL        0xbfb0
#define BT_CMD_GETVAL_POWER_SRCS    0xbfb1
#define BT_CMD_SET_IPA_TCS_INFO     0xbfc0
#define BT_CMD_KERNEL_PANIC         0xbfc1
#define UWB_CMD_KERNEL_PANIC        0xbfc2
#define UWB_CMD_PWR_CTRL            0xbfe1
#define BT_CMD_REGISTRATION         0xbfe2
#define UWB_CMD_REGISTRATION        0xbfe3
#define BT_CMD_ACCESS_CTRL          0xbfe4
#define UWB_CMD_ACCESS_CTRL         0xbfe5
#define SPI_WARM_RESET              0xbff0
#define BT_CMD_FMD_OPERATION        0xbfb2

#define MAX_GRANT_REQ         MAX_GRANT_STATE

#define CMD_SIZE                  1
#define ADDR_BYTES                4
#define PROTO_BYTE                1
#define DUMMY_CYCLE               5
#define REG_READ_DUMMY_CYCLE      2
#define CONTEXT_BUF_SIZE          512
#define WRITE_SIZE                (CMD_SIZE + ADDR_BYTES + PROTO_BYTE)
#define NOTIFIER_WRITE_SIZE       9
#define FREAD_TX_SIZE             (5 + DUMMY_CYCLE)//1 byte opcode + 4 byte addr + 4 byte dummy cycles
#define FREAD_RX_SIZE             4
#define FWRITE_SIZE               FREAD_RX_SIZE
//#define SLEEP_CMD_SIZE          6
#define IRQ_WRITE_SIZE            9
#define TX_PAYLOAD_OVERHEAD       (CMD_SIZE + ADDR_BYTES + 2 * (DATA_WORD_LEN - 1))
#define REGISTER_READ_SIZE        (2 + REG_READ_DUMMY_CYCLE)//1 byte opcode + 1 byte addr +  2 byte dummy cycles
#define CONTEXT_INFO_READ_SIZE    (5 + DUMMY_CYCLE + 20)//1 opcode + 4 addr + 5 dummy + 20 bytes context info
#define UWB                       1
#define BT                        0
#define HOST_IRQ                  0x00000001
#define SOFT_RESET_IRQ            0x00008000
#define SLEEP_CMD_BYTE            0xFE
#define RESET_CMD_BYTE            0xF0
#define CMD_BYTE_OFFSET           5
#define REG_TX_SIZE               16
#define REG_RX_SIZE               32
#define SPI_MAX_BUF_SIZE          (64 * 1024)
#define CRASH_REASON_NOT_FOUND  ((char *)"Crash reason not found")
#define PERI_SS	(0x00)
#define BT_SS	(0x01)
#define UWB_SS	(0x02)
//static u8 *client_irq_buf;

/*static u8 *host_irq_buf;
static u8 *hlen_tx_buf;
static u8 *hlen_rx_buf;
static u8 *clen_tx_buf;
static u8 *clen_rx_buf;
static u8 *soft_reset_buf;
static u8 *nop_cmd_buf;
static u8 *sleep_cmd_buf;*/
//static u8 *client_sleep_buff;
static int spi_cnss_cdev_major;
static int spi_cnss_alloc_count;

#define SPI_LOG_DBG_MSG(print, dev, x...) do { \
if (print) { \
	if (dev) \
		dev_dbg((dev), x); \
	else \
		pr_debug(x); \
} \
} while (0)

#define SPI_LOG_ERR_MSG(print, dev, x...) do { \
if (print) { \
	if (dev) \
		dev_err((dev), x); \
	else \
		pr_err(x); \
} \
} while (0)

#define SPI_CNSS_INFO(spi_ptr, x...) do { \
if (spi_ptr) { \
	if (spi_ptr->ipc && spi_ptr->ipc_log_enable) \
		ipc_log_string(spi_ptr->ipc, x);\
	if (spi_ptr->dev && spi_ptr->ipc_log_enable) \
		spi_cnss_trace_log(spi_ptr->dev, x); \
	/*pr_info(x);*/ \
} \
} while (0)

#define SPI_CNSS_DBG(spi_ptr, x...) do { \
if (spi_ptr) { \
	SPI_LOG_DBG_MSG (true, spi_ptr->dev, x); \
	if (spi_ptr->ipc && spi_ptr->ipc_log_enable) \
		ipc_log_string(spi_ptr->ipc, x); \
	if (spi_ptr->dev && spi_ptr->ipc_log_enable) \
		spi_cnss_trace_log(spi_ptr->dev, x); \
	/*pr_info(x);*/ \
} \
} while (0)

#define SPI_CNSS_ERR(spi_ptr, x...) do { \
if (spi_ptr) { \
	if (spi_ptr->ipc) \
		ipc_log_string(spi_ptr->ipc, x); \
	SPI_LOG_ERR_MSG(true, spi_ptr->dev, x); \
	if (spi_ptr->dev && spi_ptr->ipc_log_enable) \
		spi_cnss_trace_log(spi_ptr->dev, x); \
	pr_info(x); \
} \
} while (0)

typedef enum  {
	ZEALIS_POWER_INVALID_STATUS = -1,
	ZEALIS_POWER_ON_FAILED,
	ZEALIS_POWER_ON_SUCCESS,
	ZEALIS_POWER_OFF_FAILED,
	ZEALIS_POWER_OFF_SUCCESS,
} zealis_powe_status_t;

enum power_modes {
	POWER_DISABLE = 0,
	POWER_ENABLE,
	//POWER_RETENTION,
	//POWER_DISABLE_RETENTION,
};

enum SubSystem {
	BLUETOOTH_SUB = 1,
	UWB_SUB = 2,
};

enum FmdOperation {
        ENABLE_FMD,
        DISABLE_FMD,
        UPDATE_SOC_VER
};

struct fmdOperationStruct {
        unsigned char fmdOperation;
        unsigned char socFwVer;
        short int rebootStatus;
        short int fmdCycles;
};

/**
 * Crash_struct: store crash information
 * @PrimaryReason: primary reason of crash
 * @SecondaryReason: secondary reason of crash
 * This structure is used to store crash information
 * which will be sent to userspace via sysfs node.
 */
struct Crash_struct {
//	char SubSystem[10];
	char PrimaryReason[50];
	char SecondaryReason[100];
} CrashInfo;

enum UwbPrimaryReasonCode{
	UWB_HOST_REASON_DEFAULT_NONE  = 0x00,                         //INVALID REASON
	UWB_HOST_REASON_PERI_SOC_CRASHED = 0x01,                      //PERI SOC WAS CRASHED
	UWB_HOST_REASON_PERI_SOC_CRASHED_DIAG_SSR = 0x02,             //PERI SOC CRASHED DIAG INITIATED SSR
	UWB_HOST_REASON_INIT_FAILED = 0x03,                           //HOST INITIALIZATION FAILED
	UWB_HOST_REASON_CLOSE_RCVD_DURING_INIT = 0x04,                //CLOSE RECEIVED FROM STACK DURING SOC INIT
	UWB_HOST_REASON_ERROR_READING_DATA_FROM_SPI = 0x05,           //ERROR READING DATA FROM SPI
	UWB_HOST_REASON_WRITE_FAIL_SPCL_BUFF_CRASH_SOC = 0x06,        //FAILED TO WRITE SPECIAL BYTES TO CRASH SOC
	UWB_HOST_REASON_RX_THREAD_STUCK = 0x07,                       //RX THREAD STUCK
	UWB_HOST_REASON_SSR_CMD_TIMEDOUT = 0x08,                      //SSR DUE TO CMD TIMED OUT
	UWB_HOST_REASON_SSR_INVALID_BYTES_RCVD = 0x0A,                //INVALID HCI CMD TYPE RECEIVED
	UWB_HOST_REASON_SSR_RCVD_LARGE_PKT_FROM_SOC = 0x0B,           //SSR DUE TO LARGE PKT RECVIVED FROM SOC
	UWB_HOST_REASON_SSR_UNABLE_TO_WAKEUP_SOC = 0x0C,              //UNABLE TO WAKE UP SOC
	UWB_HOST_REASON_CMD_TIMEDOUT_SOC_WAIT_TIMEOUT = 0x0D,         //COMMAND TIMEOUT AND SOC CRASH WAIT TIMEOUT
	UWB_HOST_REASON_INV_BYTES_SOC_WAIT_TIMEOUT = 0x0F,            //INVALID BYTES AND SOC CRASH WAIT TIMEOUT
	UWB_HOST_REASON_SOC_WAKEUP_FAILED_SOC_WAIT_TIMEOUT = 0x10,    //SOC WAKEUP FAILURE AND SOC CRASH WAIT TIMEOUT
	UWB_HOST_REASON_SOC_CRASHED_DIAG_SSR_SOC_WAIT_TIMEOUT = 0x11, //SOC CRASHED DIAG INITIATED SSR CRASH WAIT TIMEOUT
	UWB_HOST_REASON_NONE_SOC_WAIT_TIMEOUT = 0x12,                 //INVALID FAILURE AND SOC CRASH WAIT TIMEOUT
	UWB_HOST_REASON_SOC_DEINIT_STUCK = 0x13,                      //SOC DEINIT STUCK
	UWB_HOST_REASON_SSR_INTERNAL_CMD_TIMEDOUT = 0x14,             //SSR DUE TO CMD INTERNAL TIMED OUT
	UWB_HOST_REASON_FAILED_TO_SEND_INTERNAL_CMD = 0x15,           //FAILED TO SEND INTERNAL CMD
	UWB_HOST_REASON_SSR_SLEEP_IND_NOT_RCVD = 0x16,                //SOC DID NOT RCVD SLEEP IND DURING CLOSE
	UWB_HOST_REASON_UWB_SOC_CRASHED = 0xC1,                       //UWB SOC WAS CRASHED
	UWB_HOST_REASON_UWB_SOC_CRASHED_DIAG_SSR = 0xC2,              //UWB SOC CRASHED DIAG INITIATED SSR
	UWB_HOST_REASON_DIAG_LOG_API_STUCK = 0x39,                    //DIAG log API stuck.
	UWB_HOST_REASON_PERI_CRASH_ON_OTHER_SS = 0x3A,                //Peripheral core crash detected in BT SS
	UWB_HOST_REASON_CRASH_EVT_INDUCED = 0x60,                     //Packet Type from SoC for inducing crash
};

enum UwbSecondaryReasonCode{
	UWB_SOC_REASON_DEFAULT                 =  0x00,
	UWB_SOC_REASON_TX_RX_INVALID_PKT       =  0x40,
	UWB_SOC_REASON_TX_RX_INVALID_PKT_LENE  =  0x41,
	UWB_SOC_REASON_TX_RX_OVERFLOW_BUFF     =  0x42,
	UWB_SOC_REASON_UNKNOWN                 =  0x81,
	UWB_SOC_REASON_SW_REQUESTED            =  0x82,
	UWB_SOC_REASON_STACK_OVERFLOW          =  0x83,
	UWB_SOC_REASON_EXCEPTION               =  0x84,
	UWB_SOC_REASON_ASSERT                  =  0x85,
	UWB_SOC_REASON_TRAP                    =  0x86,
	UWB_SOC_REASON_OS_FATAL                =  0x87,
	UWB_SOC_REASON_HCI_RESET               =  0x88,
	UWB_SOC_REASON_PATCH_RESET             =  0x89,
	UWB_SOC_REASON_ABT                     =  0x8A,
	UWB_SOC_REASON_RAMMASK                 =  0x8B,
	UWB_SOC_REASON_PREBARK                 =  0x8C,
	UWB_SOC_REASON_BUSERROR                =  0x8D,
	UWB_SOC_REASON_IO_FATAL                =  0x8E,
	UWB_SOC_REASON_SSR_CMD                 =  0x8F,
	UWB_SOC_REASON_POWERON                 =  0x90,
	UWB_SOC_REASON_WATCHDOG                =  0x91,
	UWB_SOC_REASON_RAMMASK_RGN1            =  0x92,
	UWB_SOC_REASON_RAMMASK_RGN0            =  0x93,
	UWB_SOC_REASON_Q6_WATCHDOG             =  0x94,
	UWB_SOC_REASON_ZEALIS_RAM_MASK_RGN0    =  0x95,
	UWB_SOC_REASON_ZEALIS_RAM_MASK_RGN1    =  0x96,
	UWB_SOC_REASON_APSS_RESET              =  0x97,
	UWB_SOC_REASON_TIME_RESET              =  0x98,
	UWB_SOC_REASON_AUDIOSS_RESET           =  0x99,
	UWB_SOC_REASON_HOST_WARMRESET          =  0x9A,
	UWB_SOC_REASON_HOST_NMI_INIT           =  0x9B,
	UWB_SOC_REASON_PANIC_FAULT             =  0x9C,
	UWB_SOC_REASON_EARLY_TRAP              =  0x9D,
	UWB_SOC_REASON_INSTR_ADDR_MISALGIN     =  0x9E,
	UWB_SOC_REASON_INSTR_ACCESS_FAULT      =  0x9F,
	UWB_SOC_REASON_ILLEGAL_INSTR           =  0xA0,
	UWB_SOC_REASON_BREAKPOINT_EXCEPTION    =  0xA1,
	UWB_SOC_REASON_LOAD_ADDR_MISALIGN      =  0xA2,
	UWB_SOC_REASON_LOAD_ACCESS_FAULT       =  0xA3,
	UWB_SOC_REASON_STORE_ADDR_MISALGN      =  0xA4,
	UWB_SOC_REASON_STORE_ACCESS_FAULT      =  0xA5,
	UWB_SOC_REASON_ECALL_UMODE             =  0xA6,
	UWB_SOC_REASON_ECALL_MMODE             =  0xA7,
	UWB_SOC_REASON_STACK_UNDERFLOW         =  0xA8,
	UWB_SOC_REASON_MACHINE_EXIT_INT        =  0xA9,
	UWB_SOC_REASON_PERF_MONITOR_OVERFLOW   =  0xAA,
	UWB_SOC_REASON_EXT_SUBSYS_RESET        =  0xAB,
	UWB_SOC_REASON_IPC_STALL               =  0xAC,
	UWB_SOC_REASON_PEER_CPU0_NMI           =  0xAD,
	UWB_SOC_REASON_PEER_CPU1_NMI           =  0xAE,
	UWB_SOC_REASON_PEER_CPU2_NMI           =  0xAF,
	UWB_SOC_REASON_TX_RX_INVALID_PKT_FATAL =  0xC0,
	UWB_SOC_REASON_TX_RX_INVALID_LEN_FATAL =  0xC1,
	UWB_SOC_REASON_TX_RX_OVERFLOW_FATAL    =  0xC2,
	UWB_SOC_REASON_INVALID_STACK           =  0xF0,
	UWB_SOC_REASON_INVALID_MCI_MSG_RCVD    =  0xF1,
	UWB_HOST_REASON_PERI_GETVER_SEND_STUCK          =  0x18,
	UWB_HOST_REASON_PERI_GETVER_NO_RSP_RCVD         =  0x19,
	UWB_HOST_REASON_PERI_PATCH_DNLD_STUCK           =  0x1B,
	UWB_HOST_REASON_PERI_GETBOARDID_CMD_STUCK       =  0x1C,
	UWB_HOST_REASON_PERI_NVM_DNLD_STUCK             =  0x1D,
	UWB_HOST_REASON_PERI_RESET_STUCK                =  0x1E,
	UWB_HOST_REASON_PERI_GETBLDINFO_CMD_STUCK       =  0x1F,
	UWB_HOST_REASON_PERI_ENHLOG_CMD_STUCK           =  0x21,
	UWB_HOST_REASON_DIAGINIT_STUCK                  =  0x22,
	UWB_HOST_REASON_DIAGDEINIT_STUCK                =  0x23,
	UWB_HOST_REASON_SECURE_BRIDGE_CMD_STUCK         =  0x26,
	UWB_HOST_REASON_FAILED_TO_SEND_CMD              =  0x27,
	UWB_HOST_REASON_PERI_RESET_CC_NOT_RCVD          =  0x28,
	UWB_HOST_REASON_HCI_PRE_SHUTDOWN_CC_NOT_RCVD    =  0x29,
	UWB_HOST_REASON_FAILED_TO_RECEIVE_SLEEP_IND     =  0x2B,
	UWB_HOST_REASON_POWER_ON_REGS_STUCK             =  0x2C,
	UWB_HOST_REASON_RX_THREAD_START_STUCK           =  0x2D,
	UWB_HOST_REASON_GET_LOCALADDR_STUCK             =  0x2E,
	UWB_HOST_REASON_OTP_INFO_GET_CMD_STUCK          =  0x2F,
	UWB_HOST_REASON_FILE_SYSTEM_CALL_STUCK          =  0x30,
	UWB_HOST_REASON_PROPERTY_GET_STUCK              =  0x31,
	UWB_HOST_REASON_PROPERTY_SET_STUCK              =  0x32,
	UWB_HOST_REASON_PERI_RAM_PATCH_READ_STUCK       =  0x33,
	UWB_HOST_REASON_PERI_NVM_PATCH_READ_STUCK       =  0x34,
	UWB_HOST_REASON_POWER_IOCTL_STUCK               =  0x36,
	UWB_HOST_REASON_PERI_PATCH_CONFIG_CMD_STUCK     =  0x37,
	UWB_HOST_REASON_PERI_PATCH_CONFIG_FAILED        =  0x38,
	UWB_HOST_REASON_UWB_GETVER_SEND_STUCK           =  0x39,
	UWB_HOST_REASON_UWB_GETVER_NO_RSP_RCVD          =  0x3A,
	UWB_HOST_REASON_SOC_NAME_UNKOWN                 =  0x3B,
	UWB_HOST_REASON_PERI_GETVER_CMD_FAILED          =  0x3C,
	UWB_HOST_REASON_BAUDRATE_CHANGE_FAILED          =  0x3D,
	UWB_HOST_REASON_PERI_TLV_DOWNLOAD_FAILED        =  0x3E,
	UWB_HOST_REASON_PERI_GETBLDINFO_CMD_FAILED      =  0x3F,
	UWB_HOST_REASON_PERI_RESET_CMD_FAILED           =  0x40,
	UWB_HOST_REASON_MEMORY_ALLOCATION_FAILED        =  0x42,
	UWB_HOST_REASON_READ_THREAD_START_FAILED        =  0x43,
	UWB_HOST_REASON_HW_FLOW_ON_FAILED               =  0x44,
	UWB_HOST_REASON_PERI_NVM_FILE_NOT_FOUND         =  0x45,
	UWB_HOST_REASON_UWB_RAM_PATCH_READ_STUCK        =  0x48,
	UWB_HOST_REASON_UWB_NVM_PATCH_READ_STUCK        =  0x49,
	UWB_HOST_REASON_UWB_NVM_FILE_NOT_FOUND          =  0x4A,
	UWB_HOST_REASON_UWB_GETBLDINFO_CMD_FAILED       =  0x4B,
	UWB_HOST_REASON_UWB_PATCH_DNLD_STUCK            =  0x4C,
	UWB_HOST_REASON_UWB_NVM_DNLD_STUCK              =  0x4D,
	UWB_HOST_REASON_UWB_GETBLDINFO_CMD_STUCK        =  0x4E,
	UWB_HOST_REASON_PERI_ACTIVATE_CMD_STUCK         =  0x4F,
	UWB_HOST_REASON_PERI_ARBITRATION_CMD_STUCK      =  0x50,
	UWB_HOST_REASON_PERI_ARBITRATION_NTF_STUCK      =  0x51,
	UWB_HOST_REASON_INITIALIZATION_FAILED           =  0x52,
	UWB_HOST_REASON_UWB_RESET_CC_NOT_RCVD           =  0x53,
	UWB_HOST_REASON_UWB_ACTIVATE_CC_NOT_RCVD        =  0x54,
	UWB_HOST_REASON_TME_ACTIVATE_CC_NOT_RCVD        =  0x55,
	UWB_HOST_REASON_SPI_INIT_STUCK                  =  0x56,
	UWB_HOST_REASON_SPI_INIT_FAILED                 =  0x57,
	UWB_HOST_REASON_UWB_TLV_DOWNLOAD_FAILED         =  0x58,
	UWB_HOST_REASON_UWB_ENHLOG_CMD_STUCK            =  0x59,
	UWB_HOST_REASON_UWB_GETVER_CMD_FAILED           =  0x5A,
	UWB_HOST_REASON_UWB_PATCH_CONFIG_CMD_STUCK      =  0x5B,
	UWB_HOST_REASON_UWB_PATCH_CONFIG_CMD_FAILED     =  0x5C,
	UWB_HOST_REASON_UWB_RESET_STUCK                 =  0x5D,
	UWB_HOST_REASON_PERI_ACTIVATE_NTF_STUCK         =  0x5E,
	UWB_HOST_REASON_UWB_CORE_RESET_CMD_FAILED       =  0x5F,
	UWB_HOST_REASON_TME_ARBITRATION_CMD_STUCK       =  0x60,
	UWB_HOST_REASON_TME_ARBITRATION_NTF_STUCK       =  0x61,
	UWB_HOST_REASON_TME_GETVER_SEND_STUCK           =  0x62,
	UWB_HOST_REASON_TME_GETVER_NO_RSP_RCVD          =  0x63,
	UWB_HOST_REASON_TME_GETVER_CMD_FAILED           =  0x64,
	UWB_HOST_REASON_TME_PATCH_DNLD_STUCK            =  0x65,
	UWB_HOST_REASON_TME_RESET_STUCK                 =  0x66,
	UWB_HOST_REASON_TME_GETBLDINFO_CMD_STUCK        =  0x67,
	UWB_HOST_REASON_TME_GETBLDINFO_CMD_FAILED       =  0x68,
	UWB_HOST_REASON_TME_RAM_PATCH_READ_STUCK        =  0x69,
	SPI_REASON_DEFAULT                              =  0xFF
};

typedef struct {
  int reason;
  char reasonstr[50];
} UwbTransportErrorCodeMap;

typedef struct {
  enum UwbSecondaryReasonCode reason;
  char reasonstr[50];
} UwbSecondaryReasonMap;

typedef struct {
  enum UwbPrimaryReasonCode reason;
  char reasonstr[100];
} UwbPrimaryReasonMap;

static UwbPrimaryReasonMap uwbPriReasonMap[] = {
	{UWB_HOST_REASON_DEFAULT_NONE, "Invalid reason"},
	{UWB_HOST_REASON_PERI_SOC_CRASHED, "Peri SOC crashed"},
	{UWB_HOST_REASON_UWB_SOC_CRASHED, "UWB SOC crashed"},
	{UWB_HOST_REASON_PERI_SOC_CRASHED_DIAG_SSR, "Peri SOC crashed with diag initiated SSR"},
	{UWB_HOST_REASON_UWB_SOC_CRASHED_DIAG_SSR, "UWB SOC crashed with diag initiated SSR"},
	{UWB_HOST_REASON_INIT_FAILED, "Init failed"},
	{UWB_HOST_REASON_CLOSE_RCVD_DURING_INIT, "Close received from stack during SOC init"},
	{UWB_HOST_REASON_ERROR_READING_DATA_FROM_SPI, "Error reading data from SPI"},
	{UWB_HOST_REASON_WRITE_FAIL_SPCL_BUFF_CRASH_SOC, "Failed to write special bytes to crash SOC"},
	{UWB_HOST_REASON_RX_THREAD_STUCK, "Rx Thread Stuck"},
	{UWB_HOST_REASON_SSR_CMD_TIMEDOUT, "SSR due to command timed out"},
	{UWB_HOST_REASON_SSR_RCVD_LARGE_PKT_FROM_SOC, "Large packet received from SOC"},
	{UWB_HOST_REASON_SSR_UNABLE_TO_WAKEUP_SOC, "Unable to wake SOC"},
	{UWB_HOST_REASON_CMD_TIMEDOUT_SOC_WAIT_TIMEOUT, "Command timedout and SOC crash wait timeout"},
	{UWB_HOST_REASON_INV_BYTES_SOC_WAIT_TIMEOUT,
		"Invalid bytes received and SOC crash wait timeout"},
	{UWB_HOST_REASON_SOC_WAKEUP_FAILED_SOC_WAIT_TIMEOUT,
		"SOC Wakeup failed and SOC crash wait timeout"},
	{UWB_HOST_REASON_SOC_CRASHED_DIAG_SSR_SOC_WAIT_TIMEOUT,
		"SOC crashed with diag initiated SSR and SOC wait timeout"},
	{UWB_HOST_REASON_NONE_SOC_WAIT_TIMEOUT, "Invalid Reason and SOC crash wait timeout"},
	{UWB_HOST_REASON_SOC_DEINIT_STUCK, "SOC Deinit Stuck"},
	{UWB_HOST_REASON_SSR_INTERNAL_CMD_TIMEDOUT, "SSR due to internal Command timeout"},
	{UWB_HOST_REASON_FAILED_TO_SEND_INTERNAL_CMD, "Failed to send internal command"},
	{UWB_HOST_REASON_SSR_SLEEP_IND_NOT_RCVD, "Failed to receive SLEEP IND during close"},
	{UWB_HOST_REASON_PERI_CRASH_ON_OTHER_SS, "Peri SOC crashed detected on BT SS"},
	{UWB_HOST_REASON_DIAG_LOG_API_STUCK, "DIAG log API stuck"}
};

static UwbSecondaryReasonMap uwbSecReasonMap[] = {
	{ UWB_SOC_REASON_DEFAULT, "Default"},
	{ UWB_SOC_REASON_TX_RX_INVALID_PKT, "Tx/Rx Inavlid Packet"},
	{ UWB_SOC_REASON_TX_RX_INVALID_PKT_LENE, "Tx/Rx Invalid Pkt Len"},
	{ UWB_SOC_REASON_TX_RX_OVERFLOW_BUFF, "Tx/Rx Overflow Buffer"},
	{ UWB_SOC_REASON_UNKNOWN, "Unknown"},
	{ UWB_SOC_REASON_TX_RX_INVALID_PKT_FATAL, "Tx/Rx invalid packet fatal error"},
	{ UWB_SOC_REASON_TX_RX_INVALID_LEN_FATAL, "Tx/Rx invalid length fatal error"},
	{ UWB_SOC_REASON_SW_REQUESTED, "SW Requested"},
	{ UWB_SOC_REASON_STACK_OVERFLOW, "Stack Overflow"},
	{ UWB_SOC_REASON_EXCEPTION, "Exception"},
	{ UWB_SOC_REASON_ASSERT, "Assert"},
	{ UWB_SOC_REASON_TRAP, "Trap"},
	{ UWB_SOC_REASON_OS_FATAL, "OS Fatal"},
	{ UWB_SOC_REASON_HCI_RESET, "HCI Reset"},
	{ UWB_SOC_REASON_PATCH_RESET, "Patch Reset"},
	{ UWB_SOC_REASON_ABT, "SoC Abort"},
	{ UWB_SOC_REASON_RAMMASK, "RAM MASK"},
	{ UWB_SOC_REASON_PREBARK, "PREBARK"},
	{ UWB_SOC_REASON_BUSERROR, "Bus error"},
	{ UWB_SOC_REASON_IO_FATAL, "IO fatal eror"},
	{ UWB_SOC_REASON_SSR_CMD, "SSR CMD"},
	{ UWB_SOC_REASON_POWERON, "Power ON"},
	{ UWB_SOC_REASON_WATCHDOG, "Watchdog"},
	{ UWB_SOC_REASON_RAMMASK_RGN1, "RAMMASK RGN1"},
	{ UWB_SOC_REASON_RAMMASK_RGN0, "RAMMASK RGN0"},
	{ UWB_SOC_REASON_Q6_WATCHDOG, "Q6 Watchdog"},
	{ UWB_SOC_REASON_ZEALIS_RAM_MASK_RGN0, "ZEALIS RAM MASK RGN0"},
	{ UWB_SOC_REASON_ZEALIS_RAM_MASK_RGN1, "ZEALIS RAM MASK RGN1"},
	{ UWB_SOC_REASON_APSS_RESET, "APSS reset"},
	{ UWB_SOC_REASON_TIME_RESET, "Time reset"},
	{ UWB_SOC_REASON_AUDIOSS_RESET, "Audioss reset"},
	{ UWB_SOC_REASON_HOST_WARMRESET, "Host warm reset"},
	{ UWB_SOC_REASON_HOST_NMI_INIT, "Host NMI init"},
	{ UWB_SOC_REASON_PANIC_FAULT, "Panic Fault"},
	{ UWB_SOC_REASON_EARLY_TRAP, "Early Trap"},
	{ UWB_SOC_REASON_INSTR_ADDR_MISALGIN, "Instruction Address Misalign"},
	{ UWB_SOC_REASON_INSTR_ACCESS_FAULT, "Instruction Access Fault"},
	{ UWB_SOC_REASON_ILLEGAL_INSTR, "Illegal Instruction"},
	{ UWB_SOC_REASON_BREAKPOINT_EXCEPTION, "Breakpoint Exception"},
	{ UWB_SOC_REASON_LOAD_ADDR_MISALIGN, "Load Address Misalign"},
	{ UWB_SOC_REASON_LOAD_ACCESS_FAULT, "Load Access Fault"},
	{ UWB_SOC_REASON_STORE_ADDR_MISALGN, "Store Address Misalign"},
	{ UWB_SOC_REASON_STORE_ACCESS_FAULT, "Store Access Fault"},
	{ UWB_SOC_REASON_ECALL_UMODE, "Ecall Umode"},
	{ UWB_SOC_REASON_ECALL_MMODE, "Ecall Mmode"},
	{ UWB_SOC_REASON_STACK_UNDERFLOW, "Stack Underflow"},
	{ UWB_SOC_REASON_MACHINE_EXIT_INT, "Machine Exit Int"},
	{ UWB_SOC_REASON_PERF_MONITOR_OVERFLOW, "Perf Monitor Overflow"},
	{ UWB_SOC_REASON_EXT_SUBSYS_RESET, "Ext Subsystem Reset"},
	{ UWB_SOC_REASON_IPC_STALL, "IPC Stall"},
	{ UWB_SOC_REASON_PEER_CPU0_NMI, "Crash in Peri CPU"},
	{ UWB_SOC_REASON_PEER_CPU1_NMI, "Crash in BT CPU"},
	{ UWB_SOC_REASON_PEER_CPU2_NMI, "Crash in UWB CPU"},
	{ UWB_SOC_REASON_INVALID_STACK, "Invalid Stack"},
	{ UWB_SOC_REASON_INVALID_MCI_MSG_RCVD, "Invalid MCI message received"},
	{ UWB_HOST_REASON_PERI_GETVER_SEND_STUCK, "PeriGetVerSendStuck"},
	{ UWB_HOST_REASON_UWB_GETVER_SEND_STUCK, "UwbGetVerSendStuck"},
	{ UWB_HOST_REASON_TME_GETVER_SEND_STUCK, "TmeGetVerSendStuck"},
	{ UWB_HOST_REASON_PERI_GETVER_NO_RSP_RCVD, "PeriGetVerNoRspRcvd"},
	{ UWB_HOST_REASON_UWB_GETVER_NO_RSP_RCVD, "UwbGetVerNoRspRcvd"},
	{ UWB_HOST_REASON_TME_GETVER_NO_RSP_RCVD, "TmeGetVerNoRspRcvd"},
	{ UWB_HOST_REASON_PERI_PATCH_DNLD_STUCK, "PeriPatchDnldStuck"},
	{ UWB_HOST_REASON_UWB_PATCH_DNLD_STUCK, "UwbPatchDnldStuck"},
	{ UWB_HOST_REASON_TME_PATCH_DNLD_STUCK, "TmePatchDnldStuck"},
	{ UWB_HOST_REASON_PERI_GETBOARDID_CMD_STUCK, "PeriGetBoardIdStuck"},
	{ UWB_HOST_REASON_PERI_NVM_DNLD_STUCK, "PeriNvmDnldStuck"},
	{ UWB_HOST_REASON_UWB_NVM_DNLD_STUCK, "UwbNvmDnldStuck"},
	{ UWB_HOST_REASON_PERI_RESET_STUCK, "PeriResetStuck"},
	{ UWB_HOST_REASON_UWB_RESET_STUCK, "UwbResetStuck"},
	{ UWB_HOST_REASON_TME_RESET_STUCK, "TmeResetStuck"},
	{ UWB_HOST_REASON_PERI_GETBLDINFO_CMD_STUCK, "PeriGetBldInfoCmdStuck"},
	{ UWB_HOST_REASON_UWB_GETBLDINFO_CMD_STUCK, "UwbGetBldInfoCmdStuck"},
	{ UWB_HOST_REASON_TME_GETBLDINFO_CMD_STUCK, "TmeGetBldInfoCmdStuck"},
	{ UWB_HOST_REASON_PERI_ENHLOG_CMD_STUCK, "Peri EnhLogCmdStuck"},
	{ UWB_HOST_REASON_UWB_ENHLOG_CMD_STUCK, "Uwb EnhLogCmdStuck"},
	{ UWB_HOST_REASON_DIAGINIT_STUCK, "DiagInitStuck"},
	{ UWB_HOST_REASON_DIAGDEINIT_STUCK, "DiagDeinitStuck"},
	{ UWB_HOST_REASON_FAILED_TO_SEND_CMD, "Failed to send internal cmd"},
	{ UWB_HOST_REASON_PERI_RESET_CC_NOT_RCVD, "Peri Reset Cmd CC Not Rcvd"},
	{ UWB_HOST_REASON_UWB_RESET_CC_NOT_RCVD, "UWB Reset Cmd CC Not Rcvd"},
	{ UWB_HOST_REASON_UWB_ACTIVATE_CC_NOT_RCVD, "UWB Activate Cmd CC Not Rcvd"},
	{ UWB_HOST_REASON_TME_ACTIVATE_CC_NOT_RCVD, "TME DeActivate Cmd CC Not Rcvd"},
	{ UWB_HOST_REASON_POWER_ON_REGS_STUCK, "SoC Power ON Sequence stuck"},
	{ UWB_HOST_REASON_POWER_IOCTL_STUCK, "Power driver IOCTL stuck"},
	{ UWB_HOST_REASON_RX_THREAD_START_STUCK, "RX thread start stuck"},
	{ UWB_HOST_REASON_OTP_INFO_GET_CMD_STUCK, "Get OTP info. cmd stuck"},
	{ UWB_HOST_REASON_FILE_SYSTEM_CALL_STUCK, "FILE system call stuck"},
	{ UWB_HOST_REASON_PROPERTY_GET_STUCK, "Property get call stuck"},
	{ UWB_HOST_REASON_PROPERTY_SET_STUCK, "Property set call stuck"},
	{ UWB_HOST_REASON_PERI_RAM_PATCH_READ_STUCK, "Peri RAM patch open/read stuck"},
	{ UWB_HOST_REASON_UWB_RAM_PATCH_READ_STUCK, "UWB RAM patch open/read stuck"},
	{ UWB_HOST_REASON_PERI_NVM_PATCH_READ_STUCK, "Peri NVM file open/read stuck"},
	{ UWB_HOST_REASON_UWB_NVM_PATCH_READ_STUCK, "UWB NVM file open/read stuck"},
	{ UWB_HOST_REASON_PERI_PATCH_CONFIG_CMD_STUCK, "Peri Patch config cmd stuck"},
	{ UWB_HOST_REASON_PERI_PATCH_CONFIG_FAILED, "Peri Patch config cmd failed"},
	{ UWB_HOST_REASON_UWB_PATCH_CONFIG_CMD_STUCK, "Uwb Patch config cmd stuck"},
	{ UWB_HOST_REASON_UWB_PATCH_CONFIG_CMD_FAILED, "Uwb Patch config cmd stuck"},
	{ UWB_HOST_REASON_SOC_NAME_UNKOWN, "SoC name unkown"},
	{ UWB_HOST_REASON_PERI_TLV_DOWNLOAD_FAILED, "Peri TLV/NVM download failed"},
	{ UWB_HOST_REASON_PERI_GETBLDINFO_CMD_FAILED, "Peri FW build info. cmd failed"},
	{ UWB_HOST_REASON_UWB_GETBLDINFO_CMD_FAILED, "UWB build info. cmd failed"},
	{ UWB_HOST_REASON_PERI_RESET_CMD_FAILED, "HCI Peri RESET cmd failed"},
	{ UWB_HOST_REASON_UWB_CORE_RESET_CMD_FAILED, "UWB Core RESET cmd failed"},
	{ UWB_HOST_REASON_MEMORY_ALLOCATION_FAILED, "Memory allocation failed"},
	{ UWB_HOST_REASON_READ_THREAD_START_FAILED, "Read thread start failed"},
	{ UWB_HOST_REASON_HW_FLOW_ON_FAILED, "HW Flow ON failed"},
	{ UWB_HOST_REASON_PERI_ACTIVATE_CMD_STUCK, "Peri actvate cmd stuck"},
	{ UWB_HOST_REASON_PERI_ACTIVATE_NTF_STUCK, "Peri activate ntf stuck"},
	{ UWB_HOST_REASON_PERI_ARBITRATION_CMD_STUCK, "Peri arbitration cmd stuck"},
	{ UWB_HOST_REASON_PERI_ARBITRATION_NTF_STUCK, "Peri arbitration ntf stuck"},
	{ UWB_HOST_REASON_INITIALIZATION_FAILED, "Initialization Failed"},
	{ UWB_HOST_REASON_SPI_INIT_STUCK, "SPI Init stuck"},
	{ UWB_HOST_REASON_SPI_INIT_FAILED, "SPI Init Failed"},
	{ UWB_HOST_REASON_UWB_TLV_DOWNLOAD_FAILED, "Uwb TLV/NVM download failed"},
	{ SPI_REASON_DEFAULT, "SPI reason Default"},
};

static UwbTransportErrorCodeMap UwbTransErrCodeMap[] = {
	{-ENOMEM, "Out of memory"},
	{-EIO, "I/O error"},
	{-EINVAL, "Invalid argument"},
	{-ENODATA, "No data available"},
	{-EBUSY, "Device or resource busy"},
	{-ETIMEDOUT, "Operation timed out"},
	{-ENODEV, "No such device"},
	{-EFAULT, "Bad address"},
	{-EAGAIN, "Try again"}
};

enum power_states {
	IDLE = 0,
	BT_ON,
	UWB_ON,
	ALL_CLIENTS_ON,
};

// enum retention_states {
// 	/* Default state */
// 	RETENTION_IDLE = 0,
// 	/* When BT is only client and it is in retention_state */
// 	BT_IN_RETENTION,
// 	/* BT is retention mode and UWB powered ON triggered */
// 	BT_OUT_OF_RETENTION,
// 	/* When UWB is only client and it is in retention_state */
// 	UWB_IN_RETENTION,
// 	/* UWB is retention mode and BT powered ON triggered */
// 	UWB_OUT_OF_RETENTION,
// 	/* Both clients are voted for retention */
// 	BOTH_CLIENTS_IN_RETENTION,
// };

enum grant_return_values {
	ACCESS_GRANTED = 0,
	ACCESS_DENIED  = 1,
	ACCESS_RELEASED = 2,
	ACCESS_DISALLOWED = -1,
};

enum grant_states {
	/* Default state */
	NO_GRANT_FOR_ANY_SS = 0,
	NO_OTHER_CLIENT_WAITING_FOR_GRANT,
	BT_HAS_GRANT,
	UWB_HAS_GRANT,
	BT_WAITING_FOR_GRANT,
	UWB_WAITING_FOR_GRANT,
};

static inline char *ConvertGrantRetToString(enum grant_return_values state)
{
	switch (state) {
	case ACCESS_GRANTED:
		return "ACCESS_GRANTED";
	case ACCESS_DENIED:
		return "ACCESS_DENIED";
	case ACCESS_RELEASED:
		return "ACCESS_RELEASED";
	case ACCESS_DISALLOWED:
		return "ACCESS_DISALLOWED";
	default:
		return "INVALID State";
	}
}

static inline char *ConvertGrantToString(enum grant_states state)
{
	switch (state) {
	case NO_GRANT_FOR_ANY_SS:
		return "NO_GRANT_FOR_ANY_SS";
	case NO_OTHER_CLIENT_WAITING_FOR_GRANT:
		return "NO_OTHER_CLIENT_WAITING_FOR_GRANT";
	case BT_HAS_GRANT:
		return "BT_HAS_GRANT";
	case UWB_HAS_GRANT:
		return "UWB_HAS_GRANT";
	case BT_WAITING_FOR_GRANT:
		return "BT_WAITING_FOR_GRANT";
	case UWB_WAITING_FOR_GRANT:
		return "UWB_WAITING_FOR_GRANT";
	default:
		return "INVALID STATE";
	}
}

enum cores {
	BT_CORE = 0,
	UWB_CORE,
	PLATFORM_CORE
};

enum ssr_states {
	SUB_STATE_IDLE = 0,
	SSR_ON_BT,
	BT_SSR_COMPLETED,
	SSR_ON_UWB,
	UWB_SSR_COMPLETED,
	REG_BT_PID,
	REG_UWB_PID,
};

enum plt_access_grant_state  {
	POWER_ON_BT = 0,
	POWER_OFF_BT,
	POWER_ON_UWB,
	POWER_OFF_UWB,
	POWER_ON_BT_RETENION,
	POWER_ON_UWB_RETENION,
	BT_ACCESS_REQ,
	UWB_ACCESS_REQ,
	BT_RELEASE_ACCESS,
	UWB_RELEASE_ACCESS,
	MAX_GRANT_STATE,
};

enum {
	PWR_WAITING_RSP = -2,
	PWR_RSP_RECV = 0,
	PWR_FAIL_RSP_RECV = -1,
	PWR_CLIENT_KILLED,
};

// static inline char *ConvertRetentionModeToString(int state)
// {
// 	switch (state) {
// 	case IDLE:
// 		return "Both client not in Retention";
// 	case BT_IN_RETENTION:
// 		return "BT in Retention";
// 	case BT_OUT_OF_RETENTION:
// 		return "BT is out off Retention";
// 	case UWB_IN_RETENTION:
// 		return "UWB in Retention";
// 	case UWB_OUT_OF_RETENTION:
// 		return "UWB is out off Retention";
// 	case BOTH_CLIENTS_IN_RETENTION:
// 		return "Both client in Retention";
// 	default:
// 		return "Retention state = INVALID STATE";
// 	}
// }

static inline char *ConvertClientReqToString(int arg)
{
	switch (arg) {
	case POWER_DISABLE:
		return "Power OFF";
	case POWER_ENABLE:
		return "Power ON";
	// case POWER_RETENTION:
	// 	return "Power Retention";
	default:
		return "INVALID STATE";
	}
}

static inline char *ConvertPowerStatusToString(int state)
{
	switch (state) {
	case IDLE:
		return "Current state is ALL Client OFF";
	case BT_ON:
		return "Current state is BT powered ON";
	case UWB_ON:
		return "Current state is UWB powered ON";
	case ALL_CLIENTS_ON:
		return "Current state is ALL Client ON";
	default:
		return "Current state is = INVALID STATE";
	}
}

static inline char *ConvertSsrStatusToString(int state)
{
	switch (state) {
	case SUB_STATE_IDLE:
		return "and No SSR";
	case SSR_ON_BT:
		return "and SSR on BT";
	case BT_SSR_COMPLETED:
		return "and BT SSR completed";
	case SSR_ON_UWB:
		return "and SSR on UWB";
	case UWB_SSR_COMPLETED:
		return "and UWB SSR completed";
	default:
		return "SSR STATE = INVALID STATE";
	}
}

static inline char *ConvertPowerReqToString(int arg)
{
	switch (arg) {
	case POWER_ON_BT:
		return "POWER_ON_BT";
	case POWER_OFF_BT:
		return "POWER_OFF_BT";
	case POWER_ON_UWB:
		return "POWER_ON_UWB";
	case POWER_OFF_UWB:
		return "POWER_OFF_UWB";
	case POWER_ON_BT_RETENION:
		return "POWER_ON_BT_RETENION";
	case POWER_ON_UWB_RETENION:
		return "POWER_ON_UWB_RETENION";
	case BT_ACCESS_REQ:
		return "BT_ACCESS_REQ";
	case UWB_ACCESS_REQ:
		return "UWB_ACCESS_REQ";
	case BT_RELEASE_ACCESS:
		return "BT_RELEASE_ACCESS";
	case UWB_RELEASE_ACCESS:
		return "UWB_RELEASE_ACCESS";
	case MAX_GRANT_STATE:
		return "MAX_GRANT_STATE";
	default:
		return "INVALID STATE";
	}
};



struct access_grant_state_machine {
	struct mutex state_machine_lock;
	enum power_states power_state;
	//enum retention_states retention_mode;
	enum grant_states grant_state;
	enum grant_states grant_pending;
};

enum sleep_state {
	ASLEEP,
	AWAKE_PENDING,
	CLIENT_WAKEUP,
	AWAKE,
	RESET,
};

struct memory_manager {
	u8* tx_payload;
	u8* rx_payload;
	u8* rx_cmd_buf;
	u8* notifier_one;
	u8* notifier_two;
	u8 *host_irq_buf;
	/*u8 *hlen_tx_buf;
	u8 *hlen_rx_buf;*/
	u8 *len_tx_buf;
	u8 *len_rx_buf;
	u8 *soft_reset_buf;
	u8 *nop_cmd_buf;
	u8 *single_byte_cmd_buf;
	u8* register_tx_buf;
	u8* register_rx_buf;
	u8* clen_notifier_one;
	u8* clen_notifier_two;
};

struct client_info {
	u32 buffer_pointer;
	atomic_t HBUF_LEN;
	atomic_t CBUF_LEN;
	u32 HBUF_SIZE;
	u32 CBUF_SIZE;
	u32 HBUF_LEN_ADDR;
	u32 CBUF_LEN_ADDR;
	u32 HBUF_BASE_ADDR;
	u32 CBUF_BASE_ADDR;
	u32 HCINT_BASE_ADDR;
	u32 CHINT_BASE_ADDR;
};
/*
* Char device struct
*/
struct spi_cnss_chrdev {
	dev_t spidev;
	struct cdev c_dev[MAX_DEV];
	int major;
	int minor;
	char dev_name[DEVICE_NAME_MAX_LEN];
	struct device *class_dev;
	struct class *spi_cnss_class;
};

/**
 * spi_cnss_packet: stuct to store user request
 */
struct spi_cnss_packet {
	int id;
	int status;
	struct spi_usr_request user_req;
	struct list_head list;
};

/**
 * spi_cnss_user: user space client structure
 */
struct spi_cnss_user {
	int id;
	atomic_t rx_avail;
	bool is_active;
	bool fifo_full;
	bool read_pending;
	wait_queue_head_t readq;
	wait_queue_head_t readwq;
	DECLARE_KFIFO(user_fifo, struct spi_client_request, MAX_CLIENT_PKTS);
	struct completion sync_wait;
};
/**
 * struct spi_cnss_priv - structure to store spi cnss information
 * @spi: pointer to spi device
 * @spi_msg1: message for single transfer
 * @sp_xfer1: single msg transfer
 * @chrdev: char device structure
 * @user: spi_cnss_user structure, user-space client associated with char dev
 * @tx_list: struct list head for tx packet
 * @rx_list: struct list head for rx
 * @kwriter: kernel write thread for user request
 * @send_msg: work function to process user request
 * @kreader: kernel read thread to read data from controller
 * @read_msg: work function to process read request
 * @dev: driver model representation of the device
 * @spi_max_freq: spi max freq
 * @irq: interrupt number
 * @gpio: gpio for interrupt
 * @readq: wait queue for rx data
 * @queue_lock: mutex lock for tx list
 * @xfer_lock: mutex lock for spi transfer
 * @usr_req: user request struct
 * @sync_wait: completion for user request
 * @bh_work: work to queue for bh ISR
 * @bh_work_wq: workqueue pointer for bh ISR
 * @rx_avail: used to notify rx data to client
 * @client: struct to store context info address
 * @write_pending: write process book keeper
 * @read_pending: read process book keeper
 * @client_init: client status
 * @usr_cnt: keeps count of active users
 * @client_state: used to store sleep state
 * @wake_wait: completion for wakeup sequence
 * @buff_wait: completion for kwriter if it is waiting for HBUF
 * @wait_to_notify: bool for buff_wait completion
 * @state_lock: mutex to protect client state update
 * @client_irq_buf: pointer to hold clear irq buf
 * @spi_alloc_cnt: number of memory chunks allocated
 *
 */
struct spi_cnss_priv {
	struct spi_device *spi;
	struct spi_message spi_msg1;
	struct spi_transfer spi_xfer1;
	struct spi_cnss_chrdev chrdev;
	struct spi_cnss_user user[MAX_DEV];
	struct list_head tx_list;
	struct list_head rx_list;
	struct kthread_worker *kwriter;
	struct kthread_work send_msg;
	struct kthread_worker *kreader;
	struct kthread_work read_msg;
	struct device *dev;
	u32 spi_max_freq;
	int irq;
	int gpio;
	wait_queue_head_t readq;
	//wait_queue_head_t readwq;
	wait_queue_head_t hbuf_wq;
	struct mutex queue_lock;
	struct mutex xfer_lock;
	struct mutex read_lock;
	struct mutex irq_lock;
	struct mutex sleep_lock;
	struct spi_usr_request usr_req;
	struct completion sync_wait;
	struct work_struct bh_work;
	struct workqueue_struct *bh_work_wq;
	struct access_grant_state_machine acces_grant_state;
	enum ssr_states sub_state;
	enum ssr_states wrkq_signal_state;
	struct notifier_block ssr_nb;
	void *ssr_handle;
	struct work_struct bt_wq;
	struct work_struct uwb_wq;
	char bt_compatible[32];
	struct workqueue_struct *workq;
	struct task_struct *reftask;
	struct task_struct *reftask_bt;
	struct task_struct *reftask_uwb;
	wait_queue_head_t rsp_wait_q[MAX_GRANT_REQ];
	int wait_status[MAX_GRANT_REQ];
	struct work_struct wq_access_voting;
	struct sk_buff_head rxq;
	struct mutex access_ctrl_mtx;

	struct work_struct sleep_work;
	struct workqueue_struct *sleep_wq;
	atomic_t rx_avail;
	struct client_info client;
	atomic_t write_pending;
	atomic_t read_pending;
	atomic_t context_read_pending;
	atomic_t client_init;
	atomic_t usr_cnt;
	atomic_t client_state;
	atomic_t state_transition;
	struct completion wake_wait;
	struct completion buff_wait;
	struct completion resume_wait;
	atomic_t check_resume_wait;
	atomic_t wait_to_notify;
	struct mutex state_lock;
	struct mutex mem_lock;
	u8 *client_irq_buf;
	atomic_t spi_alloc_cnt;
	struct timer_list client_sleep_timer;
	struct memory_manager mem_mngr;
	void *ipc;
	bool sleep_enabled;
	volatile bool ipc_log_enable;
	atomic_t write_err_code;
        atomic_t warm_reset_in_progress;
};
#endif //__LINUX_SPI_CNSS_PROTO_H
