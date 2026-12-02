// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024, Meta Platforms, Inc. All rights reserved.
 */

#include "sdl_ipc.h"

#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/spi/spi.h>
#include <linux/suspend.h>
#include <linux/of_gpio.h>
#include <linux/delay.h>

#define SET_AP_AWAKE_MODE 1 // On active low pin, this will set the pin low
#define SET_AP_SLEEP_MODE 0 // On active low pin, this will set the pin high

/* Disabled by default */
int sdl_ipc_poll_max_poll = -1;
module_param(sdl_ipc_poll_max_poll, int, 0644);
MODULE_PARM_DESC(sdl_ipc_poll_max_poll,
	"Number of pollings prior to enabling ready_in irq. Set -1 to disable the polling");

int sdl_ipc_poll_wait_interval_us = 1000;
module_param(sdl_ipc_poll_wait_interval_us, int, 0644);
MODULE_PARM_DESC(sdl_ipc_poll_wait_interval_us, "Polling wait duration in usecs.");

/*
 * Debug only: report at least this many ms in ms_in_desync, so the userspace
 * wedge/restart policy can be exercised without a wedged remote. Reporting a
 * floor rather than driving the state machine keeps a healthy link undisturbed.
 */
unsigned int sdl_ipc_debug_desync_ms;
module_param(sdl_ipc_debug_desync_ms, uint, 0644);
MODULE_PARM_DESC(sdl_ipc_debug_desync_ms,
	"Debug: floor (in ms) reported by the ms_in_desync sysfs node. 0 = report the real value.");

/*
 * RBP pacing. Exposed rather than fixed because the right values depend on how
 * fast the receiver's writer thread drains, which in turn depends on what the
 * frames are being written to. Both at 0 clocks frames back to back.
 */
unsigned int sdl_ipc_rbp_turnaround_us;
module_param(sdl_ipc_rbp_turnaround_us, uint, 0644);
MODULE_PARM_DESC(sdl_ipc_rbp_turnaround_us,
	"RBP: idle gap inserted after every frame, in us. 0 = none.");

unsigned int sdl_ipc_rbp_credit_low = 2;
module_param(sdl_ipc_rbp_credit_low, uint, 0644);
MODULE_PARM_DESC(sdl_ipc_rbp_credit_low,
	"RBP: receiver credit at or below which the controller backs off.");

unsigned int sdl_ipc_rbp_credit_sleep_us = 40000;
module_param(sdl_ipc_rbp_credit_sleep_us, uint, 0644);
MODULE_PARM_DESC(sdl_ipc_rbp_credit_sleep_us,
	"RBP: how long to back off for when credit is low, in us.");

int sdl_ipc_crc_algorithm = CRC16_CCITT;
module_param(sdl_ipc_crc_algorithm, int, 0644);
MODULE_PARM_DESC(sdl_ipc_crc_algorithm,
    "CRC algorithm selection: 0=CRC16_CCITT (default, polynomial 0x1021), "
    "1=CRC16 (polynomial 0x8005), 2=CRC_LEGACY (for legacy MCU compatibility). ");

static ssize_t cop_boot_cnt_sysfs_read(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct sdl_ipc_instance *sdl_instance = container_of(attr, struct sdl_ipc_instance, cop_status_attr);
	return sprintf(buf, "%u\n", sdl_instance->cop_boot_count);
}

static ssize_t ms_in_desync_sysfs_read(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, desync_attr);
	unsigned int ms = READ_ONCE(sdl_instance->datalink.desync_ms);

	if (sdl_ipc_debug_desync_ms > ms)
		ms = sdl_ipc_debug_desync_ms;

	return sprintf(buf, "%u\n", ms);
}

/*
 * Hangs off the same /sys/kernel/<devname>/ directory as cop_boot_count, which
 * setup_cop_status_handler() creates -- so call this after it. That directory is
 * tied to the optional cop-status GPIO; on a board without one there is nowhere
 * to put this attribute, so skip it. The link still works, userspace just has no
 * wedge detection.
 */
static int setup_desync_attr(struct sdl_ipc_instance *sdl_instance)
{
	int ret;

	if (!sdl_instance->status_in_kobject)
		return 0;

	sdl_instance->desync_attr.attr.name = "ms_in_desync";
	sdl_instance->desync_attr.attr.mode = S_IRUGO;
	sdl_instance->desync_attr.show = ms_in_desync_sysfs_read;
	sdl_instance->desync_attr.store = NULL;
	sysfs_attr_init(&sdl_instance->desync_attr.attr);

	ret = sysfs_create_file(sdl_instance->status_in_kobject,
				&sdl_instance->desync_attr.attr);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to create ms_in_desync sysfs file; ret=%d\n",
			__func__, ret);

	return ret;
}

static ssize_t rbp_sysfs_read(struct kobject *kobj,
			      struct kobj_attribute *attr,
			      char *buf)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, rbp_attr);

	return sprintf(buf, "%u\n", sdl_instance->datalink.rbp ? 1 : 0);
}

static ssize_t rbp_sysfs_write(struct kobject *kobj,
			       struct kobj_attribute *attr,
			       const char *buf,
			       size_t count)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, rbp_attr);
	struct sdl_ipc_datalink *dl = &sdl_instance->datalink;
	unsigned int mode;
	int ret;

	/* 0 = release, 1 = stream to flash, 2 = throughput measurement. */
	ret = kstrtouint(buf, 0, &mode);
	if (ret)
		return ret;
	if (mode > 2)
		return -EINVAL;

	mutex_lock(&sdl_instance->rbp_sysfs_lock);
	if (mode) {
		ret = sdl_ipc_datalink_rbp_enter(dl, mode == 2);
	} else {
		int stream_ret = 0;

		/*
		 * Production RBP carries image bytes only. The loader knows the total
		 * size from the SMP open request and returns the bus after the data
		 * frame that reaches it. Drain the asynchronous queue, send a staged
		 * tail as an ordinary frame, then leave locally. SMP reports the final
		 * committed offset and performs read-back verification.
		 *
		 * Bench mode has no SMP size, so it retains END solely as a diagnostic
		 * escape hatch.
		 */
		if (dl->rbp) {
			struct rbp_status last;
			bool have_last = false;

			/*
			 * Everything queued has to reach the wire before the tail,
			 * or the receiver commits out of order.
			 */
			int drain_ret = sdl_ipc_datalink_rbp_drain(dl, &last,
								   &have_last);

			if (drain_ret) {
				dev_warn(&sdl_instance->spi->dev,
					 "%s: drain failed; ret=%d\n",
					 __func__, drain_ret);
				stream_ret = drain_ret;
			} else if (have_last) {
				dl->rbp_committed_off = last.committed_off;
				if (last.err != RBP_ERR_NONE)
					stream_ret = -EIO;
			}

			if (!stream_ret && (dl->rbp_stage_len || dl->rbp_bench)) {
				u16 tail_len = dl->rbp_stage_len;
				u8 flags = dl->rbp_bench ? RBP_FLAG_END : 0;
				int send_ret = sdl_ipc_datalink_rbp_send(dl,
								 dl->rbp_stage,
								 tail_len,
								 dl->rbp_offset,
								 dl->rbp_seq,
								 flags,
								 NULL);

				if (send_ret) {
					dev_warn(&sdl_instance->spi->dev,
						 "%s: tail frame failed; ret=%d\n",
						 __func__, send_ret);
					stream_ret = send_ret;
				} else {
					dl->rbp_offset += tail_len;
					dl->rbp_seq++;
					dl->rbp_stage_len = 0;
				}
			}
		}

		ret = sdl_ipc_datalink_rbp_exit(dl);

		/*
		 * The bus comes back either way -- that part is not conditional
		 * on the stream having worked -- but a caller told the release
		 * succeeded would take it as the image having landed.
		 */
		if (!ret || ret == -EALREADY)
			ret = stream_ret;
	}

	/*
	 * Asking for a state we are already in is not an error from userspace's
	 * point of view -- the bus ends up where the caller wanted it.
	 */
	if (ret && ret != -EALREADY)
		goto out;

	ret = count;
out:
	mutex_unlock(&sdl_instance->rbp_sysfs_lock);
	return ret;
}

/*
 * Where the next RBP frame will claim to start.
 *
 * The SMP prelude runs over SDL first and leaves img_mgmt holding an upload
 * offset; the receiver arms from that offset, so the sender has to agree or the
 * very first frame fails the ordering check. Userspace writes the "off" it got
 * back from the last SMP upload response here before streaming. Reading it back
 * after a failure gives the committed offset to rewind to.
 */
static ssize_t rbp_offset_sysfs_read(struct kobject *kobj,
				     struct kobj_attribute *attr,
				     char *buf)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, rbp_offset_attr);

	return sprintf(buf, "%u\n", sdl_instance->datalink.rbp_offset);
}

static ssize_t rbp_offset_sysfs_write(struct kobject *kobj,
				      struct kobj_attribute *attr,
				      const char *buf,
				      size_t count)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, rbp_offset_attr);
	u32 offset;
	int ret;

	ret = kstrtou32(buf, 0, &offset);
	if (ret)
		return ret;

	mutex_lock(&sdl_instance->rbp_sysfs_lock);
	rt_mutex_lock(&sdl_instance->datalink.lock);
	sdl_instance->datalink.rbp_offset = offset;
	/*
	 * The seek is the caller's statement of where the receiver already is,
	 * taken from the SMP prelude. Until a status word says otherwise, this
	 * is the only confirmed position, so a pass that gets no reply rewinds
	 * to here rather than to a count of what was queued.
	 */
	sdl_instance->datalink.rbp_committed_off = offset;
	/*
	 * Anything half-staged belongs to the old position. Keeping it would
	 * splice bytes from before the seek onto the frame sent after it.
	 */
	sdl_instance->datalink.rbp_stage_len = 0;
	rt_mutex_unlock(&sdl_instance->datalink.lock);
	mutex_unlock(&sdl_instance->rbp_sysfs_lock);

	return count;
}

#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
/*
 * Where the time between frames actually goes. The bus is idle in that window
 * so an analyzer sees nothing; these are the send path's own stages, summed
 * over the stream and reported per frame.
 */
static ssize_t rbp_stats_sysfs_read(struct kobject *kobj,
				    struct kobj_attribute *attr,
				    char *buf)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, rbp_stats_attr);
	struct sdl_ipc_datalink *dl = &sdl_instance->datalink;
	u32 frames = dl->rbp_seq ? dl->rbp_seq : 1;

	return sprintf(buf,
		       "frames        %u\n"
		       "stage_us      %llu total %llu per_frame\n"
		       "copy_us       %llu total %llu per_frame\n"
		       "crc_us        %llu total %llu per_frame\n"
		       "spi_sync_us   %llu total %llu per_frame\n"
		       "wait_wire_us  %llu total %llu per_frame\n"
		       "write_us      %llu total %llu per_frame\n"
		       "unaccounted_us %lld total\n",
		       dl->rbp_seq,
		       dl->rbp_ns_stage / 1000, dl->rbp_ns_stage / 1000 / frames,
		       dl->rbp_ns_copy / 1000, dl->rbp_ns_copy / 1000 / frames,
		       dl->rbp_ns_crc / 1000, dl->rbp_ns_crc / 1000 / frames,
		       dl->rbp_ns_spi / 1000, dl->rbp_ns_spi / 1000 / frames,
		       dl->rbp_ns_wait / 1000, dl->rbp_ns_wait / 1000 / frames,
		       dl->rbp_ns_write / 1000, dl->rbp_ns_write / 1000 / frames,
		       (long long)(dl->rbp_ns_write - dl->rbp_ns_stage -
				   dl->rbp_ns_copy - dl->rbp_ns_crc -
				   dl->rbp_ns_spi - dl->rbp_ns_wait) / 1000);
}
#endif /* CONFIG_SDL_IPC_PKT_STATS */

#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
static int setup_rbp_stats_attr(struct sdl_ipc_instance *sdl_instance)
{
	int ret;

	if (!sdl_instance->status_in_kobject)
		return 0;

	sdl_instance->rbp_stats_attr.attr.name = "rbp_stats";
	sdl_instance->rbp_stats_attr.attr.mode = S_IRUGO;
	sdl_instance->rbp_stats_attr.show = rbp_stats_sysfs_read;
	sdl_instance->rbp_stats_attr.store = NULL;
	sysfs_attr_init(&sdl_instance->rbp_stats_attr.attr);

	ret = sysfs_create_file(sdl_instance->status_in_kobject,
				&sdl_instance->rbp_stats_attr.attr);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to create rbp_stats sysfs file; ret=%d\n",
			__func__, ret);

	return ret;
}
#else
static int setup_rbp_stats_attr(struct sdl_ipc_instance *sdl_instance)
{
	return 0;
}
#endif /* CONFIG_SDL_IPC_PKT_STATS */


#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
/*
 * Per-packet timing for the ordinary SDL path. Writing anything zeroes the
 * counters, so a measurement can be scoped to one known window of traffic.
 *
 * wire_us is what 256 bytes actually cost at the configured bus clock; every
 * other line is time the packet spends off the wire.
 */
static ssize_t sdl_pkt_stats_sysfs_read(struct kobject *kobj,
					struct kobj_attribute *attr,
					char *buf)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, sdl_pkt_stats_attr);
	struct sdl_ipc_datalink *dl = &sdl_instance->datalink;
	u32 pkts = dl->pkt_count ? dl->pkt_count : 1;
	u32 wakes = dl->pkt_wake_count ? dl->pkt_wake_count : 1;
	u32 gpios = dl->pkt_gpio_count ? dl->pkt_gpio_count : 1;
	u32 hs = dl->pkt_handshake_count ? dl->pkt_handshake_count : 1;
	u32 mtu = dl->mtu > 0 ? dl->mtu : dl->local_mtu;
	u32 hz = sdl_instance->spi->max_speed_hz;
	u64 wire_ns = hz ? div_u64((u64)mtu * 8 * NSEC_PER_SEC, hz) : 0;

	return sprintf(buf,
		       "packets        %u\n"
		       "mtu            %u bytes @ %u Hz\n"
		       "wire_us        %llu per_packet\n"
		       "alert_us       %llu total %llu per_packet %llu max\n"
		       "handshake_us   %llu total %llu per_req %llu max (%u reqs)\n"
		       "irq_to_tx_us   %llu total %llu per_packet\n"
		       "spi_us         %llu total %llu per_packet\n"
		       "cb_to_rx_us    %llu total %llu per_packet %llu max\n"
		       "rx_us          %llu total %llu per_packet %llu max\n"
		       "wake_us        %llu total %llu per_wake %llu max (%u wakes)\n"
		       "gpio_us        %llu total %llu per_set (%u sets)\n",
		       dl->pkt_count,
		       mtu, hz,
		       wire_ns / 1000,
		       dl->pkt_ns_alert / 1000, dl->pkt_ns_alert / 1000 / pkts,
		       dl->pkt_ns_alert_max / 1000,
		       dl->pkt_ns_handshake / 1000,
		       dl->pkt_ns_handshake / 1000 / hs, dl->pkt_ns_handshake_max / 1000,
		       dl->pkt_handshake_count,
		       dl->pkt_ns_irq_to_tx / 1000, dl->pkt_ns_irq_to_tx / 1000 / pkts,
		       dl->pkt_ns_spi / 1000, dl->pkt_ns_spi / 1000 / pkts,
		       dl->pkt_ns_cb_to_rx / 1000, dl->pkt_ns_cb_to_rx / 1000 / pkts,
		       dl->pkt_ns_cb_to_rx_max / 1000,
		       dl->pkt_ns_rx / 1000, dl->pkt_ns_rx / 1000 / pkts,
		       dl->pkt_ns_rx_max / 1000,
		       dl->pkt_ns_wake / 1000, dl->pkt_ns_wake / 1000 / wakes,
		       dl->pkt_ns_wake_max / 1000, dl->pkt_wake_count,
		       dl->pkt_ns_gpio / 1000, dl->pkt_ns_gpio / 1000 / gpios,
		       dl->pkt_gpio_count);
}
#endif /* CONFIG_SDL_IPC_PKT_STATS */

#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
static ssize_t sdl_pkt_stats_sysfs_write(struct kobject *kobj,
					 struct kobj_attribute *attr,
					 const char *buf,
					 size_t count)
{
	struct sdl_ipc_instance *sdl_instance =
		container_of(attr, struct sdl_ipc_instance, sdl_pkt_stats_attr);

	sdl_ipc_datalink_stats_reset(&sdl_instance->datalink);

	return count;
}
#endif /* CONFIG_SDL_IPC_PKT_STATS */


#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
/* Same directory and the same board caveat as setup_desync_attr(). */
static int setup_sdl_pkt_stats_attr(struct sdl_ipc_instance *sdl_instance)
{
	int ret;

	if (!sdl_instance->status_in_kobject)
		return 0;

	sdl_instance->sdl_pkt_stats_attr.attr.name = "sdl_pkt_stats";
	sdl_instance->sdl_pkt_stats_attr.attr.mode = S_IRUGO | S_IWUSR;
	sdl_instance->sdl_pkt_stats_attr.show = sdl_pkt_stats_sysfs_read;
	sdl_instance->sdl_pkt_stats_attr.store = sdl_pkt_stats_sysfs_write;
	sysfs_attr_init(&sdl_instance->sdl_pkt_stats_attr.attr);

	ret = sysfs_create_file(sdl_instance->status_in_kobject,
				&sdl_instance->sdl_pkt_stats_attr.attr);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to create sdl_pkt_stats sysfs file; ret=%d\n",
			__func__, ret);

	return ret;
}
#else
static int setup_sdl_pkt_stats_attr(struct sdl_ipc_instance *sdl_instance)
{
	return 0;
}
#endif /* CONFIG_SDL_IPC_PKT_STATS */


/* Same directory and the same board caveat as setup_desync_attr(). */
static int setup_rbp_offset_attr(struct sdl_ipc_instance *sdl_instance)
{
	int ret;

	if (!sdl_instance->status_in_kobject)
		return 0;

	sdl_instance->rbp_offset_attr.attr.name = "rbp_offset";
	sdl_instance->rbp_offset_attr.attr.mode = S_IRUGO | S_IWUSR;
	sdl_instance->rbp_offset_attr.show = rbp_offset_sysfs_read;
	sdl_instance->rbp_offset_attr.store = rbp_offset_sysfs_write;
	sysfs_attr_init(&sdl_instance->rbp_offset_attr.attr);

	ret = sysfs_create_file(sdl_instance->status_in_kobject,
				&sdl_instance->rbp_offset_attr.attr);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to create rbp_offset sysfs file; ret=%d\n",
			__func__, ret);

	return ret;
}

/*
 * Streaming endpoint. Userspace writes the image straight through:
 *
 *	echo 1 > rbp && cat image.bin > rbp_data && echo 0 > rbp
 *
 * The kernel hands us the write in chunks, which we reassemble into fixed
 * RBP_PAYLOAD_SIZE frames -- the receiver's DMA is armed for exactly one frame
 * size, so short frames are only legal at end of stream. A partial tail is held
 * back until the writer closes rather than being clocked out early.
 */
/*
 * Give up on everything still queued after an error.
 *
 * The status that reports a bad frame is already a couple of frames old, so by
 * the time we see it the pipeline holds frames carrying offsets from before the
 * rewind. Left in flight they arrive next, fail the receiver's ordering check,
 * and rewind us to the same place again -- the offset ping-pongs and the stream
 * never advances. Waiting for them here means the caller resumes from
 * committed_off with an empty pipe.
 */
static void rbp_abandon_inflight(struct sdl_ipc_datalink *datalink)
{
	struct rbp_status last;
	bool have_last = false;

	(void)sdl_ipc_datalink_rbp_drain(datalink, &last, &have_last);
	datalink->rbp_stage_len = 0;

	/* Freshest word on where the receiver actually is. */
	if (have_last)
		datalink->rbp_committed_off = last.committed_off;

	/*
	 * Back to the last position the receiver confirmed. Leaving rbp_offset
	 * where the queue counter reached would report those frames as
	 * delivered: a receiver that never armed answers nothing, every pass
	 * would look like progress, and the caller would stream the whole image
	 * into a dark bus and call it a success.
	 */
	datalink->rbp_offset = datalink->rbp_committed_off;
}

static ssize_t rbp_data_write(struct file *filp,
			      struct kobject *kobj,
			      struct bin_attribute *attr,
			      char *buf,
			      loff_t off,
			      size_t count)
{
	struct sdl_ipc_instance *sdl_instance = attr->private;
	struct sdl_ipc_datalink *datalink = &sdl_instance->datalink;
	struct rbp_status status;
#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
	u64 write_t0 = ktime_get_ns();
	u64 stage_t0;
#endif /* CONFIG_SDL_IPC_PKT_STATS */
	size_t done = 0;
	bool status_valid;
	ssize_t ret;

	mutex_lock(&sdl_instance->rbp_sysfs_lock);
	if (atomic_read(&datalink->rbp_aborting)) {
		ret = -ECONNRESET;
		goto out;
	}
	if (!datalink->rbp) {
		ret = -EPERM;
		goto out;
	}

	while (done < count) {
		size_t space = RBP_PAYLOAD_SIZE - datalink->rbp_stage_len;
		size_t chunk = min_t(size_t, space, count - done);

#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
		stage_t0 = ktime_get_ns();
#endif /* CONFIG_SDL_IPC_PKT_STATS */
		memcpy(datalink->rbp_stage + datalink->rbp_stage_len,
		       buf + done, chunk);
#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
		datalink->rbp_ns_stage += ktime_get_ns() - stage_t0;
#endif /* CONFIG_SDL_IPC_PKT_STATS */
		datalink->rbp_stage_len += chunk;
		done += chunk;

		/*
		 * Only a full payload goes out mid-stream: the receiver arms its
		 * DMA for exactly one frame size. A short remainder stays staged
		 * until writing 0 to "rbp" sends it as the terminal data frame.
		 */
		if (datalink->rbp_stage_len < RBP_PAYLOAD_SIZE)
			break;

		ret = sdl_ipc_datalink_rbp_send_async(datalink,
						      datalink->rbp_stage,
						      RBP_PAYLOAD_SIZE,
						      datalink->rbp_offset,
						      datalink->rbp_seq,
						      &status,
						      &status_valid);
		if (ret)
			goto out;

		datalink->rbp_offset += RBP_PAYLOAD_SIZE;
		datalink->rbp_seq++;
		datalink->rbp_stage_len = 0;

		/*
		 * Nothing came back for the first frames of a stream: the slot
		 * they reused had never carried one.
		 */
		if (!status_valid)
			continue;

		if (status.magic != RBP_STATUS_MAGIC) {
			dev_err(&sdl_instance->spi->dev,
				"%s: bad status magic 0x%08x\n",
				__func__, status.magic);
			rbp_abandon_inflight(datalink);
			ret = -EPROTO;
			goto out;
		}

		/* A status that passed the magic check is the receiver talking. */
		datalink->rbp_committed_off = status.committed_off;

		if (status.err != RBP_ERR_NONE) {
			/*
			 * Go-back-N: every status carries an absolute committed
			 * offset, so recovery is just rewinding to it.
			 */
			dev_warn(&sdl_instance->spi->dev,
				 "%s: receiver err=%u credit=%u, rewinding %u -> %u\n",
				 __func__, status.err, status.credit_frames,
				 datalink->rbp_offset, status.committed_off);
			rbp_abandon_inflight(datalink);
			ret = -EIO;
			goto out;
		}

		/*
		 * Pace on the receiver's ring occupancy. The status we just read
		 * describes the frame *before* this one, so reacting at the last
		 * free slot is always a frame too late and the ring has already
		 * overrun. Backing off once it is half full leaves the writer
		 * thread room to be scheduled against a controller that is
		 * otherwise clocking frames back to back.
		 */
		if (status.credit_frames <= sdl_ipc_rbp_credit_low)
			usleep_range(sdl_ipc_rbp_credit_sleep_us,
				     sdl_ipc_rbp_credit_sleep_us * 2);
		else if (sdl_ipc_rbp_turnaround_us)
			/*
			 * Turnaround gap. The receiver re-arms from the
			 * completion callback, and CS deasserting does not mean
			 * that has finished -- clocking the next frame too early
			 * finds the peripheral unarmed and reads back a zeroed
			 * status. A descriptor ring on the peripheral would
			 * remove the re-arm, and with it the need for any gap
			 * here.
			 */
			usleep_range(sdl_ipc_rbp_turnaround_us,
				     sdl_ipc_rbp_turnaround_us * 2);
	}

#if IS_ENABLED(CONFIG_SDL_IPC_PKT_STATS)
	datalink->rbp_ns_write += ktime_get_ns() - write_t0;
#endif /* CONFIG_SDL_IPC_PKT_STATS */

	ret = done ? done : -EAGAIN;
out:
	mutex_unlock(&sdl_instance->rbp_sysfs_lock);
	return ret;
}

static int setup_rbp_data_attr(struct sdl_ipc_instance *sdl_instance)
{
	int ret;

	if (!sdl_instance->status_in_kobject)
		return 0;

	sysfs_bin_attr_init(&sdl_instance->rbp_data_attr);
	sdl_instance->rbp_data_attr.attr.name = "rbp_data";
	sdl_instance->rbp_data_attr.attr.mode = S_IWUSR;
	sdl_instance->rbp_data_attr.size = 0;
	sdl_instance->rbp_data_attr.write = rbp_data_write;
	sdl_instance->rbp_data_attr.private = sdl_instance;

	ret = sysfs_create_bin_file(sdl_instance->status_in_kobject,
				    &sdl_instance->rbp_data_attr);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to create rbp_data sysfs file; ret=%d\n",
			__func__, ret);

	return ret;
}

/* Same directory and the same board caveat as setup_desync_attr(). */
static int setup_rbp_attr(struct sdl_ipc_instance *sdl_instance)
{
	int ret;

	if (!sdl_instance->status_in_kobject)
		return 0;

	sdl_instance->rbp_attr.attr.name = "rbp";
	sdl_instance->rbp_attr.attr.mode = S_IRUGO | S_IWUSR;
	sdl_instance->rbp_attr.show = rbp_sysfs_read;
	sdl_instance->rbp_attr.store = rbp_sysfs_write;
	sysfs_attr_init(&sdl_instance->rbp_attr.attr);

	ret = sysfs_create_file(sdl_instance->status_in_kobject,
				&sdl_instance->rbp_attr.attr);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to create rbp sysfs file; ret=%d\n",
			__func__, ret);

	return ret;
}

static irqreturn_t cop_status_irq_handler(int irq, void *priv)
{
	struct sdl_ipc_instance *sdl_instance = priv;
	sdl_instance->cop_boot_count++;
	/* wake any poll()/select() waiter (e.g. subsys_controller) on resume */
	if (sdl_instance->status_in_kobject)
		sysfs_notify(sdl_instance->status_in_kobject, NULL,
				"cop_boot_count");
	return IRQ_HANDLED;
}

static void free_cop_status_irq(struct sdl_ipc_instance *sdl_instance)
{
	if (WARN_ON(sdl_instance->irq_cop_status_in < 0))
		return;

	if (sdl_instance->cop_status_irq_wake_enabled) {
		disable_irq_wake(sdl_instance->irq_cop_status_in);
		sdl_instance->cop_status_irq_wake_enabled = false;
	}
	free_irq(sdl_instance->irq_cop_status_in, sdl_instance);
	sdl_instance->irq_cop_status_in = -1;
}

static void put_cop_kobject(struct sdl_ipc_instance *sdl_instance)
{
	dev_info(&sdl_instance->spi->dev,
		"%s Cleaning cop status sysfs directory\n", __func__);

	if (WARN_ON(!sdl_instance->status_in_kobject))
		return;

	kobject_put(sdl_instance->status_in_kobject);
	sdl_instance->status_in_kobject = NULL;
}

static int setup_cop_status_handler(struct sdl_ipc_instance *sdl_instance)
{
	int ret = 0;
	int val;

	struct device_node *of_node = sdl_instance->spi->dev.of_node;

	ret = of_property_read_bool(of_node, "cop-status-in-gpios");
	if (!ret) {
		dev_info(&sdl_instance->spi->dev,
				"%s: cop-status-in-gpios not found, disabling feature\n",
                                  __func__);
		return 0;
	}

	sdl_instance->gpio_cop_status_in = devm_gpiod_get(&sdl_instance->spi->dev,
			"cop-status-in", GPIOD_IN);
	if (IS_ERR(sdl_instance->gpio_cop_status_in)) {
		ret = PTR_ERR(sdl_instance->gpio_cop_status_in);
		dev_info(&sdl_instance->spi->dev,
				"%s: failed to get cop-status-in; ret=%d\n",
				__func__, ret);
		return ret;
	}
	sdl_instance->irq_cop_status_in = gpiod_to_irq(sdl_instance->gpio_cop_status_in);
	if (sdl_instance->irq_cop_status_in < 0) {
		ret = sdl_instance->irq_cop_status_in;
		dev_err(&sdl_instance->spi->dev,
				"%s: failed to map cop-status-in to irq; ret=%d\n",
				__func__, ret);
		return ret;
	}

	val = gpiod_get_value(sdl_instance->gpio_cop_status_in);
	sdl_instance->cop_boot_count = val;
	dev_info(&sdl_instance->spi->dev,
				"COP Status Pin is %s\n", val ? "HIGH":"LOW");
	sdl_instance->cop_status_attr.attr.name = "cop_boot_count";
	sdl_instance->cop_status_attr.attr.mode = S_IRUGO;
	sdl_instance->cop_status_attr.show = cop_boot_cnt_sysfs_read;
	sdl_instance->cop_status_attr.store = NULL;
	// Create the kobject under /sys/kernel/cop
	sdl_instance->status_in_kobject = kobject_create_and_add(dev_name(&sdl_instance->spi->dev), kernel_kobj);
	if (!sdl_instance->status_in_kobject) {
		dev_err(&sdl_instance->spi->dev,
				"%s Failed to create cop sysfs directory\n",
				__func__);
		ret = -ENOMEM;
		goto err;
	}

	// Create the sysfs entry 'cop_boot_count' under /sys/kernel/cop
	sysfs_attr_init(&sdl_instance->cop_status_attr.attr);
	ret = sysfs_create_file(sdl_instance->status_in_kobject, &sdl_instance->cop_status_attr.attr);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
				"%s Failed to create cop status sysfs file\n",
				__func__);
		goto err;
	}
	// Request the interrupt
	ret = request_threaded_irq(sdl_instance->irq_cop_status_in,
			NULL,
			cop_status_irq_handler,
			IRQF_TRIGGER_RISING | IRQF_ONESHOT,
			dev_name(&sdl_instance->spi->dev),
			sdl_instance);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
				"%s: failed to request irq; ret=%d\n",
				__func__, ret);
		goto err;
	}

	/*
	 * A COP/Alif crash toggles cop-status-in while the AP may be suspended;
	 * arm it as a wakeup source so the edge pulls us out of deep sleep and
	 * the count/notify is not lost (mirrors request-rdy-in).
	 */
	ret = enable_irq_wake(sdl_instance->irq_cop_status_in);
	if (ret) {
		dev_err(&sdl_instance->spi->dev,
				"%s: failed to enable_irq_wake; ret=%d\n",
				__func__, ret);
		goto err;
	}
	sdl_instance->cop_status_irq_wake_enabled = true;

  // Set gpio_soc_status_out_cop to fetch soc-status-out-cop gpio from dtsi
  ret = of_property_read_bool(of_node, "soc-status-out-cop-gpios");
  if(!ret) {
    dev_info(&sdl_instance->spi->dev,
        "%s: soc-status-out-cop-gpios not found, disabling feature\n",
                                  __func__);
    return 0;
  }

  sdl_instance->gpio_soc_status_out_cop = devm_gpiod_get(&sdl_instance->spi->dev, "soc-status-out-cop", GPIOD_OUT_LOW);
  if(IS_ERR(sdl_instance->gpio_soc_status_out_cop)) {
    ret = PTR_ERR(sdl_instance->gpio_soc_status_out_cop);
    dev_info(&sdl_instance->spi->dev,
        "%s: failed to get soc-status-out-cop; ret=%d\n",
        __func__, ret);
  } else {
    gpiod_set_value(sdl_instance->gpio_soc_status_out_cop, SET_AP_AWAKE_MODE);
  }

  return 0;
 err:
	free_cop_status_irq(sdl_instance);
	put_cop_kobject(sdl_instance);
	return ret;
}

static int sdl_ipc_probe(struct spi_device *spi)
{
	struct sdl_ipc_instance *sdl_instance;
	struct device_node *of_node;
	const char *devname = NULL;
	char *activity_ws_name;
	char *wake_ws_name;
	int ret;

	dev_dbg(&spi->dev, "%s\n", __func__);

	/* allocate our driver priv data */
	sdl_instance = devm_kzalloc(&spi->dev, sizeof(*sdl_instance),
				    GFP_KERNEL);
	if (!sdl_instance) {
		dev_err(&spi->dev, "%s: failed to allocate sdl_instance\n",
			__func__);
		return -ENOMEM;
	}
	sdl_instance->spi = spi;
	spi_set_drvdata(spi, sdl_instance);
	mutex_init(&sdl_instance->rbp_sysfs_lock);

	of_node = sdl_instance->spi->dev.of_node;
	if (!of_node) {
		dev_err(&spi->dev, "%s: !of_node\n", __func__);
		return -EINVAL;
	}

	if (!of_property_read_string(of_node, "devname", &devname)) {
		dev_dbg(&spi->dev, "%s: using devname=\"%s\"\n",
			__func__, devname);
		ret = dev_set_name(&spi->dev, "%s", devname);
		if (ret) {
			dev_err(&spi->dev,
				"%s: failed to set devname; ret=%d\n",
				__func__, ret);
			return ret;
		}
	}

	spin_lock_init(&sdl_instance->pm_ws_lock);
	sdl_ipc_wake_init(sdl_instance);
	/*
	 * Keep ordinary SDL work separate from a request-ready interrupt that
	 * wakes the AP. This makes kernel wakeup-source reports distinguish a
	 * suspend collision from a physical SDL wake.
	 */
	activity_ws_name = devm_kasprintf(&spi->dev, GFP_KERNEL, "%s_activity",
					 dev_name(&spi->dev));
	wake_ws_name = devm_kasprintf(&spi->dev, GFP_KERNEL, "%s_wake",
				     dev_name(&spi->dev));
	if (!activity_ws_name || !wake_ws_name)
		return -ENOMEM;

	sdl_instance->activity_ws = wakeup_source_register(NULL,
							activity_ws_name);
	if (!sdl_instance->activity_ws) {
		dev_err(&spi->dev,
			"%s: failed to register activity wakeup source\n",
			__func__);
		return -EEXIST;
	}

	sdl_instance->wake_ws = wakeup_source_register(NULL, wake_ws_name);
	if (!sdl_instance->wake_ws) {
		dev_err(&spi->dev,
			"%s: failed to register physical wakeup source\n",
			__func__);
		wakeup_source_unregister(sdl_instance->activity_ws);
		return -EEXIST;
	}

	/* initialize our datalink layer */
	ret = sdl_ipc_datalink_init(sdl_instance, &sdl_instance->datalink);
	if (ret) {
		dev_err(&spi->dev, "%s: failed datalink init; ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}

	ret = setup_cop_status_handler(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to init cop status irq; ret=%d\n",
			__func__, ret);
	}

	/*
	 * Not fatal: losing the desync counter costs userspace its wedge
	 * detection, but the link itself still works.
	 */
	ret = setup_desync_attr(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to export ms_in_desync; ret=%d\n",
			__func__, ret);
	}

	/* Not fatal either: without it the bus simply never goes to RBP. */
	ret = setup_rbp_attr(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to export rbp; ret=%d\n",
			__func__, ret);
	}

	ret = setup_rbp_data_attr(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to export rbp_data; ret=%d\n",
			__func__, ret);
	}

	ret = setup_rbp_stats_attr(sdl_instance);
	if (ret)
		dev_err(&sdl_instance->spi->dev,
			"%s: failed to export rbp_stats; ret=%d\n",
			__func__, ret);

	ret = setup_rbp_offset_attr(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to export rbp_offset; ret=%d\n",
			__func__, ret);
	}

	ret = setup_sdl_pkt_stats_attr(sdl_instance);
	if (ret)
		dev_err(&spi->dev,
			"%s: failed to export sdl_pkt_stats; ret=%d\n",
			__func__, ret);

	/* determine how many sessions we will be supporting */
	ret = sdl_ipc_session_get_count_from_of(sdl_instance,
						&sdl_instance->num_sessions);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed to determine session count; ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}
	if (sdl_instance->num_sessions == 0 ||
	    sdl_instance->num_sessions > SDL_IPC_SESSION_MAX_COUNT) {
		dev_err(&spi->dev,
			"%s: unsupported session count=%u\n",
			__func__, sdl_instance->num_sessions);
		ret = -EINVAL;
		goto err_wakeup;
	}

	/* allocate sufficient space for our sessions */
	sdl_instance->sessions = devm_kzalloc(&spi->dev,
					      sizeof(struct sdl_ipc_session) * sdl_instance->num_sessions,
					      GFP_KERNEL);
	if (!sdl_instance->sessions) {
		dev_err(&spi->dev,
			"%s: failed to allocate sessions array\n",
			__func__);
		ret = -ENOMEM;
		goto err_wakeup;
	}

	/* now initialize our sessions */
	ret = sdl_ipc_session_init(sdl_instance);
	if (ret) {
		dev_err(&spi->dev,
			"%s: failed session init; ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}

	/* initialize our transport layer */
	ret = sdl_ipc_transport_init(sdl_instance, &sdl_instance->transport);
	if (ret) {
		dev_err(&spi->dev, "%s: failed transport init; ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}

	/* as part of our init, we may have altered the spi device config */
	ret = spi_setup(spi);
	if (ret) {
		dev_err(&spi->dev, "%s: failed spi_setup(); ret=%d\n",
			__func__, ret);
		goto err_wakeup;
	}

	ret = sdl_ipc_wake_sysfs_init(sdl_instance);
	if (ret)
		goto err;

	/* now let's kick things off */
	ret = sdl_ipc_datalink_run(&sdl_instance->datalink);
	if (ret) {
		dev_err(&spi->dev, "%s: failed datalink run; ret=%d\n",
			__func__, ret);
		goto err;
	}

	return 0;

err:
	if (sdl_ipc_transport_cleanup(&sdl_instance->transport))
		dev_warn(&spi->dev, "%s: transport cleanup failed\n", __func__);
err_wakeup:
	sdl_ipc_wake_cleanup(sdl_instance);
	wakeup_source_unregister(sdl_instance->wake_ws);
	wakeup_source_unregister(sdl_instance->activity_ws);
	free_cop_status_irq(sdl_instance);
	put_cop_kobject(sdl_instance);
	return ret;
}

static void sdl_ipc_remove(struct spi_device *spi)
{
	struct sdl_ipc_instance *sdl_instance = spi_get_drvdata(spi);

	dev_info(&sdl_instance->spi->dev, "%s\n", __func__);

	free_cop_status_irq(sdl_instance);

	if (sdl_ipc_datalink_remove(&sdl_instance->datalink))
		dev_warn(&spi->dev, "%s: datalink remove failed\n", __func__);

	if (sdl_ipc_transport_cleanup(&sdl_instance->transport))
		dev_warn(&spi->dev, "%s: transport cleanup failed\n", __func__);

	sdl_ipc_wake_sysfs_remove(sdl_instance);

	if (sdl_ipc_session_cleanup(sdl_instance))
		dev_warn(&spi->dev, "%s: sessions cleanup failed\n", __func__);

	/* must be called after sdl_ipc_session_cleanup() */
	put_cop_kobject(sdl_instance);

	sdl_ipc_wake_cleanup(sdl_instance);
	wakeup_source_unregister(sdl_instance->wake_ws);
	wakeup_source_unregister(sdl_instance->activity_ws);
}

static void sdl_ipc_shutdown(struct spi_device *spi)
{
	struct sdl_ipc_instance *sdl_instance = spi_get_drvdata(spi);

	dev_info(&sdl_instance->spi->dev, "%s\n", __func__);
	sdl_ipc_remove(spi);
}

static int sdl_ipc_pm_prepare(struct device *dev)
{
	dev_dbg(dev, "%s\n", __func__);
	return 0;
}

static void sdl_ipc_pm_complete(struct device *dev)
{
	dev_dbg(dev, "%s\n", __func__);
}

static int sdl_ipc_pm_suspend(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct sdl_ipc_instance *sdl_instance = spi_get_drvdata(spi);
	int ret;

	dev_info(dev, "%s\n", __func__);

	ret = sdl_ipc_datalink_suspend(&sdl_instance->datalink);
	if (ret) {
		dev_err(dev,
			"%s: failed datalink suspend; ret=%d\n",
			__func__, ret);
		return ret;
	}

	ret = sdl_ipc_transport_suspend(&sdl_instance->transport);
	if (ret) {
		dev_err(dev,
			"%s: failed transport suspend; ret=%d\n",
			__func__, ret);
		return ret;
	}

  gpiod_set_value(sdl_instance->gpio_soc_status_out_cop, SET_AP_SLEEP_MODE);
	sdl_ipc_wake_suspend_complete(sdl_instance);
	return 0;
}

static int sdl_ipc_pm_resume(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct sdl_ipc_instance *sdl_instance = spi_get_drvdata(spi);
	int ret;

	dev_info(dev, "%s\n", __func__);

  gpiod_set_value(sdl_instance->gpio_soc_status_out_cop, SET_AP_AWAKE_MODE);

	ret = sdl_ipc_datalink_resume(&sdl_instance->datalink);
	if (ret) {
		dev_err(dev,
			"%s: failed datalink resume; ret=%d\n",
			__func__, ret);
		return ret;
	}

	ret = sdl_ipc_transport_resume(&sdl_instance->transport);
	if (ret) {
		dev_err(dev,
			"%s: failed transport resume; ret=%d\n",
			__func__, ret);
		return ret;
	}

	return 0;
}

#define SDL_PM_WS_REFCOUNT_WARN_THRESH	20
void sdl_ipc_pm_stay_awake(struct sdl_ipc_instance *sdl)
{
	struct device *dev = &sdl->spi->dev;
	unsigned long flags;

	spin_lock_irqsave(&sdl->pm_ws_lock, flags);

	if (unlikely(sdl->pm_ws_refcount < 0)) {
		dev_err(dev, "%s: invalid refcount=%d\n",
			__func__, sdl->pm_ws_refcount);
		sdl->pm_ws_refcount = 0;
	}

	if (sdl->pm_ws_refcount == 0)
		__pm_stay_awake(sdl->activity_ws);

	++sdl->pm_ws_refcount;

	/* detect mismatched stay_awake()/relax() usage */
	if (unlikely(sdl->pm_ws_refcount >= SDL_PM_WS_REFCOUNT_WARN_THRESH))
		dev_warn_ratelimited(dev,
				     "%s: likely mismatched WS usage refcount=%d\n",
				     __func__, sdl->pm_ws_refcount);

	spin_unlock_irqrestore(&sdl->pm_ws_lock, flags);
}

void sdl_ipc_pm_relax(struct sdl_ipc_instance *sdl)
{
	struct device *dev = &sdl->spi->dev;
	unsigned long flags;

	spin_lock_irqsave(&sdl->pm_ws_lock, flags);
	if (unlikely(sdl->pm_ws_refcount < 0)) {
		dev_err(dev, "%s: invalid refcount=%d\n",
			__func__, sdl->pm_ws_refcount);
		sdl->pm_ws_refcount = 0;
	}

	if (sdl->pm_ws_refcount == 1)
		__pm_relax(sdl->activity_ws);

	/* detect mismatched stay_awake()/relax() usage */
	if (unlikely(sdl->pm_ws_refcount == 0))
		dev_warn(dev, "%s: called relax with refcount=0\n",
			 __func__);
	else
		--sdl->pm_ws_refcount;

	spin_unlock_irqrestore(&sdl->pm_ws_lock, flags);
}

static const struct of_device_id sdl_ipc_of_match[] = {
	{ .compatible = "meta,sdl-ipc", },
	{ }
};
MODULE_DEVICE_TABLE(of, sdl_ipc_of_match);

static const struct spi_device_id sdl_ipc_id_table[] = {
	{ .name = "sdl-ipc", },
	{},
};
MODULE_DEVICE_TABLE(spi, sdl_ipc_id_table);

static const struct dev_pm_ops sdl_ipc_pm = {
	.prepare = sdl_ipc_pm_prepare,
	.complete = sdl_ipc_pm_complete,
	.suspend = sdl_ipc_pm_suspend,
	.resume = sdl_ipc_pm_resume,
};

static struct spi_driver sdl_ipc_spi_driver = {
	.driver = {
		.name = "sdl_ipc",
		.of_match_table = sdl_ipc_of_match,
		.pm = &sdl_ipc_pm,
	},
	.id_table = sdl_ipc_id_table,
	.probe = sdl_ipc_probe,
	.remove = sdl_ipc_remove,
	.shutdown = sdl_ipc_shutdown,
};

module_spi_driver(sdl_ipc_spi_driver);
MODULE_SOFTDEP("pre: rpmsg_ctrl");
MODULE_DESCRIPTION("SPI DataLink IPC driver");
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Daniel J. Ogorchock");
