// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bio.h>
#include <linux/bits.h>
#include <linux/blkdev.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/pstore.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#define RAWDUMP_DEV_PATH "/dev/block/by-name/rawdump"
#define QCOM_RAWDUMP_SIGNATURE "Raw_Dmp!"
#define MAX_CONFIGURED_SECTIONS 256

struct qcom_minidump_header {
	char signature[8];
	u32 version;
	u32 valid;
	u64 data;
	char context[8];
	u32 reset_trigger;
	u64 dump_size;
	u64 total_size;
	u32 sections_count;
} __packed;
static_assert(sizeof(struct qcom_minidump_header) == 56, "unexpected minidump header size");

struct qcom_minidump_section_header {
	u32 valid;
	u32 version;
	u32 section_type;
	u64 section_offset;
	u64 section_size;
	u64 paddr;
	u64 info;
	char name[20];
} __packed;
static_assert(sizeof(struct qcom_minidump_section_header) == 64, "unexpected minidump section header size");

/*
 * Layout constants for decoding the kernel "lockless" printk ring buffer that
 * the minidump captures as three separate regions:
 *   md_KLOGBUF.BIN  - text_data_ring.data  (raw text data blocks)
 *   md_LOG_DESC.BIN - desc_ring.descs      (array of struct prb_desc)
 *   md_LOG_INFO.BIN - desc_ring.infos      (array of struct printk_info)
 *
 * Mirrors extract_lockless_dmesg() in
 * vendor/qcom/opensource/tools/linux-ramdump-parser-v2/dmesglib.py. Since this
 * module is built against the kernel that produced the dump, struct layouts
 * from kernel/printk/printk_ringbuffer.h are used as fixed offsets. The
 * desc<->data link uses ring-relative logical positions (lpos) and indices,
 * not pointers, so captured pointers never need translation.
 */

/* struct prb_desc { atomic_long_t state_var; struct prb_data_blk_lpos text_blk_lpos; } */
#define PRB_DESC_STATE_VAR_OFF	0
#define PRB_DESC_BEGIN_OFF	(sizeof(long))		/* text_blk_lpos.begin */
#define PRB_DESC_NEXT_OFF	(2 * sizeof(long))	/* text_blk_lpos.next  */
#define PRB_DESC_SIZE		(3 * sizeof(long))

/* struct printk_info field offsets (seq, ts_nsec, text_len, caller_id) */
#define PRB_INFO_SEQ_OFF	0	/* u64 seq      */
#define PRB_INFO_TS_OFF		8	/* u64 ts_nsec  */
#define PRB_INFO_TEXT_LEN_OFF	16	/* u16 text_len */
#define PRB_INFO_CALLER_OFF	20	/* u32 caller_id */
#define PRB_INFO_MIN_SIZE	(PRB_INFO_CALLER_OFF + sizeof(u32))

/* state_var encoding: top two bits are the descriptor state. */
#define PRB_DESC_FLAGS_SHIFT	(BITS_PER_LONG - 2)
#define PRB_DESC_STATE(sv)	(3UL & ((sv) >> PRB_DESC_FLAGS_SHIFT))
#define PRB_DESC_COMMITTED	0x1UL
#define PRB_DESC_FINALIZED	0x2UL

/* struct prb_data_block { unsigned long id; char data[]; } */
#define PRB_DATA_ID_SIZE	(sizeof(unsigned long))

/* lpos bit0 set => the record carries no data block (FAILED/EMPTY_LINE lpos). */
#define PRB_LPOS_DATALESS(lpos)	((lpos) & 1UL)

/* Upper bound on a single decoded log line's text (kernel LOG_LINE_MAX). */
#define DMESG_TEXT_LINE_MAX	1024

/* Headroom for the "[secs.usecs] [Tcaller] " prefix plus the '\n' and NUL. */
#define DMESG_LINE_PREFIX_MAX	64

/* A single decoded printk record, gathered from the desc/info regions. */
struct dmesg_record {
	u64 seq;
	u64 ts_nsec;
	u32 caller_id;
	const char *text;	/* points into the text data ring buffer */
	u16 text_len;
};

/*
 * An empty dmesg node means either "no crash" or "parse unfinished"; userspace
 * cannot tell them apart and polls to a timeout every clean boot.
 * PENDING stays 0 so the kzalloc'd default is correct before the work is queued.
 */
enum minidump_parse_state {
	MD_PARSE_PENDING = 0,
	MD_PARSE_NO_DUMP,
	MD_PARSE_READY,
};

struct minidump_data {
	struct kobject kobj;
	bool data_loaded;
	enum minidump_parse_state parse_state;
	struct qcom_minidump_header md_header;
	struct qcom_minidump_section_header *sections;
	struct qcom_minidump_section_header *kboot_log_section;
	char *kboot_log_data;

	/* Decoded (or raw fallback) dmesg from the previous boot */
	char *dmesg_data;
	size_t dmesg_size;

	/* Combined PStore is a special set of sections that get concatenated later on */
	char *combined_pstore_data;
	size_t combined_pstore_size;
	struct work_struct minidump_init_work;
};

static struct minidump_data *g_minidump_data;

#define to_minidump_data(x) container_of(x, struct minidump_data, kobj)

static bool validate_minidump_header(struct qcom_minidump_header *hdr)
{
	if (strncmp(hdr->signature, QCOM_RAWDUMP_SIGNATURE, strlen(QCOM_RAWDUMP_SIGNATURE)) != 0) {
		pr_debug("minidump: Invalid minidump signature: %.8s\n",
			hdr->signature);
		return false;
	}
	if (hdr->valid != 1) {
		pr_debug("minidump: Minidump valid flag not set: %u\n", hdr->valid);
		return false;
	}
	return true;
}

static int load_bio_sectors(struct minidump_data *md, struct block_device *bdev,
					size_t offset_bytes, size_t total_bytes, char *buffer)
{
	struct bio *bio;
	struct page *page;
	int ret = 0;
	const size_t page_aligned_offset = offset_bytes & ~(PAGE_SIZE - 1);
	const size_t offset_in_page = offset_bytes - page_aligned_offset;
	sector_t sector = page_aligned_offset / SECTOR_SIZE;
	size_t copy_size;
	size_t pages_needed;
	char *page_buffer;

	page = alloc_page(GFP_KERNEL);
	if (!page)
		return -ENOMEM;

	pages_needed = DIV_ROUND_UP(offset_in_page + total_bytes, PAGE_SIZE);
	for (size_t i = 0; i < pages_needed; i++) {
		bio = bio_alloc(bdev, 1, REQ_OP_READ, GFP_KERNEL);
		if (!bio) {
			__free_page(page);
			return -ENOMEM;
		}

		bio->bi_iter.bi_sector = sector + (i * PAGE_SIZE / SECTOR_SIZE);
		if (!bio_add_page(bio, page, PAGE_SIZE, 0)) {
			bio_put(bio);
			__free_page(page);
			return -EIO;
		}
		ret = submit_bio_wait(bio);
		bio_put(bio);
		if (ret) {
			pr_err("minidump: Bio read failed for page %zu: %d\n", i, ret);
			__free_page(page);
			return ret;
		}
		page_buffer = page_address(page);

		if (i == 0) {
			/* Skip to starting offset */
			copy_size = min_t(size_t, PAGE_SIZE - offset_in_page, total_bytes);
			memcpy(buffer, page_buffer + offset_in_page, copy_size);
		} else {
			size_t bytes_copied = PAGE_SIZE - offset_in_page + (i - 1) * PAGE_SIZE;
			size_t remaining = total_bytes - bytes_copied;

			copy_size = min_t(size_t, PAGE_SIZE, remaining);
			memcpy(buffer + bytes_copied, page_buffer, copy_size);
		}
	}
	__free_page(page);

	return 0;
}

static struct qcom_minidump_section_header *find_minidump_section(struct minidump_data *md,
							   const char *section_name)
{
	if (!md->sections || !md->data_loaded)
		return NULL;

	for (int i = 0; i < md->md_header.sections_count; i++) {
		if (strncmp(md->sections[i].name, section_name, sizeof(md->sections[i].name)) == 0) {
			pr_debug("minidump: Found section '%s': offset=0x%llx size=0x%llx\n",
				 section_name,
				 md->sections[i].section_offset,
				 md->sections[i].section_size);
			return &md->sections[i];
		}
	}

	pr_info("minidump: Section '%s' not found\n", section_name);
	return NULL;
}

static int load_section_data(struct minidump_data *md,
			     struct qcom_minidump_section_header *section,
			     char **out_data)
{
	struct file *bdev_file;
	char *data;
	int ret = 0;

	if (!section || *out_data)
		return 0;

	bdev_file = bdev_file_open_by_path(RAWDUMP_DEV_PATH, BLK_OPEN_READ, NULL, NULL);
	if (IS_ERR(bdev_file)) {
		pr_err("minidump: Failed to open %s: %ld\n",
			RAWDUMP_DEV_PATH, PTR_ERR(bdev_file));
		return PTR_ERR(bdev_file);
	}

	data = kzalloc(section->section_size, GFP_KERNEL);
	if (!data) {
		ret = -ENOMEM;
		goto out_put_bdev;
	}

	ret = load_bio_sectors(md, file_bdev(bdev_file),
					section->section_offset,
					section->section_size,
					data);
	if (ret) {
		kfree(data);
		goto out_put_bdev;
	}

	*out_data = data;

out_put_bdev:
	bdev_fput(bdev_file);
	return ret;
}

static int load_kboot_log_section(struct minidump_data *md)
{
	return load_section_data(md, md->kboot_log_section, &md->kboot_log_data);
}

static int dmesg_record_seq_cmp(const void *left, const void *right)
{
	const struct dmesg_record *a = left;
	const struct dmesg_record *b = right;

	if (a->seq < b->seq)
		return -1;
	if (a->seq > b->seq)
		return 1;
	return 0;
}

/*
 * Format the gathered records into the same human-readable form as
 * `dmesg`/dmesglib.py. When @out is NULL this only measures the required size,
 * so the caller can run it once to size the buffer and once to fill it.
 */
static size_t dmesg_format(const struct dmesg_record *recs, int n,
			   char *out, size_t out_cap)
{
	char line[DMESG_TEXT_LINE_MAX + DMESG_LINE_PREFIX_MAX];
	size_t total = 0;

	for (int i = 0; i < n; i++) {
		u64 sec = recs[i].ts_nsec;
		u32 nsec_rem = do_div(sec, 1000000000);
		u32 usec = nsec_rem / 1000;
		const char *text = recs[i].text;
		size_t len = recs[i].text_len;
		size_t pos = 0;

		/* Emit one output line per '\n'-separated segment (>=1 line). */
		do {
			const char *seg = text ? text + pos : "";
			size_t seg_len = 0;

			if (text && pos < len) {
				const char *nl = memchr(seg, '\n', len - pos);

				seg_len = nl ? (size_t)(nl - seg) : (len - pos);
			}
			if (seg_len > DMESG_TEXT_LINE_MAX)
				seg_len = DMESG_TEXT_LINE_MAX;

#ifdef CONFIG_PRINTK_CALLER
			{
				u32 cid = recs[i].caller_id;
				char tag = (cid & 0x80000000U) ? 'C' : 'T';
				int m = snprintf(line, sizeof(line),
						 "[%5llu.%06u] [%c%-6u] %.*s\n",
						 sec, usec, tag, cid & ~0x80000000U,
						 (int)seg_len, seg);

				if (m < 0)
					m = 0;
				if (out && total + m <= out_cap)
					memcpy(out + total, line, m);
				total += m;
			}
#else
			{
				int m = snprintf(line, sizeof(line),
						 "[%5llu.%06u] %.*s\n",
						 sec, usec, (int)seg_len, seg);

				if (m < 0)
					m = 0;
				if (out && total + m <= out_cap)
					memcpy(out + total, line, m);
				total += m;
			}
#endif
			pos += seg_len + 1;	/* skip past the '\n' */
		} while (pos < len);
	}

	return total;
}

/*
 * Decode the captured lockless printk ring buffer into formatted text.
 * Requires all three ring buffer regions (KLOGBUF/LOG_DESC/LOG_INFO); returns
 * -ENODATA if they are not all present so the caller can fall back to raw.
 */
static int decode_dmesg_ringbuffer(struct minidump_data *md, char **out_data,
				   size_t *out_size)
{
	struct qcom_minidump_section_header *text_sec =
		find_minidump_section(md, "md_KLOGBUF.BIN");
	struct qcom_minidump_section_header *desc_sec =
		find_minidump_section(md, "md_LOG_DESC.BIN");
	struct qcom_minidump_section_header *info_sec =
		find_minidump_section(md, "md_LOG_INFO.BIN");
	char *text_data = NULL, *desc_data = NULL, *info_data = NULL;
	struct dmesg_record *recs = NULL;
	struct block_device *bdev;
	struct file *bdev_file;
	size_t data_size, total;
	u32 count, info_stride;
	char *decoded;
	int n = 0;
	int ret;

	if (!text_sec || !desc_sec || !info_sec)
		return -ENODATA;

	/* text_data_ring size is always a power of two (1 << size_bits). */
	data_size = text_sec->section_size;
	if (!data_size || (data_size & (data_size - 1))) {
		pr_warn("minidump: KLOGBUF size 0x%zx is not a power of two\n",
			data_size);
		return -EINVAL;
	}

	count = desc_sec->section_size / PRB_DESC_SIZE;
	if (count == 0)
		return -EINVAL;

	/* Derive printk_info stride from the region so we need not hardcode it. */
	info_stride = info_sec->section_size / count;
	if (info_stride < PRB_INFO_MIN_SIZE) {
		pr_warn("minidump: LOG_INFO stride %u too small\n", info_stride);
		return -EINVAL;
	}

	bdev_file = bdev_file_open_by_path(RAWDUMP_DEV_PATH, BLK_OPEN_READ, NULL, NULL);
	if (IS_ERR(bdev_file)) {
		pr_err("minidump: Failed to open %s: %ld\n",
		       RAWDUMP_DEV_PATH, PTR_ERR(bdev_file));
		return PTR_ERR(bdev_file);
	}
	bdev = file_bdev(bdev_file);

	text_data = kvmalloc(text_sec->section_size, GFP_KERNEL);
	desc_data = kvmalloc(desc_sec->section_size, GFP_KERNEL);
	info_data = kvmalloc(info_sec->section_size, GFP_KERNEL);
	recs = kvmalloc_array(count, sizeof(*recs), GFP_KERNEL);
	if (!text_data || !desc_data || !info_data || !recs) {
		ret = -ENOMEM;
		goto out;
	}

	ret = load_bio_sectors(md, bdev, text_sec->section_offset,
			       text_sec->section_size, text_data);
	if (ret)
		goto out;
	ret = load_bio_sectors(md, bdev, desc_sec->section_offset,
			       desc_sec->section_size, desc_data);
	if (ret)
		goto out;
	ret = load_bio_sectors(md, bdev, info_sec->section_offset,
			       info_sec->section_size, info_data);
	if (ret)
		goto out;

	for (u32 i = 0; i < count; i++) {
		const char *desc = desc_data + (size_t)i * PRB_DESC_SIZE;
		const char *info = info_data + (size_t)i * info_stride;
		unsigned long sv = *(const unsigned long *)(desc + PRB_DESC_STATE_VAR_OFF);
		unsigned long state = PRB_DESC_STATE(sv);
		unsigned long begin, next;
		size_t text_start;
		u16 text_len;

		/* Only committed/finalized descriptors hold current records. */
		if (state != PRB_DESC_COMMITTED && state != PRB_DESC_FINALIZED)
			continue;

		recs[n].seq = *(const u64 *)(info + PRB_INFO_SEQ_OFF);
		recs[n].ts_nsec = *(const u64 *)(info + PRB_INFO_TS_OFF);
		recs[n].caller_id = *(const u32 *)(info + PRB_INFO_CALLER_OFF);
		recs[n].text = NULL;
		recs[n].text_len = 0;

		text_len = *(const u16 *)(info + PRB_INFO_TEXT_LEN_OFF);
		begin = *(const unsigned long *)(desc + PRB_DESC_BEGIN_OFF);
		next = *(const unsigned long *)(desc + PRB_DESC_NEXT_OFF);

		if (text_len == 0 || PRB_LPOS_DATALESS(begin)) {
			n++;
			continue;
		}

		begin %= data_size;
		next %= data_size;
		/* A data block that wrapped the ring restarts at offset 0. */
		if (begin > next)
			begin = 0;

		text_start = begin + PRB_DATA_ID_SIZE;	/* skip the block id */
		if (next > text_start) {
			size_t avail = next - text_start;

			if (avail < text_len)
				text_len = avail;
			recs[n].text = text_data + text_start;
			recs[n].text_len = text_len;
		}
		n++;
	}

	/* Records are stored by descriptor index; order them by sequence. */
	sort(recs, n, sizeof(*recs), dmesg_record_seq_cmp, NULL);

	total = dmesg_format(recs, n, NULL, 0);
	decoded = kvmalloc(total + 1, GFP_KERNEL);
	if (!decoded) {
		ret = -ENOMEM;
		goto out;
	}
	dmesg_format(recs, n, decoded, total);
	decoded[total] = '\0';

	*out_data = decoded;
	*out_size = total;
	ret = 0;

out:
	bdev_fput(bdev_file);
	kvfree(recs);
	kvfree(text_data);
	kvfree(desc_data);
	kvfree(info_data);
	return ret;
}

/*
 * Populate md->dmesg_data with the decoded previous-boot dmesg. Falls back to
 * exposing the raw dmesg section when the ring buffer regions needed for
 * decoding are not available (e.g. pstore-only captures).
 */
static int load_dmesg(struct minidump_data *md)
{
	struct qcom_minidump_section_header *raw_sec;
	char *raw = NULL;
	int ret;

	if (md->dmesg_data)
		return 0;

	ret = decode_dmesg_ringbuffer(md, &md->dmesg_data, &md->dmesg_size);
	if (ret == 0)
		return 0;
	if (ret != -ENODATA)
		pr_warn("minidump: dmesg decode failed (%d), falling back to raw\n", ret);

	raw_sec = find_minidump_section(md, "md_KDMESG.BIN");
	if (!raw_sec)
		raw_sec = find_minidump_section(md, "md_KLOGBUF.BIN");
	if (!raw_sec)
		return -ENODATA;

	ret = load_section_data(md, raw_sec, &raw);
	if (ret)
		return ret;

	md->dmesg_data = kvmalloc(raw_sec->section_size, GFP_KERNEL);
	if (!md->dmesg_data) {
		kfree(raw);
		return -ENOMEM;
	}
	memcpy(md->dmesg_data, raw, raw_sec->section_size);
	md->dmesg_size = raw_sec->section_size;
	kfree(raw);
	return 0;
}

static int load_header(struct minidump_data *md)
{
	struct file *bdev_file;
	int ret = 0;

	bdev_file = bdev_file_open_by_path(RAWDUMP_DEV_PATH, BLK_OPEN_READ, NULL, NULL);
	if (IS_ERR(bdev_file)) {
		pr_err("minidump: Failed to open %s: %ld\n", RAWDUMP_DEV_PATH, PTR_ERR(bdev_file));
		return PTR_ERR(bdev_file);
	}

	ret = load_bio_sectors(md, file_bdev(bdev_file), 0, sizeof(struct qcom_minidump_header), (char *)&(md->md_header));
	if (ret) {
		pr_err("minidump: Failed to read minidump header: %d\n", ret);
		goto out_put_bdev;
	}

	if (!validate_minidump_header(&md->md_header)) {
		ret = -ENODEV;
		goto out_put_bdev;
	}

	if (md->md_header.sections_count > MAX_CONFIGURED_SECTIONS) {
		pr_err("minidump: Section count exceeds limit: %u > %u\n",
				md->md_header.sections_count, MAX_CONFIGURED_SECTIONS);
		ret = -EINVAL;
		goto out_put_bdev;
	}

	const size_t total_size = md->md_header.sections_count * sizeof(struct qcom_minidump_section_header);

	md->sections = kzalloc(total_size, GFP_KERNEL);
	if (!md->sections) {
		ret = -ENOMEM;
		goto out_put_bdev;
	}

	ret = load_bio_sectors(md, file_bdev(bdev_file), sizeof(struct qcom_minidump_header), total_size, (char *)md->sections);
	if (ret) {
		kfree(md->sections);
		md->sections = NULL;
		goto out_put_bdev;
	}
	md->data_loaded = true;

out_put_bdev:
	bdev_fput(bdev_file);
	return ret;
}

static int invalidate_minidump_header(void)
{
	struct file *bdev_file;
	struct bio *bio;
	struct page *page;
	char *page_buffer;
	int ret = 0;

	bdev_file = bdev_file_open_by_path(RAWDUMP_DEV_PATH, BLK_OPEN_WRITE, NULL, NULL);
	if (IS_ERR(bdev_file)) {
		pr_err("minidump: Failed to open %s for write: %ld\n",
			 RAWDUMP_DEV_PATH, PTR_ERR(bdev_file));
		return PTR_ERR(bdev_file);
	}
	page = alloc_page(GFP_KERNEL);
	if (!page) {
		ret = -ENOMEM;
		goto out_put_bdev;
	}

	page_buffer = page_address(page);
	memset(page_buffer, 0, sizeof(struct qcom_minidump_header));
	bio = bio_alloc(file_bdev(bdev_file), 1, REQ_OP_WRITE, GFP_KERNEL);
	if (!bio) {
		ret = -ENOMEM;
		goto out_free_page;
	}

	bio->bi_iter.bi_sector = 0;
	if (!bio_add_page(bio, page, PAGE_SIZE, 0)) {
		bio_put(bio);
		ret = -EIO;
		goto out_free_page;
	}

	ret = submit_bio_wait(bio);
	if (ret)
		pr_err("minidump: Failed to write to bio: %d\n", ret);
	bio_put(bio);

out_free_page:
	__free_page(page);
out_put_bdev:
	bdev_fput(bdev_file);
	return ret;
}

static int section_offset_cmp(const void *left, const void *right)
{
	const struct qcom_minidump_section_header * const *section_a = left;
	const struct qcom_minidump_section_header * const *section_b = right;

	if ((*section_a)->section_offset < (*section_b)->section_offset)
		return -1;
	if ((*section_a)->section_offset > (*section_b)->section_offset)
		return 1;
	return 0;
}

static int load_combined_pstore_data(struct minidump_data *md)
{
	struct file *bdev_file;
	struct qcom_minidump_section_header *sections[4];
	size_t total_size = 0;
	int section_count = 0;
	int ret = 0;
	struct qcom_minidump_section_header *kdmesg_section = find_minidump_section(md, "md_KDMESG.BIN");
	struct qcom_minidump_section_header *kconsole_section = find_minidump_section(md, "md_KCONSOLE.BIN");
	struct qcom_minidump_section_header *kftrace_section = find_minidump_section(md, "md_KFTRACE.BIN");
	struct qcom_minidump_section_header *kpmsg_section = find_minidump_section(md, "md_KPMSG.BIN");

	if (md->combined_pstore_data)
		return 0;

	if (kdmesg_section)
		sections[section_count++] = kdmesg_section;
	if (kconsole_section)
		sections[section_count++] = kconsole_section;
	if (kftrace_section)
		sections[section_count++] = kftrace_section;
	if (kpmsg_section)
		sections[section_count++] = kpmsg_section;

	if (section_count == 0) {
		struct qcom_minidump_section_header *klogbuf_section =
			find_minidump_section(md, "md_KLOGBUF.BIN");
		if (klogbuf_section) {
			pr_info("minidump: No pstore sections found, falling back to KLOGBUF\n");
			sections[section_count++] = klogbuf_section;
		}
	}

	/*
	 * Sort sections by their actual file offset to ensure correct order, This assumes that
	 * minidump is writing out the sections in the order that ramoops saves them.
	 */
	sort(sections, section_count, sizeof(struct qcom_minidump_section_header *),
	     section_offset_cmp, NULL);

	if (section_count == 0) {
		pr_info("minidump: No pstore or KLOGBUF sections found for combined buffer\n");
		return -ENODATA;
	}

	for (int i = 0; i < section_count; i++)
		total_size += sections[i]->section_size;

	bdev_file = bdev_file_open_by_path(RAWDUMP_DEV_PATH, BLK_OPEN_READ, NULL, NULL);
	if (IS_ERR(bdev_file)) {
		pr_err("minidump: Failed to open %s: %ld\n",
			RAWDUMP_DEV_PATH, PTR_ERR(bdev_file));
		return PTR_ERR(bdev_file);
	}

	md->combined_pstore_data = kzalloc(total_size, GFP_KERNEL);
	if (!md->combined_pstore_data) {
		ret = -ENOMEM;
		goto out_put_bdev;
	}

	/* Check if sections are contiguous */
	u64 start_offset = sections[0]->section_offset;
	bool contiguous = true;
	u64 expected_offset = sections[0]->section_offset;

	for (int i = 0; i < section_count; i++) {
		if (sections[i]->section_offset != expected_offset) {
			contiguous = false;
			break;
		}
		expected_offset += sections[i]->section_size;
	}

	if (!contiguous) {
		pr_err("minidump: pstore sections are not contiguous - cannot create combined buffer\n");
		ret = -EINVAL;
		goto out_free_and_put_bdev;
	}
	ret = load_bio_sectors(md, file_bdev(bdev_file), start_offset, total_size,
			       md->combined_pstore_data);
	if (ret) {
		pr_err("minidump: Failed to load contiguous pstore sections: %d\n", ret);
		goto out_free_and_put_bdev;
	}
	md->combined_pstore_size = total_size;
	bdev_fput(bdev_file);

	return 0;

out_free_and_put_bdev:
	kfree(md->combined_pstore_data);
	md->combined_pstore_data = NULL;
out_put_bdev:
	bdev_fput(bdev_file);
	return ret;
}

static void minidump_work_handler(struct work_struct *work)
{
	int ret;
	struct minidump_data *md = container_of(work, struct minidump_data, minidump_init_work);

	/* non-fatal as there may not have been a crash */
	ret = load_header(md);
	if (ret) {
		smp_store_release(&md->parse_state, MD_PARSE_NO_DUMP);
		pr_info("minidump: parse_state=no-dump (no valid header, ret=%d)\n", ret);
		return;
	}

	md->kboot_log_section = find_minidump_section(md, "md_KBOOT_LOG.BIN");

	ret = load_combined_pstore_data(md);
	if (ret) {
		pr_warn("minidump: Failed to preload pstore data: %d\n", ret);
	} else {
		pr_info("minidump: pstore data loaded (%zu bytes), available via sysfs\n",
			md->combined_pstore_size);
		ret = ramoops_populate_from_buffer(virt_to_phys(md->combined_pstore_data),
						   md->combined_pstore_size);
		if (ret)
			pr_err("minidump: Failed to populate pstore data: %d\n", ret);
	}

	ret = invalidate_minidump_header();
	if (ret)
		pr_warn("minidump: Failed to invalidate minidump header: %d\n", ret);

	/*
	 * Release last: a reader seeing READY also sees the buffers above. pstore
	 * population is deliberately not a precondition - it can fail with the
	 * dump still readable.
	 */
	smp_store_release(&md->parse_state, MD_PARSE_READY);
	pr_info("minidump: parse_state=ready (dmesg %zu bytes, pstore %zu bytes)\n",
		md->dmesg_size, md->combined_pstore_size);
}

static ssize_t header_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct minidump_data *md = to_minidump_data(kobj);
	int len = 0;

	if (!md->data_loaded)
		return scnprintf(buf, PAGE_SIZE, "Minidump data not loaded\n");

	len += scnprintf(buf + len, PAGE_SIZE - len,
			"Minidump signature: %.8s\n"
			"Version: %u\n"
			"Sections: %u\n",
			md->md_header.signature,
			md->md_header.version,
			md->md_header.sections_count);

	return len;
}

static ssize_t sections_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct minidump_data *md = to_minidump_data(kobj);
	int len = 0;

	if (!md->data_loaded)
		return scnprintf(buf, PAGE_SIZE, "Minidump data not loaded\n");

	if (!md->sections)
		return scnprintf(buf, PAGE_SIZE, "No sections available\n");

	/* Approximate size of the print buffer per section */
	const int section_print_size = 50;

	for (int i = 0; i < md->md_header.sections_count && len < PAGE_SIZE - section_print_size; i++) {
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "Section %d: Name: %.20s\n",
				 i,
				 md->sections[i].name);
	}

	return len;
}

static ssize_t kboot_log_read(struct file *file, struct kobject *kobj,
			     struct bin_attribute *attr, char *buf,
			     loff_t offset, size_t count)
{
	struct minidump_data *md = to_minidump_data(kobj);
	int ret;

	if (!md->data_loaded)
		return -ENODATA;

	if (!md->kboot_log_section)
		return -ENODATA;

	if (offset < 0)
		return -EINVAL;

	if (!md->kboot_log_data) {
		ret = load_kboot_log_section(md);
		if (ret)
			return ret;
	}

	if (offset >= md->kboot_log_section->section_size)
		return 0;

	if (offset + count > md->kboot_log_section->section_size)
		count = md->kboot_log_section->section_size - offset;

	memcpy(buf, md->kboot_log_data + offset, count);
	return count;
}

static ssize_t dmesg_read(struct file *file, struct kobject *kobj,
			  struct bin_attribute *attr, char *buf,
			  loff_t offset, size_t count)
{
	struct minidump_data *md = to_minidump_data(kobj);
	int ret;

	if (!md->data_loaded)
		return -ENODATA;

	if (offset < 0)
		return -EINVAL;

	if (!md->dmesg_data) {
		ret = load_dmesg(md);
		if (ret)
			return ret;
	}

	if (offset >= md->dmesg_size)
		return 0;

	if (offset + count > md->dmesg_size)
		count = md->dmesg_size - offset;

	memcpy(buf, md->dmesg_data + offset, count);
	return count;
}

static ssize_t pstore_read(struct file *file, struct kobject *kobj,
			   struct bin_attribute *attr, char *buf,
			   loff_t offset, size_t count)
{
	struct minidump_data *md = to_minidump_data(kobj);
	int ret;

	if (!md->data_loaded)
		return -ENODATA;

	if (offset < 0)
		return -EINVAL;

	/* Load combined pstore data if not already loaded */
	if (!md->combined_pstore_data) {
		ret = load_combined_pstore_data(md);
		if (ret)
			return ret;
	}

	if (offset >= md->combined_pstore_size)
		return 0;

	if (offset + count > md->combined_pstore_size)
		count = md->combined_pstore_size - offset;

	memcpy(buf, md->combined_pstore_data + offset, count);
	return count;
}

static ssize_t parse_state_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct minidump_data *md = to_minidump_data(kobj);
	const char *state;

	switch (smp_load_acquire(&md->parse_state)) {
	case MD_PARSE_NO_DUMP:
		state = "no-dump";
		break;
	case MD_PARSE_READY:
		state = "ready";
		break;
	default:
		state = "pending";
		break;
	}

	return scnprintf(buf, PAGE_SIZE, "%s\n", state);
}

static struct kobj_attribute header_attr = __ATTR_RO(header);
static struct kobj_attribute sections_attr = __ATTR_RO(sections);
static struct kobj_attribute parse_state_attr = __ATTR_RO(parse_state);

static struct bin_attribute kboot_log_attr = {
	.attr = {
		.name = "kboot_log",
		.mode = 0444,
	},
	.size = 0,
	.read = kboot_log_read,
};

static struct bin_attribute dmesg_attr = {
	.attr = {
		.name = "dmesg",
		.mode = 0444,
	},
	.size = 0,
	.read = dmesg_read,
};

static struct bin_attribute pstore_attr = {
	.attr = {
		.name = "pstore",
		.mode = 0444,
	},
	.size = 0,
	.read = pstore_read,
};

static struct attribute *minidump_attrs[] = {
	&header_attr.attr,
	&sections_attr.attr,
	&parse_state_attr.attr,
	NULL,
};

static struct bin_attribute *minidump_bin_attrs[] = {
	&kboot_log_attr,
	&dmesg_attr,
	&pstore_attr,
	NULL,
};

static const struct attribute_group minidump_attr_group = {
	.attrs = minidump_attrs,
	.bin_attrs = minidump_bin_attrs,
};

static void minidump_kobj_release(struct kobject *kobj)
{
	struct minidump_data *data = to_minidump_data(kobj);

	kfree(data->sections);
	kfree(data->kboot_log_data);
	kvfree(data->dmesg_data);
	kfree(data->combined_pstore_data);
	kfree(data);
}

static struct kobj_type minidump_ktype = {
	.release = minidump_kobj_release,
	.sysfs_ops = &kobj_sysfs_ops,
};

static int __init minidump_parser_init(void)
{
	struct minidump_data *md;
	int ret;

	pr_info("minidump: Initializing Meta Qualcomm minidump parser\n");

	md = kzalloc(sizeof(*md), GFP_KERNEL);
	if (!md)
		return -ENOMEM;

	g_minidump_data = md;

	kobject_init(&md->kobj, &minidump_ktype);
	ret = kobject_add(&md->kobj, fs_kobj, "minidump");
	if (ret) {
		pr_err("minidump: Failed to add kobject\n");
		goto out_free_data;
	}

	ret = sysfs_create_group(&md->kobj, &minidump_attr_group);
	if (ret) {
		pr_err("minidump: Failed to create sysfs files: %d\n", ret);
		goto out_free_data;
	}

	INIT_WORK(&md->minidump_init_work, minidump_work_handler);
	schedule_work(&md->minidump_init_work);

	return 0;

out_free_data:
	kobject_put(&md->kobj);
	g_minidump_data = NULL;
	return ret;
}

static void __exit minidump_parser_exit(void)
{
	if (g_minidump_data) {
		cancel_work_sync(&g_minidump_data->minidump_init_work);
		sysfs_remove_group(&g_minidump_data->kobj, &minidump_attr_group);
		kobject_put(&g_minidump_data->kobj);
		g_minidump_data = NULL;
	}
}

subsys_initcall(minidump_parser_init);
module_exit(minidump_parser_exit);

MODULE_AUTHOR("Meta Platforms, Inc.");
MODULE_DESCRIPTION("Meta Qualcomm Minidump Parser");
MODULE_LICENSE("GPL v2");
