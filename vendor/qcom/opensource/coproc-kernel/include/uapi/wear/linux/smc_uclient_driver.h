/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef LINUX_SMC_CLIENT_DRIVER_H
#define LINUX_SMC_CLIENT_DRIVER_H

#include <linux/types.h>

#define SEND_QCC_SUBSYS_EVENT 1
#define SEND_SMC_CMD          2
#define EXCHANGE_CODE  'V'

#ifndef __user
#define __user
#endif

#define SMC_BUILD_SIZE           100U  /* Size allocated for SMC (SOC Management CPU) build information */
#define BT_UWB_IMG_VER_MAX_LEN   100U  /* Maximum length for BT_UWB image version string*/
#define WLAN_IMG_VER_MAX_LEN     100U  /* Maximum length for Wlan image version string */

struct smc_ui_data {
	__u32  cmd;
	__u32  event;
	__u32  num_of_words;
	__u8 __user *buffer;
} __attribute__ ((packed));

#ifdef __KERNEL__
#ifdef CONFIG_COMPAT
struct compat_smc_ui_data {
	__u32  cmd;
	__u32  event;
	__u32  num_of_words;
	compat_uptr_t buffer; // Use compat_uptr_t for 32-bit compatibility
} __attribute__((packed));
#endif
#endif

typedef struct {
	__u16 major;       // Hardware major version
	__u16 minor;       // Hardware minor version
} SmcHwVersion_t;

typedef struct {
	__u16 high;        // OTP high version
	__u16 low;         // OTP low version
} SmcOtpVersion_t;

typedef struct {
	SmcHwVersion_t hw;    // Hardware version
	SmcOtpVersion_t otp;  // OTP version
	__u32 feature_config; // feature config field
} SmcHwOtpInfo_t;

typedef struct {
	char smc_fw[SMC_BUILD_SIZE];          // SMC firmware image version
	char smc_rampatch[SMC_BUILD_SIZE];    // SMC rampatch image version
	char bt_uwb[BT_UWB_IMG_VER_MAX_LEN];  // BT/UWB image version
	char wlan[WLAN_IMG_VER_MAX_LEN];      // WLAN image version
} SmcFwVersionInfo_t;

typedef struct {
	SmcHwOtpInfo_t hw_otp_info;        // HW + OTP version info
	SmcFwVersionInfo_t fw_versions;    // Firmware version info
} SmcVersionInfo_t;

/* duplicated from gmi_client_smc_daemon.h */
typedef enum
{
    SMC_HOSTCOMM_DBG_INFO_DATA   = 0x2,
    SMC_HC_DBG_INFO              = 0x21
}smc_debug_command;

/* Sleep time stats */
typedef struct {
    __u64 activeTimeTotalUs;     /* Total time spent in active state */
    __u64 pgdsTimeTotalUs;       /* Total time spent in PG deep sleep state */
    __u64 cgdsTimeTotalUs;       /* Total time spent in CG deep sleep state */
    __u64 cglsTimeTotalUs;       /* Total time spent in CG light sleep state */
    __u64 shallowSlpTimeTotalUs; /* Total time spent in shallow sleep state */
    __u64 lastSlpEndTimeUs;      /* Time stamp just after last low power mode exit */
} Smcdbginfo_t;

/*
 * Enum for representing different groups(SMC & QCC subsytems),
 * which client can register for corresponding events.
 */
enum smc_event_group_type {
	QCC_BT_UWB_EVENT            = 0x1,  /* Bluetooth & Ultra-Wideband event */
	QCC_WLAN_EVENT              = 0x2,  /* Wireless LAN event */
	QCC_GNSS_EVENT              = 0x3,  /* Global Navigation Satellite System event */
	SMC_STATE_EVENT             = 0x4,  /* SMC State event */
	SMC_CMD                     = 0x5,  /* SMC Boot command */
	SMC_TIME_SYNC_EVENT         = 0x6,  /* Time synchronization event */
	SSR_DUMP_EVENT              = 0x7,  /* Subsystem Restart dump event */
	SMC_GET_VERSION             = 0x9,  /* SMC version*/
	SMC_BT_XO_CAL               = 0xA, /* write BT XO Calibration value to the PMIC Node */
	SMC_DBG_INFO                = 0xB,  /* SMC debug info*/
};

/* Enum representing different QCC subsystems. */
enum qcc_subsys_type {
	SUBSYS_BT_UWB               = 0x01,  /* Bluetooth & Ultra-Wideband subsystems */
	SUBSYS_WLAN                 = 0x02,  /* Wireless LAN subsystem */
	SUBSYS_GNSS                 = 0x03,  /* Global Navigation Satellite System subsystem */
};

/*
 * Enum for representing different commands,
 * which client can trigger for corresponding events.
 */
enum smc_command {
	SMC_POWER_VOTE              = 0x1, /* smc vote the power regulators, rf_clk */
	SMC_POWER_UNVOTE            = 0x2, /* smc unvote the power regulators, rf_clk*/
	SMC_RESET                   = 0x3, /* to send smc reset command */
	SMC_SHUTDOWN                = 0x4, /* to power down SMC*/
	SMC_POWER_UP                = 0x5, /* to power up SMC*/
	SMC_PREPARE_FMD_ENTRY       = 0x6, /* prepare for FMD entry, vote for resources (voltage and mode) */
	SMC_ENTER_FMD               = 0x7, /* enter FMD */
	SMC_POWER_CPR_OL            = 0x8, /* Ge CPR OL voltage to set max volatge for S7 LDO */
};

/* Enum representing various events for SMC_STATE_EVENT group. */
enum qcom_smc_notify_type {
	QCOM_SMC_BEFORE_POWERUP     = 0x1,  /* SMC about to start (prepare stage) */
	QCOM_SMC_AFTER_POWERUP      = 0x2,  /* SMC is running (start stage) */
	QCOM_SMC_RAM_DUMP           = 0x3,  /* SMC RAM dump available */
	QCOM_SMC_BEFORE_SHUTDOWN    = 0x4,  /* SMC crashed or shutting down (stop stage) */
	QCOM_SMC_AFTER_SHUTDOWN     = 0x5,  /* SMC is down (unprepare stage) */
};

/**
 * @brief Reasons for SMC shutdown events.
 */
enum smc_shutdown_reason {
	SMC_SHUTDOWN_CRASH           = 0x1,  /* Subsystem crashed */
	SMC_SHUTDOWN_GRACEFUL        = 0x2   /* Subsystem shut down cleanly (e.g., hibernate) */
};

/* Enum representing various events related to all qcc_subsys_type groups */
enum qcc_subsys_event {
	ENABLE_SUBSYS               = 0x1,  /* Request to enable the subsystem */
	DISABLE_SUBSYS              = 0x2,  /* Request to disable the subsystem */
	POWER_UP_SUCCESS            = 0x3,  /* Subsystem powered up successfully */
	POWER_UP_FAIL               = 0x4,  /* Subsystem power up failed */
	POWER_DOWN_SUCCESS          = 0x5,  /* Subsystem powered down successfully */
	POWER_DOWN_FAIL             = 0x6,  /* Subsystem power down failed */
	SSR_DUMP_BEGIN              = 0x07, /* SSR dump process has begun */
	SSR_DUMP_COMPLETED          = 0x08, /* SSR dump process completed successfully */
	SSR_DUMP_FAILED             = 0x09, /* SSR dump process failed */
	TIME_SYNC_INIT              = 0x0A, /* Request to initialize time sync */
	TIME_SYNC_COMPLETE          = 0x0B, /* Time sync completed */
	TIME_SYNC_FAIL              = 0x0C, /* Time sync failed */
	SMC_VERSION_SUCCESS         = 0x0D, /* SMC Version Success */
	SMC_VERSION_FAIL            = 0x0E, /* SMC Version Failed*/
	RAMDUMP_AVAILABLE           = 0x0F, /* QCC sub system ramdump available state */
	SMC_VERSION_COMPLETE        = 0x10, /* SMC Version Complete*/
	/* Induce BUG command and generic failure */
	TECH_IP_INDUCE_BUG          = 0x11,
	TECH_IP_INDUCE_BUG_FAIL     = 0x12,
	/* Crash IPC status codes (mapped from hl_ss_crash_status, but at unique values) */
	TECH_IP_BUG_IPC_SUCCESS           = 0x13,
	TECH_IP_BUG_PEER_NOT_BOOTED       = 0x14,
	TECH_IP_BUG_PEER_IPC_NOT_READY    = 0x15,
	TECH_IP_BUG_PEER_CLIENT_NOT_READY = 0x16,
	TECH_IP_BUG_RING_BUFFER_FULL      = 0x17,
	TECH_IP_BUG_OUT_OF_MEMORY         = 0x18,
	TECH_IP_BUG_IPC_INACTIVE          = 0x19,
	TECH_IP_BUG_IPC_CLIENT_NOT_BOOTED = 0x1A,
	TECH_IP_BUG_INVALID_SUBSYSTEM     = 0x1B,
	SMC_INDUCE_BUG                    = 0x1C, /* SMC Crash Command */
};

/*
 * Subsystem crash response status (used only for induce_bug commands).
 * These values are returned to kernel (and optionally userspace)
 * so that clients can parse detailed crash status for a given
 * subsystem crash request.
 */
enum hl_ss_crash_status {
	HL_SS_CRASH_IPC_SUCCESS           = 0xA,
	HL_SS_CRASH_PEER_NOT_BOOTED       = 0xB,
	HL_SS_CRASH_PEER_IPC_NOT_READY    = 0xC,
	HL_SS_CRASH_PEER_CLIENT_NOT_READY = 0xD,
	HL_SS_CRASH_RING_BUFFER_FULL      = 0xE,
	HL_SS_CRASH_OUT_OF_MEMORY         = 0xF,
	HL_SS_CRASH_IPC_INACTIVE          = 0x10,
	HL_SS_CRASH_IPC_CLIENT_NOT_BOOTED = 0x11,
	PATCH_TECH_IP_INVALID_SUBSYSTEM   = 0x12,
};

#define SMC_IOCTL_EVENT _IOWR(EXCHANGE_CODE, SEND_QCC_SUBSYS_EVENT, struct smc_ui_data)
#define SMC_IOCTL_CMD _IOWR(EXCHANGE_CODE, SEND_SMC_CMD, struct smc_ui_data)

#endif /* LINUX_SMC_CLIENT_DRIVER_H */
