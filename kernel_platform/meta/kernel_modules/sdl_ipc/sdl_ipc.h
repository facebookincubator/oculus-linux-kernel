// SPDX-License-Identifier: GPL-2.0
/*
 * sdl_ipc
 *
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */
#ifndef _SDL_IPC_H_
#define _SDL_IPC_H_

#include "sdl_ipc_datalink.h"
#include "sdl_ipc_transport.h"
#include "sdl_ipc_session.h"

#include <linux/spi/spi.h>
#include <linux/crc16.h>
#include <linux/crc-ccitt.h>
#include <linux/pm_wakeup.h>
#include <linux/sysfs.h>

#define SDL_IPC_VERSION_MAJOR	(1)
#define SDL_IPC_VERSION_MINOR	(1)
#define SDL_IPC_VERSION_REV	(0)

#define SDL_IPC_CREDIT_BITS	(16)
#define SDL_IPC_CREDIT_VAL_LIMIT	(1ULL << SDL_IPC_CREDIT_BITS)

extern int sdl_ipc_poll_max_poll;
extern unsigned int sdl_ipc_debug_desync_ms;
extern int sdl_ipc_poll_wait_interval_us;

/*
 * packet format definitions and helpers
 *
 * Note: Unless specified otherwise, assume packet formats are little endian
 */

enum sdl_ipc_hdr_fmt {
	SDL_IPC_HDR_FMT_MIN_NOTIF = 0x00,	/* no notifs being advertised */
	SDL_IPC_HDR_FMT_MAX_NOTIF = 0x20,	/* max notifs advertised in 1 pkt */
	SDL_IPC_HDR_FMT_RESV_START = 0x21,	/* start reserved for datalink */
	SDL_IPC_HDR_FMT_RESV_END = 0x3D,	/* end reserved for datalink */
	SDL_IPC_HDR_FMT_RESEND_REQ = 0x3E,	/* resend request packet */
	SDL_IPC_HDR_FMT_SYNC = 0x3F,		/* sync packet */
};

struct sdl_ipc_hdr {
	/*
	 * The crc accounts for the entire packet excluding the crc itself (that
	 * is, it does include the rest of this header).
	 */
	u16 crc;

	/*
	 * in order from least to most significant bit:
	 *
	 * retry flag:					1 bit
	 * format (num notifs or special meaning):	6 bits
	 * len (of entire packets sans this header):	9 bits
	 */
	u16 retry_format_len;

	u8 payload[];
} __packed;

static inline void sdl_ipc_from_hdr(const struct sdl_ipc_hdr *hdr,
				    u16 *crc,
				    bool *retry,
				    u8 *format,
				    u16 *len)
{
	u16 retry_format_len = le16_to_cpu(hdr->retry_format_len);

	*crc = le16_to_cpu(hdr->crc);
	*retry = (retry_format_len & 0x0001) ? true : false;
	*format = (retry_format_len >> 1) & 0x003F;
	*len = (retry_format_len >> 7) & 0x01FF;
}

/*
* The legacy MCU SDL implementations used a CRC computation technique
* matching what's in the `if (crc_algorithm == CRC_LEGACY)` block below.
* When communicating with the legacy MCU, use the kernel param CRC_LEGACY
* to avoid CRC mismatch.
* The default option is the CRC-16/CCITT algorithm (with the polynomial 0x1021).
* CRC-16 with the polynomial 0x8005 is also available.
*/

enum {
	/* CRC16/CCITT w/ polynomial 0x1021 */
	CRC16_CCITT = 0,
	/* CRC16 w/ polynomial 0x8005 */
	CRC16,
	/* a legacy CRC used in the old mcu */
	CRC_LEGACY,
};
extern int sdl_ipc_crc_algorithm;

static inline u16 sdl_ipc_calc_hdr_crc(struct sdl_ipc_hdr *hdr)
{
	u16 crc;
	bool retry;
	u8 format;
	u16 len;

	/* get length from the header */
	sdl_ipc_from_hdr(hdr, &crc, &retry, &format, &len);

	len += sizeof(u16);

	/*
	 * compute the crc16 of the entire packet (including the header sans the
	 * crc itself).
	 */
	if (sdl_ipc_crc_algorithm == CRC16_CCITT) {
		crc = crc_ccitt(0, (const u8*)&hdr->retry_format_len, len);
	} else if (sdl_ipc_crc_algorithm == CRC16) {
		crc = crc16(0, (const u8*)&hdr->retry_format_len, len);
	} else if (sdl_ipc_crc_algorithm == CRC_LEGACY) {
		int offset = 0;
		u8 *buf = (u8 *)&hdr->retry_format_len;
		crc = 0x1234;
		for (offset = 0; offset < len; offset++) {
			u16 tmp = (crc << 8) + buf[offset] * 17;
			crc = tmp ^ crc;
		}
	}
	return crc;
}

/*
 * Note: this helper expects the full packet to be passed to it via the hdr
 * pointer. It needs the packet's payload in order to calculate the header's
 * CRC.
 */
static inline void sdl_ipc_make_hdr(struct sdl_ipc_hdr *hdr,
				    bool retry,
				    u8 format,
				    u16 len)
{
	u16 retry_format_len = 0;

	if (retry) {
		retry_format_len |= 1;
	}
	retry_format_len |= (format & 0x003F) << 1;
	retry_format_len |= (len & 0x01FF) << 7;

	hdr->retry_format_len = cpu_to_le16(retry_format_len);

	hdr->crc = cpu_to_le16(sdl_ipc_calc_hdr_crc(hdr));
}

struct sdl_ipc_notif {
	u32 channel : 5;
	u32 rsvd : 10;
	u32 open : 1;
	u32 credit : 16;
} __packed;

static inline struct sdl_ipc_notif sdl_ipc_notif_ntoh(const struct sdl_ipc_notif* notif) {
	u32 bytes = cpu_to_le32(*(const u32*)notif);
	return *(struct sdl_ipc_notif*)&bytes;
}

static inline struct sdl_ipc_notif sdl_ipc_notif_hton(const struct sdl_ipc_notif* notif) {
	u32 bytes = le32_to_cpu(*(u32*)notif);
	return *(struct sdl_ipc_notif*)&bytes;
}

struct sdl_ipc_sync {
	/*
	 * in order from least to most significant bit:
	 *
	 * rev:						16 bits
	 * minor:					8 bits
	 * major:					8 bits
	 */
	u32 version;

	/* the MTU */
	u16 size;

	/* reserved */
	u16 res;
} __packed;

static inline void sdl_ipc_from_sync(const struct sdl_ipc_sync *sync,
				     u8 *version_major,
				     u8 *version_minor,
				     u16 *version_rev,
				     u16 *size)
{
	u32 version = le32_to_cpu(sync->version);

	*version_major = (version >> 24) & 0xFF;
	*version_minor = (version >> 16) & 0xFF;
	*version_rev = version & 0xFFFF;

	*size = le16_to_cpu(sync->size);
}

static inline void sdl_ipc_make_sync(struct sdl_ipc_sync *sync,
				     u8 version_major,
				     u8 version_minor,
				     u16 version_rev,
				     u16 size)
{
	u32 version = 0;

	version |= version_major << 24;
	version |= version_minor << 16;
	version |= version_rev;

	sync->version = cpu_to_le32(version);
	sync->size = cpu_to_le16(size);
}

/* SDL IPC instance (instance maps to device tree spi child node) */
struct sdl_ipc_instance {
	struct spi_device *spi;

	/* datalink (lowest layer), one per instance */
	struct sdl_ipc_datalink datalink;

	/* transport (mid layer), one per instance*/
	struct sdl_ipc_transport transport;

	/* session(s) (highest layer), akin to channels */
	struct sdl_ipc_session *sessions;
	unsigned int num_sessions;
	unsigned int num_initialized_sessions;

	/* pm wake/relax refcounting */
	int pm_ws_refcount;
	spinlock_t pm_ws_lock;
	struct wakeup_source *ws;

	char msg[PAGE_SIZE]; // for sysfs node content

	unsigned int cop_boot_count;
	struct kobj_attribute cop_status_attr;
	struct kobj_attribute desync_attr;
	struct kobject *status_in_kobject;
	struct gpio_desc *gpio_cop_status_in;
	/* irq number associated with gpio_cop_status_in */
	int irq_cop_status_in;
	/* true once irq_cop_status_in is armed as a wakeup source */
	bool cop_status_irq_wake_enabled;
  struct gpio_desc* gpio_soc_status_out_cop;
  struct kobj_attribute sdl_session_info_attr;
};

/* reference counted wrapper of of kernel's pm_stay_awake()/pm_relax() */
void sdl_ipc_pm_stay_awake(struct sdl_ipc_instance *sdl);
void sdl_ipc_pm_relax(struct sdl_ipc_instance *sdl);

#endif
