/*
 * Copyright (C) 2020 Novatek, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 */
#ifndef 	_LINUX_NVT_TOUCH_H
#define		_LINUX_NVT_TOUCH_H

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include "meta_touch_analytics.h"
#include <linux/types.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/ktime.h>
#include <linux/math64.h>

#ifdef CONFIG_HAS_EARLYSUSPEND
#include <linux/earlysuspend.h>
#endif

#include "nt383xx_mem_map.h"
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
#define HAVE_PROC_OPS
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
#define HAVE_VFS_WRITE
#endif

#define NVT_DEBUG 0

//---GPIO number---
#define NVTTOUCH_RST_PIN 980
#define NVTTOUCH_INT_PIN 943


//---INT trigger mode---
//#define IRQ_TYPE_EDGE_RISING 1
//#define IRQ_TYPE_EDGE_FALLING 2
#define INT_TRIGGER_TYPE IRQ_TYPE_EDGE_RISING


//---I2C driver info.---
#define NVT_I2C_NAME "NVT-ts"
#define I2C_BLDR_Address 0x01
#define I2C_FW_Address 0x01
#define I2C_HW_Address 0x62

// Should be able to remove regulator details once UEFI is updated
#define I2C_VTG_MIN_UV    1800000
#define I2C_VTG_MAX_UV    1800000

//---FW CMD---
#define HANDSHAKING_HOST_READY 0xBB

#if NVT_DEBUG
#define NVT_LOG(fmt, args...)    pr_err("[%s] %s %d: " fmt, NVT_I2C_NAME, __func__, __LINE__, ##args)
#else
#if 0
#define NVT_LOG(fmt, args...)    pr_debug("[%s] %s %d: " fmt, NVT_I2C_NAME, __func__, __LINE__, ##args)
#else
#define NVT_LOG(fmt, args...)    do {} while(0)
#endif
#endif
#define NVT_INF(fmt, args...)    pr_info("[%s] %s: " fmt, NVT_I2C_NAME, __func__, ##args)
#define NVT_ERR(fmt, args...)    pr_err("[%s] %s %d: " fmt, NVT_I2C_NAME, __func__, __LINE__, ##args)

//---Input device info.---
#define NVT_TS_NAME "NVTCapacitiveTouchScreen"


//---Touch info.---
#define TOUCH_MAX_WIDTH 466
#define TOUCH_MAX_HEIGHT 466
#define TOUCH_MAX_FINGER_NUM 2
#define TOUCH_KEY_NUM 0
#if TOUCH_KEY_NUM > 0
extern const uint16_t touch_key_array[TOUCH_KEY_NUM];
#endif
#define TOUCH_FORCE_NUM 1000

/* Enable only when module have tp reset pin and connected to host */
#define NVT_TOUCH_SUPPORT_HW_RST 1

//---Customerized func.---
#define NVT_TOUCH_PROC 1
#define NVT_TOUCH_EXT_PROC 1
#define NVT_TOUCH_MP 1
#define NVT_SAVE_TEST_DATA_IN_FILE 0
#define MT_PROTOCOL_B 1
#define WAKEUP_GESTURE 0
#define REMAIN_ACTIVE_ON_SLEEP 1

/* Idle-mode (LP) and DOZE wake-on-touch.
 * Idle mode is entered when the panel drops to 1 FPS (60->1 FPS LP state);
 * DOZE is the AOD low-power state. In both states a tap on the panel would
 * normally wake the display (KEY_POWER input-key reporting).
 * When enabled (1), this tap-to-wake reporting is active.
 * When disabled (0), idle/DOZE frames are consumed without reporting any touch
 * or wake key, so the display can only be woken from AOD/off via a physical
 * button press.
 */
#define NVT_IDLE_MODE_EN 1
#if WAKEUP_GESTURE
extern const uint16_t gesture_key_array[];
#endif
#define BOOT_UPDATE_FIRMWARE 1
#define BOOT_UPDATE_FIRMWARE_SYNC 1	/* Block probe until upgrade is complete */
#define BOOT_UPDATE_FIRMWARE_NAME "novatek_ts_fw.bin"
#define BOOT_UPDATE_FIRMWARE_NAME_PFX "novatek_ts_fw_"
#define UPDATE_FIRMWARE_PATH_EXTERNAL "novatek_ts_ext_fw.bin"
#define MAX_FIRMWARE_NAME_LENGTH 32

//---ESD Protect.---
#define NVT_TOUCH_ESD_PROTECT 0
#define NVT_TOUCH_ESD_CHECK_PERIOD 1500	/* ms */

/* Timeout (ms) to recover from a missed NFC coex falling edge interrupt.
 * If the NFC coex GPIO stays asserted longer than this, nfc_active is
 * cleared to prevent indefinite touch suppression.
 */
#define NFC_COEX_TIMEOUT_MS 10000

#define NVT_TOUCH_OFFLOAD_DISABLED	0
#define NVT_TOUCH_OFFLOAD_ENABLED	1
#define NVT_TOUCH_OFFLOAD_TRANSITIONING	2

enum nvt_health_panel_state {
	NVT_HEALTH_PANEL_UNKNOWN = 0,
	NVT_HEALTH_PANEL_ON,
	NVT_HEALTH_PANEL_LP,
	NVT_HEALTH_PANEL_OFF,
};

/*
 * Per-exit-path counters for nvt_ts_work_func(). Several exits are silent
 * in production builds (NVT_LOG is pr_debug), so without these a "taps not
 * delivered" field report cannot distinguish "no IRQ" from "IRQ dropped".
 * Updated under ts->lock except irq, which is counted before the lock.
 */
struct nvt_health_counters {
	u32 drop_not_owned;
	u32 i2c_err;
	u32 drop_nfc;
	u32 drop_fw_recovery;
	u32 drop_lp;
	u32 lp_wakeup;
	u32 ext_palm_on;
	u32 ext_palm_off;
	u32 ext_other;
	u8 ext_other_last_id;
	u8 ext_other_last_type;
	/* Slots with a valid finger id but a status other than enter/move/leave. */
	u32 slot_other;
	u8 slot_other_status_mask;
	u32 drop_doze;
	u32 frames;
	u32 finger_frames;
	u32 downs;
	u32 bad_coord;
};

/*
 * Transitions that are only logged via pr_debug in production. Atomic
 * because several sites (IRQ enable, bootloader reset) run without ts->lock.
 */
enum nvt_health_event {
	NVT_HEV_RESUME_OK,
	NVT_HEV_RESUME_FAIL,
	NVT_HEV_SUSPEND,
	NVT_HEV_IRQ_ON,
	NVT_HEV_IRQ_OFF,
	NVT_HEV_MCU_HANDOFF,
	NVT_HEV_MCU_HANDBACK,
	NVT_HEV_RESET,
	NVT_HEV_RECAL,
	NVT_HEV_FPS_CHANGE,
	NVT_HEV_MAX,
};

/*
 * ts->lock hold/wait telemetry. Updated by the nvt_ts_lock()/nvt_ts_unlock()
 * wrappers with ts->lock held; the health watchdog snapshots and clears the
 * window counters while it holds the lock. t0_ns/ip describe the current
 * holder and are also read locklessly when the watchdog cannot get the lock.
 */
struct nvt_lock_stats {
	u64 t0_ns;
	unsigned long ip;
	u32 hold_max_us;
	unsigned long hold_max_ip;
	u32 long_holds;
	u32 irq_wait_max_us;
	u32 irq_long_waits;
};

struct nvt_health {
	struct delayed_work work;
	struct nvt_lock_stats lk;
	atomic_t irq;
	atomic_t ev[NVT_HEV_MAX];
	/* Since probe, so one health line answers which re-baseline path ran. */
	atomic_t rst_total;
	atomic_t recal_total;
	/* (old_fps << 16) | new_fps of the most recent committed fps change */
	atomic_t last_fps_change;
	struct nvt_health_counters cnt;
	unsigned long last_irq_jiffies;
	unsigned long last_frame_jiffies;
	int prev_finger_cnt;
	enum nvt_health_panel_state panel_state;
	int fps;
	u32 anomalies_prev;
	int logged_panel_state;
	u32 int_asserted_ticks;
	u32 offloaded_ticks;
	u32 palm_ticks;
	u32 fw_not_running_ticks;
	u32 tddi_fail_ticks;
	u32 irq_missed_ticks;
	u32 lock_busy_ticks;
	unsigned long last_print_jiffies;
	bool running;
	bool enabled;
};

struct nvt_ts_data {
	struct i2c_client *client;
	struct input_dev *input_dev;
	struct delayed_work nvt_fwu_work;
	uint16_t addr;
	int8_t phys[32];
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#if defined(CONFIG_DRM_PANEL)
	struct notifier_block drm_panel_notif;
#elif defined(_MSM_DRM_NOTIFY_H_)
	struct notifier_block drm_notif;
#elif defined(CONFIG_FB)
	struct notifier_block fb_notif;
#elif defined(CONFIG_HAS_EARLYSUSPEND)
	struct early_suspend early_suspend;
#endif
#endif
	uint8_t fw_ver;
	uint8_t x_num;
	uint8_t y_num;
	uint8_t max_touch_num;
	uint8_t max_button_num;
	uint32_t int_trigger_type;
	int32_t irq_gpio;
	uint32_t irq_flags;
	int32_t reset_gpio;
	uint32_t reset_flags;
	int32_t soc_enable_gpio;
	uint32_t soc_enable_flags;
	struct mutex lock;
	const struct nvt_ts_mem_map *mmap;
	uint16_t nvt_pid;
	uint8_t *xbuf;
	struct mutex xbuf_lock;
	bool irq_enabled;
	bool bTouchIsAwake;
	/*
	 * Set from the system-suspend callback until the system-resume callback.
	 * The wake IRQ thread can run before the I2C adapter accepts transfers.
	 */
	bool dev_pm_suspended;
	struct completion dev_pm_resume_completion;
	/*
	 * Set when the health watchdog could not restore the event buffer
	 * page after reading TDDI registers on another page; the IRQ handler
	 * must reselect it or it decodes those registers as touch data.
	 */
	bool event_page_stale;
	bool idle_mode;
	bool support_mcu_only_touch;
	int touch_offload;       /* 0=disabled, 1=enabled, 2=transitioning */
	int force_disable_count; /* Number of times force_disable was used */
	char fw_name[MAX_FIRMWARE_NAME_LENGTH];
	struct pinctrl *ts_pinctrl;
	struct pinctrl_state *pinctrl_state_active;
	struct pinctrl_state *pinctrl_state_suspend;
	struct pinctrl_state *pinctrl_state_release;
	struct touch_analytics_soc *analytics;
	int nfc_irq_gpio;           /* NFC coex interrupt GPIO */
	int nfc_irq;                /* IRQ number for NFC coex interrupt */
	atomic_t nfc_active;        /* NFC state: 0=inactive, 1=active */
	uint8_t nfc_finger_active[TOUCH_MAX_FINGER_NUM]; /* Per-slot active tracking for NFC coex */
	bool nfc_touch_post_suppression;  /* Touches were canceled by NFC coex, drop until fresh DOWN */
	struct delayed_work nfc_coex_timeout_work; /* Watchdog for missed NFC falling edge */
	bool nfc_coex_irq_disabled;         /* NFC coex IRQ currently disabled by offload */
	atomic_t driver_removing;           /* Set during nvt_ts_remove to guard panel callback */
	bool is_palm;               /* Palm detection state for KEY_SLEEP */
	bool doze_mode;             /* Set when display is in DOZE state */
	struct nvt_health health;
};

#if NVT_TOUCH_PROC
struct nvt_flash_data{
	rwlock_t lock;
	struct i2c_client *client;
};
#endif

typedef enum {
	RESET_STATE_INIT = 0xA0,// IC reset
	RESET_STATE_REK,		// ReK baseline
	RESET_STATE_REK_FINISH,	// baseline is ready
	RESET_STATE_NORMAL_RUN,	// normal run
	RESET_STATE_MAX  = 0xAF
} RST_COMPLETE_STATE;

typedef enum {
    EVENT_MAP_HOST_CMD                      = 0x50,
    EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE   = 0x51,
    EVENT_MAP_RESET_COMPLETE                = 0x60,
    EVENT_MAP_FWINFO                        = 0x78,
    EVENT_MAP_PROJECTID                     = 0x9A,
} I2C_EVENT_MAP;

typedef enum {
    GESTURE_CLICK = 15,
    GESTURE_SLIDE_UP = 21,
    GESTURE_SLIDE_DOWN = 22,
    GESTURE_SLIDE_LEFT = 23,
    GESTURE_SLIDE_RIGHT = 24,
} nvt_wkup_gesture_id_t;

#define NVT_XBUF_LEN	(1025)

//---extern structures---
extern struct nvt_ts_data *ts;

//---extern functions---
extern void nvt_irq_enable(bool enable);
extern void nvt_irq_disable_locked(void);
extern int32_t CTP_I2C_READ(struct i2c_client *client, uint16_t address, uint8_t *buf, uint16_t len);
extern int32_t CTP_I2C_WRITE(struct i2c_client *client, uint16_t address, uint8_t *buf, uint16_t len);
extern void nvt_bootloader_reset(void);
extern void nvt_sw_reset_idle(void);
extern int32_t nvt_check_fw_reset_state(RST_COMPLETE_STATE check_reset_state);
extern int32_t nvt_get_fw_info(void);
extern int32_t nvt_clear_fw_status(void);
extern int32_t nvt_check_fw_status(void);
extern int32_t nvt_set_page(uint16_t i2c_addr, uint32_t addr);
extern int32_t nvt_deep_sleep(void);
#if NVT_TOUCH_ESD_PROTECT
extern void nvt_esd_check_enable(uint8_t enable);
#endif /* #if NVT_TOUCH_ESD_PROTECT */
extern void nvt_stop_crc_reboot(void);

/* Touch offload functions */
extern int nvt_touch_offload_glink_init(void);
extern int nvt_touch_offload_sysfs_init(struct nvt_ts_data *ts_data);
extern void nvt_touch_offload_sysfs_deinit(struct nvt_ts_data *ts_data);

/* Touch inject functions */
extern int nvt_touch_inject_sysfs_init(struct nvt_ts_data *ts_data);
extern void nvt_touch_inject_sysfs_deinit(struct nvt_ts_data *ts_data);

/* Touch health watchdog */
extern void nvt_health_init(struct nvt_ts_data *ts_data);
extern void nvt_health_start(struct nvt_ts_data *ts_data);
extern void nvt_health_deinit(struct nvt_ts_data *ts_data);
extern void nvt_health_panel_event(struct nvt_ts_data *ts_data,
				   enum nvt_health_panel_state state, int fps);

static inline void nvt_health_event(struct nvt_ts_data *ts_data,
				    enum nvt_health_event ev)
{
	atomic_inc(&ts_data->health.ev[ev]);
	if (ev == NVT_HEV_RESET)
		atomic_inc(&ts_data->health.rst_total);
	else if (ev == NVT_HEV_RECAL)
		atomic_inc(&ts_data->health.recal_total);
}

/* Holds and IRQ-thread waits at or above this many us are counted as long. */
extern unsigned int nvt_lock_long_us;

static inline void nvt_lock_acquired(struct nvt_ts_data *ts_data,
				     unsigned long ip)
{
	WRITE_ONCE(ts_data->health.lk.ip, ip);
	WRITE_ONCE(ts_data->health.lk.t0_ns, ktime_get_ns());
}

static inline void nvt_lock_release(struct nvt_ts_data *ts_data)
{
	struct nvt_lock_stats *lk = &ts_data->health.lk;
	u64 t0 = lk->t0_ns;
	u32 us;

	if (!t0)
		return;
	us = (u32)min_t(u64, div_u64(ktime_get_ns() - t0, NSEC_PER_USEC),
			U32_MAX);
	if (us > lk->hold_max_us) {
		lk->hold_max_us = us;
		lk->hold_max_ip = lk->ip;
	}
	if (us >= READ_ONCE(nvt_lock_long_us))
		lk->long_holds++;
	WRITE_ONCE(lk->t0_ns, 0);
}

/*
 * All ts->lock users go through these so every hold is timed and attributed
 * to its acquire site (_THIS_IP_ resolves to the caller via %pS).
 */
#define nvt_ts_lock(t)						\
	do {							\
		mutex_lock(&(t)->lock);				\
		nvt_lock_acquired((t), _THIS_IP_);		\
	} while (0)

#define nvt_ts_lock_interruptible(t)				\
	({							\
		int __nvt_r = mutex_lock_interruptible(&(t)->lock); \
		if (!__nvt_r)					\
			nvt_lock_acquired((t), _THIS_IP_);	\
		__nvt_r;					\
	})

#define nvt_ts_trylock(t)					\
	({							\
		int __nvt_r = mutex_trylock(&(t)->lock);	\
		if (__nvt_r)					\
			nvt_lock_acquired((t), _THIS_IP_);	\
		__nvt_r;					\
	})

#define nvt_ts_unlock(t)					\
	do {							\
		nvt_lock_release(t);				\
		mutex_unlock(&(t)->lock);			\
	} while (0)

#endif /* _LINUX_NVT_TOUCH_H */
