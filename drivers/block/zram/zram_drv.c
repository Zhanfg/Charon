/*
 * Compressed RAM block device
 *
 * Copyright (C) 2008, 2009, 2010  Nitin Gupta
 *               2012, 2013 Minchan Kim
 *
 * This code is released using a dual license strategy: BSD/GPL
 * You can choose the licence that better fits your requirements.
 *
 * Released under the terms of 3-clause BSD License
 * Released under the terms of GNU General Public License Version 2.0
 *
 */

#define KMSG_COMPONENT "zram"
#define pr_fmt(fmt) KMSG_COMPONENT ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/bio.h>
#include <linux/bitops.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/device.h>
#include <linux/highmem.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/backing-dev.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/sysfs.h>
#include <linux/debugfs.h>
#include <linux/cpuhotplug.h>
#include <linux/part_stat.h>
#if defined(CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL) && defined(CONFIG_ZRAM_MULTI_COMP)
#include <linux/sched/signal.h>
#endif
#ifdef CONFIG_ZRAM_CHARON_SWAP_OWNER
#include <linux/charon_swap_owner.h>
#include <linux/memcontrol.h>
#endif

#include "zram_drv.h"
#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
#include <linux/crypto.h>
#include "charon_sddc_delta.h"
#include "charon_sddc_lz4kd.h"
#include "charon_sddc_record.h"
#endif
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
#include <linux/device-mapper.h>
#include "charon_wb_frame.h"
#include "charon_wb_pack.h"
#endif
#ifdef CONFIG_ZRAM_CHARON_SDDC_SHADOW
#include "charon_sddc_observer.h"
#ifdef CONFIG_ZRAM_CHARON_SDDC_KUNIT_TEST
#include <kunit/test.h>
#endif
#endif

#if defined(CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL) && defined(CONFIG_ZRAM_MULTI_COMP)
#define ZRAM_CHARON_SCAN_MAX 4096UL
#define ZRAM_CHARON_IDLE_AGE_MAX 86400U

static int zram_recompress_scan_window(unsigned long total, bool have_start,
				       bool have_slots, unsigned long start,
				       unsigned long slots, unsigned long *end)
{
	if (!have_start && !have_slots)
		return 0;
	if (!have_start || !have_slots || !slots || slots > ZRAM_CHARON_SCAN_MAX ||
	    start >= total || slots > total - start)
		return -EINVAL;
	*end = start + slots;
	return 0;
}

#endif

static DEFINE_IDR(zram_index_idr);
/* idr index must be protected */
static DEFINE_MUTEX(zram_index_mutex);

static int zram_major;
static const char *default_compressor = CONFIG_ZRAM_DEF_COMP;

/* Module params (documentation at end) */
static unsigned int num_devices = 1;
/*
 * Pages that compress to sizes equals or greater than this are stored
 * uncompressed in memory.
 */
static size_t huge_class_size;

static const struct block_device_operations zram_devops;

static void zram_free_page(struct zram *zram, size_t index);
static int zram_read_page(struct zram *zram, struct page *page, u32 index,
			  struct bio *parent);

static int zram_slot_trylock(struct zram *zram, u32 index)
{
	return bit_spin_trylock(ZRAM_LOCK, &zram->table[index].flags);
}

static void zram_slot_lock(struct zram *zram, u32 index)
{
	bit_spin_lock(ZRAM_LOCK, &zram->table[index].flags);
}

static void zram_slot_unlock(struct zram *zram, u32 index)
{
	bit_spin_unlock(ZRAM_LOCK, &zram->table[index].flags);
}

#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
#define ZRAM_DELTA_FIRST 2U
#define ZRAM_DELTA_MAX 32U
#define ZRAM_DELTA_DOMAIN 1U
#define ZRAM_DELTA_READ_LANES 2U

struct zram_delta_read_lane {
	spinlock_t lock;
	u8 *workspace;
};

static bool charon_delta_dual_read __ro_after_init;

static int __init charon_delta_dual_setup(char *str)
{
	return str ? kstrtobool(str, &charon_delta_dual_read) : -EINVAL;
}
early_param("charon_sddc_dual_read_test", charon_delta_dual_setup);

struct zram_sddc_delta_fixture {
	struct charon_sddc_pool pool;
	struct charon_sddc_budget budget;
	struct charon_sddc_slot slots[ZRAM_DELTA_MAX];
	spinlock_t state_lock;
	unsigned int count;
	unsigned int nr_lanes;
	struct zram_delta_read_lane read[ZRAM_DELTA_READ_LANES];
};

static void zram_sddc_delta_destroy(struct zram_sddc_delta_fixture *d)
{
	unsigned int i;

	if (!d)
		return;
	for (i = 0; i < d->count; i++)
		charon_sddc_record_put(d->slots[i].record);
	WARN_ON_ONCE(charon_sddc_pool_close(&d->pool));
	for (i = 0; i < d->nr_lanes; i++)
		kfree_sensitive(d->read[i].workspace);
	kfree(d);
}
#endif

/* Slot lock (or complete I/O quiescence) required by callers. */
static bool zram_sddc_is_alias(struct zram *zram, u32 index)
{
#ifdef CONFIG_ZRAM_CHARON_SDDC_ALIAS_FIXTURE
	if (index == 1 || index == 2)
		return atomic_read(&zram->alias_slots) & BIT(index - 1);
#endif
	return false;
}

static bool zram_sddc_is_delta(struct zram *zram, u32 index)
{
#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
	struct zram_sddc_delta_fixture *d;

	if (index < ZRAM_DELTA_FIRST || index - ZRAM_DELTA_FIRST >= ZRAM_DELTA_MAX)
		return false;
	d = smp_load_acquire(&zram->sddc_delta);
	return d && index - ZRAM_DELTA_FIRST < d->count &&
	       d->slots[index - ZRAM_DELTA_FIRST].record;
#else
	return false;
#endif
}

static inline bool init_done(struct zram *zram)
{
	return zram->disksize;
}

static inline struct zram *dev_to_zram(struct device *dev)
{
	return (struct zram *)dev_to_disk(dev)->private_data;
}

static unsigned long zram_get_handle(struct zram *zram, u32 index)
{
	return zram->table[index].handle;
}

static void zram_set_handle(struct zram *zram, u32 index, unsigned long handle)
{
	zram->table[index].handle = handle;
}

/* flag operations require table entry bit_spin_lock() being held */
static bool zram_test_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	return zram->table[index].flags & BIT(flag);
}

static void zram_set_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	zram->table[index].flags |= BIT(flag);
}

static void zram_clear_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	zram->table[index].flags &= ~BIT(flag);
}

static inline void zram_set_element(struct zram *zram, u32 index,
			unsigned long element)
{
	zram->table[index].element = element;
}

static unsigned long zram_get_element(struct zram *zram, u32 index)
{
	return zram->table[index].element;
}

static size_t zram_get_obj_size(struct zram *zram, u32 index)
{
	return zram->table[index].flags & (BIT(ZRAM_FLAG_SHIFT) - 1);
}

static void zram_set_obj_size(struct zram *zram,
					u32 index, size_t size)
{
	unsigned long flags = zram->table[index].flags >> ZRAM_FLAG_SHIFT;

	zram->table[index].flags = (flags << ZRAM_FLAG_SHIFT) | size;
}

static inline bool zram_allocated(struct zram *zram, u32 index)
{
	return zram_get_obj_size(zram, index) ||
			zram_test_flag(zram, index, ZRAM_SAME) ||
			zram_test_flag(zram, index, ZRAM_WB);
}

#if PAGE_SIZE != 4096
static inline bool is_partial_io(struct bio_vec *bvec)
{
	return bvec->bv_len != PAGE_SIZE;
}
#define ZRAM_PARTIAL_IO		1
#else
static inline bool is_partial_io(struct bio_vec *bvec)
{
	return false;
}
#endif

static inline void zram_set_priority(struct zram *zram, u32 index, u32 prio)
{
	prio &= ZRAM_COMP_PRIORITY_MASK;
	/*
	 * Clear previous priority value first, in case if we recompress
	 * further an already recompressed page
	 */
	zram->table[index].flags &= ~(ZRAM_COMP_PRIORITY_MASK <<
				      ZRAM_COMP_PRIORITY_BIT1);
	zram->table[index].flags |= (prio << ZRAM_COMP_PRIORITY_BIT1);
}

static inline u32 zram_get_priority(struct zram *zram, u32 index)
{
	u32 prio = zram->table[index].flags >> ZRAM_COMP_PRIORITY_BIT1;

	return prio & ZRAM_COMP_PRIORITY_MASK;
}

static void zram_accessed(struct zram *zram, u32 index)
{
	zram_clear_flag(zram, index, ZRAM_IDLE);
#ifdef CONFIG_ZRAM_TRACK_ENTRY_ACTIME
	zram->table[index].ac_time = ktime_get_boottime();
#endif
}

static inline void update_used_max(struct zram *zram,
					const unsigned long pages)
{
	unsigned long cur_max = atomic_long_read(&zram->stats.max_used_pages);

	do {
		if (cur_max >= pages)
			return;
	} while (!atomic_long_try_cmpxchg(&zram->stats.max_used_pages,
					  &cur_max, pages));
}

static inline void zram_fill_page(void *ptr, unsigned long len,
					unsigned long value)
{
	WARN_ON_ONCE(!IS_ALIGNED(len, sizeof(unsigned long)));
	memset_l(ptr, value, len / sizeof(unsigned long));
}

static bool page_same_filled(void *ptr, unsigned long *element)
{
	unsigned long *page;
	unsigned long val;
	unsigned int pos, last_pos = PAGE_SIZE / sizeof(*page) - 1;

	page = (unsigned long *)ptr;
	val = page[0];

	if (val != page[last_pos])
		return false;

	for (pos = 1; pos < last_pos; pos++) {
		if (val != page[pos])
			return false;
	}

	*element = val;

	return true;
}

static ssize_t initstate_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u32 val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	val = init_done(zram);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%u\n", val);
}

static ssize_t disksize_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", zram->disksize);
}

static ssize_t mem_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	u64 limit;
	char *tmp;
	struct zram *zram = dev_to_zram(dev);

	limit = memparse(buf, &tmp);
	if (buf == tmp) /* no chars parsed, invalid input */
		return -EINVAL;

	down_write(&zram->init_lock);
	zram->limit_pages = PAGE_ALIGN(limit) >> PAGE_SHIFT;
	up_write(&zram->init_lock);

	return len;
}

static ssize_t mem_used_max_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	int err;
	unsigned long val;
	struct zram *zram = dev_to_zram(dev);

	err = kstrtoul(buf, 10, &val);
	if (err || val != 0)
		return -EINVAL;

	down_read(&zram->init_lock);
	if (init_done(zram)) {
		atomic_long_set(&zram->stats.max_used_pages,
				zs_get_total_pages(zram->mem_pool));
	}
	up_read(&zram->init_lock);

	return len;
}

/*
 * Mark all pages which are older than or equal to cutoff as IDLE.
 * Callers should hold the zram init lock in read mode
 */
static void mark_idle(struct zram *zram, ktime_t cutoff)
{
	int is_idle = 1;
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	int index;

	for (index = 0; index < nr_pages; index++) {
		/*
		 * Do not mark ZRAM_UNDER_WB slot as ZRAM_IDLE to close race.
		 * See the comment in writeback_store.
		 *
		 * Also do not mark ZRAM_SAME slots as ZRAM_IDLE, because no
		 * post-processing (recompress, writeback) happens to the
		 * ZRAM_SAME slot.
		 *
		 * And ZRAM_WB slots simply cannot be ZRAM_IDLE.
		 */
		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index) ||
		    zram_sddc_is_alias(zram, index) ||
		    zram_sddc_is_delta(zram, index) ||
		    zram_test_flag(zram, index, ZRAM_WB) ||
		    zram_test_flag(zram, index, ZRAM_UNDER_WB) ||
		    zram_test_flag(zram, index, ZRAM_SAME)) {
			zram_slot_unlock(zram, index);
			continue;
		}

#ifdef CONFIG_ZRAM_TRACK_ENTRY_ACTIME
		is_idle = !cutoff ||
			ktime_after(cutoff, zram->table[index].ac_time);
#endif
		if (is_idle)
			zram_set_flag(zram, index, ZRAM_IDLE);
		else
			zram_clear_flag(zram, index, ZRAM_IDLE);
		zram_slot_unlock(zram, index);
	}
}

static ssize_t idle_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	ktime_t cutoff_time = 0;
	ssize_t rv = -EINVAL;

	if (!sysfs_streq(buf, "all")) {
		/*
		 * If it did not parse as 'all' try to treat it as an integer
		 * when we have memory tracking enabled.
		 */
		u64 age_sec;

		if (IS_ENABLED(CONFIG_ZRAM_TRACK_ENTRY_ACTIME) && !kstrtoull(buf, 0, &age_sec))
			cutoff_time = ktime_sub(ktime_get_boottime(),
					ns_to_ktime(age_sec * NSEC_PER_SEC));
		else
			goto out;
	}

	down_read(&zram->init_lock);
	if (!init_done(zram))
		goto out_unlock;

	/*
	 * A cutoff_time of 0 marks everything as idle, this is the
	 * "all" behavior.
	 */
	mark_idle(zram, cutoff_time);
	rv = len;

out_unlock:
	up_read(&zram->init_lock);
out:
	return rv;
}

#ifdef CONFIG_ZRAM_WRITEBACK
#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
/* Cap reference storage to 4 MiB (4 GiB of 4 KiB backing pages). */
#define ZRAM_WB_RESEARCH_PAGES_MAX (1U << 20)
#endif

static ssize_t writeback_limit_enable_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	u64 val;
	ssize_t ret = -EINVAL;

	if (kstrtoull(buf, 10, &val))
		return ret;

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	zram->wb_limit_enable = val;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);
	ret = len;

	return ret;
}

static ssize_t writeback_limit_enable_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	bool val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	val = zram->wb_limit_enable;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%d\n", val);
}

static ssize_t writeback_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	u64 val;
	ssize_t ret = -EINVAL;

	if (kstrtoull(buf, 10, &val))
		return ret;

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	zram->bd_wb_limit = val;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);
	ret = len;

	return ret;
}

static ssize_t writeback_limit_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u64 val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	val = zram->bd_wb_limit;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", val);
}

static void reset_bdev(struct zram *zram)
{
	struct block_device *bdev;

	if (!zram->backing_dev)
		return;

	bdev = zram->bdev;
	blkdev_put(bdev, zram);
	/* hope filp_close flush all of IO */
	filp_close(zram->backing_dev, NULL);
	zram->backing_dev = NULL;
	zram->bdev = NULL;
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
	zram->wb_compressed = false;
#endif
	zram->disk->fops = &zram_devops;
	kvfree(zram->bitmap);
	zram->bitmap = NULL;
#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	kvfree(zram->wb_refs);
	zram->wb_refs = NULL;
#endif
}

static ssize_t backing_dev_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct file *file;
	struct zram *zram = dev_to_zram(dev);
	char *p;
	ssize_t ret;

	down_read(&zram->init_lock);
	file = zram->backing_dev;
	if (!file) {
		memcpy(buf, "none\n", 5);
		up_read(&zram->init_lock);
		return 5;
	}

	p = file_path(file, buf, PAGE_SIZE - 1);
	if (IS_ERR(p)) {
		ret = PTR_ERR(p);
		goto out;
	}

	ret = strlen(p);
	memmove(buf, p, ret);
	buf[ret++] = '\n';
out:
	up_read(&zram->init_lock);
	return ret;
}

static ssize_t backing_dev_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	char *file_name;
	size_t sz;
	struct file *backing_dev = NULL;
	struct inode *inode;
	struct address_space *mapping;
	unsigned int bitmap_sz;
	unsigned long nr_pages, *bitmap = NULL;
#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	refcount_t *refs;
#endif
	struct block_device *bdev = NULL;
	int err;
	struct zram *zram = dev_to_zram(dev);

	file_name = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!file_name)
		return -ENOMEM;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		pr_info("Can't setup backing device for initialized device\n");
		err = -EBUSY;
		goto out;
	}

	strscpy(file_name, buf, PATH_MAX);
	/* ignore trailing newline */
	sz = strlen(file_name);
	if (sz > 0 && file_name[sz - 1] == '\n')
		file_name[sz - 1] = 0x00;

	backing_dev = filp_open_block(file_name, O_RDWR|O_LARGEFILE, 0);
	if (IS_ERR(backing_dev)) {
		err = PTR_ERR(backing_dev);
		backing_dev = NULL;
		goto out;
	}

	mapping = backing_dev->f_mapping;
	inode = mapping->host;

	/* Support only block device in this moment */
	if (!S_ISBLK(inode->i_mode)) {
		err = -ENOTBLK;
		goto out;
	}

	bdev = blkdev_get_by_dev(inode->i_rdev, BLK_OPEN_READ | BLK_OPEN_WRITE,
				 zram, NULL);
	if (IS_ERR(bdev)) {
		err = PTR_ERR(bdev);
		bdev = NULL;
		goto out;
	}

	nr_pages = i_size_read(inode) >> PAGE_SHIFT;
	/* Refuse to use zero sized device (also prevents self reference) */
	if (!nr_pages) {
		err = -EINVAL;
		goto out;
	}

#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	if (nr_pages > ZRAM_WB_RESEARCH_PAGES_MAX) {
		err = -E2BIG;
		goto out;
	}
#endif
	bitmap_sz = BITS_TO_LONGS(nr_pages) * sizeof(long);
	bitmap = kvzalloc(bitmap_sz, GFP_KERNEL);
	if (!bitmap) {
		err = -ENOMEM;
		goto out;
	}

#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	refs = kvcalloc(nr_pages, sizeof(*refs), GFP_KERNEL);
	if (!refs) {
		err = -ENOMEM;
		goto out;
	}
#endif
	reset_bdev(zram);
#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	zram->wb_refs = refs;
#endif

	zram->bdev = bdev;
	zram->backing_dev = backing_dev;
	zram->bitmap = bitmap;
	zram->nr_pages = nr_pages;
	up_write(&zram->init_lock);

	pr_info("setup backing device %s\n", file_name);
	kfree(file_name);

	return len;
out:
	kvfree(bitmap);

	if (bdev)
		blkdev_put(bdev, zram);

	if (backing_dev)
		filp_close(backing_dev, NULL);

	up_write(&zram->init_lock);

	kfree(file_name);

	return err;
}


#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
static ssize_t charon_wb_compressed_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	bool enabled;

	down_read(&zram->init_lock);
	enabled = zram->wb_compressed;
	up_read(&zram->init_lock);
	return sysfs_emit(buf, "%u\n", enabled);
}

static ssize_t charon_wb_compressed_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	bool enabled;
	int ret = kstrtobool(buf, &enabled);

	if (ret)
		return ret;
	down_write(&zram->init_lock);
	if (init_done(zram))
		ret = -EBUSY;
	else if (enabled && (!zram->bdev || !dm_charon_single_crypt(zram->bdev->bd_dev)))
		ret = -EOPNOTSUPP;
	else
		zram->wb_compressed = enabled;
	up_write(&zram->init_lock);
	return ret ? ret : len;
}

/* Snapshot from zsmalloc under the existing slot lock; no new allocation. */
static u16 zram_wb_frame_snapshot(struct zram *zram, struct page *page,
				  u32 index, u8 *priority)
{
	u16 length = zram_get_obj_size(zram, index);
	unsigned long handle = zram_get_handle(zram, index);
	void *src;
	u8 *dst;

	if (!handle || zram_test_flag(zram, index, ZRAM_HUGE) ||
	    !charon_wb_frame_fits(PAGE_SIZE, length))
		return 0;
	*priority = zram_get_priority(zram, index);
	dst = kmap_local_page(page);
	src = zs_map_object(zram->mem_pool, handle, ZS_MM_RO);
	memcpy(dst + CHARON_WB_HEADER, src, length);
	zs_unmap_object(zram->mem_pool, handle);
	charon_wb_frame_finish(dst, PAGE_SIZE, index, length, *priority);
	kunmap_local(dst);
	return length;
}
#endif

static unsigned long alloc_block_bdev(struct zram *zram)
{
	unsigned long blk_idx = 1;
retry:
	/* skip 0 bit to confuse zram.handle = 0 */
	blk_idx = find_next_zero_bit(zram->bitmap, zram->nr_pages, blk_idx);
	if (blk_idx == zram->nr_pages)
		return 0;

	if (test_and_set_bit(blk_idx, zram->bitmap))
		goto retry;

#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	refcount_set(&zram->wb_refs[blk_idx], 1);
#endif
	atomic64_inc(&zram->stats.bd_count);
	return blk_idx;
}

static void free_block_bdev(struct zram *zram, unsigned long blk_idx)
{
	int was_set;

#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	if (!refcount_dec_and_test(&zram->wb_refs[blk_idx]))
		return;
#endif
	was_set = test_and_clear_bit(blk_idx, zram->bitmap);
	WARN_ON_ONCE(!was_set);
	atomic64_dec(&zram->stats.bd_count);
}

#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
struct zram_wb_read_ctx {
	struct zram *zram;
	struct bio *parent;
	unsigned long entry;
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
	struct work_struct work;
	struct page *bounce;
	struct page *destination;
	u32 index;
	u16 size;
	u8 priority;
	bool packed;
#ifdef CONFIG_ZRAM_CHARON_WB_PACK_FIXTURE
	struct page *peer_page;
	u32 peer_index;
	u16 peer_size;
	u8 peer_priority;
#endif
#endif
};

static void zram_wb_finish_read(struct zram_wb_read_ctx *ctx, blk_status_t status)
{
	struct bio *parent = ctx->parent;

	if (status && !parent->bi_status)
		parent->bi_status = status;
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
	if (ctx->bounce)
		__free_page(ctx->bounce);
#endif
	free_block_bdev(ctx->zram, ctx->entry);
	kfree(ctx);
	bio_endio(parent);
}

#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
static int zram_wb_decode_payload(const u8 *block, u32 index, u16 size,
				  u8 priority, bool packed, const u8 **data)
{
	int ret;

	*data = NULL;
	if (packed)
		return charon_pack_lookup(block, PAGE_SIZE, index, size, priority,
					   ZRAM_MAX_COMPS, data);
	ret = charon_wb_frame_verify(block, PAGE_SIZE, index, size, priority);
	if (!ret)
		*data = block + CHARON_WB_HEADER;
	return ret;
}

static int zram_wb_decode_page(struct zram_wb_read_ctx *ctx,
			      struct page *destination, u32 index, u16 size,
			      u8 priority)
{
	struct zram *zram = ctx->zram;
	struct zcomp_strm *stream;
	struct zcomp *comp;
	const u8 *src, *payload;
	void *dst;
	int ret;

	src = kmap_local_page(ctx->bounce);
	ret = zram_wb_decode_payload(src, index, size, priority, ctx->packed, &payload);
	comp = priority < ZRAM_MAX_COMPS ? zram->comps[priority] : NULL;
	if (!ret && !comp)
		ret = -EILSEQ;
	if (!ret) {
		stream = zcomp_stream_get(comp);
		dst = kmap_local_page(destination);
		ret = zcomp_decompress(stream, payload, size, dst);
		kunmap_local(dst);
		zcomp_stream_put(comp);
	}
	kunmap_local(src);
	if (!ret)
		flush_dcache_page(destination);
	else
		atomic64_inc(&zram->stats.failed_reads);
	return ret;
}

static void zram_wb_decode_work(struct work_struct *work)
{
	struct zram_wb_read_ctx *ctx = container_of(work, struct zram_wb_read_ctx, work);
	int ret;

	ret = zram_wb_decode_page(ctx, ctx->destination, ctx->index, ctx->size, ctx->priority);
#ifdef CONFIG_ZRAM_CHARON_WB_PACK_FIXTURE
	if (ctx->peer_page) {
		int peer = zram_wb_decode_page(ctx, ctx->peer_page, ctx->peer_index,
					       ctx->peer_size, ctx->peer_priority);

		if (!ret)
			ret = peer;
	}
#endif
	zram_wb_finish_read(ctx, errno_to_blk_status(ret));
}
#endif

/* As with bio_chain(), the original BIO completes after every child. */
static void zram_wb_read_done(struct bio *bio)
{
	struct zram_wb_read_ctx *ctx = bio->bi_private;
	blk_status_t status = bio->bi_status;

	bio_put(bio);
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
	if (ctx->bounce && !status) {
		queue_work(system_unbound_wq, &ctx->work);
		return;
	}
#endif
	zram_wb_finish_read(ctx, status);
}
#else
static void read_from_bdev_async(struct zram *zram, struct page *page,
			unsigned long entry, struct bio *parent)
{
	struct bio *bio;

	bio = bio_alloc(zram->bdev, 1, parent->bi_opf, GFP_NOIO);
	bio->bi_iter.bi_sector = entry * (PAGE_SIZE >> 9);
	__bio_add_page(bio, page, PAGE_SIZE, 0);
	bio_chain(bio, parent);
	submit_bio(bio);
}
#endif

#define PAGE_WB_SIG "page_index="

#define PAGE_WRITEBACK			0
#define HUGE_WRITEBACK			(1<<0)
#define IDLE_WRITEBACK			(1<<1)
#define INCOMPRESSIBLE_WRITEBACK	(1<<2)

static ssize_t writeback_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	unsigned long index = 0;
	struct bio bio;
	struct bio_vec bio_vec;
	struct page *page;
	ssize_t ret = len;
	int mode, err;
	unsigned long blk_idx = 0;

	if (sysfs_streq(buf, "idle"))
		mode = IDLE_WRITEBACK;
	else if (sysfs_streq(buf, "huge"))
		mode = HUGE_WRITEBACK;
	else if (sysfs_streq(buf, "huge_idle"))
		mode = IDLE_WRITEBACK | HUGE_WRITEBACK;
	else if (sysfs_streq(buf, "incompressible"))
		mode = INCOMPRESSIBLE_WRITEBACK;
	else {
		if (strncmp(buf, PAGE_WB_SIG, sizeof(PAGE_WB_SIG) - 1))
			return -EINVAL;

		if (kstrtol(buf + sizeof(PAGE_WB_SIG) - 1, 10, &index) ||
				index >= nr_pages)
			return -EINVAL;

		nr_pages = 1;
		mode = PAGE_WRITEBACK;
	}

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		ret = -EINVAL;
		goto release_init_lock;
	}

	if (!zram->backing_dev) {
		ret = -ENODEV;
		goto release_init_lock;
	}
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
	if (zram->wb_compressed && !dm_charon_single_crypt(zram->bdev->bd_dev)) {
		ret = -EOPNOTSUPP;
		goto release_init_lock;
	}
#endif

	page = alloc_page(GFP_KERNEL);
	if (!page) {
		ret = -ENOMEM;
		goto release_init_lock;
	}

	for (; nr_pages != 0; index++, nr_pages--) {
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
		u16 frame_size = 0;
		u8 frame_priority = 0;
#endif
		spin_lock(&zram->wb_limit_lock);
		if (zram->wb_limit_enable && !zram->bd_wb_limit) {
			spin_unlock(&zram->wb_limit_lock);
			ret = -EIO;
			break;
		}
		spin_unlock(&zram->wb_limit_lock);

		if (!blk_idx) {
			blk_idx = alloc_block_bdev(zram);
			if (!blk_idx) {
				ret = -ENOSPC;
				break;
			}
		}

		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index))
			goto next;

		if (zram_sddc_is_alias(zram, index) ||
		    zram_sddc_is_delta(zram, index) ||
		    zram_test_flag(zram, index, ZRAM_WB) ||
		    zram_test_flag(zram, index, ZRAM_SAME) ||
		    zram_test_flag(zram, index, ZRAM_UNDER_WB))
			goto next;

		if (mode & IDLE_WRITEBACK &&
		    !zram_test_flag(zram, index, ZRAM_IDLE))
			goto next;
		if (mode & HUGE_WRITEBACK &&
		    !zram_test_flag(zram, index, ZRAM_HUGE))
			goto next;
		if (mode & INCOMPRESSIBLE_WRITEBACK &&
		    !zram_test_flag(zram, index, ZRAM_INCOMPRESSIBLE))
			goto next;

		/*
		 * Clearing ZRAM_UNDER_WB is duty of caller.
		 * IOW, zram_free_page never clear it.
		 */
		zram_set_flag(zram, index, ZRAM_UNDER_WB);
		/* Need for hugepage writeback racing */
		zram_set_flag(zram, index, ZRAM_IDLE);
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
		if (zram->wb_compressed)
			frame_size = zram_wb_frame_snapshot(zram, page, index, &frame_priority);
#endif
		zram_slot_unlock(zram, index);
		if (
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
		    !frame_size &&
#endif
		    zram_read_page(zram, page, index, NULL)) {
			zram_slot_lock(zram, index);
			zram_clear_flag(zram, index, ZRAM_UNDER_WB);
			zram_clear_flag(zram, index, ZRAM_IDLE);
			zram_slot_unlock(zram, index);
			continue;
		}

		bio_init(&bio, zram->bdev, &bio_vec, 1,
			 REQ_OP_WRITE | REQ_SYNC);
		bio.bi_iter.bi_sector = blk_idx * (PAGE_SIZE >> 9);
		__bio_add_page(&bio, page, PAGE_SIZE, 0);

		/*
		 * XXX: A single page IO would be inefficient for write
		 * but it would be not bad as starter.
		 */
		err = submit_bio_wait(&bio);
		if (err) {
			zram_slot_lock(zram, index);
			zram_clear_flag(zram, index, ZRAM_UNDER_WB);
			zram_clear_flag(zram, index, ZRAM_IDLE);
			zram_slot_unlock(zram, index);
			/*
			 * BIO errors are not fatal, we continue and simply
			 * attempt to writeback the remaining objects (pages).
			 * At the same time we need to signal user-space that
			 * some writes (at least one, but also could be all of
			 * them) were not successful and we do so by returning
			 * the most recent BIO error.
			 */
			ret = err;
			continue;
		}

		atomic64_inc(&zram->stats.bd_writes);
		/*
		 * We released zram_slot_lock so need to check if the slot was
		 * changed. If there is freeing for the slot, we can catch it
		 * easily by zram_allocated.
		 * A subtle case is the slot is freed/reallocated/marked as
		 * ZRAM_IDLE again. To close the race, idle_store doesn't
		 * mark ZRAM_IDLE once it found the slot was ZRAM_UNDER_WB.
		 * Thus, we could close the race by checking ZRAM_IDLE bit.
		 */
		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index) ||
			  !zram_test_flag(zram, index, ZRAM_IDLE)) {
			zram_clear_flag(zram, index, ZRAM_UNDER_WB);
			zram_clear_flag(zram, index, ZRAM_IDLE);
			goto next;
		}

		zram_free_page(zram, index);
		zram_clear_flag(zram, index, ZRAM_UNDER_WB);
		zram_set_flag(zram, index, ZRAM_WB);
		zram_set_element(zram, index, blk_idx);
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
		if (frame_size) {
			zram_set_obj_size(zram, index, frame_size);
			zram_set_priority(zram, index, frame_priority);
		}
#endif
		blk_idx = 0;
		atomic64_inc(&zram->stats.pages_stored);
		spin_lock(&zram->wb_limit_lock);
		if (zram->wb_limit_enable && zram->bd_wb_limit > 0)
			zram->bd_wb_limit -=  1UL << (PAGE_SHIFT - 12);
		spin_unlock(&zram->wb_limit_lock);
next:
		zram_slot_unlock(zram, index);
	}

	if (blk_idx)
		free_block_bdev(zram, blk_idx);
	__free_page(page);
release_init_lock:
	up_read(&zram->init_lock);

	return ret;
}

struct zram_work {
	struct work_struct work;
	struct zram *zram;
	unsigned long entry;
	struct page *page;
	int error;
};

static void zram_sync_read(struct work_struct *work)
{
	struct zram_work *zw = container_of(work, struct zram_work, work);
	struct bio_vec bv;
	struct bio bio;

	bio_init(&bio, zw->zram->bdev, &bv, 1, REQ_OP_READ);
	bio.bi_iter.bi_sector = zw->entry * (PAGE_SIZE >> 9);
	__bio_add_page(&bio, zw->page, PAGE_SIZE, 0);
	zw->error = submit_bio_wait(&bio);
}

/*
 * Block layer want one ->submit_bio to be active at a time, so if we use
 * chained IO with parent IO in same context, it's a deadlock. To avoid that,
 * use a worker thread context.
 */
static int read_from_bdev_sync(struct zram *zram, struct page *page,
				unsigned long entry)
{
	struct zram_work work;

	work.page = page;
	work.zram = zram;
	work.entry = entry;

	INIT_WORK_ONSTACK(&work.work, zram_sync_read);
	queue_work(system_unbound_wq, &work.work);
	flush_work(&work.work);
	destroy_work_on_stack(&work.work);

	return work.error;
}

#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
static int read_from_bdev_pinned(struct zram *zram, struct page *page,
				unsigned long entry, struct bio *parent,
				struct zram_wb_read_ctx *ctx)
{
	struct bio *bio;
	int ret;

	atomic64_inc(&zram->stats.bd_reads);
	if (!parent) {
		ret = IS_ENABLED(ZRAM_PARTIAL_IO) ?
			read_from_bdev_sync(zram, page, entry) : -EIO;
		free_block_bdev(zram, entry);
		return ret;
	}

	ctx->zram = zram;
	ctx->parent = parent;
	ctx->entry = entry;
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
	ctx->bounce = NULL;
	if (ctx->size || ctx->packed) {
		ctx->bounce = alloc_page(GFP_NOIO);
		if (!ctx->bounce) {
			free_block_bdev(zram, entry);
			kfree(ctx);
			return -ENOMEM;
		}
		ctx->destination = page;
		page = ctx->bounce;
		INIT_WORK(&ctx->work, zram_wb_decode_work);
	}
#endif
	bio = bio_alloc(zram->bdev, 1, parent->bi_opf, GFP_NOIO);
	bio->bi_iter.bi_sector = entry * (PAGE_SIZE >> 9);
	__bio_add_page(bio, page, PAGE_SIZE, 0);
	bio->bi_private = ctx;
	bio->bi_end_io = zram_wb_read_done;
	bio_inc_remaining(parent);
	submit_bio(bio);
	return 0;
}
#else
static int read_from_bdev(struct zram *zram, struct page *page,
			unsigned long entry, struct bio *parent)
{
	atomic64_inc(&zram->stats.bd_reads);
	if (!parent) {
		if (WARN_ON_ONCE(!IS_ENABLED(ZRAM_PARTIAL_IO)))
			return -EIO;
		return read_from_bdev_sync(zram, page, entry);
	}
	read_from_bdev_async(zram, page, entry, parent);
	return 0;
}
#endif
#else
static inline void reset_bdev(struct zram *zram) {};
static int read_from_bdev(struct zram *zram, struct page *page,
			unsigned long entry, struct bio *parent)
{
	return -EIO;
}

static void free_block_bdev(struct zram *zram, unsigned long blk_idx) {};
#endif

#ifdef CONFIG_ZRAM_MEMORY_TRACKING

static struct dentry *zram_debugfs_root;

static void zram_debugfs_create(void)
{
	zram_debugfs_root = debugfs_create_dir("zram", NULL);
}

static void zram_debugfs_destroy(void)
{
	debugfs_remove_recursive(zram_debugfs_root);
}

static ssize_t read_block_state(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	char *kbuf;
	ssize_t index, written = 0;
	struct zram *zram = file->private_data;
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	struct timespec64 ts;

	kbuf = kvmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		kvfree(kbuf);
		return -EINVAL;
	}

	for (index = *ppos; index < nr_pages; index++) {
		int copied;

		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index))
			goto next;

		ts = ktime_to_timespec64(zram->table[index].ac_time);
		copied = snprintf(kbuf + written, count,
			"%12zd %12lld.%06lu %c%c%c%c%c%c\n",
			index, (s64)ts.tv_sec,
			ts.tv_nsec / NSEC_PER_USEC,
			zram_test_flag(zram, index, ZRAM_SAME) ? 's' : '.',
			zram_test_flag(zram, index, ZRAM_WB) ? 'w' : '.',
			zram_test_flag(zram, index, ZRAM_HUGE) ? 'h' : '.',
			zram_test_flag(zram, index, ZRAM_IDLE) ? 'i' : '.',
			zram_get_priority(zram, index) ? 'r' : '.',
			zram_test_flag(zram, index,
				       ZRAM_INCOMPRESSIBLE) ? 'n' : '.');

		if (count <= copied) {
			zram_slot_unlock(zram, index);
			break;
		}
		written += copied;
		count -= copied;
next:
		zram_slot_unlock(zram, index);
		*ppos += 1;
	}

	up_read(&zram->init_lock);
	if (copy_to_user(buf, kbuf, written))
		written = -EFAULT;
	kvfree(kbuf);

	return written;
}

static const struct file_operations proc_zram_block_state_op = {
	.open = simple_open,
	.read = read_block_state,
	.llseek = default_llseek,
};

static void zram_debugfs_register(struct zram *zram)
{
	if (!zram_debugfs_root)
		return;

	zram->debugfs_dir = debugfs_create_dir(zram->disk->disk_name,
						zram_debugfs_root);
	debugfs_create_file("block_state", 0400, zram->debugfs_dir,
				zram, &proc_zram_block_state_op);
}

static void zram_debugfs_unregister(struct zram *zram)
{
	debugfs_remove_recursive(zram->debugfs_dir);
}
#else
static void zram_debugfs_create(void) {};
static void zram_debugfs_destroy(void) {};
static void zram_debugfs_register(struct zram *zram) {};
static void zram_debugfs_unregister(struct zram *zram) {};
#endif

/*
 * We switched to per-cpu streams and this attr is not needed anymore.
 * However, we will keep it around for some time, because:
 * a) we may revert per-cpu streams in the future
 * b) it's visible to user space and we need to follow our 2 years
 *    retirement rule; but we already have a number of 'soon to be
 *    altered' attrs, so max_comp_streams need to wait for the next
 *    layoff cycle.
 */
static ssize_t max_comp_streams_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", num_online_cpus());
}

static ssize_t max_comp_streams_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	return len;
}

static void comp_algorithm_set(struct zram *zram, u32 prio, const char *alg)
{
	/* Do not free statically defined compression algorithms */
	if (zram->comp_algs[prio] != default_compressor)
		kfree(zram->comp_algs[prio]);

	zram->comp_algs[prio] = alg;
}

static ssize_t __comp_algorithm_show(struct zram *zram, u32 prio, char *buf)
{
	ssize_t sz;

	down_read(&zram->init_lock);
	sz = zcomp_available_show(zram->comp_algs[prio], buf);
	up_read(&zram->init_lock);

	return sz;
}

static int __comp_algorithm_store(struct zram *zram, u32 prio, const char *buf)
{
	char *compressor;
	size_t sz;

	sz = strlen(buf);
	if (sz >= CRYPTO_MAX_ALG_NAME)
		return -E2BIG;

	compressor = kstrdup(buf, GFP_KERNEL);
	if (!compressor)
		return -ENOMEM;

	/* ignore trailing newline */
	if (sz > 0 && compressor[sz - 1] == '\n')
		compressor[sz - 1] = 0x00;

	if (!zcomp_available_algorithm(compressor)) {
		kfree(compressor);
		return -EINVAL;
	}

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		up_write(&zram->init_lock);
		kfree(compressor);
		pr_info("Can't change algorithm for initialized device\n");
		return -EBUSY;
	}

	comp_algorithm_set(zram, prio, compressor);
	up_write(&zram->init_lock);
	return 0;
}

static ssize_t comp_algorithm_show(struct device *dev,
				   struct device_attribute *attr,
				   char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return __comp_algorithm_show(zram, ZRAM_PRIMARY_COMP, buf);
}

static ssize_t comp_algorithm_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf,
				    size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	int ret;

	ret = __comp_algorithm_store(zram, ZRAM_PRIMARY_COMP, buf);
	return ret ? ret : len;
}

#ifdef CONFIG_ZRAM_MULTI_COMP
static ssize_t recomp_algorithm_show(struct device *dev,
				     struct device_attribute *attr,
				     char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t sz = 0;
	u32 prio;

	for (prio = ZRAM_SECONDARY_COMP; prio < ZRAM_MAX_COMPS; prio++) {
		if (!zram->comp_algs[prio])
			continue;

		sz += scnprintf(buf + sz, PAGE_SIZE - sz - 2, "#%d: ", prio);
		sz += __comp_algorithm_show(zram, prio, buf + sz);
	}

	return sz;
}

static ssize_t recomp_algorithm_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf,
				      size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	int prio = ZRAM_SECONDARY_COMP;
	char *args, *param, *val;
	char *alg = NULL;
	int ret;

	args = skip_spaces(buf);
	while (*args) {
		args = next_arg(args, &param, &val);

		if (!val || !*val)
			return -EINVAL;

		if (!strcmp(param, "algo")) {
			alg = val;
			continue;
		}

		if (!strcmp(param, "priority")) {
			ret = kstrtoint(val, 10, &prio);
			if (ret)
				return ret;
			continue;
		}
	}

	if (!alg)
		return -EINVAL;

	if (prio < ZRAM_SECONDARY_COMP || prio >= ZRAM_MAX_COMPS)
		return -EINVAL;

	ret = __comp_algorithm_store(zram, prio, alg);
	return ret ? ret : len;
}
#endif

static ssize_t compact_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}

	zs_compact(zram->mem_pool);
	up_read(&zram->init_lock);

	return len;
}

static ssize_t io_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			"%8llu %8llu 0 %8llu\n",
			(u64)atomic64_read(&zram->stats.failed_reads),
			(u64)atomic64_read(&zram->stats.failed_writes),
			(u64)atomic64_read(&zram->stats.notify_free));
	up_read(&zram->init_lock);

	return ret;
}

static ssize_t mm_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	struct zs_pool_stats pool_stats;
	u64 orig_size, mem_used = 0;
	long max_used;
	ssize_t ret;

	memset(&pool_stats, 0x00, sizeof(struct zs_pool_stats));

	down_read(&zram->init_lock);
	if (init_done(zram)) {
		mem_used = zs_get_total_pages(zram->mem_pool);
		zs_pool_stats(zram->mem_pool, &pool_stats);
	}

	orig_size = atomic64_read(&zram->stats.pages_stored);
	max_used = atomic_long_read(&zram->stats.max_used_pages);

	ret = scnprintf(buf, PAGE_SIZE,
			"%8llu %8llu %8llu %8lu %8ld %8llu %8lu %8llu %8llu\n",
			orig_size << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.compr_data_size),
			mem_used << PAGE_SHIFT,
			zram->limit_pages << PAGE_SHIFT,
			max_used << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.same_pages),
			atomic_long_read(&pool_stats.pages_compacted),
			(u64)atomic64_read(&zram->stats.huge_pages),
			(u64)atomic64_read(&zram->stats.huge_pages_since));
	up_read(&zram->init_lock);

	return ret;
}


#ifdef CONFIG_ZRAM_WRITEBACK
#define FOUR_K(x) ((x) * (1 << (PAGE_SHIFT - 12)))
static ssize_t bd_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
		"%8llu %8llu %8llu\n",
			FOUR_K((u64)atomic64_read(&zram->stats.bd_count)),
			FOUR_K((u64)atomic64_read(&zram->stats.bd_reads)),
			FOUR_K((u64)atomic64_read(&zram->stats.bd_writes)));
	up_read(&zram->init_lock);

	return ret;
}
#endif

static ssize_t debug_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	int version = 1;
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			"version: %d\n%8llu %8llu\n",
			version,
			(u64)atomic64_read(&zram->stats.writestall),
			(u64)atomic64_read(&zram->stats.miss_free));
	up_read(&zram->init_lock);

	return ret;
}

#ifdef CONFIG_ZRAM_CHARON_SDDC_SHADOW
/* Bounded per-device state. A bucket collision only drops a sample. */
#define ZRAM_SHADOW_EPOCHS 256U
#define ZRAM_SHADOW_OWNER_TAGS 32U
struct zram_shadow_owner_tag {
	u64 serial;
	u64 generation;
	u32 slot;
};
struct zram_sddc_shadow {
	struct charon_observer observer;
	struct page *scratch;
	spinlock_t epoch_lock;
	u64 epoch[ZRAM_SHADOW_EPOCHS];
#ifdef CONFIG_ZRAM_CHARON_SWAP_OWNER
	atomic64_t owner_observed;
	atomic64_t owner_tagged;
	struct zram_shadow_owner_tag owner_tags[ZRAM_SHADOW_OWNER_TAGS];
#endif
};

static int zram_read_from_zspool(struct zram *zram, struct page *page, u32 index);
static int zram_shadow_observe(void *owner, const struct charon_observe_job *job);

static u64 zram_shadow_epoch(struct zram_sddc_shadow *s, u32 index, bool advance)
{
	unsigned long flags;
	u64 *epoch = &s->epoch[index % ZRAM_SHADOW_EPOCHS];
	u64 value;

	spin_lock_irqsave(&s->epoch_lock, flags);
	/* Saturation disables sampling for this bucket until device reset. */
	if (advance && *epoch != U64_MAX)
		++*epoch;
	value = *epoch;
	spin_unlock_irqrestore(&s->epoch_lock, flags);
	return value;
}

static bool zram_shadow_eligible(struct zram *zram, u32 index)
{
	return zram_get_handle(zram, index) &&
	       !zram_sddc_is_alias(zram, index) &&
	       !zram_sddc_is_delta(zram, index) &&
	       !zram_test_flag(zram, index, ZRAM_SAME) &&
	       !zram_test_flag(zram, index, ZRAM_HUGE) &&
	       !zram_test_flag(zram, index, ZRAM_WB) &&
	       !zram_test_flag(zram, index, ZRAM_UNDER_WB);
}

static void zram_shadow_invalidate(struct zram *zram, u32 index)
{
	if (zram->sddc_shadow)
		zram_shadow_epoch(zram->sddc_shadow, index, true);
}

/* Called under the existing slot lock after a successful ordinary write. */
static void zram_shadow_written(struct zram *zram, u32 index)
{
	struct zram_sddc_shadow *s = zram->sddc_shadow;
	struct charon_observe_job job = { .slot = index };

	if (!s || !zram_shadow_eligible(zram, index))
		return;

	/* Domain zero is unknown, not a shared domain. No base or record is
	 * created: generic block I/O does not carry trusted page ownership.
	 */
	job.generation = zram_shadow_epoch(s, index, false);
	if (job.generation && job.generation != U64_MAX)
		charon_observer_submit(&s->observer, &job);
}

static int zram_shadow_start(struct zram *zram)
{
	struct zram_sddc_shadow *s;
	int ret;

	if (!zram->sddc_shadow_requested)
		return 0;

	s = kzalloc(sizeof(*s), GFP_NOIO);
	if (!s)
		return -ENOMEM;
	s->scratch = alloc_page(GFP_NOIO | __GFP_ZERO);
	if (!s->scratch) {
		kfree(s);
		return -ENOMEM;
	}
	spin_lock_init(&s->epoch_lock);
	ret = charon_observer_init(&s->observer, zram, zram_shadow_observe);
	if (ret) {
		__free_page(s->scratch);
		kfree(s);
		return ret;
	}
	zram->sddc_shadow = s;
	return 0;
}

static void zram_shadow_stop(struct zram *zram)
{
	struct zram_sddc_shadow *s = zram->sddc_shadow;

	if (!s)
		return;
	/* Caller has quiesced normal I/O; the callback takes no init_lock. */
	charon_observer_stop(&s->observer);
	zram->sddc_shadow = NULL;
	__free_page(s->scratch);
	kfree(s);
}

static ssize_t charon_sddc_shadow_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	bool requested;

	down_read(&zram->init_lock);
	requested = zram->sddc_shadow_requested;
	up_read(&zram->init_lock);
	return sysfs_emit(buf, "%u\n", requested);
}

static ssize_t charon_sddc_shadow_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	bool requested;
	int ret;

	ret = kstrtobool(buf, &requested);
	if (ret)
		return ret;
	down_write(&zram->init_lock);
	if (init_done(zram))
		ret = -EBUSY;
	else
		zram->sddc_shadow_requested = requested;
	up_write(&zram->init_lock);
	if (ret)
		return ret;
	return len;
}

static ssize_t charon_sddc_shadow_stat_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	struct charon_observer *o;
	unsigned long flags;
	u64 accepted, completed, stale, failed, full;
	ssize_t len;

	down_read(&zram->init_lock);
	if (!zram->sddc_shadow) {
		len = sysfs_emit(buf, "accepted=0 completed=0 stale=0 failed=0 full=0\n");
		goto out;
	}

	o = &zram->sddc_shadow->observer;
	spin_lock_irqsave(&o->lock, flags);
	accepted = o->accepted;
	completed = o->completed;
	stale = o->stale;
	failed = o->failed;
	full = o->full;
	spin_unlock_irqrestore(&o->lock, flags);
	len = sysfs_emit(buf, "accepted=%llu completed=%llu stale=%llu failed=%llu full=%llu\n",
			 (unsigned long long)accepted, (unsigned long long)completed,
			 (unsigned long long)stale, (unsigned long long)failed,
			 (unsigned long long)full);
out:
	up_read(&zram->init_lock);
	return len;
}

static DEVICE_ATTR(charon_sddc_shadow, 0600, charon_sddc_shadow_show,
		   charon_sddc_shadow_store);
static DEVICE_ATTR(charon_sddc_shadow_stat, 0400, charon_sddc_shadow_stat_show,
		   NULL);
#else
static inline void zram_shadow_invalidate(struct zram *zram, u32 index) {}
static inline void zram_shadow_written(struct zram *zram, u32 index) {}
static inline int zram_shadow_start(struct zram *zram) { return 0; }
static inline void zram_shadow_stop(struct zram *zram) {}
#endif


#ifdef CONFIG_ZRAM_CHARON_SWAP_OWNER
/*
 * Scope is caller-stack storage from the synchronous MM path. The matching
 * lock never nests under a slot lock, and the owner ref is dropped outside it.
 */
#define ZRAM_OWNER_SCOPES 16
static struct charon_swap_owner *zram_owner_scopes[ZRAM_OWNER_SCOPES];
static DEFINE_SPINLOCK(zram_owner_lock);

static bool zram_owner_single_page(struct bio *bio)
{
	struct bio_vec bv;

	if (bio_op(bio) != REQ_OP_WRITE || !(bio->bi_opf & REQ_SWAP) ||
	    bio->bi_iter.bi_size != PAGE_SIZE ||
	    (bio->bi_iter.bi_sector & (SECTORS_PER_PAGE - 1)))
		return false;
	bv = bio_iter_iovec(bio, bio->bi_iter);
	return bv.bv_len == PAGE_SIZE && !bv.bv_offset;
}

void charon_swap_owner_begin(struct charon_swap_owner *scope, struct bio *bio,
			     struct folio *folio)
{
	struct cgroup_subsys_state *css;
	struct mem_cgroup *memcg;
	struct zram *zram;
	unsigned long flags;
	unsigned int i;

	if (bio->bi_bdev->bd_disk->fops != &zram_devops ||
	    bdev_is_partition(bio->bi_bdev) || !zram_owner_single_page(bio) ||
	    !folio_test_locked(folio) || !folio_test_anon(folio) ||
	    !folio_test_swapcache(folio) || folio_test_ksm(folio) ||
	    folio_nr_pages(folio) != 1 ||
	    mem_cgroup_disabled() || !cgroup_subsys_on_dfl(memory_cgrp_subsys))
		return;

	zram = bio->bi_bdev->bd_disk->private_data;
	if (!READ_ONCE(zram->sddc_shadow))
		return;

	/* For this anonymous folio the folio lock stabilizes its charge. */
	memcg = folio_memcg(folio);
	if (!memcg || mem_cgroup_is_root(memcg))
		return;
	css = &memcg->css;
	if (!css_tryget_online(css))
		return;

	spin_lock_irqsave(&zram_owner_lock, flags);
	for (i = 0; i < ZRAM_OWNER_SCOPES; i++) {
		if (zram_owner_scopes[i])
			continue;
		scope->bio = bio;
		scope->bdev = bio->bi_bdev;
		scope->page = &folio->page;
		scope->css = css;
		scope->submitter = current;
		scope->sector = bio->bi_iter.bi_sector;
		zram_owner_scopes[i] = scope;
		break;
	}
	spin_unlock_irqrestore(&zram_owner_lock, flags);
	if (i == ZRAM_OWNER_SCOPES)
		css_put(css);
}

void charon_swap_owner_end(struct charon_swap_owner *scope)
{
	unsigned long flags;
	unsigned int i;

	if (!scope->css)
		return;

	spin_lock_irqsave(&zram_owner_lock, flags);
	for (i = 0; i < ZRAM_OWNER_SCOPES; i++) {
		if (zram_owner_scopes[i] == scope) {
			zram_owner_scopes[i] = NULL;
			break;
		}
	}
	spin_unlock_irqrestore(&zram_owner_lock, flags);
	css_put(scope->css);
	scope->css = NULL;
}

/* Copy an accounting domain token before acquiring a slot lock. */
static u64 zram_owner_capture(struct zram *zram, struct bio *bio)
{
	u64 serial = 0;
	unsigned long flags;
	unsigned int i;

	if (!READ_ONCE(zram->sddc_shadow) || !zram_owner_single_page(bio))
		return 0;

	spin_lock_irqsave(&zram_owner_lock, flags);
	for (i = 0; i < ZRAM_OWNER_SCOPES; i++) {
		struct charon_swap_owner *scope = zram_owner_scopes[i];

		if (!scope || scope->bio != bio || scope->bdev != bio->bi_bdev ||
		    scope->sector != bio->bi_iter.bi_sector ||
		    scope->submitter != current ||
		    scope->page != bio_iter_iovec(bio, bio->bi_iter).bv_page)
			continue;
		if ((READ_ONCE(scope->css->flags) & CSS_ONLINE) &&
		    !css_is_dying(scope->css))
			serial = READ_ONCE(scope->css->serial_nr);
		break;
	}
	spin_unlock_irqrestore(&zram_owner_lock, flags);
	return serial;
}

/* Publish as part of the successful slot write, under that slot lock. */
static void zram_owner_record(struct zram *zram, u32 index, u64 serial)
{
	struct zram_sddc_shadow *s = zram->sddc_shadow;
	struct zram_shadow_owner_tag *tag;
	unsigned long flags;
	u64 gen;

	if (!s || !serial)
		return;
	atomic64_inc(&s->owner_observed);
	if (!zram_shadow_eligible(zram, index))
		return;

	spin_lock_irqsave(&s->epoch_lock, flags);
	gen = s->epoch[index % ZRAM_SHADOW_EPOCHS];
	if (gen && gen != U64_MAX) {
		tag = &s->owner_tags[index % ZRAM_SHADOW_OWNER_TAGS];
		*tag = (struct zram_shadow_owner_tag) {
			.serial = serial, .generation = gen, .slot = index,
		};
		atomic64_inc(&s->owner_tagged);
	}
	spin_unlock_irqrestore(&s->epoch_lock, flags);
}

/*
 * The token is bookkeeping, not an application identity or offline check.
 * No CSS reference or numeric reusable cgroup ID is retained.
 */
static u64 __maybe_unused zram_owner_lookup(struct zram *zram, u32 index)
{
	struct zram_sddc_shadow *s = zram->sddc_shadow;
	const struct zram_shadow_owner_tag *tag;
	unsigned long flags;
	u64 gen, serial = 0;

	if (!s)
		return 0;
	spin_lock_irqsave(&s->epoch_lock, flags);
	gen = s->epoch[index % ZRAM_SHADOW_EPOCHS];
	tag = &s->owner_tags[index % ZRAM_SHADOW_OWNER_TAGS];
	if (gen && gen != U64_MAX && tag->slot == index &&
	    tag->generation == gen)
		serial = tag->serial;
	spin_unlock_irqrestore(&s->epoch_lock, flags);
	return serial;
}

static ssize_t charon_swap_owner_stat_show(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	u64 observed = 0;

	down_read(&zram->init_lock);
	if (zram->sddc_shadow)
		observed = atomic64_read(&zram->sddc_shadow->owner_observed);
	up_read(&zram->init_lock);
	return sysfs_emit(buf, "observed=%llu\n", observed);
}
static DEVICE_ATTR(charon_swap_owner_stat, 0400, charon_swap_owner_stat_show,
		   NULL);
static ssize_t charon_swap_owner_tags_show(struct device *dev,
					   struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	u64 tagged = 0;

	down_read(&zram->init_lock);
	if (zram->sddc_shadow)
		tagged = atomic64_read(&zram->sddc_shadow->owner_tagged);
	up_read(&zram->init_lock);
	return sysfs_emit(buf, "tagged=%llu\n", tagged);
}
static DEVICE_ATTR(charon_swap_owner_tags, 0400, charon_swap_owner_tags_show,
		   NULL);
#else
static inline u64 zram_owner_capture(struct zram *zram, struct bio *bio) { return 0; }
static inline void zram_owner_record(struct zram *zram, u32 index, u64 serial) {}
#endif

static DEVICE_ATTR_RO(io_stat);
static DEVICE_ATTR_RO(mm_stat);
#ifdef CONFIG_ZRAM_WRITEBACK
static DEVICE_ATTR_RO(bd_stat);
#endif
static DEVICE_ATTR_RO(debug_stat);

static void zram_meta_free(struct zram *zram, u64 disksize)
{
	size_t num_pages = disksize >> PAGE_SHIFT;
	size_t index;

	if (!zram->table)
		return;

	zram_shadow_stop(zram);

	/* Free all pages that are still in this zram device */
	for (index = 0; index < num_pages; index++)
		zram_free_page(zram, index);
#ifdef CONFIG_ZRAM_CHARON_SDDC_ALIAS_FIXTURE
	WARN_ON_ONCE(atomic_read(&zram->alias_slots));
#endif
#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
	zram_sddc_delta_destroy(zram->sddc_delta);
	zram->sddc_delta = NULL;
#endif

	zs_destroy_pool(zram->mem_pool);
	vfree(zram->table);
	zram->table = NULL;
}

static bool zram_meta_alloc(struct zram *zram, u64 disksize)
{
	size_t num_pages;

	num_pages = disksize >> PAGE_SHIFT;
	zram->table = vzalloc(array_size(num_pages, sizeof(*zram->table)));
	if (!zram->table)
		return false;

	zram->mem_pool = zs_create_pool(zram->disk->disk_name);
	if (!zram->mem_pool) {
		vfree(zram->table);
		zram->table = NULL;
		return false;
	}

	if (!huge_class_size)
		huge_class_size = zs_huge_class_size(zram->mem_pool);
	return true;
}

/*
 * To protect concurrent access to the same index entry,
 * caller should hold this table index entry's bit_spinlock to
 * indicate this index entry is accessing.
 */
static void zram_free_page(struct zram *zram, size_t index)
{
	unsigned long handle;

	zram_shadow_invalidate(zram, index);

#ifdef CONFIG_ZRAM_TRACK_ENTRY_ACTIME
	zram->table[index].ac_time = 0;
#endif
	if (zram_test_flag(zram, index, ZRAM_IDLE))
		zram_clear_flag(zram, index, ZRAM_IDLE);

	if (zram_test_flag(zram, index, ZRAM_HUGE)) {
		zram_clear_flag(zram, index, ZRAM_HUGE);
		atomic64_dec(&zram->stats.huge_pages);
	}

	if (zram_test_flag(zram, index, ZRAM_INCOMPRESSIBLE))
		zram_clear_flag(zram, index, ZRAM_INCOMPRESSIBLE);

	zram_set_priority(zram, index, 0);

	if (zram_test_flag(zram, index, ZRAM_WB)) {
		zram_clear_flag(zram, index, ZRAM_WB);
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
		zram_clear_flag(zram, index, ZRAM_WB_PACKED);
#endif
		free_block_bdev(zram, zram_get_element(zram, index));
		goto out;
	}

	/*
	 * No memory is allocated for same element filled pages.
	 * Simply clear same page flag.
	 */
	if (zram_test_flag(zram, index, ZRAM_SAME)) {
		zram_clear_flag(zram, index, ZRAM_SAME);
		atomic64_dec(&zram->stats.same_pages);
		goto out;
	}

#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
	if (zram_sddc_is_delta(zram, index)) {
		struct zram_sddc_delta_fixture *d = zram->sddc_delta;
		struct charon_sddc_record *record;

		spin_lock(&d->state_lock);
		charon_sddc_slot_invalidate(&d->slots[index - ZRAM_DELTA_FIRST],
					   ZRAM_DELTA_DOMAIN, &record);
		charon_sddc_record_put(record);
		/* The immutable shared base is kept until its last record drops. */
		charon_sddc_pool_trim(&d->pool);
		spin_unlock(&d->state_lock);
		goto out;
	}
#endif
	handle = zram_get_handle(zram, index);
	if (!handle)
		return;

#ifdef CONFIG_ZRAM_CHARON_SDDC_ALIAS_FIXTURE
	if (zram_sddc_is_alias(zram, index)) {
		unsigned int bit = BIT(index - 1);
		unsigned int previous = atomic_fetch_andnot(bit, &zram->alias_slots);

		/* The surviving slot still owns the immutable zsmalloc handle. */
		if (previous & ~bit)
			goto out;
	}
#endif
	zs_free(zram->mem_pool, handle);

	atomic64_sub(zram_get_obj_size(zram, index),
			&zram->stats.compr_data_size);
out:
	atomic64_dec(&zram->stats.pages_stored);
	zram_set_handle(zram, index, 0);
	zram_set_obj_size(zram, index, 0);
	WARN_ON_ONCE(zram->table[index].flags &
		~(1UL << ZRAM_LOCK | 1UL << ZRAM_UNDER_WB));
}

#if defined(CONFIG_ZRAM_CHARON_SDDC_SHADOW) && defined(CONFIG_ZRAM_CHARON_SDDC_KUNIT_TEST)
static void zram_shadow_epoch_test(struct kunit *test)
{
	struct zram_table_entry entry = {};
	struct zram zram = { .table = &entry };
	struct zram_sddc_shadow *s;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	spin_lock_init(&s->epoch_lock);
	zram.sddc_shadow = s;
	KUNIT_EXPECT_EQ(test, zram_shadow_epoch(s, 0, false), 0ULL);
	zram_slot_lock(&zram, 0);
	zram_free_page(&zram, 0);
	zram_slot_unlock(&zram, 0);
	KUNIT_EXPECT_EQ(test, zram_shadow_epoch(s, 0, false), 1ULL);
	KUNIT_EXPECT_EQ(test, zram_shadow_epoch(s, 1, false), 0ULL);
	KUNIT_EXPECT_EQ(test, zram_shadow_epoch(s, ZRAM_SHADOW_EPOCHS, true), 2ULL);
	KUNIT_EXPECT_EQ(test, zram_shadow_epoch(s, 0, false), 2ULL);

	s->epoch[0] = U64_MAX - 1;
	KUNIT_EXPECT_EQ(test, zram_shadow_epoch(s, 0, true), U64_MAX);
	KUNIT_EXPECT_EQ(test, zram_shadow_epoch(s, 0, true), U64_MAX);
}

static void zram_shadow_state_test(struct kunit *test)
{
	struct zram_table_entry entry = {};
	struct zram zram = { .table = &entry };
	const enum zram_pageflags excluded[] = {
		ZRAM_SAME, ZRAM_HUGE, ZRAM_WB, ZRAM_UNDER_WB,
	};
	unsigned int i;

	KUNIT_EXPECT_FALSE(test, zram_shadow_eligible(&zram, 0));
	entry.handle = 1;
	KUNIT_EXPECT_TRUE(test, zram_shadow_eligible(&zram, 0));
	entry.flags = BIT(ZRAM_IDLE);
	KUNIT_EXPECT_TRUE(test, zram_shadow_eligible(&zram, 0));
	for (i = 0; i < ARRAY_SIZE(excluded); i++) {
		entry.flags = BIT(excluded[i]);
		KUNIT_EXPECT_FALSE(test, zram_shadow_eligible(&zram, 0));
	}
}

#ifdef CONFIG_ZRAM_MULTI_COMP
static void zram_recompress_scan_window_test(struct kunit *test)
{
	unsigned long end = 16;

	KUNIT_EXPECT_EQ(test, zram_recompress_scan_window(16, false, false,
							 0, 0, &end), 0);
	KUNIT_EXPECT_EQ(test, end, 16UL);
	KUNIT_EXPECT_EQ(test, zram_recompress_scan_window(16, true, true,
							 12, 4, &end), 0);
	KUNIT_EXPECT_EQ(test, end, 16UL);
	KUNIT_EXPECT_EQ(test, zram_recompress_scan_window(16, true, false,
							 0, 0, &end), -EINVAL);
	KUNIT_EXPECT_EQ(test, zram_recompress_scan_window(16, true, true,
							 15, 2, &end), -EINVAL);
	KUNIT_EXPECT_EQ(test, zram_recompress_scan_window(65536, true, true,
							 0, 4097, &end), -EINVAL);
	KUNIT_EXPECT_EQ(test, zram_recompress_scan_window(16, true, true,
							 ULONG_MAX, 1, &end), -EINVAL);
}
#endif


#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
static void zram_wb_reference_test(struct kunit *test)
{
	DECLARE_BITMAP(bits, 8) = { 0 };
	refcount_t refs[8];
	struct zram zram = { .nr_pages = 8, .bitmap = bits, .wb_refs = refs };
	unsigned long block;

	block = alloc_block_bdev(&zram);
	KUNIT_ASSERT_EQ(test, block, 1UL);
	KUNIT_ASSERT_TRUE(test, refcount_inc_not_zero(&refs[block]));
	KUNIT_EXPECT_EQ(test, refcount_read(&refs[block]), 2U);
	free_block_bdev(&zram, block);
	KUNIT_EXPECT_TRUE(test, test_bit(block, bits));
	KUNIT_EXPECT_EQ(test, atomic64_read(&zram.stats.bd_count), 1LL);
	free_block_bdev(&zram, block);
	KUNIT_EXPECT_FALSE(test, test_bit(block, bits));
	KUNIT_EXPECT_EQ(test, atomic64_read(&zram.stats.bd_count), 0LL);
	KUNIT_EXPECT_EQ(test, refcount_read(&refs[block]), 0U);
}
#endif


#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
/*
 * Research pack ownership only: the writer has sole access to the block until
 * I/O succeeds and all slots have been revalidated with their locks held.
 * Success converts that writer reference to one credit per slot, before any
 * slot becomes visible. This helper neither submits I/O nor publishes slots.
 */
struct zram_wb_pack_reservation {
	unsigned long entry;
	u8 slots;
};

static int zram_wb_pack_reserve(struct zram *zram,
				struct zram_wb_pack_reservation *res, u8 count)
{
	if (res->entry || !charon_pack_count_valid(count))
		return -EINVAL;
	res->entry = alloc_block_bdev(zram);
	if (!res->entry)
		return -ENOSPC;
	res->slots = count;
	return 0;
}

static int zram_wb_pack_finish(struct zram *zram,
			       struct zram_wb_pack_reservation *res,
			       int io_error, bool slots_valid, unsigned long *entry)
{
	unsigned long block = res->entry;
	u8 slots = res->slots;

	*entry = 0;
	if (!block || !charon_pack_count_valid(slots))
		return -EINVAL;
	res->entry = 0;
	res->slots = 0;
	if (io_error || !slots_valid) {
		free_block_bdev(zram, block);
		return io_error ? io_error : -EAGAIN;
	}
	refcount_add(slots - 1, &zram->wb_refs[block]);
	*entry = block;
	return 0;
}

/* Revalidate all real slot identities with no waiting or partial lock result. */
struct zram_wb_pack_slot {
	u64 generation;
	unsigned long handle;
	u32 index;
	u16 size;
	u8 priority;
};

static void zram_wb_pack_unlock(struct zram *zram,
			       const struct zram_wb_pack_slot *slots, unsigned int n)
{
	while (n)
		zram_slot_unlock(zram, slots[--n].index);
}

/*
 * Caller holds init_lock to pin disk metadata and the shadow context. On
 * success the caller owns all slot locks; on failure it owns none. The
 * handle value is only compared under lock, never dereferenced.
 */
static int zram_wb_pack_lock_match(struct zram *zram,
				  const struct zram_wb_pack_slot *slots, unsigned int n)
{
	unsigned int i, locked = 0;
	int ret = -EAGAIN;

	if (!zram->sddc_shadow || !charon_pack_count_valid(n))
		return -EINVAL;
	for (i = 0; i < n; i++) {
		if (slots[i].index >= (zram->disksize >> PAGE_SHIFT) ||
		    (i && slots[i - 1].index >= slots[i].index) ||
		    !slots[i].generation || slots[i].generation == U64_MAX ||
		    !slots[i].handle || !slots[i].size ||
		    slots[i].priority >= ZRAM_MAX_COMPS)
			return -EINVAL;
	}

	for (i = 0; i < n; i++) {
		const struct zram_wb_pack_slot *snap = &slots[i];
		u32 idx = snap->index;

		if (!zram_slot_trylock(zram, idx))
			goto out;
		locked++;
		if (!zram_shadow_eligible(zram, idx) ||
		    zram_shadow_epoch(zram->sddc_shadow, idx, false) != snap->generation ||
		    zram_get_handle(zram, idx) != snap->handle ||
		    zram_get_obj_size(zram, idx) != snap->size ||
		    zram_get_priority(zram, idx) != snap->priority)
			goto out;
	}
	return 0;
out:
	zram_wb_pack_unlock(zram, slots, locked);
	return ret;
}

#ifdef CONFIG_ZRAM_CHARON_WB_PACK_FIXTURE
/* Closed scratch device, fixed slots 1 and 2, no live Swap or physical backing. */
static int zram_wb_run_pack_fixture(struct zram *zram)
{
	struct zram_wb_pack_slot slots[2] = { { .index = 1 }, { .index = 2 } };
	struct charon_pack_item items[ARRAY_SIZE(slots)];
	struct zram_wb_pack_reservation res = { };
	u8 *scratch, *encoded;
	struct page *page;
	struct bio bio;
	struct bio_vec vec;
	unsigned long entry;
	unsigned int i;
	int ret;

	if (!zram->disk->first_minor || !zram->wb_compressed || !zram->bdev ||
	    !zram->sddc_shadow || PAGE_SIZE != CHARON_PACK_BLOCK || zram->disksize < 3 * PAGE_SIZE ||
	    atomic64_read(&zram->stats.pages_stored) != ARRAY_SIZE(slots) ||
	    atomic64_read(&zram->stats.bd_count) ||
	    !dm_charon_ram_crypt(zram->bdev->bd_dev))
		return -EOPNOTSUPP;
	if (zram->wb_limit_enable)
		return -EBUSY; /* This test does not enable or alter writeback quotas. */
	scratch = kmalloc(ARRAY_SIZE(slots) * PAGE_SIZE, GFP_NOIO);
	page = alloc_page(GFP_NOIO);
	if (!scratch || !page) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		struct zram_wb_pack_slot *slot = &slots[i];
		u32 idx = slot->index;
		u8 *data = scratch + i * PAGE_SIZE;
		void *src;

		zram_slot_lock(zram, idx);
		if (!zram_shadow_eligible(zram, idx)) {
			zram_slot_unlock(zram, idx);
			ret = -EAGAIN;
			goto out;
		}
		slot->generation = zram_shadow_epoch(zram->sddc_shadow, idx, false);
		slot->handle = zram_get_handle(zram, idx);
		slot->size = zram_get_obj_size(zram, idx);
		slot->priority = zram_get_priority(zram, idx);
		if (!slot->generation || slot->generation == U64_MAX ||
		    !charon_wb_frame_fits(PAGE_SIZE, slot->size)) {
			zram_slot_unlock(zram, idx);
			ret = -EAGAIN;
			goto out;
		}
		src = zs_map_object(zram->mem_pool, slot->handle, ZS_MM_RO);
		memcpy(data, src, slot->size);
		zs_unmap_object(zram->mem_pool, slot->handle);
		zram_slot_unlock(zram, idx);
		items[i] = (struct charon_pack_item) {
			.data = data, .index = idx, .size = slot->size,
			.priority = slot->priority,
		};
	}
	encoded = kmap_local_page(page);
	ret = charon_pack_encode(encoded, PAGE_SIZE, items, ARRAY_SIZE(items),
				 ZRAM_MAX_COMPS);
	kunmap_local(encoded);
	if (ret)
		goto out;
	ret = zram_wb_pack_reserve(zram, &res, ARRAY_SIZE(slots));
	if (ret)
		goto out;
	bio_init(&bio, zram->bdev, &vec, 1, REQ_OP_WRITE | REQ_SYNC);
	bio.bi_iter.bi_sector = res.entry * (PAGE_SIZE >> 9);
	__bio_add_page(&bio, page, PAGE_SIZE, 0);
	ret = submit_bio_wait(&bio);
	bio_uninit(&bio);
	if (ret) {
		ret = zram_wb_pack_finish(zram, &res, ret, false, &entry);
		goto out;
	}
	atomic64_inc(&zram->stats.bd_writes);
	if (zram_wb_pack_lock_match(zram, slots, ARRAY_SIZE(slots))) {
		ret = zram_wb_pack_finish(zram, &res, 0, false, &entry);
		goto out;
	}
	ret = zram_wb_pack_finish(zram, &res, 0, true, &entry);
	if (!ret) {
		for (i = 0; i < ARRAY_SIZE(slots); i++) {
			u32 idx = slots[i].index;

			zram_free_page(zram, idx);
			zram_set_flag(zram, idx, ZRAM_WB);
			zram_set_flag(zram, idx, ZRAM_WB_PACKED);
			zram_set_element(zram, idx, entry);
			zram_set_obj_size(zram, idx, slots[i].size);
			zram_set_priority(zram, idx, slots[i].priority);
			atomic64_inc(&zram->stats.pages_stored);
		}
	}
	zram_wb_pack_unlock(zram, slots, ARRAY_SIZE(slots));
out:
	if (page)
		__free_page(page);
	kfree_sensitive(scratch);
	return ret;
}

static ssize_t charon_pack_fixture_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct gendisk *disk = zram->disk;
	int ret;

	if (!sysfs_streq(buf, "1"))
		return -EINVAL;
	mutex_lock(&disk->open_mutex);
	if (disk_openers(disk) || zram->claim) {
		mutex_unlock(&disk->open_mutex);
		return -EBUSY;
	}
	zram->claim = true;
	mutex_unlock(&disk->open_mutex);

	ret = sync_blockdev(disk->part0);
	if (!ret) {
		down_write(&zram->init_lock);
		ret = zram_wb_run_pack_fixture(zram);
		up_write(&zram->init_lock);
	}

	mutex_lock(&disk->open_mutex);
	zram->claim = false;
	mutex_unlock(&disk->open_mutex);
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(charon_pack_fixture);
#endif

static void zram_wb_packed_revalidate_test(struct kunit *test)
{
	struct zram_wb_pack_slot slots[] = {
		{ .index = 0, .handle = 1, .size = 120, .generation = 1 },
		{ .index = 2, .handle = 2, .size = 180, .generation = 1 },
	};
	struct zram_table_entry table[3] = { };
	struct zram zram = { .table = table, .disksize = 3 * PAGE_SIZE };
	struct zram_sddc_shadow *shadow;
	int ret;

	shadow = kunit_kzalloc(test, sizeof(*shadow), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shadow);
	spin_lock_init(&shadow->epoch_lock);
	zram.sddc_shadow = shadow;
	for (unsigned int i = 0; i < ARRAY_SIZE(slots); i++) {
		u32 idx = slots[i].index;

		zram_set_handle(&zram, idx, slots[i].handle);
		zram_set_obj_size(&zram, idx, slots[i].size);
		zram_shadow_invalidate(&zram, idx);
	}

	ret = zram_wb_pack_lock_match(&zram, slots, ARRAY_SIZE(slots));
	if (!ret)
		zram_wb_pack_unlock(&zram, slots, ARRAY_SIZE(slots));
	KUNIT_ASSERT_EQ(test, ret, 0);

	/* Hold the second lock so the first would leak on partial failure. */
	zram_slot_lock(&zram, 2);
	ret = zram_wb_pack_lock_match(&zram, slots, ARRAY_SIZE(slots));
	zram_slot_unlock(&zram, 2);
	KUNIT_EXPECT_EQ(test, ret, -EAGAIN);
	KUNIT_ASSERT_FALSE(test, zram_test_flag(&zram, 0, ZRAM_LOCK));

	/* Unchanged handle/size are not sufficient after a generation change. */
	zram_shadow_invalidate(&zram, 2);
	ret = zram_wb_pack_lock_match(&zram, slots, ARRAY_SIZE(slots));
	if (!ret)
		zram_wb_pack_unlock(&zram, slots, ARRAY_SIZE(slots));
	KUNIT_EXPECT_EQ(test, ret, -EAGAIN);
	KUNIT_EXPECT_FALSE(test, zram_test_flag(&zram, 2, ZRAM_LOCK));
	slots[1].index = 0;
	KUNIT_EXPECT_EQ(test, zram_wb_pack_lock_match(&zram, slots, ARRAY_SIZE(slots)), -EINVAL);
	slots[1].index = 3;
	KUNIT_EXPECT_EQ(test, zram_wb_pack_lock_match(&zram, slots, ARRAY_SIZE(slots)), -EINVAL);
}

static void zram_wb_packed_ownership_test(struct kunit *test)
{
	DECLARE_BITMAP(bits, 2) = { 0 };
	refcount_t refs[2];
	struct zram zram = { .nr_pages = 2, .bitmap = bits, .wb_refs = refs };
	struct zram_wb_pack_reservation res = { };
	struct zram_wb_pack_reservation second = { };
	unsigned long entry;

	KUNIT_ASSERT_EQ(test, zram_wb_pack_reserve(&zram, &res, 3), 0);
	KUNIT_EXPECT_EQ(test, zram_wb_pack_reserve(&zram, &second, 2), -ENOSPC);
	KUNIT_EXPECT_EQ(test, zram_wb_pack_finish(&zram, &res, -EIO, true, &entry), -EIO);
	KUNIT_EXPECT_EQ(test, entry, 0UL);
	KUNIT_EXPECT_EQ(test, atomic64_read(&zram.stats.bd_count), 0LL);
	KUNIT_EXPECT_FALSE(test, test_bit(1, bits));

	KUNIT_ASSERT_EQ(test, zram_wb_pack_reserve(&zram, &res, 3), 0);
	KUNIT_EXPECT_EQ(test, zram_wb_pack_finish(&zram, &res, 0, false, &entry), -EAGAIN);
	KUNIT_EXPECT_EQ(test, entry, 0UL);
	KUNIT_EXPECT_EQ(test, atomic64_read(&zram.stats.bd_count), 0LL);

	KUNIT_ASSERT_EQ(test, zram_wb_pack_reserve(&zram, &res, 3), 0);
	KUNIT_ASSERT_EQ(test, zram_wb_pack_finish(&zram, &res, 0, true, &entry), 0);
	KUNIT_ASSERT_EQ(test, entry, 1UL);
	KUNIT_EXPECT_EQ(test, refcount_read(&refs[1]), 3U);
	KUNIT_EXPECT_EQ(test, atomic64_read(&zram.stats.bd_count), 1LL);
	KUNIT_EXPECT_EQ(test, zram_wb_pack_finish(&zram, &res, 0, true, &entry), -EINVAL);

	KUNIT_ASSERT_TRUE(test, refcount_inc_not_zero(&refs[1])); /* active reader */
	free_block_bdev(&zram, 1); /* three slot owners drop their credits */
	free_block_bdev(&zram, 1);
	free_block_bdev(&zram, 1);
	KUNIT_EXPECT_TRUE(test, test_bit(1, bits));
	KUNIT_EXPECT_EQ(test, refcount_read(&refs[1]), 1U);
	KUNIT_EXPECT_EQ(test, atomic64_read(&zram.stats.bd_count), 1LL);
	free_block_bdev(&zram, 1);
	KUNIT_EXPECT_FALSE(test, test_bit(1, bits));
	KUNIT_EXPECT_EQ(test, atomic64_read(&zram.stats.bd_count), 0LL);
	KUNIT_EXPECT_FALSE(test, refcount_inc_not_zero(&refs[1]));
}

static void zram_wb_packed_layout_test(struct kunit *test)
{
	static const u8 first[] = { 22, 33, 44 };
	static const u8 second[] = { 55, 66, 77, 88 };
	struct charon_pack_item items[] = {
		{ first, 29, sizeof(first), 0 },
		{ second, 11, sizeof(second), 1 },
	};
	const u8 *out = NULL;
	u8 *block = kunit_kzalloc(test, CHARON_PACK_BLOCK, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, block);
	KUNIT_ASSERT_EQ(test, charon_pack_encode(block, CHARON_PACK_BLOCK,
						 items, 2, 2), 0);
	KUNIT_ASSERT_EQ(test, charon_pack_lookup(block, CHARON_PACK_BLOCK,
						 11, sizeof(second), 1, 2, &out), 0);
	KUNIT_EXPECT_EQ(test, memcmp(out, second, sizeof(second)), 0);
	KUNIT_ASSERT_EQ(test, charon_pack_lookup(block, CHARON_PACK_BLOCK,
						 29, sizeof(first), 0, 2, &out), 0);
	KUNIT_EXPECT_EQ(test, memcmp(out, first, sizeof(first)), 0);
	KUNIT_EXPECT_EQ(test, charon_pack_lookup(block, CHARON_PACK_BLOCK,
						 11, sizeof(second), 0, 2, &out), -EILSEQ);
	KUNIT_EXPECT_PTR_EQ(test, out, NULL);
	KUNIT_EXPECT_EQ(test, charon_pack_lookup(block, CHARON_PACK_BLOCK - 1,
						 11, sizeof(second), 1, 2, &out), -EILSEQ);
	items[1].size = CHARON_PACK_BLOCK;
	KUNIT_EXPECT_EQ(test, charon_pack_encode(block, CHARON_PACK_BLOCK,
						 items, 2, 2), -ENOSPC);
	items[1].size = sizeof(second);
	items[1].index = items[0].index;
	KUNIT_EXPECT_EQ(test, charon_pack_encode(block, CHARON_PACK_BLOCK,
						 items, 2, 2), -EINVAL);
	/* Failed encodes preserve the old block. */
	KUNIT_ASSERT_EQ(test, charon_pack_lookup(block, CHARON_PACK_BLOCK,
						 11, sizeof(second), 1, 2, &out), 0);
	block[CHARON_PACK_HEADER + 4] ^= 1;
	KUNIT_EXPECT_EQ(test, charon_pack_lookup(block, CHARON_PACK_BLOCK,
						 11, sizeof(second), 1, 2, &out), -EILSEQ);
	/* Recheck layout independent of the checksum. */
	put_unaligned_le32(crc32_le(0, block, CHARON_PACK_CRC), block + CHARON_PACK_CRC);
	KUNIT_EXPECT_EQ(test, charon_pack_lookup(block, CHARON_PACK_BLOCK,
						 11, sizeof(second), 1, 2, &out), -EILSEQ);
}

static void zram_wb_decode_dispatch_test(struct kunit *test)
{
	static const u8 a[] = { 14, 37 }, b[] = { 21, 40, 55 };
	struct charon_pack_item items[] = {
		{ a, 3, sizeof(a), 0 },
		{ b, 4, sizeof(b), 0 },
	};
	const u8 *out;
	u8 *block = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, block);
	KUNIT_ASSERT_EQ(test, charon_pack_encode(block, PAGE_SIZE, items, 2, 1), 0);
	KUNIT_ASSERT_EQ(test, zram_wb_decode_payload(block, 4, sizeof(b), 0, true, &out), 0);
	KUNIT_EXPECT_EQ(test, memcmp(out, b, sizeof(b)), 0);
	KUNIT_EXPECT_EQ(test, zram_wb_decode_payload(block, 4, sizeof(b), 0, false, &out), -EILSEQ);
	KUNIT_EXPECT_PTR_EQ(test, out, NULL);
	memcpy(block + CHARON_WB_HEADER, b, sizeof(b));
	charon_wb_frame_finish(block, PAGE_SIZE, 4, sizeof(b), 0);
	KUNIT_ASSERT_EQ(test, zram_wb_decode_payload(block, 4, sizeof(b), 0, false, &out), 0);
	KUNIT_EXPECT_EQ(test, memcmp(out, b, sizeof(b)), 0);
	KUNIT_EXPECT_EQ(test, zram_wb_decode_payload(block, 4, sizeof(b), 0, true, &out), -EILSEQ);
	KUNIT_EXPECT_PTR_EQ(test, out, NULL);
}

static void zram_wb_frame_test(struct kunit *test)
{
	u8 buffer[128];
	const u16 length = 32;

	memset(buffer, 0xa5, sizeof(buffer));
	charon_wb_frame_finish(buffer, sizeof(buffer), 12, length, 1);
	KUNIT_EXPECT_EQ(test, charon_wb_frame_verify(buffer, sizeof(buffer), 12,
						      length, 1), 0);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(buffer + CHARON_WB_HEADER + length, 0,
				 sizeof(buffer) - CHARON_WB_HEADER - length), NULL);
	KUNIT_EXPECT_EQ(test, charon_wb_frame_verify(buffer, sizeof(buffer), 13,
						      length, 1), -EILSEQ);
	KUNIT_EXPECT_EQ(test, charon_wb_frame_verify(buffer, sizeof(buffer), 12,
						      length, 2), -EILSEQ);
	buffer[CHARON_WB_HEADER] ^= 1;
	KUNIT_EXPECT_EQ(test, charon_wb_frame_verify(buffer, sizeof(buffer), 12,
						      length, 1), -EILSEQ);
	KUNIT_EXPECT_EQ(test, charon_wb_frame_verify(buffer, 16, 12, length, 1), -EILSEQ);
}
#endif

#ifdef CONFIG_ZRAM_CHARON_SWAP_OWNER
static void zram_wb_owner_tag_test(struct kunit *test)
{
	struct zram_sddc_shadow *shadow;
	struct zram_table_entry *table;
	struct zram zram = { };
	const u32 second = ZRAM_SHADOW_OWNER_TAGS;

	shadow = kunit_kzalloc(test, sizeof(*shadow), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shadow);
	table = kunit_kzalloc(test, (second + 1) * sizeof(*table), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);
	spin_lock_init(&shadow->epoch_lock);
	zram.sddc_shadow = shadow;
	zram.table = table;
	zram_set_handle(&zram, 0, 1);
	zram_set_handle(&zram, second, 2);
	zram_shadow_invalidate(&zram, 0);
	zram_shadow_invalidate(&zram, second);
	zram_owner_record(&zram, 0, 0);
	KUNIT_EXPECT_EQ(test, zram_owner_lookup(&zram, 0), 0ULL);
	zram_owner_record(&zram, 0, 5);
	KUNIT_EXPECT_EQ(test, zram_owner_lookup(&zram, 0), 5ULL);
	zram_owner_record(&zram, second, 11);
	KUNIT_EXPECT_EQ(test, zram_owner_lookup(&zram, 0), 0ULL);
	KUNIT_EXPECT_EQ(test, zram_owner_lookup(&zram, second), 11ULL);
	zram_shadow_invalidate(&zram, second);
	KUNIT_EXPECT_EQ(test, zram_owner_lookup(&zram, second), 0ULL);
}
#endif

static struct kunit_case zram_shadow_cases[] = {
#ifdef CONFIG_ZRAM_CHARON_SWAP_OWNER
	KUNIT_CASE(zram_wb_owner_tag_test),
#endif
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
	KUNIT_CASE(zram_wb_frame_test),
	KUNIT_CASE(zram_wb_decode_dispatch_test),
	KUNIT_CASE(zram_wb_packed_layout_test),
	KUNIT_CASE(zram_wb_packed_ownership_test),
	KUNIT_CASE(zram_wb_packed_revalidate_test),
#endif
#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	KUNIT_CASE(zram_wb_reference_test),
#endif
#ifdef CONFIG_ZRAM_MULTI_COMP
	KUNIT_CASE(zram_recompress_scan_window_test),
#endif
	KUNIT_CASE(zram_shadow_epoch_test),
	KUNIT_CASE(zram_shadow_state_test),
	{}
};

static struct kunit_suite zram_shadow_suite = {
	.name = "charon_zram_shadow",
	.test_cases = zram_shadow_cases,
};

kunit_test_suite(zram_shadow_suite);
#endif

/*
 * Reads (decompresses if needed) a page from zspool (zsmalloc).
 * Corresponding ZRAM slot should be locked.
 */
static int zram_read_from_zspool(struct zram *zram, struct page *page,
				 u32 index)
{
	struct zcomp_strm *zstrm;
	unsigned long handle;
	unsigned int size;
	void *src, *dst;
	u32 prio;
	int ret;

#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
	if (zram_sddc_is_delta(zram, index)) {
		struct zram_sddc_delta_fixture *d = zram->sddc_delta;

		unsigned int slot = index - ZRAM_DELTA_FIRST;
		struct zram_delta_read_lane *lane = &d->read[slot % d->nr_lanes];

		/* Slot lock pins the record and its base; only scratch needs the lane lock. */
		spin_lock(&lane->lock);
		dst = kmap_local_page(page);
		ret = charon_sddc_record_read_generic(d->slots[slot].record,
						      lane->workspace, NULL, dst);
		kunmap_local(dst);
		spin_unlock(&lane->lock);
		return ret;
	}
#endif
	handle = zram_get_handle(zram, index);
	if (!handle || zram_test_flag(zram, index, ZRAM_SAME)) {
		unsigned long value;
		void *mem;

		value = handle ? zram_get_element(zram, index) : 0;
		mem = kmap_atomic(page);
		zram_fill_page(mem, PAGE_SIZE, value);
		kunmap_atomic(mem);
		return 0;
	}

	size = zram_get_obj_size(zram, index);

	if (size != PAGE_SIZE) {
		prio = zram_get_priority(zram, index);
		zstrm = zcomp_stream_get(zram->comps[prio]);
	}

	src = zs_map_object(zram->mem_pool, handle, ZS_MM_RO);
	if (size == PAGE_SIZE) {
		dst = kmap_atomic(page);
		memcpy(dst, src, PAGE_SIZE);
		kunmap_atomic(dst);
		ret = 0;
	} else {
		dst = kmap_atomic(page);
		ret = zcomp_decompress(zstrm, src, size, dst);
		kunmap_atomic(dst);
		zcomp_stream_put(zram->comps[prio]);
	}
	zs_unmap_object(zram->mem_pool, handle);
	return ret;
}

#ifdef CONFIG_ZRAM_CHARON_SDDC_SHADOW
static int zram_shadow_observe(void *owner, const struct charon_observe_job *job)
{
	struct zram *zram = owner;
	struct zram_sddc_shadow *s = zram->sddc_shadow;
	u32 index = job->slot;
	void *scratch;
	int ret;

	/* The worker lifetime is bounded by zram_meta_free(). Normal I/O
	 * supplied the index; only a current, memory-resident slot is read.
	 */
	if (job->domain || index >= zram->disksize >> PAGE_SHIFT)
		return -EINVAL;

	zram_slot_lock(zram, index);
	if (!zram_shadow_eligible(zram, index) ||
	    job->generation != zram_shadow_epoch(s, index, false)) {
		zram_slot_unlock(zram, index);
		return -ESTALE;
	}
	ret = zram_read_from_zspool(zram, s->scratch, index);
	zram_slot_unlock(zram, index);

	/* Ordered work owns one scratch page. Do not expose or retain bytes,
	 * even if the decoder failed or the slot changed in the meantime.
	 */
	scratch = kmap_local_page(s->scratch);
	memzero_explicit(scratch, PAGE_SIZE);
	kunmap_local(scratch);

	zram_slot_lock(zram, index);
	if (!zram_shadow_eligible(zram, index) ||
	    job->generation != zram_shadow_epoch(s, index, false))
		ret = -ESTALE;
	zram_slot_unlock(zram, index);
	return ret;
}
#endif

static int zram_read_page(struct zram *zram, struct page *page, u32 index,
			  struct bio *parent)
{
	int ret;
#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
	struct zram_wb_read_ctx *ctx = NULL;
	unsigned long entry;

retry:
#endif
	zram_slot_lock(zram, index);
	if (!zram_test_flag(zram, index, ZRAM_WB)) {
		/* Slot should be locked through out the function call */
		ret = zram_read_from_zspool(zram, page, index);
		zram_slot_unlock(zram, index);
#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
		kfree(ctx);
#endif
	} else {
#ifdef CONFIG_ZRAM_CHARON_WB_LIFETIME
		if (parent && !ctx) {
			zram_slot_unlock(zram, index);
			ctx = kmalloc(sizeof(*ctx), GFP_NOIO);
			if (!ctx)
				return -ENOMEM;
			goto retry;
		}
		entry = zram_get_element(zram, index);
		if (!entry || entry >= zram->nr_pages ||
		    !refcount_inc_not_zero(&zram->wb_refs[entry])) {
			zram_slot_unlock(zram, index);
			kfree(ctx);
			return -EIO;
		}
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
		if (ctx) {
			ctx->size = zram_get_obj_size(zram, index);
			ctx->packed = zram_test_flag(zram, index, ZRAM_WB_PACKED);
			ctx->index = index;
			ctx->priority = zram_get_priority(zram, index);
#ifdef CONFIG_ZRAM_CHARON_WB_PACK_FIXTURE
			ctx->peer_page = NULL;
#endif
		}
#endif
		zram_slot_unlock(zram, index);
		ret = read_from_bdev_pinned(zram, page, entry, parent, ctx);
#else
		/*
		 * The slot should be unlocked before reading from the backing
		 * device.
		 */
		zram_slot_unlock(zram, index);

		ret = read_from_bdev(zram, page, zram_get_element(zram, index),
				     parent);
#endif
	}

	/* Should NEVER happen. Return bio error if it does. */
	if (WARN_ON(ret < 0))
		pr_err("Decompression failed! err=%d, page=%u\n", ret, index);

	return ret;
}

/*
 * Use a temporary buffer to decompress the page, as the decompressor
 * always expects a full page for the output.
 */
static int zram_bvec_read_partial(struct zram *zram, struct bio_vec *bvec,
				  u32 index, int offset)
{
	struct page *page = alloc_page(GFP_NOIO);
	int ret;

	if (!page)
		return -ENOMEM;
	ret = zram_read_page(zram, page, index, NULL);
	if (likely(!ret))
		memcpy_to_bvec(bvec, page_address(page) + offset);
	__free_page(page);
	return ret;
}

static int zram_bvec_read(struct zram *zram, struct bio_vec *bvec,
			  u32 index, int offset, struct bio *bio)
{
	if (is_partial_io(bvec))
		return zram_bvec_read_partial(zram, bvec, index, offset);
	return zram_read_page(zram, bvec->bv_page, index, bio);
}

static int zram_write_page(struct zram *zram, struct page *page, u32 index,
			   u64 owner_serial)
{
	int ret = 0;
	unsigned long alloced_pages;
	unsigned long handle = -ENOMEM;
	unsigned int comp_len = 0;
	void *src, *dst, *mem;
	struct zcomp_strm *zstrm;
	unsigned long element = 0;
	enum zram_pageflags flags = 0;

	mem = kmap_atomic(page);
	if (page_same_filled(mem, &element)) {
		kunmap_atomic(mem);
		/* Free memory associated with this sector now. */
		flags = ZRAM_SAME;
		atomic64_inc(&zram->stats.same_pages);
		goto out;
	}
	kunmap_atomic(mem);

compress_again:
	zstrm = zcomp_stream_get(zram->comps[ZRAM_PRIMARY_COMP]);
	src = kmap_atomic(page);
	ret = zcomp_compress(zstrm, src, &comp_len);
	kunmap_atomic(src);

	if (unlikely(ret)) {
		zcomp_stream_put(zram->comps[ZRAM_PRIMARY_COMP]);
		pr_err("Compression failed! err=%d\n", ret);
		zs_free(zram->mem_pool, handle);
		return ret;
	}

	if (comp_len >= huge_class_size)
		comp_len = PAGE_SIZE;
	/*
	 * handle allocation has 2 paths:
	 * a) fast path is executed with preemption disabled (for
	 *  per-cpu streams) and has __GFP_DIRECT_RECLAIM bit clear,
	 *  since we can't sleep;
	 * b) slow path enables preemption and attempts to allocate
	 *  the page with __GFP_DIRECT_RECLAIM bit set. we have to
	 *  put per-cpu compression stream and, thus, to re-do
	 *  the compression once handle is allocated.
	 *
	 * if we have a 'non-null' handle here then we are coming
	 * from the slow path and handle has already been allocated.
	 */
	if (IS_ERR_VALUE(handle))
		handle = zs_malloc(zram->mem_pool, comp_len,
				__GFP_KSWAPD_RECLAIM |
				__GFP_NOWARN |
				__GFP_HIGHMEM |
				__GFP_MOVABLE |
				__GFP_CMA);
	if (IS_ERR_VALUE(handle)) {
		zcomp_stream_put(zram->comps[ZRAM_PRIMARY_COMP]);
		atomic64_inc(&zram->stats.writestall);
		handle = zs_malloc(zram->mem_pool, comp_len,
				GFP_NOIO | __GFP_HIGHMEM |
				__GFP_MOVABLE | __GFP_CMA);
		if (IS_ERR_VALUE(handle))
			return PTR_ERR((void *)handle);

		if (comp_len != PAGE_SIZE)
			goto compress_again;
		/*
		 * If the page is not compressible, you need to acquire the
		 * lock and execute the code below. The zcomp_stream_get()
		 * call is needed to disable the cpu hotplug and grab the
		 * zstrm buffer back. It is necessary that the dereferencing
		 * of the zstrm variable below occurs correctly.
		 */
		zstrm = zcomp_stream_get(zram->comps[ZRAM_PRIMARY_COMP]);
	}

	alloced_pages = zs_get_total_pages(zram->mem_pool);
	update_used_max(zram, alloced_pages);

	if (zram->limit_pages && alloced_pages > zram->limit_pages) {
		zcomp_stream_put(zram->comps[ZRAM_PRIMARY_COMP]);
		zs_free(zram->mem_pool, handle);
		return -ENOMEM;
	}

	dst = zs_map_object(zram->mem_pool, handle, ZS_MM_WO);

	src = zstrm->buffer;
	if (comp_len == PAGE_SIZE)
		src = kmap_atomic(page);
	memcpy(dst, src, comp_len);
	if (comp_len == PAGE_SIZE)
		kunmap_atomic(src);

	zcomp_stream_put(zram->comps[ZRAM_PRIMARY_COMP]);
	zs_unmap_object(zram->mem_pool, handle);
	atomic64_add(comp_len, &zram->stats.compr_data_size);
out:
	/*
	 * Free memory associated with this sector
	 * before overwriting unused sectors.
	 */
	zram_slot_lock(zram, index);
	zram_free_page(zram, index);

	if (comp_len == PAGE_SIZE) {
		zram_set_flag(zram, index, ZRAM_HUGE);
		atomic64_inc(&zram->stats.huge_pages);
		atomic64_inc(&zram->stats.huge_pages_since);
	}

	if (flags) {
		zram_set_flag(zram, index, flags);
		zram_set_element(zram, index, element);
	}  else {
		zram_set_handle(zram, index, handle);
		zram_set_obj_size(zram, index, comp_len);
	}
	zram_owner_record(zram, index, owner_serial);
	zram_shadow_written(zram, index);
	zram_slot_unlock(zram, index);

	/* Update stats */
	atomic64_inc(&zram->stats.pages_stored);
	return ret;
}

/*
 * This is a partial IO. Read the full page before writing the changes.
 */
static int zram_bvec_write_partial(struct zram *zram, struct bio_vec *bvec,
				   u32 index, int offset, struct bio *bio)
{
	struct page *page = alloc_page(GFP_NOIO);
	int ret;

	if (!page)
		return -ENOMEM;

	ret = zram_read_page(zram, page, index, bio);
	if (!ret) {
		memcpy_from_bvec(page_address(page) + offset, bvec);
		ret = zram_write_page(zram, page, index, 0);
	}
	__free_page(page);
	return ret;
}

static int zram_bvec_write(struct zram *zram, struct bio_vec *bvec,
			   u32 index, int offset, struct bio *bio)
{
	if (is_partial_io(bvec))
		return zram_bvec_write_partial(zram, bvec, index, offset, bio);
	return zram_write_page(zram, bvec->bv_page, index, zram_owner_capture(zram, bio));
}

#ifdef CONFIG_ZRAM_MULTI_COMP
/*
 * This function will decompress (unless it's ZRAM_HUGE) the page and then
 * attempt to compress it using provided compression algorithm priority
 * (which is potentially more effective).
 *
 * Corresponding ZRAM slot should be locked.
 */
static int zram_recompress(struct zram *zram, u32 index, struct page *page,
			   u32 threshold, u32 prio, u32 prio_max)
{
	struct zcomp_strm *zstrm = NULL;
	unsigned long handle_old;
	unsigned long handle_new;
	unsigned int comp_len_old;
	unsigned int comp_len_new;
	unsigned int class_index_old;
	unsigned int class_index_new;
	u32 num_recomps = 0;
	void *src, *dst;
	int ret;

	handle_old = zram_get_handle(zram, index);
	if (!handle_old)
		return -EINVAL;

	comp_len_old = zram_get_obj_size(zram, index);
	/*
	 * Do not recompress objects that are already "small enough".
	 */
	if (comp_len_old < threshold)
		return 0;

	ret = zram_read_from_zspool(zram, page, index);
	if (ret)
		return ret;

	/*
	 * We touched this entry so mark it as non-IDLE. This makes sure that
	 * we don't preserve IDLE flag and don't incorrectly pick this entry
	 * for different post-processing type (e.g. writeback).
	 */
	zram_clear_flag(zram, index, ZRAM_IDLE);

	class_index_old = zs_lookup_class_index(zram->mem_pool, comp_len_old);
	/*
	 * Iterate the secondary comp algorithms list (in order of priority)
	 * and try to recompress the page.
	 */
	for (; prio < prio_max; prio++) {
		if (!zram->comps[prio])
			continue;

		/*
		 * Skip if the object is already re-compressed with a higher
		 * priority algorithm (or same algorithm).
		 */
		if (prio <= zram_get_priority(zram, index))
			continue;

		num_recomps++;
		zstrm = zcomp_stream_get(zram->comps[prio]);
		src = kmap_atomic(page);
		ret = zcomp_compress(zstrm, src, &comp_len_new);
		kunmap_atomic(src);

		if (ret) {
			zcomp_stream_put(zram->comps[prio]);
			return ret;
		}

		class_index_new = zs_lookup_class_index(zram->mem_pool,
							comp_len_new);

		/* Continue until we make progress */
		if (class_index_new >= class_index_old ||
		    (threshold && comp_len_new >= threshold)) {
			zcomp_stream_put(zram->comps[prio]);
			continue;
		}

		/* Recompression was successful so break out */
		break;
	}

	/*
	 * We did not try to recompress, e.g. when we have only one
	 * secondary algorithm and the page is already recompressed
	 * using that algorithm
	 */
	if (!zstrm)
		return 0;

	if (class_index_new >= class_index_old) {
		/*
		 * Secondary algorithms failed to re-compress the page
		 * in a way that would save memory, mark the object as
		 * incompressible so that we will not try to compress
		 * it again.
		 *
		 * We need to make sure that all secondary algorithms have
		 * failed, so we test if the number of recompressions matches
		 * the number of active secondary algorithms.
		 */
		if (num_recomps == zram->num_active_comps - 1)
			zram_set_flag(zram, index, ZRAM_INCOMPRESSIBLE);
		return 0;
	}

	/* Successful recompression but above threshold */
	if (threshold && comp_len_new >= threshold)
		return 0;

	/*
	 * No direct reclaim (slow path) for handle allocation and no
	 * re-compression attempt (unlike in zram_write_bvec()) since
	 * we already have stored that object in zsmalloc. If we cannot
	 * alloc memory for recompressed object then we bail out and
	 * simply keep the old (existing) object in zsmalloc.
	 */
	handle_new = zs_malloc(zram->mem_pool, comp_len_new,
			       __GFP_KSWAPD_RECLAIM |
			       __GFP_NOWARN |
			       __GFP_HIGHMEM |
			       __GFP_MOVABLE);
	if (IS_ERR_VALUE(handle_new)) {
		zcomp_stream_put(zram->comps[prio]);
		return PTR_ERR((void *)handle_new);
	}

	dst = zs_map_object(zram->mem_pool, handle_new, ZS_MM_WO);
	memcpy(dst, zstrm->buffer, comp_len_new);
	zcomp_stream_put(zram->comps[prio]);

	zs_unmap_object(zram->mem_pool, handle_new);

	zram_free_page(zram, index);
	zram_set_handle(zram, index, handle_new);
	zram_set_obj_size(zram, index, comp_len_new);
	zram_set_priority(zram, index, prio);

	atomic64_add(comp_len_new, &zram->stats.compr_data_size);
	atomic64_inc(&zram->stats.pages_stored);

	return 0;
}

#define RECOMPRESS_IDLE		(1 << 0)
#define RECOMPRESS_HUGE		(1 << 1)

#ifdef CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL
static ssize_t charon_recompress_scan_max_show(struct device *dev,
					     struct device_attribute *attr,
					     char *buf)
{
	return sysfs_emit(buf, "%lu\n", ZRAM_CHARON_SCAN_MAX);
}
static DEVICE_ATTR(charon_recompress_scan_max, 0444,
		   charon_recompress_scan_max_show, NULL);
#ifdef CONFIG_ZRAM_TRACK_ENTRY_ACTIME
static ssize_t charon_recompress_idle_age_max_show(struct device *dev,
						  struct device_attribute *attr,
						  char *buf)
{
	return sysfs_emit(buf, "%u\n", ZRAM_CHARON_IDLE_AGE_MAX);
}
static DEVICE_ATTR_RO(charon_recompress_idle_age_max);
#endif
#endif

static ssize_t recompress_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	u32 prio = ZRAM_SECONDARY_COMP, prio_max = ZRAM_MAX_COMPS;
	struct zram *zram = dev_to_zram(dev);
	unsigned long scan_start = 0, scan_end;
#ifdef CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL
	unsigned long scan_slots = 0;
	bool have_start = false, have_slots = false;
#ifdef CONFIG_ZRAM_TRACK_ENTRY_ACTIME
	u32 idle_age = 0;
	ktime_t age_cutoff = 0;
#endif
#endif
	char *args, *param, *val, *algo = NULL;
	u32 mode = 0, threshold = 0;
	unsigned long index;
	struct page *page;
	ssize_t ret;

	args = skip_spaces(buf);
	while (*args) {
		args = next_arg(args, &param, &val);

		if (!val || !*val)
			return -EINVAL;

		if (!strcmp(param, "type")) {
			if (!strcmp(val, "idle"))
				mode = RECOMPRESS_IDLE;
			if (!strcmp(val, "huge"))
				mode = RECOMPRESS_HUGE;
			if (!strcmp(val, "huge_idle"))
				mode = RECOMPRESS_IDLE | RECOMPRESS_HUGE;
			continue;
		}

		if (!strcmp(param, "threshold")) {
			/*
			 * We will re-compress only idle objects equal or
			 * greater in size than watermark.
			 */
			ret = kstrtouint(val, 10, &threshold);
			if (ret)
				return ret;
			continue;
		}

#ifdef CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL
		if (!strcmp(param, "charon_scan_start")) {
			if (have_start || kstrtoul(val, 10, &scan_start))
				return -EINVAL;
			have_start = true;
			continue;
		}

		if (!strcmp(param, "charon_scan_slots")) {
			if (have_slots || kstrtoul(val, 10, &scan_slots))
				return -EINVAL;
			have_slots = true;
			continue;
		}
#else
		if (!strcmp(param, "charon_scan_start") ||
		    !strcmp(param, "charon_scan_slots"))
			return -EOPNOTSUPP;
#endif

		if (!strcmp(param, "charon_idle_age_sec")) {
#if defined(CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL) && defined(CONFIG_ZRAM_TRACK_ENTRY_ACTIME)
			if (idle_age || kstrtou32(val, 10, &idle_age) || !idle_age ||
			    idle_age > ZRAM_CHARON_IDLE_AGE_MAX)
				return -EINVAL;
			continue;
#else
			return -EOPNOTSUPP;
#endif
		}

		if (!strcmp(param, "algo")) {
			algo = val;
			continue;
		}
	}

#if defined(CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL) && defined(CONFIG_ZRAM_TRACK_ENTRY_ACTIME)
	if (idle_age) {
		if (!have_start || !have_slots || !(mode & RECOMPRESS_IDLE))
			return -EINVAL;
		age_cutoff = ktime_sub_ns(ktime_get_boottime(),
					(u64)idle_age * NSEC_PER_SEC);
	}
#endif

	if (threshold >= huge_class_size)
		return -EINVAL;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		ret = -EINVAL;
		goto release_init_lock;
	}

	/* Read current capacity under the same lock that pins the table. */
	scan_end = zram->disksize >> PAGE_SHIFT;
#ifdef CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL
	ret = zram_recompress_scan_window(scan_end, have_start, have_slots,
					  scan_start, scan_slots, &scan_end);
	if (ret)
		goto release_init_lock;
#endif

	if (algo) {
		bool found = false;

		for (; prio < ZRAM_MAX_COMPS; prio++) {
			if (!zram->comp_algs[prio])
				continue;

			if (!strcmp(zram->comp_algs[prio], algo)) {
				prio_max = min(prio + 1, ZRAM_MAX_COMPS);
				found = true;
				break;
			}
		}

		if (!found) {
			ret = -EINVAL;
			goto release_init_lock;
		}
	}

	page = alloc_page(GFP_KERNEL);
	if (!page) {
		ret = -ENOMEM;
		goto release_init_lock;
	}

	ret = len;
	for (index = scan_start; index < scan_end; index++) {
		int err = 0;
#if defined(CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL) && defined(CONFIG_ZRAM_TRACK_ENTRY_ACTIME)
		ktime_t last_access = 0;
#endif

#ifdef CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL
		/* A bounded request may stop between complete slot transactions. */
		if (have_slots && signal_pending(current)) {
			ret = -EINTR;
			break;
		}
#endif
		zram_slot_lock(zram, index);

		if (!zram_allocated(zram, index))
			goto next;

#if defined(CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL) && defined(CONFIG_ZRAM_TRACK_ENTRY_ACTIME)
		if (idle_age) {
			last_access = zram->table[index].ac_time;
			/* Unknown or recently accessed pages are never candidates. */
			if (!last_access || !ktime_after(age_cutoff, last_access))
				goto next;
		} else
#endif
		if (mode & RECOMPRESS_IDLE &&
		    !zram_test_flag(zram, index, ZRAM_IDLE))
			goto next;

		if (mode & RECOMPRESS_HUGE &&
		    !zram_test_flag(zram, index, ZRAM_HUGE))
			goto next;

		if (zram_sddc_is_alias(zram, index) ||
		    zram_sddc_is_delta(zram, index) ||
		    zram_test_flag(zram, index, ZRAM_WB) ||
		    zram_test_flag(zram, index, ZRAM_UNDER_WB) ||
		    zram_test_flag(zram, index, ZRAM_SAME) ||
		    zram_test_flag(zram, index, ZRAM_INCOMPRESSIBLE))
			goto next;

		err = zram_recompress(zram, index, page, threshold,
				      prio, prio_max);
#if defined(CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL) && defined(CONFIG_ZRAM_TRACK_ENTRY_ACTIME)
		/* An age-filtered recompression isn't application access. */
		if (idle_age && !err)
			zram->table[index].ac_time = last_access;
#endif
next:
		zram_slot_unlock(zram, index);
		if (err) {
			ret = err;
			break;
		}

		cond_resched();
	}

	__free_page(page);

release_init_lock:
	up_read(&zram->init_lock);
	return ret;
}
#endif

static void zram_bio_discard(struct zram *zram, struct bio *bio)
{
	size_t n = bio->bi_iter.bi_size;
	u32 index = bio->bi_iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
	u32 offset = (bio->bi_iter.bi_sector & (SECTORS_PER_PAGE - 1)) <<
			SECTOR_SHIFT;

	/*
	 * zram manages data in physical block size units. Because logical block
	 * size isn't identical with physical block size on some arch, we
	 * could get a discard request pointing to a specific offset within a
	 * certain physical block.  Although we can handle this request by
	 * reading that physiclal block and decompressing and partially zeroing
	 * and re-compressing and then re-storing it, this isn't reasonable
	 * because our intent with a discard request is to save memory.  So
	 * skipping this logical block is appropriate here.
	 */
	if (offset) {
		if (n <= (PAGE_SIZE - offset))
			return;

		n -= (PAGE_SIZE - offset);
		index++;
	}

	while (n >= PAGE_SIZE) {
		zram_slot_lock(zram, index);
		zram_free_page(zram, index);
		zram_slot_unlock(zram, index);
		atomic64_inc(&zram->stats.notify_free);
		index++;
		n -= PAGE_SIZE;
	}

	bio_endio(bio);
}

#ifdef CONFIG_ZRAM_CHARON_WB_PACK_FIXTURE
/*
 * Restrict this first batch-in experiment to the two scratch fixture slots.
 * Both records are snapshotted under slot locks; the immutable frame retains
 * one backing reference until both destination pages complete. No cache.
 */
static bool zram_wb_try_read_pair(struct zram *zram, struct bio *bio)
{
	struct bvec_iter iter = bio->bi_iter;
	struct zram_wb_read_ctx *ctx;
	struct bio_vec first, peer;
	unsigned long entry;

	if (iter.bi_size != 2 * PAGE_SIZE ||
	    iter.bi_sector != SECTORS_PER_PAGE || !zram->disk->first_minor)
		return false;
	first = bio_iter_iovec(bio, iter);
	if (first.bv_len != PAGE_SIZE || first.bv_offset)
		return false;
	bio_advance_iter_single(bio, &iter, PAGE_SIZE);
	peer = bio_iter_iovec(bio, iter);
	if (peer.bv_len != PAGE_SIZE || peer.bv_offset || peer.bv_page == first.bv_page)
		return false;
	ctx = kmalloc(sizeof(*ctx), GFP_NOIO);
	if (!ctx)
		return false;
	zram_slot_lock(zram, 1);
	if (!zram_slot_trylock(zram, 2))
		goto unlock_first;
	if (!zram_test_flag(zram, 1, ZRAM_WB) || !zram_test_flag(zram, 2, ZRAM_WB) ||
	    !zram_test_flag(zram, 1, ZRAM_WB_PACKED) || !zram_test_flag(zram, 2, ZRAM_WB_PACKED))
		goto unlock_both;
	entry = zram_get_element(zram, 1);
	if (!entry || entry >= zram->nr_pages || zram_get_element(zram, 2) != entry ||
	    !refcount_inc_not_zero(&zram->wb_refs[entry]))
		goto unlock_both;
	ctx->index = 1;
	ctx->size = zram_get_obj_size(zram, 1);
	ctx->priority = zram_get_priority(zram, 1);
	ctx->packed = true;
	ctx->peer_page = peer.bv_page;
	ctx->peer_index = 2;
	ctx->peer_size = zram_get_obj_size(zram, 2);
	ctx->peer_priority = zram_get_priority(zram, 2);
	zram_accessed(zram, 1);
	zram_accessed(zram, 2);
	zram_slot_unlock(zram, 2);
	zram_slot_unlock(zram, 1);

	if (read_from_bdev_pinned(zram, first.bv_page, entry, bio, ctx) < 0) {
		atomic64_inc(&zram->stats.failed_reads);
		bio->bi_status = BLK_STS_IOERR;
	}
	return true;
unlock_both:
	zram_slot_unlock(zram, 2);
unlock_first:
	zram_slot_unlock(zram, 1);
	kfree(ctx);
	return false;
}
#endif

static void zram_bio_read(struct zram *zram, struct bio *bio)
{
	unsigned long start_time = bio_start_io_acct(bio);
	struct bvec_iter iter = bio->bi_iter;

#ifdef CONFIG_ZRAM_CHARON_WB_PACK_FIXTURE
	if (zram_wb_try_read_pair(zram, bio))
		goto finish;
#endif
	do {
		u32 index = iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
		u32 offset = (iter.bi_sector & (SECTORS_PER_PAGE - 1)) <<
				SECTOR_SHIFT;
		struct bio_vec bv = bio_iter_iovec(bio, iter);

		bv.bv_len = min_t(u32, bv.bv_len, PAGE_SIZE - offset);

		if (zram_bvec_read(zram, &bv, index, offset, bio) < 0) {
			atomic64_inc(&zram->stats.failed_reads);
			bio->bi_status = BLK_STS_IOERR;
			break;
		}
		flush_dcache_page(bv.bv_page);

		zram_slot_lock(zram, index);
		zram_accessed(zram, index);
		zram_slot_unlock(zram, index);

		bio_advance_iter_single(bio, &iter, bv.bv_len);
	} while (iter.bi_size);

#ifdef CONFIG_ZRAM_CHARON_WB_PACK_FIXTURE
finish:
#endif
	bio_end_io_acct(bio, start_time);
	bio_endio(bio);
}

static void zram_bio_write(struct zram *zram, struct bio *bio)
{
	unsigned long start_time = bio_start_io_acct(bio);
	struct bvec_iter iter = bio->bi_iter;

	do {
		u32 index = iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
		u32 offset = (iter.bi_sector & (SECTORS_PER_PAGE - 1)) <<
				SECTOR_SHIFT;
		struct bio_vec bv = bio_iter_iovec(bio, iter);

		bv.bv_len = min_t(u32, bv.bv_len, PAGE_SIZE - offset);

		if (zram_bvec_write(zram, &bv, index, offset, bio) < 0) {
			atomic64_inc(&zram->stats.failed_writes);
			bio->bi_status = BLK_STS_IOERR;
			break;
		}

		zram_slot_lock(zram, index);
		zram_accessed(zram, index);
		zram_slot_unlock(zram, index);

		bio_advance_iter_single(bio, &iter, bv.bv_len);
	} while (iter.bi_size);

	bio_end_io_acct(bio, start_time);
	bio_endio(bio);
}

/*
 * Handler function for all zram I/O requests.
 */
static void zram_submit_bio(struct bio *bio)
{
	struct zram *zram = bio->bi_bdev->bd_disk->private_data;

	switch (bio_op(bio)) {
	case REQ_OP_READ:
		zram_bio_read(zram, bio);
		break;
	case REQ_OP_WRITE:
		zram_bio_write(zram, bio);
		break;
	case REQ_OP_DISCARD:
	case REQ_OP_WRITE_ZEROES:
		zram_bio_discard(zram, bio);
		break;
	default:
		WARN_ON_ONCE(1);
		bio_endio(bio);
	}
}

static void zram_slot_free_notify(struct block_device *bdev,
				unsigned long index)
{
	struct zram *zram;

	zram = bdev->bd_disk->private_data;

	atomic64_inc(&zram->stats.notify_free);
	if (!zram_slot_trylock(zram, index)) {
		atomic64_inc(&zram->stats.miss_free);
		return;
	}

	zram_free_page(zram, index);
	zram_slot_unlock(zram, index);
}

static void zram_destroy_comps(struct zram *zram)
{
	u32 prio;

	for (prio = 0; prio < ZRAM_MAX_COMPS; prio++) {
		struct zcomp *comp = zram->comps[prio];

		zram->comps[prio] = NULL;
		if (!comp)
			continue;
		zcomp_destroy(comp);
		zram->num_active_comps--;
	}

	for (prio = ZRAM_PRIMARY_COMP; prio < ZRAM_MAX_COMPS; prio++) {
		/* Do not free statically defined compression algorithms */
		if (zram->comp_algs[prio] != default_compressor)
			kfree(zram->comp_algs[prio]);
		zram->comp_algs[prio] = NULL;
	}
}

static void zram_reset_device(struct zram *zram)
{
	down_write(&zram->init_lock);

	zram->limit_pages = 0;

	set_capacity_and_notify(zram->disk, 0);
	part_stat_set_all(zram->disk->part0, 0);

	/* I/O operation under all of CPU are done so let's free */
	zram_meta_free(zram, zram->disksize);
	zram->disksize = 0;
#ifdef CONFIG_ZRAM_CHARON_SDDC_SHADOW
	zram->sddc_shadow_requested = false;
#endif
	zram_destroy_comps(zram);
	memset(&zram->stats, 0, sizeof(zram->stats));
	reset_bdev(zram);

	comp_algorithm_set(zram, ZRAM_PRIMARY_COMP, default_compressor);
	up_write(&zram->init_lock);
}

static ssize_t disksize_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	u64 disksize;
	struct zcomp *comp;
	struct zram *zram = dev_to_zram(dev);
	int err;
	u32 prio;

	disksize = memparse(buf, NULL);
	if (!disksize)
		return -EINVAL;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		pr_info("Cannot change disksize for initialized device\n");
		err = -EBUSY;
		goto out_unlock;
	}

	disksize = PAGE_ALIGN(disksize);
	if (!zram_meta_alloc(zram, disksize)) {
		err = -ENOMEM;
		goto out_unlock;
	}

	for (prio = 0; prio < ZRAM_MAX_COMPS; prio++) {
		if (!zram->comp_algs[prio])
			continue;

		comp = zcomp_create(zram->comp_algs[prio]);
		if (IS_ERR(comp)) {
			pr_err("Cannot initialise %s compressing backend\n",
			       zram->comp_algs[prio]);
			err = PTR_ERR(comp);
			goto out_free_comps;
		}

		zram->comps[prio] = comp;
		zram->num_active_comps++;
	}
	err = zram_shadow_start(zram);
	if (err)
		goto out_free_comps;
	zram->disksize = disksize;
	set_capacity_and_notify(zram->disk, zram->disksize >> SECTOR_SHIFT);
	up_write(&zram->init_lock);

	return len;

out_free_comps:
	zram_destroy_comps(zram);
	zram_meta_free(zram, disksize);
out_unlock:
	up_write(&zram->init_lock);
	return err;
}

static ssize_t reset_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	int ret;
	unsigned short do_reset;
	struct zram *zram;
	struct gendisk *disk;

	ret = kstrtou16(buf, 10, &do_reset);
	if (ret)
		return ret;

	if (!do_reset)
		return -EINVAL;

	zram = dev_to_zram(dev);
	disk = zram->disk;

	mutex_lock(&disk->open_mutex);
	/* Do not reset an active device or claimed device */
	if (disk_openers(disk) || zram->claim) {
		mutex_unlock(&disk->open_mutex);
		return -EBUSY;
	}

	/* From now on, anyone can't open /dev/zram[0-9] */
	zram->claim = true;
	mutex_unlock(&disk->open_mutex);

	/* Make sure all the pending I/O are finished */
	sync_blockdev(disk->part0);
	zram_reset_device(zram);

	mutex_lock(&disk->open_mutex);
	zram->claim = false;
	mutex_unlock(&disk->open_mutex);

	return len;
}

static int zram_open(struct gendisk *disk, blk_mode_t mode)
{
	struct zram *zram = disk->private_data;

	WARN_ON(!mutex_is_locked(&disk->open_mutex));

	/* zram was claimed to reset so open request fails */
	if (zram->claim)
		return -EBUSY;
	return 0;
}

static const struct block_device_operations zram_devops = {
	.open = zram_open,
	.submit_bio = zram_submit_bio,
	.swap_slot_free_notify = zram_slot_free_notify,
	.owner = THIS_MODULE
};

static DEVICE_ATTR_WO(compact);
static DEVICE_ATTR_RW(disksize);
static DEVICE_ATTR_RO(initstate);
static DEVICE_ATTR_WO(reset);
static DEVICE_ATTR_WO(mem_limit);
static DEVICE_ATTR_WO(mem_used_max);
static DEVICE_ATTR_WO(idle);
static DEVICE_ATTR_RW(max_comp_streams);
static DEVICE_ATTR_RW(comp_algorithm);
#ifdef CONFIG_ZRAM_WRITEBACK
static DEVICE_ATTR_RW(backing_dev);
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
static DEVICE_ATTR_RW(charon_wb_compressed);
#endif
static DEVICE_ATTR_WO(writeback);
static DEVICE_ATTR_RW(writeback_limit);
static DEVICE_ATTR_RW(writeback_limit_enable);
#endif
#ifdef CONFIG_ZRAM_MULTI_COMP
static DEVICE_ATTR_RW(recomp_algorithm);
static DEVICE_ATTR_WO(recompress);
#endif

#ifdef CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL
/* Aggregate known backing only: no slot identity or ownership is exported. */
static ssize_t charon_meta_stat_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	const size_t entry = sizeof(*zram->table);
	size_t stamp = 0, shadow_slab = 0, queue = 0, scratch = 0;
	u64 slots = 0, payload = 0, backing = 0, pool = 0;

#ifdef CONFIG_ZRAM_TRACK_ENTRY_ACTIME
	stamp = sizeof(zram->table[0].ac_time);
#endif
	down_read(&zram->init_lock);
	if (init_done(zram)) {
		slots = zram->disksize >> PAGE_SHIFT;
		payload = slots * entry;
		backing = round_up(payload, (u64)PAGE_SIZE);
		pool = (u64)zs_get_total_pages(zram->mem_pool) << PAGE_SHIFT;
#ifdef CONFIG_ZRAM_CHARON_SDDC_SHADOW
		if (zram->sddc_shadow) {
			shadow_slab = ksize(zram->sddc_shadow);
			queue = sizeof(zram->sddc_shadow->observer.jobs);
			scratch = PAGE_SIZE;
		}
#endif
	}
	up_read(&zram->init_lock);

	return sysfs_emit(buf,
			  "slots=%llu entry_bytes=%zu timestamp_bytes_per_slot=%zu "
			  "table_payload_bytes=%llu table_backing_bytes=%llu "
			  "pool_backing_bytes=%llu shadow_slab_bytes=%zu "
			  "shadow_queue_payload_bytes=%zu shadow_scratch_bytes=%zu\n",
			  slots, entry, stamp, payload, backing, pool,
			  shadow_slab, queue, scratch);
}
static DEVICE_ATTR_RO(charon_meta_stat);
#endif

#ifdef CONFIG_ZRAM_CHARON_SDDC_ALIAS_FIXTURE
/* This image cannot contain Swap; the opt-in controls only disposable zram1. */
static bool charon_alias_enabled __ro_after_init;

static int __init charon_alias_setup(char *str)
{
	return str ? kstrtobool(str, &charon_alias_enabled) : -EINVAL;
}
early_param("charon_sddc_alias_test", charon_alias_setup);

static int zram_sddc_alias_run(struct zram *zram, struct page *left,
			       struct page *right)
{
	unsigned long base_handle, replaced;
	unsigned int base_size, dropped;
	void *a, *b;
	int ret = -EINVAL;

	lockdep_assert_held_write(&zram->init_lock);
	if (!zram->sddc_shadow || zram->disksize != 16 * SZ_1M ||
	    atomic_read(&zram->alias_slots))
		return -EINVAL;
#ifdef CONFIG_ZRAM_WRITEBACK
	if (zram->backing_dev)
		return -EINVAL;
#endif
	zram_slot_lock(zram, 1);
	if (!zram_slot_trylock(zram, 2)) {
		zram_slot_unlock(zram, 1);
		return -EAGAIN;
	}

	/* Both locks cover all reads, the exact comparison, and publication. */
	if (!zram_shadow_eligible(zram, 1) || !zram_shadow_eligible(zram, 2) ||
	    zram_test_flag(zram, 1, ZRAM_INCOMPRESSIBLE) ||
	    zram_test_flag(zram, 2, ZRAM_INCOMPRESSIBLE))
		goto out;
	base_handle = zram_get_handle(zram, 1);
	replaced = zram_get_handle(zram, 2);
	base_size = zram_get_obj_size(zram, 1);
	dropped = zram_get_obj_size(zram, 2);
	if (!base_size || !dropped || base_handle == replaced)
		goto out;
	ret = zram_read_from_zspool(zram, left, 1);
	if (!ret)
		ret = zram_read_from_zspool(zram, right, 2);
	if (ret)
		goto out;
	a = kmap_local_page(left);
	b = kmap_local_page(right);
	ret = memcmp(a, b, PAGE_SIZE) ? -ENODATA : 0;
	kunmap_local(b);
	kunmap_local(a);
	if (ret)
		goto out;

	zram_shadow_invalidate(zram, 1);
	zram_shadow_invalidate(zram, 2);
	zram_clear_flag(zram, 1, ZRAM_IDLE);
	zram_clear_flag(zram, 2, ZRAM_IDLE);
	zram_set_handle(zram, 2, base_handle);
	zram_set_obj_size(zram, 2, base_size);
	zram_set_priority(zram, 2, zram_get_priority(zram, 1));
	atomic_set(&zram->alias_slots, BIT(0) | BIT(1));
	zs_free(zram->mem_pool, replaced);
	atomic64_sub(dropped, &zram->stats.compr_data_size);
out:
	zram_slot_unlock(zram, 2);
	zram_slot_unlock(zram, 1);
	return ret;
}

static ssize_t charon_sddc_alias_fixture_store(struct device *dev,
					       struct device_attribute *attr,
					       const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct gendisk *disk = zram->disk;
	struct page *left, *right;
	int ret = -ENOMEM;

	if (!charon_alias_enabled || strcmp(disk->disk_name, "zram1"))
		return -EOPNOTSUPP;
	if (!sysfs_streq(buf, "1"))
		return -EINVAL;
	left = alloc_page(GFP_NOIO);
	right = alloc_page(GFP_NOIO);
	if (!left || !right)
		goto free;

	mutex_lock(&disk->open_mutex);
	if (disk_openers(disk) || zram->claim) {
		mutex_unlock(&disk->open_mutex);
		ret = -EBUSY;
		goto free;
	}
	zram->claim = true;
	mutex_unlock(&disk->open_mutex);

	ret = sync_blockdev(disk->part0);
	if (!ret) {
		down_write(&zram->init_lock);
		ret = zram_sddc_alias_run(zram, left, right);
		up_write(&zram->init_lock);
	}
	mutex_lock(&disk->open_mutex);
	zram->claim = false;
	mutex_unlock(&disk->open_mutex);
free:
	if (right) {
		clear_highpage(right);
		__free_page(right);
	}
	if (left) {
		clear_highpage(left);
		__free_page(left);
	}
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(charon_sddc_alias_fixture);
#endif

#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
struct zram_delta_snapshot {
	unsigned long handle;
	u64 generation;
	unsigned int size;
};

static int zram_delta_snapshot(struct zram *zram, unsigned int index,
			      struct page *scratch, u8 *out,
			      struct zram_delta_snapshot *snap)
{
	void *mapped;
	int ret = -EINVAL;

	zram_slot_lock(zram, index);
	if (!zram_shadow_eligible(zram, index) ||
	    zram_test_flag(zram, index, ZRAM_INCOMPRESSIBLE))
		goto unlock;
	snap->generation = zram_shadow_epoch(zram->sddc_shadow, index, false);
	if (!snap->generation || snap->generation == U64_MAX)
		goto unlock;
	snap->handle = zram_get_handle(zram, index);
	snap->size = zram_get_obj_size(zram, index);
	ret = zram_read_from_zspool(zram, scratch, index);
	if (!ret) {
		mapped = kmap_local_page(scratch);
		memcpy(out, mapped, PAGE_SIZE);
		kunmap_local(mapped);
	}
unlock:
	zram_slot_unlock(zram, index);
	return ret;
}

static bool zram_delta_match(struct zram *zram, unsigned int index,
			     const struct zram_delta_snapshot *snap)
{
	return zram_shadow_eligible(zram, index) &&
	       zram_shadow_epoch(zram->sddc_shadow, index, false) == snap->generation &&
	       zram_get_handle(zram, index) == snap->handle &&
	       zram_get_obj_size(zram, index) == snap->size;
}

/* All records are prepared privately before any native slot is replaced. */
static int zram_delta_publish(struct zram *zram,
			      struct zram_sddc_delta_fixture *d,
			      const struct zram_delta_snapshot *snap,
			      const unsigned int *used)
{
	unsigned int locked = 0, i, index;
	int ret = -EAGAIN;

	/* Base then targets in ascending order. Never wait with multiple locks. */
	for (i = 0; i <= d->count; i++) {
		index = i + 1;
		if (!zram_slot_trylock(zram, index))
			goto unlock;
		locked++;
	}
	ret = -ESTALE;
	for (i = 0; i <= d->count; i++)
		if (!zram_delta_match(zram, i + 1, &snap[i]))
			goto unlock;

	for (i = 0; i < d->count; i++) {
		index = i + ZRAM_DELTA_FIRST;
		zram_free_page(zram, index);
		zram_set_obj_size(zram, index, used[i]);
		atomic64_inc(&zram->stats.pages_stored);
	}
	smp_store_release(&zram->sddc_delta, d);
	ret = 0;
unlock:
	while (locked)
		zram_slot_unlock(zram, locked--);
	return ret;
}

static int zram_sddc_delta_run(struct zram *zram, unsigned int count)
{
	struct zram_delta_snapshot snap[ZRAM_DELTA_MAX + 1];
	unsigned int used[ZRAM_DELTA_MAX];
	struct zram_sddc_delta_fixture *d;
	struct crypto_comp *tfm = NULL;
	struct charon_sddc_base *base = NULL;
	struct charon_sddc_record *record = NULL, *old;
	struct page *page;
	u8 *work, *left, *right, *payload, *scratch, *frame, *expected;
	unsigned int compressed = 2 * PAGE_SIZE, base_len, i;
	u64 base_generation;
	u32 crc;
	long before;
	int ret = -ENOMEM;
	const char *stage = "alloc";

	lockdep_assert_held_write(&zram->init_lock);
	if (!count || count > ZRAM_DELTA_MAX ||
	    !zram->sddc_shadow || zram->sddc_delta ||
	    zram->disksize != 16 * SZ_1M || atomic_read(&zram->alias_slots))
		return -EINVAL;
#ifdef CONFIG_ZRAM_WRITEBACK
	if (zram->backing_dev)
		return -EINVAL;
#endif
	d = kzalloc(sizeof(*d), GFP_NOIO);
	if (!d)
		return -ENOMEM;
	d->count = count;
	spin_lock_init(&d->state_lock);
	charon_sddc_pool_init(&d->pool, PAGE_SIZE * 2);
	charon_sddc_budget_init(&d->budget, PAGE_SIZE);
	page = alloc_page(GFP_NOIO);
	/* LZ4KD checks its worst-case bound before it tries to encode. */
	work = kvzalloc(7 * PAGE_SIZE, GFP_NOIO);
	d->nr_lanes = charon_delta_dual_read ? ZRAM_DELTA_READ_LANES : 1;
	if (!page || !work)
		goto free;
	for (i = 0; i < d->nr_lanes; i++) {
		spin_lock_init(&d->read[i].lock);
		d->read[i].workspace = kmalloc(PAGE_SIZE, GFP_NOIO);
		if (!d->read[i].workspace)
			goto free;
	}
	stage = "alloc_codec";
	tfm = crypto_alloc_comp("lz4kd-generic", 0, 0);
	if (IS_ERR(tfm)) {
		ret = PTR_ERR(tfm);
		goto free;
	}

	left = work;
	right = left + PAGE_SIZE;
	payload = right + PAGE_SIZE;
	scratch = payload + 2 * PAGE_SIZE;
	frame = scratch + PAGE_SIZE;
	expected = frame + PAGE_SIZE;
	stage = "base_snapshot";
	ret = zram_delta_snapshot(zram, 1, page, left, &snap[0]);
	if (ret)
		goto free;
	stage = "base_compress";
	ret = crypto_comp_compress(tfm, left, PAGE_SIZE, payload, &compressed);
	if (ret)
		goto free;
	stage = "base_admit";
	ret = charon_sddc_lz4kd_admit(&d->pool, tfm, ZRAM_DELTA_DOMAIN, 1,
				     left, payload, compressed, scratch, &base);
	if (ret)
		goto free;
	charon_sddc_base_payload(base, &base_len, &crc, &base_generation);
	for (i = 0; i < count; i++) {
		struct charon_sddc_slot *slot = &d->slots[i];

		stage = "target_snapshot";
		ret = zram_delta_snapshot(zram, i + ZRAM_DELTA_FIRST, page,
					  right, &snap[i + 1]);
		if (ret)
			goto free;
		stage = "same_page";
		if (!memcmp(left, right, PAGE_SIZE)) {
			ret = -ENODATA;
			goto free;
		}
		stage = "encode";
		/* Base admission copied its bytes into the immutable pool. */
		ret = charon_sddc_lz4kd_try_fixture(tfm, left, right, scratch,
						   frame, payload, PAGE_SIZE,
						   snap[i + 1].size, 128, 32,
						   &used[i]);
		if (ret)
			goto free;
		slot->domain = ZRAM_DELTA_DOMAIN;
		slot->generation = snap[i + 1].generation;
		before = atomic_long_read(&d->budget.bytes);
		stage = "record_create";
		ret = charon_sddc_record_new(&d->budget, base, base_generation,
					     slot->domain, slot->generation,
					     frame, used[i], &record);
		if (ret)
			goto free;
		stage = "record_budget";
		if (atomic_long_read(&d->budget.bytes) - before >= snap[i + 1].size) {
			ret = -ENOSPC;
			goto free;
		}
		stage = "reconstruct";
		ret = charon_sddc_record_read(record, tfm, d->read[0].workspace,
					      scratch, expected);
		if (ret || memcmp(expected, right, PAGE_SIZE)) {
			ret = -EIO;
			goto free;
		}
		stage = "direct_decoder_check";
		ret = charon_sddc_record_read_generic(record, d->read[0].workspace,
						      scratch, expected);
		if (ret || memcmp(expected, right, PAGE_SIZE)) {
			ret = -EIO;
			goto free;
		}
		stage = "single_page_decoder_check";
		ret = charon_sddc_record_read_generic(record, d->read[0].workspace,
						      NULL, expected);
		if (ret)
			goto free; /* Unsupported frames keep all native objects. */
		if (memcmp(expected, right, PAGE_SIZE)) {
			ret = -EIO;
			goto free;
		}
		stage = "stage_record";
		ret = charon_sddc_slot_publish(slot, record, &old);
		if (ret)
			goto free;
		charon_sddc_record_put(old);
		charon_sddc_record_put(record);
		record = NULL;
	}
	crypto_free_comp(tfm);
	tfm = NULL;
	stage = "publish";
	ret = zram_delta_publish(zram, d, snap, used);
free:
	if (!IS_ERR_OR_NULL(tfm))
		crypto_free_comp(tfm);
	if (ret && ret != -ENODATA)
		pr_info("scratch Delta rejected: stage=%s error=%d\n", stage, ret);
	charon_sddc_record_put(record);
	charon_sddc_base_put(base);
	if (ret)
		zram_sddc_delta_destroy(d);
	if (page) {
		clear_highpage(page);
		__free_page(page);
	}
	if (work)
		kvfree_sensitive(work, 7 * PAGE_SIZE);
	return ret;
}

static ssize_t charon_sddc_delta_fixture_store(struct device *dev,
					       struct device_attribute *attr,
					       const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct gendisk *disk = zram->disk;
	unsigned int count;
	int ret;

	if (!charon_alias_enabled || strcmp(disk->disk_name, "zram1"))
		return -EOPNOTSUPP;
	if (kstrtouint(buf, 10, &count) ||
	    (count != 1 && count != 8 && count != 16 &&
	     count != 24 && count != ZRAM_DELTA_MAX))
		return -EINVAL;
	mutex_lock(&disk->open_mutex);
	if (disk_openers(disk) || zram->claim) {
		mutex_unlock(&disk->open_mutex);
		return -EBUSY;
	}
	zram->claim = true;
	mutex_unlock(&disk->open_mutex);
	ret = sync_blockdev(disk->part0);
	if (!ret) {
		down_write(&zram->init_lock);
		ret = zram_sddc_delta_run(zram, count);
		up_write(&zram->init_lock);
	}
	mutex_lock(&disk->open_mutex);
	zram->claim = false;
	mutex_unlock(&disk->open_mutex);
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(charon_sddc_delta_fixture);

static ssize_t charon_sddc_delta_stat_show(struct device *dev,
					   struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_sddc_delta_fixture *d;
	size_t context = 0, workspace = 0, base = 0, record = 0;
	unsigned int i;
	u64 zsmalloc_pages = 0;

	if (strcmp(zram->disk->disk_name, "zram1"))
		return -EOPNOTSUPP;
	down_read(&zram->init_lock);
	if (init_done(zram))
		zsmalloc_pages = zs_get_total_pages(zram->mem_pool);
	d = zram->sddc_delta;
	if (d) {
		spin_lock(&d->state_lock);
		context = ksize(d);
		for (i = 0; i < d->nr_lanes; i++)
			workspace += ksize(d->read[i].workspace);
		base = d->pool.bytes;
		record = atomic_long_read(&d->budget.bytes);
		spin_unlock(&d->state_lock);
	}
	up_read(&zram->init_lock);
	return sysfs_emit(buf,
			  "zsmalloc_backing_bytes=%llu delta_context_slab_bytes=%zu "
			  "delta_read_slab_bytes=%zu delta_base_slab_bytes=%zu "
			  "delta_record_slab_bytes=%zu delta_transform_slab_bytes=0 "
			  "delta_encoder_pages_bytes=0 delta_owned_lower_bound_bytes=%zu\n",
			  zsmalloc_pages << PAGE_SHIFT, context, workspace, base,
			  record, context + workspace + base + record);
}
static DEVICE_ATTR(charon_sddc_delta_stat, 0400, charon_sddc_delta_stat_show, NULL);
#endif

static struct attribute *zram_disk_attrs[] = {
#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
	&dev_attr_charon_sddc_delta_fixture.attr,
	&dev_attr_charon_sddc_delta_stat.attr,
#endif
#ifdef CONFIG_ZRAM_CHARON_SDDC_ALIAS_FIXTURE
	&dev_attr_charon_sddc_alias_fixture.attr,
#endif
	&dev_attr_disksize.attr,
	&dev_attr_initstate.attr,
	&dev_attr_reset.attr,
	&dev_attr_compact.attr,
	&dev_attr_mem_limit.attr,
	&dev_attr_mem_used_max.attr,
	&dev_attr_idle.attr,
	&dev_attr_max_comp_streams.attr,
	&dev_attr_comp_algorithm.attr,
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_backing_dev.attr,
#ifdef CONFIG_ZRAM_CHARON_WB_COMPRESSED
	&dev_attr_charon_wb_compressed.attr,
#endif
#ifdef CONFIG_ZRAM_CHARON_WB_PACK_FIXTURE
	&dev_attr_charon_pack_fixture.attr,
#endif
	&dev_attr_writeback.attr,
	&dev_attr_writeback_limit.attr,
	&dev_attr_writeback_limit_enable.attr,
#endif
	&dev_attr_io_stat.attr,
	&dev_attr_mm_stat.attr,
#ifdef CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL
	&dev_attr_charon_meta_stat.attr,
#endif
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_bd_stat.attr,
#endif
	&dev_attr_debug_stat.attr,
#ifdef CONFIG_ZRAM_CHARON_SDDC_SHADOW
	&dev_attr_charon_sddc_shadow.attr,
	&dev_attr_charon_sddc_shadow_stat.attr,
#ifdef CONFIG_ZRAM_CHARON_SWAP_OWNER
	&dev_attr_charon_swap_owner_stat.attr,
	&dev_attr_charon_swap_owner_tags.attr,
#endif
#endif
#ifdef CONFIG_ZRAM_MULTI_COMP
	&dev_attr_recomp_algorithm.attr,
	&dev_attr_recompress.attr,
#ifdef CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL
	&dev_attr_charon_recompress_scan_max.attr,
#ifdef CONFIG_ZRAM_TRACK_ENTRY_ACTIME
	&dev_attr_charon_recompress_idle_age_max.attr,
#endif
#endif
#endif
	NULL,
};

ATTRIBUTE_GROUPS(zram_disk);

/*
 * Allocate and initialize new zram device. the function returns
 * '>= 0' device_id upon success, and negative value otherwise.
 */
static int zram_add(void)
{
	struct zram *zram;
	int ret, device_id;

	zram = kzalloc(sizeof(struct zram), GFP_KERNEL);
	if (!zram)
		return -ENOMEM;

	ret = idr_alloc(&zram_index_idr, zram, 0, 0, GFP_KERNEL);
	if (ret < 0)
		goto out_free_dev;
	device_id = ret;

	init_rwsem(&zram->init_lock);
#ifdef CONFIG_ZRAM_WRITEBACK
	spin_lock_init(&zram->wb_limit_lock);
#endif

	/* gendisk structure */
	zram->disk = blk_alloc_disk(NUMA_NO_NODE);
	if (!zram->disk) {
		pr_err("Error allocating disk structure for device %d\n",
			device_id);
		ret = -ENOMEM;
		goto out_free_idr;
	}

	zram->disk->major = zram_major;
	zram->disk->first_minor = device_id;
	zram->disk->minors = 1;
	zram->disk->flags |= GENHD_FL_NO_PART;
	zram->disk->fops = &zram_devops;
	zram->disk->private_data = zram;
	snprintf(zram->disk->disk_name, 16, "zram%d", device_id);

	comp_algorithm_set(zram, ZRAM_PRIMARY_COMP, default_compressor);

	/* Actual capacity set using sysfs (/sys/block/zram<id>/disksize */
	set_capacity(zram->disk, 0);
	/* zram devices sort of resembles non-rotational disks */
	blk_queue_flag_set(QUEUE_FLAG_NONROT, zram->disk->queue);
	blk_queue_flag_set(QUEUE_FLAG_SYNCHRONOUS, zram->disk->queue);

	/*
	 * To ensure that we always get PAGE_SIZE aligned
	 * and n*PAGE_SIZED sized I/O requests.
	 */
	blk_queue_physical_block_size(zram->disk->queue, PAGE_SIZE);
	blk_queue_logical_block_size(zram->disk->queue,
					ZRAM_LOGICAL_BLOCK_SIZE);
	blk_queue_io_min(zram->disk->queue, PAGE_SIZE);
	blk_queue_io_opt(zram->disk->queue, PAGE_SIZE);
	zram->disk->queue->limits.discard_granularity = PAGE_SIZE;
	blk_queue_max_discard_sectors(zram->disk->queue, UINT_MAX);

	/*
	 * zram_bio_discard() will clear all logical blocks if logical block
	 * size is identical with physical block size(PAGE_SIZE). But if it is
	 * different, we will skip discarding some parts of logical blocks in
	 * the part of the request range which isn't aligned to physical block
	 * size.  So we can't ensure that all discarded logical blocks are
	 * zeroed.
	 */
	if (ZRAM_LOGICAL_BLOCK_SIZE == PAGE_SIZE)
		blk_queue_max_write_zeroes_sectors(zram->disk->queue, UINT_MAX);

	blk_queue_flag_set(QUEUE_FLAG_STABLE_WRITES, zram->disk->queue);
	ret = device_add_disk(NULL, zram->disk, zram_disk_groups);
	if (ret)
		goto out_cleanup_disk;

	zram_debugfs_register(zram);
	pr_info("Added device: %s\n", zram->disk->disk_name);
	return device_id;

out_cleanup_disk:
	put_disk(zram->disk);
out_free_idr:
	idr_remove(&zram_index_idr, device_id);
out_free_dev:
	kfree(zram);
	return ret;
}

static int zram_remove(struct zram *zram)
{
	bool claimed;

	mutex_lock(&zram->disk->open_mutex);
	if (disk_openers(zram->disk)) {
		mutex_unlock(&zram->disk->open_mutex);
		return -EBUSY;
	}

	claimed = zram->claim;
	if (!claimed)
		zram->claim = true;
	mutex_unlock(&zram->disk->open_mutex);

	zram_debugfs_unregister(zram);

	if (claimed) {
		/*
		 * If we were claimed by reset_store(), del_gendisk() will
		 * wait until reset_store() is done, so nothing need to do.
		 */
		;
	} else {
		/* Make sure all the pending I/O are finished */
		sync_blockdev(zram->disk->part0);
		zram_reset_device(zram);
	}

	pr_info("Removed device: %s\n", zram->disk->disk_name);

	del_gendisk(zram->disk);

	/* del_gendisk drains pending reset_store */
	WARN_ON_ONCE(claimed && zram->claim);

	/*
	 * disksize_store() may be called in between zram_reset_device()
	 * and del_gendisk(), so run the last reset to avoid leaking
	 * anything allocated with disksize_store()
	 */
	zram_reset_device(zram);

	put_disk(zram->disk);
	kfree(zram);
	return 0;
}

/* zram-control sysfs attributes */

/*
 * NOTE: hot_add attribute is not the usual read-only sysfs attribute. In a
 * sense that reading from this file does alter the state of your system -- it
 * creates a new un-initialized zram device and returns back this device's
 * device_id (or an error code if it fails to create a new device).
 */
static ssize_t hot_add_show(const struct class *class,
			const struct class_attribute *attr,
			char *buf)
{
	int ret;

	mutex_lock(&zram_index_mutex);
	ret = zram_add();
	mutex_unlock(&zram_index_mutex);

	if (ret < 0)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n", ret);
}
/* This attribute must be set to 0400, so CLASS_ATTR_RO() can not be used */
static struct class_attribute class_attr_hot_add =
	__ATTR(hot_add, 0400, hot_add_show, NULL);

static ssize_t hot_remove_store(const struct class *class,
			const struct class_attribute *attr,
			const char *buf,
			size_t count)
{
	struct zram *zram;
	int ret, dev_id;

	/* dev_id is gendisk->first_minor, which is `int' */
	ret = kstrtoint(buf, 10, &dev_id);
	if (ret)
		return ret;
	if (dev_id < 0)
		return -EINVAL;

	mutex_lock(&zram_index_mutex);

	zram = idr_find(&zram_index_idr, dev_id);
	if (zram) {
		ret = zram_remove(zram);
		if (!ret)
			idr_remove(&zram_index_idr, dev_id);
	} else {
		ret = -ENODEV;
	}

	mutex_unlock(&zram_index_mutex);
	return ret ? ret : count;
}
static CLASS_ATTR_WO(hot_remove);

static struct attribute *zram_control_class_attrs[] = {
	&class_attr_hot_add.attr,
	&class_attr_hot_remove.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zram_control_class);

static struct class zram_control_class = {
	.name		= "zram-control",
	.class_groups	= zram_control_class_groups,
};

static int zram_remove_cb(int id, void *ptr, void *data)
{
	WARN_ON_ONCE(zram_remove(ptr));
	return 0;
}

static void destroy_devices(void)
{
	class_unregister(&zram_control_class);
	idr_for_each(&zram_index_idr, &zram_remove_cb, NULL);
	zram_debugfs_destroy();
	idr_destroy(&zram_index_idr);
	unregister_blkdev(zram_major, "zram");
	cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
}

static int __init zram_init(void)
{
	int ret;

	BUILD_BUG_ON(__NR_ZRAM_PAGEFLAGS > BITS_PER_LONG);

	ret = cpuhp_setup_state_multi(CPUHP_ZCOMP_PREPARE, "block/zram:prepare",
				      zcomp_cpu_up_prepare, zcomp_cpu_dead);
	if (ret < 0)
		return ret;

	ret = class_register(&zram_control_class);
	if (ret) {
		pr_err("Unable to register zram-control class\n");
		cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
		return ret;
	}

	zram_debugfs_create();
	zram_major = register_blkdev(0, "zram");
	if (zram_major <= 0) {
		pr_err("Unable to get major number\n");
		class_unregister(&zram_control_class);
		cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
		return -EBUSY;
	}

	while (num_devices != 0) {
		mutex_lock(&zram_index_mutex);
		ret = zram_add();
		mutex_unlock(&zram_index_mutex);
		if (ret < 0)
			goto out_error;
		num_devices--;
	}

	return 0;

out_error:
	destroy_devices();
	return ret;
}

static void __exit zram_exit(void)
{
	destroy_devices();
}

module_init(zram_init);
module_exit(zram_exit);

module_param(num_devices, uint, 0);
MODULE_PARM_DESC(num_devices, "Number of pre-created zram devices");

MODULE_LICENSE("Dual BSD/GPL");
MODULE_AUTHOR("Nitin Gupta <ngupta@vflare.org>");
MODULE_DESCRIPTION("Compressed RAM Block Device");
