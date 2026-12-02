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
#include "sdl_ipc_wake.h"

#include <linux/spi/spi.h>
#include <linux/build_bug.h>
#include <linux/crc16.h>
#include <linux/crc-ccitt.h>
#include <linux/mutex.h>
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
	SDL_IPC_HDR_FMT_RESV_START = 0x23,	/* start reserved for datalink */
	SDL_IPC_HDR_FMT_RBP = 0x21,		/* hand the bus over to RBP */
	SDL_IPC_HDR_FMT_RBP_BENCH = 0x22,	/* as above, frames measured + dropped */
	SDL_IPC_HDR_FMT_RESV_END = 0x3D,	/* end reserved for datalink */
	SDL_IPC_HDR_FMT_RESEND_REQ = 0x3E,	/* resend request packet */
	SDL_IPC_HDR_FMT_SYNC = 0x3F,		/* sync packet */
};

/*
 * RBP (Really Big Pipe) wire format. Hand-kept in sync with the firmware copy
 * in apps/wrist/wristband2_loader/base_he/src/rbp_proto.h. Both ends are
 * little-endian, so these go on the wire as-is.
 */
#define RBP_FRAME_MAGIC		0x50425240U	/* "@RBP" */
#define RBP_STATUS_MAGIC	0x53425240U	/* "@RBS" */

#define RBP_PAYLOAD_SIZE	16384U
#define RBP_HDR_SIZE		16U
#define RBP_TRAILER_SIZE	16U
#define RBP_FRAME_SIZE		(RBP_HDR_SIZE + RBP_PAYLOAD_SIZE + RBP_TRAILER_SIZE)

/* Diagnostic end marker for bench mode, which has no SMP-provided size. */
#define RBP_FLAG_END		0x01U

enum rbp_err {
	RBP_ERR_NONE = 0,
	RBP_ERR_MAGIC,
	RBP_ERR_CRC,
	RBP_ERR_OFFSET,
	RBP_ERR_WRITE,
};

struct rbp_hdr {
	u32 magic;
	u32 offset;
	u32 seq;
	u16 len;
	u8 flags;
	u8 rsvd;
} __packed;

struct rbp_trailer {
	u32 crc32;
	u8 rsvd[12];
} __packed;

struct rbp_status {
	u32 magic;
	u32 committed_off;
	u32 last_good_seq;
	u16 credit_frames;
	u8 err;
	u8 flags;
} __packed;

/*
 * The sizes are the wire format, and the two copies of these structs are kept
 * in agreement by hand. The firmware side asserts the same three things;
 * without them here, a field added on this side would silently shift every
 * frame the receiver parses rather than failing the build.
 */
static_assert(sizeof(struct rbp_hdr) == RBP_HDR_SIZE, "rbp_hdr must be 16 bytes");
static_assert(sizeof(struct rbp_trailer) == RBP_TRAILER_SIZE, "rbp_trailer must be 16 bytes");
static_assert(sizeof(struct rbp_status) <= RBP_HDR_SIZE, "rbp_status must fit the status slot");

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

	/* capability bits, SDL_IPC_SYNC_CAP_*; was reserved */
	u16 caps;
} __packed;

/*
 * Capability bits carried in sdl_ipc_sync.caps, so each end can tell what the
 * other can do before it tries. A sender that knows no capability sends 0.
 *
 * A reader must first check that the sender declared a long enough sync packet.
 * A remote older than these bits sets the header length to 4, which covers the
 * version alone and leaves the rest of the struct outside both the declared
 * packet and the CRC. Read caps only when the declared length reaches
 * sizeof(struct sdl_ipc_sync).
 *
 * The firmware side of this wire format lives in
 * arvr/firmware/wearables/libs/sdl/sdl/sdl_common.h and must agree.
 */
#define SDL_IPC_SYNC_CAP_RBP	0x0001U /* remote can receive an RBP stream */

static inline void sdl_ipc_from_sync(const struct sdl_ipc_sync *sync,
				     u8 *version_major,
				     u8 *version_minor,
				     u16 *version_rev,
				     u16 *size,
				     u16 *caps)
{
	u32 version = le32_to_cpu(sync->version);

	*version_major = (version >> 24) & 0xFF;
	*version_minor = (version >> 16) & 0xFF;
	*version_rev = version & 0xFFFF;

	*size = le16_to_cpu(sync->size);
	*caps = le16_to_cpu(sync->caps);
}

static inline void sdl_ipc_make_sync(struct sdl_ipc_sync *sync,
				     u8 version_major,
				     u8 version_minor,
				     u16 version_rev,
				     u16 size,
				     u16 caps)
{
	u32 version = 0;

	version |= version_major << 24;
	version |= version_minor << 16;
	version |= version_rev;

	sync->version = cpu_to_le32(version);
	sync->size = cpu_to_le16(size);
	/*
	 * Written every time. The tx buffers are reused packet to packet, so a
	 * field left alone here carries whatever the last packet put at this
	 * offset -- and the header length already declares these bytes, which
	 * puts that stale content under the CRC and makes it look deliberate.
	 */
	sync->caps = cpu_to_le16(caps);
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
	struct wakeup_source *activity_ws;
	struct wakeup_source *wake_ws;
	struct sdl_ipc_wake_state wake;

	char msg[PAGE_SIZE]; // for sysfs node content

	unsigned int cop_boot_count;
	struct kobj_attribute cop_status_attr;
	struct kobj_attribute desync_attr;
	struct kobj_attribute rbp_attr;
	struct bin_attribute rbp_data_attr;
	struct kobj_attribute rbp_offset_attr;
	/* Serialize RBP control, data, and offset sysfs writes. */
	struct mutex rbp_sysfs_lock;
#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
	struct kobj_attribute rbp_stats_attr;
	struct kobj_attribute sdl_pkt_stats_attr;
#endif /* CONFIG_SDL_IPC_PKT_STATS */
	struct kobject *status_in_kobject;
	struct gpio_desc *gpio_cop_status_in;
	/* irq number associated with gpio_cop_status_in */
	int irq_cop_status_in;
	/* true once irq_cop_status_in is armed as a wakeup source */
	bool cop_status_irq_wake_enabled;
  struct gpio_desc* gpio_soc_status_out_cop;
  struct kobj_attribute sdl_session_info_attr;
	struct kobj_attribute sdl_wake_stats_attr;
	bool sdl_wake_stats_sysfs_created;
};

/* reference counted wrapper of of kernel's pm_stay_awake()/pm_relax() */
void sdl_ipc_pm_stay_awake(struct sdl_ipc_instance *sdl);
void sdl_ipc_pm_relax(struct sdl_ipc_instance *sdl);

#endif
