// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * NVT touch health watchdog.
 *
 * Field reports of "touch stopped responding" (e.g. T300434764) arrive with
 * a bugreport in which the framework saw no MotionEvents for tens of seconds
 * while the display was on, and dmesg contains nothing from this driver,
 * because most drop paths in nvt_ts_work_func() log via pr_debug. This
 * watchdog periodically emits one dmesg line with per-path IRQ/frame counters
 * and driver state so the bugreport shows where the taps were lost.
 *
 * It only runs while the panel is ON or in LP. The work is deferrable (does
 * not wake an idle CPU) and queued on a freezable workqueue (never runs
 * during system suspend).
 *
 * Printed lines are also kept in a private ring readable via /proc/nvt_health.
 * The shared dmesg buffer wraps in ~15-30 min on Solvang, and its timestamps
 * stop during suspend; the ring keeps wall-clock and boottime per line so it
 * can be aligned with logcat directly.
 */

#include <linux/gpio.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/time.h>
#include <linux/timekeeping.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include "nt383xx.h"

static unsigned int health_period_ms = 5000;
module_param(health_period_ms, uint, 0644);
MODULE_PARM_DESC(health_period_ms, "Touch health log period in ms, 0 disables");

static bool health_verbose;
module_param(health_verbose, bool, 0644);
MODULE_PARM_DESC(health_verbose, "Print every health field instead of the compact touch/idle line");

unsigned int nvt_lock_long_us = 8000;
module_param_named(lock_long_us, nvt_lock_long_us, uint, 0644);
MODULE_PARM_DESC(lock_long_us,
		 "ts->lock holds and IRQ-thread lock waits at or above this many us are counted as long (default: one 120 Hz frame)");

/*
 * Idle panels still log at least this often so the absence of lines is
 * meaningful. Time-based rather than a tick count: the work is deferrable,
 * so on an idle CPU ticks slip well past health_period_ms.
 */
#define NVT_HEALTH_HEARTBEAT_MS		30000
/* Persisting anomalies are repeated this often rather than every tick. */
#define NVT_HEALTH_ANOM_REPEAT_MS	30000
/* Transient states (offload handback, palm) need this many ticks to flag. */
#define NVT_HEALTH_STICKY_TICKS		2
/* Fewer IRQs than this with zero frames can be legitimate extern events. */
#define NVT_HEALTH_DROP_MIN_IRQS	3
/*
 * Binary records (~120 B) formatted on read: 640 entries is ~75 KB and holds
 * ~53 min of continuous touch activity at one line per 5 s, hours otherwise.
 */
#define NVT_HEALTH_RING_LEN		640
#define NVT_HEALTH_LINE_LEN		640
#define NVT_HEALTH_PROC_NAME		"nvt_health"
/* 2020-01-01: anything earlier means the wall clock was not set yet. */
#define NVT_HEALTH_WALLCLOCK_VALID_SEC	1577836800LL

/* TDDI monitor registers, per Novatek. */
#define NVT_TDDI_FW_STATE_ADDR		0x20060
#define NVT_TDDI_FW_STATUS_ADDR		0x2000C
#define NVT_TDDI_DISP_STATUS_ADDR	0x3F061

/* FW status bytes at 0x2000C/0x2000D, per Novatek "NT38360 FW Status Intro". */
#define NVT_FWS_OBJECT_ON	0xF8
#define NVT_FWS_OBJECT_OFF	0x00
#define NVT_FWS_FINGER		BIT(0)
#define NVT_FWS_PALM		BIT(1)
#define NVT_FWS_GLOVE		BIT(2)
#define NVT_FWS_HOPPING		BIT(3)
#define NVT_FWS_RESERVED	0xF0

/* Per-window counts are saturated to u16; a 5 s window sees < 1000 IRQs. */
struct nvt_health_rec {
	s64 real_sec;
	u64 boot_ns;
	u32 real_ms;
	u32 last_irq_ms;
	u32 last_frm_ms;
	u16 anom;
	u16 irq, frames, finger_frames, downs;
	u16 drop_not_owned, i2c_err, drop_nfc, drop_fw_recovery;
	u16 drop_lp, lp_wakeup, drop_doze, bad_coord;
	u16 ext_palm_on, ext_palm_off, ext_other, slot_other;
	u16 ev[NVT_HEV_MAX];
	u16 fps_old, fps_new;
	s16 fps;
	u8 ext_other_last_id, ext_other_last_type, slot_other_status_mask;
	u8 tddi_fw_status[2];
	u8 tddi_fw_state, tddi_disp_status;
	u8 panel;
	s8 irq_depth;
	s8 int_asserted;
	s8 touch_offload;
	u8 irq_enabled:1, awake:1, idle_mode:1, doze_mode:1,
	   is_palm:1, nfc_active:1, nfc_post_suppression:1;
	u8 tddi_result;
	/* ts->lock: longest hold and its acquire site, IRQ-thread wait. */
	u32 lock_hold_max_us;
	u32 lock_irq_wait_max_us;
	unsigned long lock_hold_max_ip;
	u16 lock_long_holds, lock_irq_long_waits;
	u32 rst_total, recal_total;
};

/* The driver is single-instance (global ts), so the ring is too. */
static struct {
	struct mutex lock;
	struct nvt_health_rec *rec;
	u32 head;
	u32 count;
	u64 total;
	struct proc_dir_entry *proc;
} nvt_health_ring = {
	.lock = __MUTEX_INITIALIZER(nvt_health_ring.lock),
};

enum {
	NVT_ANOM_NOT_AWAKE		= BIT(0),
	NVT_ANOM_IRQ_OFF		= BIT(1),
	NVT_ANOM_OFFLOADED		= BIT(2),
	NVT_ANOM_IDLE_AT_FULL_FPS	= BIT(3),
	NVT_ANOM_IRQ_NO_FRAMES		= BIT(4),
	NVT_ANOM_INT_STUCK		= BIT(5),
	NVT_ANOM_PALM_LATCHED		= BIT(6),
	NVT_ANOM_LOCK_BUSY		= BIT(7),
	NVT_ANOM_IRQ_DEPTH		= BIT(8),
	NVT_ANOM_UNHANDLED_EVENT	= BIT(9),
	NVT_ANOM_FW_NOT_RUNNING		= BIT(10),
	NVT_ANOM_TDDI_READ_FAIL		= BIT(11),
	NVT_ANOM_IRQ_MISSED		= BIT(12),
};

enum nvt_tddi_result {
	NVT_TDDI_NOT_READ = 0,
	NVT_TDDI_OK,
	NVT_TDDI_FAILED,
};

static const char *const tddi_result_str[] = {
	[NVT_TDDI_NOT_READ] = "-",
	[NVT_TDDI_OK] = "ok",
	[NVT_TDDI_FAILED] = "err",
};

static const char *const panel_state_str[] = {
	[NVT_HEALTH_PANEL_UNKNOWN] = "UNK",
	[NVT_HEALTH_PANEL_ON] = "ON",
	[NVT_HEALTH_PANEL_LP] = "LP",
	[NVT_HEALTH_PANEL_OFF] = "OFF",
};

struct nvt_health_snapshot {
	struct nvt_health_counters cnt;
	u32 ev[NVT_HEV_MAX];
	u32 rst_total, recal_total;
	u32 last_fps_change;
	u32 irq;
	bool irq_enabled;
	int irq_depth;
	bool awake;
	bool idle_mode;
	bool doze_mode;
	int touch_offload;
	bool is_palm;
	bool nfc_post_suppression;
	struct nvt_lock_stats lk;
};

struct nvt_tddi_regs {
	u8 fw_status[2];
	u8 fw_state;
	u8 disp_status;
};

static unsigned int ms_since(unsigned long then)
{
	if (!then)
		return UINT_MAX;
	return jiffies_to_msecs(jiffies - then);
}

/*
 * The NT383xx drives INT low while a frame is pending and the line idles
 * high on its pull-up (verified on Solvang: gpio40 "in high ... pull up").
 * INT_TRIGGER_TYPE is rising-edge, so the IRQ fires on release; a line held
 * low therefore never produces the next IRQ.
 */
static int nvt_health_int_asserted(struct nvt_ts_data *ts_data)
{
	if (!gpio_is_valid(ts_data->irq_gpio))
		return -1;
	return !gpio_get_value(ts_data->irq_gpio);
}

static int nvt_health_read_reg(struct nvt_ts_data *ts_data, u32 addr,
			       u8 *val, u16 len)
{
	u8 buf[3] = {0};
	int ret;

	if (WARN_ON_ONCE(len > sizeof(buf) - 1))
		return -EINVAL;
	ret = nvt_set_page(I2C_FW_Address, addr);
	if (ret < 0)
		return ret;
	buf[0] = addr & 0xFF;
	ret = CTP_I2C_READ(ts_data->client, I2C_FW_Address, buf, len + 1);
	if (ret < 0)
		return ret;
	memcpy(val, &buf[1], len);
	return 0;
}

/*
 * Caller holds ts->lock. nvt_ts_work_func() reads point data at offset 0 of
 * the current xdata page, so the event buffer page is restored before the
 * lock is dropped, even if a read failed. If the restore itself fails,
 * event_page_stale makes the IRQ handler reselect the page before its read.
 */
static enum nvt_tddi_result
nvt_health_read_tddi_locked(struct nvt_ts_data *ts_data,
			    struct nvt_tddi_regs *r)
{
	int ret, restore;

	/* Asleep (gesture/deep sleep), MCU-owned, or I2C adapter not resumed. */
	if (!ts_data->bTouchIsAwake ||
	    ts_data->touch_offload != NVT_TOUCH_OFFLOAD_DISABLED ||
	    READ_ONCE(ts_data->dev_pm_suspended))
		return NVT_TDDI_NOT_READ;

	ret = nvt_health_read_reg(ts_data, NVT_TDDI_FW_STATE_ADDR,
				  &r->fw_state, 1);
	if (!ret)
		ret = nvt_health_read_reg(ts_data, NVT_TDDI_FW_STATUS_ADDR,
					  r->fw_status, 2);
	if (!ret)
		ret = nvt_health_read_reg(ts_data, NVT_TDDI_DISP_STATUS_ADDR,
					  &r->disp_status, 1);
	restore = nvt_set_page(I2C_FW_Address, ts_data->mmap->EVENT_BUF_ADDR);
	ts_data->event_page_stale = restore < 0;
	return (ret || restore < 0) ? NVT_TDDI_FAILED : NVT_TDDI_OK;
}

static u16 sat16(u32 v)
{
	return v > U16_MAX ? U16_MAX : v;
}

static bool nvt_health_any(const u16 *v, int n)
{
	while (n--)
		if (v[n])
			return true;
	return false;
}

/*
 * Only 0x00/0xF8 are defined for the object byte and bits 4-7 are reserved.
 * Right after a controller reset the registers read ff:0f, which is not a
 * status report and must not be decoded or compared.
 */
static bool nvt_fws_plausible(const u8 *fws)
{
	return (fws[0] == NVT_FWS_OBJECT_ON || fws[0] == NVT_FWS_OBJECT_OFF) &&
	       !(fws[1] & NVT_FWS_RESERVED);
}

static size_t nvt_fws_format(char *buf, size_t len, const u8 *fws)
{
	if (!nvt_fws_plausible(fws))
		return scnprintf(buf, len, "fw=%02x:%02x", fws[0], fws[1]);
	return scnprintf(buf, len, "obj=%d fing=%d palm=%d glove=%d hop=%d",
			 fws[0] == NVT_FWS_OBJECT_ON,
			 !!(fws[1] & NVT_FWS_FINGER), !!(fws[1] & NVT_FWS_PALM),
			 !!(fws[1] & NVT_FWS_GLOVE),
			 !!(fws[1] & NVT_FWS_HOPPING));
}

static void nvt_health_format_full(const struct nvt_health_rec *r, char *buf,
				   size_t len)
{
	scnprintf(buf, len,
		  "nvt_health: p=%s fps=%d irq=%u frm=%u fing=%u dn=%u "
		  "drop[own=%u i2c=%u nfc=%u fwr=%u lp=%u lpw=%u doze=%u coord=%u] "
		  "ext[palm=%u/%u other=%u last=%02x:%02x] slot_other=%u sts=0x%02x "
		  "ev[res=%u/%u sus=%u irq=+%u/-%u mcu=%u/%u fps=%u(%u->%u)] "
		  "tot[rst=%u recal=%u] "
		  "st[irq_en=%d depth=%d awake=%d idle=%d doze=%d off=%d palm=%d "
		  "nfc=%d/%d int=%d] tddi[%s st=0x%02x fw=%02x:%02x disp=0x%02x] "
		  "lock[max=%uus@%ps long=%u irqw=%uus/%u] "
		  "last_irq=%ums last_frm=%ums anom=0x%x",
		  panel_state_str[r->panel], r->fps, r->irq, r->frames,
		  r->finger_frames, r->downs, r->drop_not_owned, r->i2c_err,
		  r->drop_nfc, r->drop_fw_recovery, r->drop_lp, r->lp_wakeup,
		  r->drop_doze, r->bad_coord, r->ext_palm_on, r->ext_palm_off,
		  r->ext_other, r->ext_other_last_id, r->ext_other_last_type,
		  r->slot_other, r->slot_other_status_mask,
		  r->ev[NVT_HEV_RESUME_OK], r->ev[NVT_HEV_RESUME_FAIL],
		  r->ev[NVT_HEV_SUSPEND], r->ev[NVT_HEV_IRQ_ON],
		  r->ev[NVT_HEV_IRQ_OFF], r->ev[NVT_HEV_MCU_HANDOFF],
		  r->ev[NVT_HEV_MCU_HANDBACK], r->ev[NVT_HEV_FPS_CHANGE],
		  r->fps_old, r->fps_new, r->rst_total, r->recal_total,
		  r->irq_enabled, r->irq_depth, r->awake, r->idle_mode,
		  r->doze_mode, r->touch_offload, r->is_palm,
		  r->nfc_active, r->nfc_post_suppression, r->int_asserted,
		  tddi_result_str[r->tddi_result], r->tddi_fw_state,
		  r->tddi_fw_status[0],
		  r->tddi_fw_status[1], r->tddi_disp_status,
		  r->lock_hold_max_us, (void *)r->lock_hold_max_ip,
		  r->lock_long_holds, r->lock_irq_wait_max_us,
		  r->lock_irq_long_waits, r->last_irq_ms,
		  r->last_frm_ms, r->anom);
}

/*
 * A window with touch IRQs prints every field except the TDDI registers,
 * which are only read in quiet windows. A quiet window prints driver and
 * controller state; a group absent from that line was all zero.
 */
static void nvt_health_format_compact(const struct nvt_health_rec *r,
				      char *buf, size_t len)
{
	size_t n;

	n = scnprintf(buf, len, "nvt_health: p=%s fps=%d",
		      panel_state_str[r->panel], r->fps);

	if (r->irq)
		n += scnprintf(buf + n, len - n,
			       " touch irq=%u frm=%u fing=%u dn=%u"
			       " drop[own=%u i2c=%u nfc=%u fwr=%u lp=%u lpw=%u doze=%u coord=%u]"
			       " ext[palm=%u/%u other=%u last=%02x:%02x]"
			       " slot_other=%u sts=0x%02x",
			       r->irq, r->frames, r->finger_frames, r->downs,
			       r->drop_not_owned, r->i2c_err, r->drop_nfc,
			       r->drop_fw_recovery, r->drop_lp, r->lp_wakeup,
			       r->drop_doze, r->bad_coord, r->ext_palm_on,
			       r->ext_palm_off, r->ext_other,
			       r->ext_other_last_id, r->ext_other_last_type,
			       r->slot_other, r->slot_other_status_mask);
	else
		n += scnprintf(buf + n, len - n, " idle");

	if (r->irq || nvt_health_any(r->ev, NVT_HEV_MAX))
		n += scnprintf(buf + n, len - n,
			       " ev[res=%u/%u sus=%u irq=+%u/-%u mcu=%u/%u fps=%u(%u->%u)]",
			       r->ev[NVT_HEV_RESUME_OK],
			       r->ev[NVT_HEV_RESUME_FAIL],
			       r->ev[NVT_HEV_SUSPEND], r->ev[NVT_HEV_IRQ_ON],
			       r->ev[NVT_HEV_IRQ_OFF],
			       r->ev[NVT_HEV_MCU_HANDOFF],
			       r->ev[NVT_HEV_MCU_HANDBACK],
			       r->ev[NVT_HEV_FPS_CHANGE],
			       r->fps_old, r->fps_new);

	n += scnprintf(buf + n, len - n, " tot[rst=%u recal=%u]",
		       r->rst_total, r->recal_total);

	n += scnprintf(buf + n, len - n,
		       " st[irq_en=%d depth=%d awake=%d idle=%d doze=%d off=%d palm=%d nfc=%d/%d int=%d]",
		       r->irq_enabled, r->irq_depth, r->awake, r->idle_mode,
		       r->doze_mode, r->touch_offload, r->is_palm,
		       r->nfc_active, r->nfc_post_suppression,
		       r->int_asserted);

	if (!r->irq) {
		if (r->tddi_result == NVT_TDDI_OK) {
			n += scnprintf(buf + n, len - n, " tddi[st=0x%02x ",
				       r->tddi_fw_state);
			n += nvt_fws_format(buf + n, len - n,
					    r->tddi_fw_status);
			n += scnprintf(buf + n, len - n, " disp=0x%02x]",
				       r->tddi_disp_status);
		} else
			n += scnprintf(buf + n, len - n, " tddi[%s]",
				       tddi_result_str[r->tddi_result]);
	}

	/* Absent unless a hold or IRQ-thread wait reached lock_long_us. */
	if (r->lock_long_holds || r->lock_irq_long_waits)
		n += scnprintf(buf + n, len - n,
			       " lock[max=%uus@%ps long=%u irqw=%uus/%u]",
			       r->lock_hold_max_us,
			       (void *)r->lock_hold_max_ip,
			       r->lock_long_holds, r->lock_irq_wait_max_us,
			       r->lock_irq_long_waits);

	scnprintf(buf + n, len - n, " last_irq=%ums last_frm=%ums anom=0x%x",
		  r->last_irq_ms, r->last_frm_ms, r->anom);
}

/* Records are formatted on output, so the param also applies to the ring. */
static void nvt_health_format(const struct nvt_health_rec *r, char *buf,
			      size_t len)
{
	if (READ_ONCE(health_verbose))
		nvt_health_format_full(r, buf, len);
	else
		nvt_health_format_compact(r, buf, len);
}

static void nvt_health_ring_add(const struct nvt_health_rec *rec)
{
	mutex_lock(&nvt_health_ring.lock);
	if (nvt_health_ring.rec) {
		nvt_health_ring.rec[nvt_health_ring.head] = *rec;
		nvt_health_ring.head =
			(nvt_health_ring.head + 1) % NVT_HEALTH_RING_LEN;
		if (nvt_health_ring.count < NVT_HEALTH_RING_LEN)
			nvt_health_ring.count++;
		nvt_health_ring.total++;
	}
	mutex_unlock(&nvt_health_ring.lock);
}

static void nvt_health_seq_time(struct seq_file *m, s64 real_sec,
				u32 real_ms, u64 boot_ns)
{
	struct tm tm;
	u64 boot_s = boot_ns;
	u32 boot_ms = do_div(boot_s, NSEC_PER_SEC) / NSEC_PER_MSEC;

	/* Early-boot entries predate RTC/network time; only boottime is valid. */
	if (real_sec < NVT_HEALTH_WALLCLOCK_VALID_SEC) {
		seq_printf(m, "wallclock-unset         boot=%llu.%03u",
			   boot_s, boot_ms);
		return;
	}

	time64_to_tm(real_sec, 0, &tm);
	seq_printf(m, "%04ld-%02d-%02d %02d:%02d:%02d.%03u UTC boot=%llu.%03u",
		   tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
		   tm.tm_min, tm.tm_sec, real_ms, boot_s, boot_ms);
}

static int nvt_health_proc_show(struct seq_file *m, void *v)
{
	struct timespec64 now;
	char line[NVT_HEALTH_LINE_LEN];
	u32 i, idx;

	ktime_get_real_ts64(&now);
	mutex_lock(&nvt_health_ring.lock);
	seq_puts(m, "# now ");
	nvt_health_seq_time(m, now.tv_sec, now.tv_nsec / NSEC_PER_MSEC,
			    ktime_get_boottime_ns());
	seq_printf(m, "\n# entries=%u/%u total=%llu overwritten=%llu period_ms=%u\n",
		   nvt_health_ring.count, NVT_HEALTH_RING_LEN,
		   nvt_health_ring.total,
		   nvt_health_ring.total - nvt_health_ring.count,
		   READ_ONCE(health_period_ms));

	if (nvt_health_ring.rec) {
		idx = (nvt_health_ring.head + NVT_HEALTH_RING_LEN -
		       nvt_health_ring.count) % NVT_HEALTH_RING_LEN;
		for (i = 0; i < nvt_health_ring.count; i++) {
			const struct nvt_health_rec *r = &nvt_health_ring.rec[idx];

			nvt_health_seq_time(m, r->real_sec, r->real_ms,
					    r->boot_ns);
			nvt_health_format(r, line, sizeof(line));
			seq_printf(m, " %s\n", line);
			idx = (idx + 1) % NVT_HEALTH_RING_LEN;
		}
	}
	mutex_unlock(&nvt_health_ring.lock);
	return 0;
}

static int nvt_health_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, nvt_health_proc_show, NULL);
}

static const struct proc_ops nvt_health_proc_ops = {
	.proc_open = nvt_health_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void nvt_health_reschedule(struct nvt_ts_data *ts_data)
{
	unsigned int period = READ_ONCE(health_period_ms);

	if (!period ||
	    READ_ONCE(ts_data->health.panel_state) == NVT_HEALTH_PANEL_OFF) {
		WRITE_ONCE(ts_data->health.running, false);
		return;
	}
	queue_delayed_work(system_freezable_power_efficient_wq,
			   &ts_data->health.work, msecs_to_jiffies(period));
}

static void nvt_health_work_func(struct work_struct *work)
{
	struct nvt_health *h = container_of(to_delayed_work(work),
					    struct nvt_health, work);
	struct nvt_ts_data *ts_data = container_of(h, struct nvt_ts_data,
						   health);
	struct nvt_health_snapshot s = {0};
	struct nvt_health_rec rec = {0};
	struct nvt_tddi_regs tddi = {0};
	enum nvt_tddi_result tddi_res = NVT_TDDI_NOT_READ;
	struct timespec64 now;
	char line[NVT_HEALTH_LINE_LEN];
	struct irq_desc *desc;
	enum nvt_health_panel_state panel;
	bool panel_on, activity, print;
	u32 anom = 0;
	u32 ev_total = 0;
	int fps, int_asserted, i;

	if (atomic_read(&ts_data->driver_removing))
		return;

	panel = READ_ONCE(h->panel_state);
	fps = READ_ONCE(h->fps);
	panel_on = panel == NVT_HEALTH_PANEL_ON;

	/*
	 * trylock: a holder stuck for a whole period is itself the finding
	 * (cf. "Avoid NVT IRQ deadlock on failed resume"), and the watchdog
	 * must not add to the pile-up.
	 */
	if (!nvt_ts_trylock(ts_data)) {
		if (++h->lock_busy_ticks >= NVT_HEALTH_STICKY_TICKS) {
			/* Lockless and racy, but names a holder that never lets go. */
			u64 t0 = READ_ONCE(h->lk.t0_ns);
			unsigned long ip = READ_ONCE(h->lk.ip);
			u64 held_ms = t0 ? div_u64(ktime_get_ns() - t0,
						   NSEC_PER_MSEC) : 0;

			pr_warn("[%s] nvt_health: ts->lock busy for %u ticks, held %llums by %pS, p=%s irq=%d\n",
				NVT_I2C_NAME, h->lock_busy_ticks, held_ms,
				(void *)ip, panel_state_str[panel],
				atomic_read(&h->irq));
		}
		goto out;
	}
	if (h->lock_busy_ticks >= NVT_HEALTH_STICKY_TICKS)
		anom |= NVT_ANOM_LOCK_BUSY;
	h->lock_busy_ticks = 0;

	s.cnt = h->cnt;
	memset(&h->cnt, 0, sizeof(h->cnt));
	/* Window counters only; t0_ns/ip currently describe this watchdog. */
	s.lk = h->lk;
	h->lk.hold_max_us = 0;
	h->lk.hold_max_ip = 0;
	h->lk.long_holds = 0;
	h->lk.irq_wait_max_us = 0;
	h->lk.irq_long_waits = 0;
	s.irq = atomic_xchg(&h->irq, 0);
	s.irq_enabled = ts_data->irq_enabled;
	s.awake = ts_data->bTouchIsAwake;
	s.idle_mode = ts_data->idle_mode;
	s.doze_mode = ts_data->doze_mode;
	s.touch_offload = ts_data->touch_offload;
	s.is_palm = ts_data->is_palm;
	s.nfc_post_suppression = ts_data->nfc_touch_post_suppression;
	/*
	 * Only probe a quiet controller while active: IRQs in this window
	 * already prove the firmware is running, and LP/AOD stays I2C-free.
	 */
	if (panel_on && !s.irq)
		tddi_res = nvt_health_read_tddi_locked(ts_data, &tddi);
	/*
	 * Untimed release: counting the watchdog's own hold (TDDI reads in
	 * quiet windows) would let it trigger its own next print.
	 */
	WRITE_ONCE(h->lk.t0_ns, 0);
	mutex_unlock(&ts_data->lock);

	for (i = 0; i < NVT_HEV_MAX; i++) {
		s.ev[i] = atomic_xchg(&h->ev[i], 0);
		ev_total += s.ev[i];
	}
	s.rst_total = atomic_read(&h->rst_total);
	s.recal_total = atomic_read(&h->recal_total);
	s.last_fps_change = atomic_read(&h->last_fps_change);

	desc = irq_to_desc(ts_data->client->irq);
	s.irq_depth = desc ? desc->depth : -1;
	int_asserted = nvt_health_int_asserted(ts_data);

	if (panel_on && !s.awake)
		anom |= NVT_ANOM_NOT_AWAKE;
	if (panel_on && s.awake && !s.irq_enabled)
		anom |= NVT_ANOM_IRQ_OFF;
	if (s.irq_enabled && s.irq_depth > 0)
		anom |= NVT_ANOM_IRQ_DEPTH;

	h->offloaded_ticks = (panel_on &&
		s.touch_offload != NVT_TOUCH_OFFLOAD_DISABLED) ?
		h->offloaded_ticks + 1 : 0;
	if (h->offloaded_ticks >= NVT_HEALTH_STICKY_TICKS)
		anom |= NVT_ANOM_OFFLOADED;

	/* idle_mode makes nvt_handle_lp_gesture() swallow every finger frame. */
	if (panel_on && s.idle_mode && fps != 1)
		anom |= NVT_ANOM_IDLE_AT_FULL_FPS;

	/*
	 * In LP the idle-mode path swallows every frame by design, and a palm
	 * produces only extern events; neither is an unexplained drop.
	 */
	if (panel_on && s.irq >= NVT_HEALTH_DROP_MIN_IRQS && s.cnt.frames == 0 &&
	    !s.cnt.ext_palm_on && !s.cnt.ext_palm_off)
		anom |= NVT_ANOM_IRQ_NO_FRAMES;

	/* Edge-triggered INT held asserted means the next edge never comes. */
	h->int_asserted_ticks = (int_asserted == 1 && s.irq == 0) ?
		h->int_asserted_ticks + 1 : 0;
	if (h->int_asserted_ticks >= NVT_HEALTH_STICKY_TICKS)
		anom |= NVT_ANOM_INT_STUCK;

	if (s.cnt.ext_other || s.cnt.slot_other)
		anom |= NVT_ANOM_UNHANDLED_EVENT;

	/* Firmware passes through INIT/CAL for a while after every reset. */
	h->fw_not_running_ticks = (tddi_res == NVT_TDDI_OK &&
		tddi.fw_state != RESET_STATE_NORMAL_RUN) ?
		h->fw_not_running_ticks + 1 : 0;
	if (h->fw_not_running_ticks >= NVT_HEALTH_STICKY_TICKS)
		anom |= NVT_ANOM_FW_NOT_RUNNING;

	/* A controller that stops ACKing I2C is not running either. */
	h->tddi_fail_ticks = tddi_res == NVT_TDDI_FAILED ?
		h->tddi_fail_ticks + 1 : 0;
	if (h->tddi_fail_ticks >= NVT_HEALTH_STICKY_TICKS)
		anom |= NVT_ANOM_TDDI_READ_FAIL;

	/*
	 * The registers are only read in windows without IRQs. A finger the
	 * controller reports there should have produced coordinate IRQs at the
	 * frame rate; a resting palm legitimately produces none.
	 */
	h->irq_missed_ticks = (tddi_res == NVT_TDDI_OK &&
		nvt_fws_plausible(tddi.fw_status) &&
		(tddi.fw_status[1] & NVT_FWS_FINGER) &&
		!(tddi.fw_status[1] & NVT_FWS_PALM)) ?
		h->irq_missed_ticks + 1 : 0;
	if (h->irq_missed_ticks >= NVT_HEALTH_STICKY_TICKS)
		anom |= NVT_ANOM_IRQ_MISSED;

	h->palm_ticks = s.is_palm ? h->palm_ticks + 1 : 0;
	if (h->palm_ticks >= NVT_HEALTH_STICKY_TICKS)
		anom |= NVT_ANOM_PALM_LATCHED;

	activity = s.irq || s.cnt.frames || s.cnt.drop_not_owned ||
		   s.cnt.i2c_err || s.cnt.drop_nfc || s.cnt.drop_fw_recovery ||
		   s.cnt.drop_lp || s.cnt.ext_palm_on || s.cnt.ext_palm_off ||
		   s.cnt.ext_other || s.cnt.slot_other || s.cnt.drop_doze ||
		   s.lk.long_holds || s.lk.irq_long_waits || ev_total;

	/*
	 * A panel-state change always logs once, so silence after a p=LP line
	 * is attributable to idle AOD rather than to a dead watchdog.
	 */
	if (anom != h->anomalies_prev || activity ||
	    panel != h->logged_panel_state) {
		print = true;
	} else if (!anom && panel == NVT_HEALTH_PANEL_LP) {
		/* Idle AOD is the expected steady state; a heartbeat is noise. */
		print = false;
	} else {
		print = time_after_eq(jiffies, h->last_print_jiffies +
				      msecs_to_jiffies(anom ?
						NVT_HEALTH_ANOM_REPEAT_MS :
						NVT_HEALTH_HEARTBEAT_MS));
	}
	h->anomalies_prev = anom;

	if (!print)
		goto out;
	h->logged_panel_state = panel;
	h->last_print_jiffies = jiffies;

	ktime_get_real_ts64(&now);
	rec.real_sec = now.tv_sec;
	rec.real_ms = now.tv_nsec / NSEC_PER_MSEC;
	rec.boot_ns = ktime_get_boottime_ns();
	rec.last_irq_ms = ms_since(READ_ONCE(h->last_irq_jiffies));
	rec.last_frm_ms = ms_since(READ_ONCE(h->last_frame_jiffies));
	rec.anom = anom;
	rec.irq = sat16(s.irq);
	rec.frames = sat16(s.cnt.frames);
	rec.finger_frames = sat16(s.cnt.finger_frames);
	rec.downs = sat16(s.cnt.downs);
	rec.drop_not_owned = sat16(s.cnt.drop_not_owned);
	rec.i2c_err = sat16(s.cnt.i2c_err);
	rec.drop_nfc = sat16(s.cnt.drop_nfc);
	rec.drop_fw_recovery = sat16(s.cnt.drop_fw_recovery);
	rec.drop_lp = sat16(s.cnt.drop_lp);
	rec.lp_wakeup = sat16(s.cnt.lp_wakeup);
	rec.drop_doze = sat16(s.cnt.drop_doze);
	rec.bad_coord = sat16(s.cnt.bad_coord);
	rec.ext_palm_on = sat16(s.cnt.ext_palm_on);
	rec.ext_palm_off = sat16(s.cnt.ext_palm_off);
	rec.ext_other = sat16(s.cnt.ext_other);
	rec.slot_other = sat16(s.cnt.slot_other);
	for (i = 0; i < NVT_HEV_MAX; i++)
		rec.ev[i] = sat16(s.ev[i]);
	rec.rst_total = s.rst_total;
	rec.recal_total = s.recal_total;
	rec.fps_old = s.last_fps_change >> 16;
	rec.fps_new = s.last_fps_change & 0xffff;
	rec.fps = fps;
	rec.ext_other_last_id = s.cnt.ext_other_last_id;
	rec.ext_other_last_type = s.cnt.ext_other_last_type;
	rec.slot_other_status_mask = s.cnt.slot_other_status_mask;
	rec.panel = panel;
	rec.irq_depth = s.irq_depth;
	rec.int_asserted = int_asserted;
	rec.touch_offload = s.touch_offload;
	rec.irq_enabled = s.irq_enabled;
	rec.awake = s.awake;
	rec.idle_mode = s.idle_mode;
	rec.doze_mode = s.doze_mode;
	rec.is_palm = s.is_palm;
	rec.nfc_active = !!atomic_read(&ts_data->nfc_active);
	rec.nfc_post_suppression = s.nfc_post_suppression;
	rec.tddi_result = tddi_res;
	rec.lock_hold_max_us = s.lk.hold_max_us;
	rec.lock_hold_max_ip = s.lk.hold_max_ip;
	rec.lock_long_holds = sat16(s.lk.long_holds);
	rec.lock_irq_wait_max_us = s.lk.irq_wait_max_us;
	rec.lock_irq_long_waits = sat16(s.lk.irq_long_waits);

	rec.tddi_fw_state = tddi.fw_state;
	memcpy(rec.tddi_fw_status, tddi.fw_status, sizeof(rec.tddi_fw_status));
	rec.tddi_disp_status = tddi.disp_status;

	nvt_health_format(&rec, line, sizeof(line));
	/*
	 * KERN_WARNING, not KERN_ERR: console_loglevel is 4 and ttyMSM0 is a
	 * 115200-baud legacy console, so an err line costs ~50 ms of synchronous
	 * UART output (likely with IRQs off) on the CPUs that take the touch IRQ.
	 */
	if (anom)
		pr_warn("[%s] %s\n", NVT_I2C_NAME, line);
	else
		pr_info("[%s] %s\n", NVT_I2C_NAME, line);
	nvt_health_ring_add(&rec);

out:
	nvt_health_reschedule(ts_data);
}

void nvt_health_panel_event(struct nvt_ts_data *ts_data,
			    enum nvt_health_panel_state state, int fps)
{
	struct nvt_health *h = &ts_data->health;

	if (fps >= 0)
		WRITE_ONCE(h->fps, fps);
	WRITE_ONCE(h->panel_state, state);

	if (state == NVT_HEALTH_PANEL_OFF) {
		cancel_delayed_work(&h->work);
		WRITE_ONCE(h->running, false);
		return;
	}

	if (!READ_ONCE(h->enabled) || !READ_ONCE(health_period_ms) ||
	    READ_ONCE(h->running))
		return;
	WRITE_ONCE(h->running, true);
	h->last_print_jiffies = jiffies;
	queue_delayed_work(system_freezable_power_efficient_wq, &h->work,
			   msecs_to_jiffies(health_period_ms));
}

/*
 * Must run before the panel notifier is registered, since the notifier
 * reports panel events here. Events are only recorded until
 * nvt_health_start() so a later probe failure never leaves work queued.
 */
void nvt_health_init(struct nvt_ts_data *ts_data)
{
	struct nvt_health *h = &ts_data->health;
	int i;

	INIT_DEFERRABLE_WORK(&h->work, nvt_health_work_func);
	atomic_set(&h->irq, 0);
	for (i = 0; i < NVT_HEV_MAX; i++)
		atomic_set(&h->ev[i], 0);
	atomic_set(&h->rst_total, 0);
	atomic_set(&h->recal_total, 0);
	atomic_set(&h->last_fps_change, 0);
	memset(&h->cnt, 0, sizeof(h->cnt));
	h->panel_state = NVT_HEALTH_PANEL_UNKNOWN;
	h->fps = -1;
	h->logged_panel_state = -1;
	h->running = false;
	h->enabled = false;
}

void nvt_health_start(struct nvt_ts_data *ts_data)
{
	struct nvt_health *h = &ts_data->health;
	struct nvt_health_rec *rec;

	/* The ring is diagnostics only; dmesg logging continues without it. */
	rec = vzalloc(array_size(NVT_HEALTH_RING_LEN, sizeof(*rec)));
	if (rec) {
		mutex_lock(&nvt_health_ring.lock);
		nvt_health_ring.rec = rec;
		nvt_health_ring.head = 0;
		nvt_health_ring.count = 0;
		nvt_health_ring.total = 0;
		mutex_unlock(&nvt_health_ring.lock);
		nvt_health_ring.proc = proc_create(NVT_HEALTH_PROC_NAME, 0444,
						   NULL, &nvt_health_proc_ops);
		if (!nvt_health_ring.proc)
			NVT_ERR("create /proc/%s failed\n", NVT_HEALTH_PROC_NAME);
	} else {
		NVT_ERR("nvt_health ring allocation failed\n");
	}

	WRITE_ONCE(h->enabled, true);
	nvt_health_panel_event(ts_data, READ_ONCE(h->panel_state), -1);
}

void nvt_health_deinit(struct nvt_ts_data *ts_data)
{
	WRITE_ONCE(ts_data->health.enabled, false);
	WRITE_ONCE(ts_data->health.panel_state, NVT_HEALTH_PANEL_OFF);
	cancel_delayed_work_sync(&ts_data->health.work);
	WRITE_ONCE(ts_data->health.running, false);

	/* proc_remove() waits for in-flight readers before the ring is freed. */
	proc_remove(nvt_health_ring.proc);
	nvt_health_ring.proc = NULL;
	mutex_lock(&nvt_health_ring.lock);
	vfree(nvt_health_ring.rec);
	nvt_health_ring.rec = NULL;
	nvt_health_ring.count = 0;
	mutex_unlock(&nvt_health_ring.lock);
}
