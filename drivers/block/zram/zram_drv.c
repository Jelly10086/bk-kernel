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
#include <linux/wait_bit.h>
#include <linux/bitfield.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/device.h>
#include <linux/genhd.h>
#include <linux/highmem.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/backing-dev.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/sysfs.h>
#include <linux/debugfs.h>
#include <linux/cpuhotplug.h>
#include <linux/completion.h>
#include <linux/part_stat.h>
#include <linux/kernel_read_file.h>
#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
#include <linux/backlight.h>
#include <linux/jiffies.h>
#include <linux/thermal.h>
#endif

#include "zram_drv.h"

static DEFINE_IDR(zram_index_idr);
/* idr index must be protected */
static DEFINE_MUTEX(zram_index_mutex);

static int zram_major;
static const char *default_compressor = CONFIG_ZRAM_DEF_COMP;
#ifdef CONFIG_ZRAM_MULTI_COMP
static const char *default_recomp_compressor = CONFIG_ZRAM_DEF_RECOMP;
#endif

/* Module params (documentation at end) */
static unsigned int num_devices = 1;
/*
 * Pages that compress to sizes equals or greater than this are stored
 * uncompressed in memory.
 */
static size_t huge_class_size;

static const struct block_device_operations zram_devops;
static const struct block_device_operations zram_wb_devops;

static void zram_free_page(struct zram *zram, size_t index);
static void zram_release_object(struct zram *zram, size_t index);
static int read_from_zspool(struct zram *zram, u32 index, struct page *page);

/* swap_slot_free_notify can run under the swap lock. */
static __must_check bool zram_slot_trylock(struct zram *zram, u32 index)
{
	return !test_and_set_bit_lock(ZRAM_LOCK, &zram->table[index].flags);
}

static void zram_slot_lock(struct zram *zram, u32 index)
{
	wait_on_bit_lock(&zram->table[index].flags, ZRAM_LOCK, TASK_UNINTERRUPTIBLE);
}

static void zram_slot_unlock(struct zram *zram, u32 index)
{
	clear_and_wake_up_bit(ZRAM_LOCK, &zram->table[index].flags);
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

/* Flag updates require the slot lock. */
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

static unsigned int zram_priority(struct zram *zram, u32 index)
{
#ifdef CONFIG_ZRAM_MULTI_COMP
	return FIELD_GET(ZRAM_PRIO_MASK, zram->table[index].flags);
#else
	return 0;
#endif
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
#else
static inline bool is_partial_io(struct bio_vec *bvec)
{
	return false;
}
#endif

/*
 * Check if request is within bounds and aligned on zram logical blocks.
 */
static inline bool valid_io_request(struct zram *zram,
		sector_t start, unsigned int size)
{
	u64 end, bound;

	/* unaligned request */
	if (unlikely(start & (ZRAM_SECTOR_PER_LOGICAL_BLOCK - 1)))
		return false;
	if (unlikely(size & (ZRAM_LOGICAL_BLOCK_SIZE - 1)))
		return false;

	end = start + (size >> SECTOR_SHIFT);
	bound = zram->disksize >> SECTOR_SHIFT;
	/* out of range range */
	if (unlikely(start >= bound || end > bound || start > end))
		return false;

	/* I/O request is valid */
	return true;
}

static void update_position(u32 *index, int *offset, struct bio_vec *bvec)
{
	*index  += (*offset + bvec->bv_len) / PAGE_SIZE;
	*offset = (*offset + bvec->bv_len) % PAGE_SIZE;
}

static inline void update_used_max(struct zram *zram,
					const unsigned long pages)
{
	unsigned long old_max, cur_max;

	old_max = atomic_long_read(&zram->stats.max_used_pages);

	do {
		cur_max = old_max;
		if (pages > cur_max)
			old_max = atomic_long_cmpxchg(
				&zram->stats.max_used_pages, cur_max, pages);
	} while (old_max != cur_max);
}

static bool zram_over_limit(struct zram *zram)
{
	unsigned long pages = zs_get_total_pages(zram->mem_pool);
	unsigned long limit = READ_ONCE(zram->limit_pages);

	update_used_max(zram, pages);
	return limit && pages > limit;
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
	if (buf == tmp || limit > U64_MAX - (PAGE_SIZE - 1))
		return -EINVAL;

	down_write(&zram->init_lock);
	WRITE_ONCE(zram->limit_pages, PAGE_ALIGN(limit) >> PAGE_SHIFT);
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

#ifdef CONFIG_ZRAM_SHENG
#define ZRAM_TIME_BUCKETS 64

struct zram_lifetime {
	struct rcu_head rcu;
	u32 count;
	u32 seconds[ZRAM_TIME_BUCKETS];
	atomic64_t bins[ZRAM_TIME_BUCKETS + 1];
};

static void zram_update_peak(atomic64_t *peak, s64 value)
{
	s64 old = atomic64_read(peak);

	while (old < value && !atomic64_try_cmpxchg_relaxed(peak, &old, value))
		;
}

static void zram_update_average(struct zram *zram, u64 pages)
{
	u64 now = ktime_to_ms(ktime_get_boottime());
	u64 delta, length, avg;

	zram_update_peak(&zram->stats.origin_pages_max, pages);
	if (now <= READ_ONCE(zram->last_sample) + 200 &&
	    READ_ONCE(zram->last_sample))
		return;

	spin_lock(&zram->sample_lock);
	avg = atomic64_read(&zram->stats.avg_size);
	if (!zram->last_sample) {
		zram->first_sample = now;
		avg = pages;
	} else if (now > zram->last_sample + 200) {
		delta = now - zram->last_sample;
		length = now - zram->first_sample;
		if (pages > avg)
			avg += mul_u64_u64_div_u64(pages - avg, delta, length);
		else
			avg -= mul_u64_u64_div_u64(avg - pages, delta, length);
	} else {
		goto out;
	}
	atomic64_set(&zram->stats.avg_size, avg);
	WRITE_ONCE(zram->last_sample, now);
out:
	spin_unlock(&zram->sample_lock);
}

static void zram_record_life(struct zram *zram, u64 elapsed)
{
	struct zram_lifetime *life;
	u64 seconds;
	int i;

	seconds = div_u64(elapsed, NSEC_PER_SEC);
	rcu_read_lock();
	life = rcu_dereference(zram->life);
	if (life) {
		for (i = 0; i < life->count && seconds > life->seconds[i]; i++)
			;
		atomic64_inc(&life->bins[i]);
	}
	rcu_read_unlock();
}

static ssize_t lifetime_show(struct zram *zram, char *buf, bool counts)
{
	struct zram_lifetime *life;
	ssize_t len = 0;
	unsigned int i;

	down_read(&zram->init_lock);
	life = rcu_dereference_protected(zram->life, lockdep_is_held(&zram->init_lock));
	if (!life) {
		len = -EINVAL;
		goto out;
	}
	for (i = 0; i < life->count; i++)
		len += sysfs_emit_at(buf, len, "%u\t", life->seconds[i]);
	len += sysfs_emit_at(buf, len, ">%u\n", life->seconds[i - 1]);
	if (counts) {
		for (i = 0; i <= life->count; i++)
			len += sysfs_emit_at(buf, len, "%lld%c",
					     atomic64_read(&life->bins[i]),
					     i == life->count ? '\n' : '\t');
	}
out:
	up_read(&zram->init_lock);
	return len;
}

static ssize_t pages_life_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	return lifetime_show(dev_to_zram(dev), buf, true);
}

static ssize_t time_list_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	return lifetime_show(dev_to_zram(dev), buf, false);
}

static ssize_t time_list_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_lifetime *life;
	char *args, *input, *field;
	unsigned int i;
	ssize_t ret = -EINVAL;

	input = kstrndup(buf, len, GFP_KERNEL);
	if (!input)
		return -ENOMEM;
	life = kzalloc(sizeof(*life), GFP_KERNEL);
	if (!life) {
		kfree(input);
		return -ENOMEM;
	}
	args = strim(input);
	field = strsep(&args, " ");
	if (kstrtouint(field, 10, &life->count) ||
	    !life->count || life->count > ZRAM_TIME_BUCKETS)
		goto out;
	for (i = 0; i < life->count; i++) {
		field = strsep(&args, " ");
		if (!field || kstrtouint(field, 10, &life->seconds[i]) ||
		    (i && life->seconds[i] <= life->seconds[i - 1]))
			goto out;
	}
	if (args)
		goto out;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		life = rcu_replace_pointer(zram->life, life,
					    lockdep_is_held(&zram->init_lock));
		ret = len;
	}
	up_write(&zram->init_lock);
out:
	kfree_rcu(life, rcu);
	kfree(input);
	return ret;
}

static ssize_t avg_size_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	return sysfs_emit(buf, "%8lld\n", atomic64_read(&dev_to_zram(dev)->stats.avg_size));
}

static ssize_t origin_pages_max_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%8lld\n",
			  atomic64_read(&dev_to_zram(dev)->stats.origin_pages_max));
}

static ssize_t wb_pages_max_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	return sysfs_emit(buf, "%8lld\n",
			  atomic64_read(&dev_to_zram(dev)->stats.wb_pages_max));
}

static DEVICE_ATTR_RW(time_list);
static DEVICE_ATTR_RO(pages_life);
static DEVICE_ATTR_RO(avg_size);
static DEVICE_ATTR_RO(origin_pages_max);
static DEVICE_ATTR_RO(wb_pages_max);
#endif

static void zram_clear_idle(struct zram *zram, u32 index)
{
	zram->table[index].flags &= ~(BIT(ZRAM_IDLE) | ZRAM_IDLE_MASK | BIT(ZRAM_PP_SLOT));
}

static unsigned int zram_idle_count(struct zram *zram, u32 index)
{
	return FIELD_GET(ZRAM_IDLE_MASK, zram->table[index].flags);
}

static bool zram_idle_candidate(struct zram *zram, u32 index)
{
	if (zram_test_flag(zram, index, ZRAM_PP_SLOT) ||
	    zram_test_flag(zram, index, ZRAM_WB))
		return false;
	if (IS_ENABLED(CONFIG_ZRAM_SHENG))
		return zram_test_flag(zram, index, ZRAM_COMPRESS_LOW);
	return zram_allocated(zram, index);
}

static ssize_t zram_mark_idle(struct zram *zram, const char *buf, size_t len,
			      bool idle)
{
	unsigned long nr_pages, index;

	if (!sysfs_streq(buf, "all"))
		return -EINVAL;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}

	nr_pages = zram->disksize >> PAGE_SHIFT;
	for (index = 0; index < nr_pages; index++) {
		cond_resched();
		zram_slot_lock(zram, index);
		if (!idle) {
			zram_clear_idle(zram, index);
		} else if (zram_idle_candidate(zram, index)) {
			if (zram_idle_count(zram, index) < ZRAM_IDLE_MAX)
				zram->table[index].flags += FIELD_PREP(ZRAM_IDLE_MASK, 1);
			zram_set_flag(zram, index, ZRAM_IDLE);
		}
		zram_slot_unlock(zram, index);
	}
	up_read(&zram->init_lock);
	return len;
}

static ssize_t idle_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t len)
{
	return zram_mark_idle(dev_to_zram(dev), buf, len, true);
}

#ifdef CONFIG_ZRAM_SHENG
static ssize_t new_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t len)
{
	return zram_mark_idle(dev_to_zram(dev), buf, len, false);
}

static ssize_t zram_idle_stats(struct zram *zram, char *buf, bool idle)
{
	unsigned long counts[ZRAM_IDLE_MAX + 1] = {};
	unsigned long index, nr_pages;
	ssize_t len = 0;
	int i;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}
	nr_pages = zram->disksize >> PAGE_SHIFT;
	for (index = 0; index < nr_pages; index++) {
		cond_resched();
		zram_slot_lock(zram, index);
		if (zram_idle_candidate(zram, index))
			counts[zram_idle_count(zram, index)]++;
		zram_slot_unlock(zram, index);
	}
	up_read(&zram->init_lock);
	if (!idle)
		return sysfs_emit(buf, "%lu\n", counts[0]);
	for (i = 1; i <= ZRAM_IDLE_MAX; i++)
		len += sysfs_emit_at(buf, len, "%lu%c", counts[i],
				     i == ZRAM_IDLE_MAX ? '\n' : ' ');
	return len;
}

static ssize_t idle_stat_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	return zram_idle_stats(dev_to_zram(dev), buf, true);
}

static ssize_t new_stat_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	return zram_idle_stats(dev_to_zram(dev), buf, false);
}

static ssize_t low_compress_ratio_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(dev_to_zram(dev)->low_compress_ratio));
}

static ssize_t low_compress_ratio_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t len)
{
	unsigned int ratio;

	if (kstrtouint(buf, 10, &ratio) || ratio > 100)
		return -EINVAL;
	WRITE_ONCE(dev_to_zram(dev)->low_compress_ratio, ratio);
	return len;
}

static DEVICE_ATTR_WO(new);
static DEVICE_ATTR_RO(new_stat);
static DEVICE_ATTR_RO(idle_stat);
static DEVICE_ATTR_RW(low_compress_ratio);
#endif

#if defined(CONFIG_ZRAM_WRITEBACK) || defined(CONFIG_ZRAM_MULTI_COMP)
#define PP_BUCKET_SIZE 64
#define PP_BUCKETS (PAGE_SIZE / PP_BUCKET_SIZE + 1)
#define PP_HUGE BIT(0)
#define PP_IDLE BIT(1)

struct zram_pp_chunk {
	struct zram_pp_chunk *next;
	unsigned int count;
	u32 indices[252];
};

struct zram_pp {
	struct zram_pp_chunk *bucket[PP_BUCKETS];
	int largest;
};

struct zram_scan {
	unsigned int mode;
	unsigned int age;
	unsigned int priority;
	unsigned int threshold;
};

static bool pp_candidate(struct zram *zram, u32 index, const struct zram_scan *scan)
{
	if (!zram_get_obj_size(zram, index) || zram_test_flag(zram, index, ZRAM_WB))
		return false;
	if ((scan->mode & PP_IDLE) && (!zram_test_flag(zram, index, ZRAM_IDLE) ||
				       zram_idle_count(zram, index) < scan->age))
		return false;
	if ((scan->mode & PP_HUGE) && !zram_test_flag(zram, index, ZRAM_HUGE))
		return false;
#ifdef CONFIG_ZRAM_MULTI_COMP
	if (scan->priority)
		return zram_priority(zram, index) < scan->priority &&
		       !(zram->table[index].flags & ZRAM_TRIED(scan->priority)) &&
		       zram_get_obj_size(zram, index) >= scan->threshold;
#endif

	return !IS_ENABLED(CONFIG_ZRAM_SHENG) ||
		zram_test_flag(zram, index, ZRAM_COMPRESS_LOW);
}

static int pp_scan(struct zram *zram, struct zram_pp *pp,
		   const struct zram_scan *scan, u32 first, unsigned long count)
{
	unsigned long i;

	for (i = 0; i < count; i++) {
		struct zram_pp_chunk *chunk;
		u32 index = first + i;
		int bucket;

		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
		zram_slot_lock(zram, index);
		if (!pp_candidate(zram, index, scan)) {
			zram_slot_unlock(zram, index);
			continue;
		}
		bucket = zram_get_obj_size(zram, index) / PP_BUCKET_SIZE;
		zram_set_flag(zram, index, ZRAM_PP_SLOT);
		zram_slot_unlock(zram, index);

		chunk = pp->bucket[bucket];
		if (!chunk || chunk->count == ARRAY_SIZE(chunk->indices)) {
			chunk = kmalloc(sizeof(*chunk), GFP_KERNEL);
			if (!chunk) {
				zram_slot_lock(zram, index);
				zram_clear_flag(zram, index, ZRAM_PP_SLOT);
				zram_slot_unlock(zram, index);
				return -ENOMEM;
			}
			chunk->next = pp->bucket[bucket];
			chunk->count = 0;
			pp->bucket[bucket] = chunk;
			pp->largest = max(pp->largest, bucket);
		}
		chunk->indices[chunk->count++] = index;
	}
	return 0;
}

static bool pp_next(struct zram_pp *pp, u32 *index)
{
	while (pp->largest >= 0) {
		struct zram_pp_chunk *chunk = pp->bucket[pp->largest];

		if (!chunk) {
			pp->largest--;
			continue;
		}
		*index = chunk->indices[--chunk->count];
		if (!chunk->count) {
			pp->bucket[pp->largest] = chunk->next;
			kfree(chunk);
		}
		return true;
	}
	return false;
}

static void pp_release(struct zram *zram, struct zram_pp *pp)
{
	u32 index;

	if (pp) {
		while (pp_next(pp, &index)) {
			cond_resched();
			zram_slot_lock(zram, index);
			zram_clear_flag(zram, index, ZRAM_PP_SLOT);
			zram_slot_unlock(zram, index);
		}
		kfree(pp);
	}
	atomic_set(&zram->post_processing, 0);
}
#endif

#ifdef CONFIG_ZRAM_WRITEBACK
#define ZRAM_WB_BATCH_DEFAULT 32
#define ZRAM_WB_BATCH_MAX 128
#define ZRAM_WB_UNITS (PAGE_SIZE / SZ_4K)

static ssize_t compressed_writeback_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	bool enabled;
	int ret = 0;

	if (kstrtobool(buf, &enabled))
		return -EINVAL;
	down_write(&zram->init_lock);
	if (init_done(zram))
		ret = -EBUSY;
	else
		zram->compressed_wb = enabled;
	up_write(&zram->init_lock);
	return ret ?: len;
}

static ssize_t compressed_writeback_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	bool enabled;

	down_read(&zram->init_lock);
	enabled = zram->compressed_wb;
	up_read(&zram->init_lock);
	return sysfs_emit(buf, "%d\n", enabled);
}
static DEVICE_ATTR_RW(compressed_writeback);

static ssize_t writeback_batch_size_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	u32 size;

	if (kstrtou32(buf, 10, &size) || !size || size > ZRAM_WB_BATCH_MAX)
		return -EINVAL;
	down_write(&zram->init_lock);
	zram->wb_batch_size = size;
	up_write(&zram->init_lock);
	return len;
}

static ssize_t writeback_batch_size_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	u32 size;

	down_read(&zram->init_lock);
	size = zram->wb_batch_size;
	up_read(&zram->init_lock);
	return sysfs_emit(buf, "%u\n", size);
}
static DEVICE_ATTR_RW(writeback_batch_size);

static ssize_t writeback_limit_enable_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	u64 val;
	ssize_t ret = -EINVAL;

	if (kstrtoull(buf, 10, &val))
		return ret;

	down_write(&zram->init_lock);
	zram->wb_limit_enable = val;
	up_write(&zram->init_lock);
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

	down_write(&zram->init_lock);
	zram->bd_wb_limit = round_down(val, ZRAM_WB_UNITS);
	up_write(&zram->init_lock);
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

static void zram_put_read(struct zram *zram)
{
	if (refcount_dec_and_test(&zram->read_refs))
		complete(&zram->reads_done);
}

static void drain_backing_reads(struct zram *zram)
{
	if (!zram->read_wq)
		return;
	zram_put_read(zram);
	wait_for_completion(&zram->reads_done);
	destroy_workqueue(zram->read_wq);
	zram->read_wq = NULL;
}

static void reset_bdev(struct zram *zram)
{
	struct block_device *bdev;

	if (!zram->backing_dev)
		return;

	drain_backing_reads(zram);
	bdev = zram->bdev;
	blkdev_put(bdev, FMODE_READ|FMODE_WRITE|FMODE_EXCL);
	/* hope filp_close flush all of IO */
	filp_close(zram->backing_dev, NULL);
	zram->backing_dev = NULL;
	zram->bdev = NULL;
	zram->disk->fops = &zram_devops;
	kvfree(zram->bitmap);
	zram->bitmap = NULL;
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
	struct workqueue_struct *wq;
	struct inode *inode;
	struct address_space *mapping;
	size_t bitmap_sz;
	unsigned long nr_pages, *bitmap = NULL;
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

	strlcpy(file_name, buf, PATH_MAX);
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

	bdev = blkdev_get_by_dev(inode->i_rdev,
			FMODE_READ | FMODE_WRITE | FMODE_EXCL, zram);
	if (IS_ERR(bdev)) {
		err = PTR_ERR(bdev);
		bdev = NULL;
		goto out;
	}

	nr_pages = i_size_read(inode) >> PAGE_SHIFT;
	/* Refuse to use zero sized device (also prevents self reference) */
	if (nr_pages < 2) {
		err = -EINVAL;
		goto out;
	}

	bitmap_sz = BITS_TO_LONGS(nr_pages) * sizeof(long);
	bitmap = kvzalloc(bitmap_sz, GFP_KERNEL);
	if (!bitmap) {
		err = -ENOMEM;
		goto out;
	}

	wq = alloc_workqueue("zram_read", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!wq) {
		err = -ENOMEM;
		goto out;
	}

	reset_bdev(zram);
	init_completion(&zram->reads_done);
	refcount_set(&zram->read_refs, 1);
	zram->read_wq = wq;
	zram->bdev = bdev;
	zram->backing_dev = backing_dev;
	zram->bitmap = bitmap;
	zram->nr_pages = nr_pages;
	/*
	 * With writeback feature, zram does asynchronous IO so it's no longer
	 * synchronous device so let's remove synchronous io flag. Othewise,
	 * upper layer(e.g., swap) could wait IO completion rather than
	 * (submit and return), which will cause system sluggish.
	 * Furthermore, when the IO function returns(e.g., swap_readpage),
	 * upper layer expects IO was done so it could deallocate the page
	 * freely but in fact, IO is going on so finally could cause
	 * use-after-free when the IO is really done.
	 */
	zram->disk->fops = &zram_wb_devops;
	up_write(&zram->init_lock);

	pr_info("setup backing device %s\n", file_name);
	kfree(file_name);

	return len;
out:
	kvfree(bitmap);

	if (bdev)
		blkdev_put(bdev, FMODE_READ | FMODE_WRITE | FMODE_EXCL);

	if (backing_dev)
		filp_close(backing_dev, NULL);

	up_write(&zram->init_lock);

	kfree(file_name);

	return err;
}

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

#ifdef CONFIG_ZRAM_SHENG
	zram_update_peak(&zram->stats.wb_pages_max,
			 atomic64_inc_return(&zram->stats.bd_count));
#else
	atomic64_inc(&zram->stats.bd_count);
#endif
	return blk_idx;
}

static void free_block_bdev(struct zram *zram, unsigned long blk_idx)
{
	int was_set;

	was_set = test_and_clear_bit(blk_idx, zram->bitmap);
	WARN_ON_ONCE(!was_set);
	atomic64_dec(&zram->stats.bd_count);
}

struct zram_backing {
	unsigned long block;
	refcount_t refs;
	unsigned int size;
	u8 priority;
};

static void zram_put_backing(struct zram *zram, struct zram_backing *entry)
{
	if (refcount_dec_and_test(&entry->refs)) {
		free_block_bdev(zram, entry->block);
		kfree(entry);
	}
}

struct zram_read {
	struct zram *zram;
	struct zram_backing *entry;
	struct bio *parent;
	struct bio *bio;
	struct page *page;
	struct page *compressed;
	struct work_struct work;
};

static int decode_backing(struct zram_read *read)
{
	struct zram_backing *entry = read->entry;
	struct scatterlist sg;

	sg_init_table(&sg, 1);
	sg_set_page(&sg, read->compressed, entry->size, 0);
	return zcomp_decompress(read->zram->comps[entry->priority],
				&sg, entry->size, read->page);
}

static void zram_finish_read(struct zram_read *read, blk_status_t status)
{
	struct zram *zram = read->zram;
	struct bio *parent = read->parent;
	struct page *page = read->page;

	if (status)
		atomic64_inc(&zram->stats.failed_reads);
	else
		flush_dcache_page(page);
	bio_put(read->bio);
	if (read->compressed)
		__free_page(read->compressed);
	zram_put_backing(zram, read->entry);
	kfree(read);
	zram_put_read(zram);
	if (parent) {
		if (status && !parent->bi_status)
			parent->bi_status = status;
		bio_endio(parent);
	} else {
		page_endio(page, false, blk_status_to_errno(status));
	}
}

static void zram_decode_work(struct work_struct *work)
{
	struct zram_read *read = container_of(work, struct zram_read, work);
	int ret = decode_backing(read);

	zram_finish_read(read, errno_to_blk_status(ret));
}

static void zram_read_end_io(struct bio *bio)
{
	struct zram_read *read = bio->bi_private;

	if (!bio->bi_status && read->compressed) {
		queue_work(read->zram->read_wq, &read->work);
		return;
	}
	zram_finish_read(read, bio->bi_status);
}

/* A nested synchronous submission must run outside the parent bio list. */
static void zram_sync_read(struct work_struct *work)
{
	struct zram_read *read = container_of(work, struct zram_read, work);

	submit_bio_wait(read->bio);
}

static int zram_read_backing(struct zram *zram, struct zram_backing *entry,
			     struct page *page, struct bio *parent, bool sync)
{
	struct zram_read *read;
	struct bio *bio;
	int ret = -ENOMEM;

	read = kzalloc(sizeof(*read), GFP_NOIO);
	if (!read)
		goto put_entry;
	if (entry->size != PAGE_SIZE) {
		read->compressed = alloc_page(GFP_NOIO | __GFP_HIGHMEM);
		if (!read->compressed)
			goto free_read;
	}
	bio = bio_alloc(GFP_NOIO, 1);
	if (!bio)
		goto free_read;

	bio_set_dev(bio, zram->bdev);
	bio->bi_iter.bi_sector = entry->block << SECTORS_PER_PAGE_SHIFT;
	bio->bi_opf = REQ_OP_READ;
	if (bio_add_page(bio, read->compressed ?: page, PAGE_SIZE, 0) != PAGE_SIZE) {
		ret = -EIO;
		goto put_bio;
	}

	read->bio = bio;
	read->zram = zram;
	read->entry = entry;
	read->parent = parent;
	read->page = page;
	atomic64_inc(&zram->stats.bd_reads);
	if (sync) {
		INIT_WORK(&read->work, zram_sync_read);
		queue_work(zram->read_wq, &read->work);
		flush_work(&read->work);
		ret = blk_status_to_errno(bio->bi_status);
		if (!ret && read->compressed)
			ret = decode_backing(read);
		goto put_bio;
	}

	if (read->compressed)
		INIT_WORK(&read->work, zram_decode_work);
	bio->bi_private = read;
	bio->bi_end_io = zram_read_end_io;
	if (parent)
		bio_inc_remaining(parent);
	submit_bio(bio);
	return 1;

put_bio:
	bio_put(bio);
free_read:
	if (read->compressed)
		__free_page(read->compressed);
	kfree(read);
put_entry:
	zram_put_backing(zram, entry);
	zram_put_read(zram);
	return ret;
}

#define PAGE_WB_SIG "page_index="

static int zram_parse_idle(const char *buf, unsigned long *limit, unsigned int *age)
{
	char *input, *args, *field;
	int ret = -EINVAL;

	if (sysfs_streq(buf, "idle"))
		return 0;
	if (!IS_ENABLED(CONFIG_ZRAM_SHENG) || strncmp(buf, "idle ", 5))
		return -EINVAL;
	args = input = kstrdup(buf + 5, GFP_KERNEL);
	if (!input)
		return -ENOMEM;
	field = strsep(&args, " ");
	if (kstrtoul(field, 10, limit))
		goto out;
	if (args && kstrtouint(args, 10, age))
		goto out;
	*age = min_t(unsigned int, *age, ZRAM_IDLE_MAX);
	ret = 0;
out:
	kfree(input);
	return ret;
}

struct zram_wb_req {
	struct completion done;
	struct zram_backing *entry;
	struct page *page;
	struct bio *bio;
	u32 index;
};

static void zram_writeback_end_io(struct bio *bio)
{
	struct zram_wb_req *req = bio->bi_private;

	complete(&req->done);
}

static void refund_writeback(struct zram *zram)
{
	spin_lock(&zram->wb_limit_lock);
	if (zram->wb_limit_enable)
		zram->bd_wb_limit += ZRAM_WB_UNITS;
	spin_unlock(&zram->wb_limit_lock);
}

static int finish_writeback(struct zram *zram, struct zram_wb_req *req)
{
	int ret;
	u32 index = req->index;

	wait_for_completion_io(&req->done);
	ret = blk_status_to_errno(req->bio->bi_status);
	bio_put(req->bio);
	if (ret)
		refund_writeback(zram);
	else
		atomic64_inc(&zram->stats.bd_writes);

	zram_slot_lock(zram, index);
	if (!ret && zram_test_flag(zram, index, ZRAM_PP_SLOT)) {
		zram_release_object(zram, index);
		zram_set_flag(zram, index, ZRAM_WB);
		zram->table[index].backing = req->entry;
	} else {
		zram_put_backing(zram, req->entry);
	}
	zram_clear_flag(zram, index, ZRAM_PP_SLOT);
	zram_slot_unlock(zram, index);
	return ret;
}

static int copy_compressed_slot(struct zram *zram, u32 index, struct page *page,
				unsigned int size)
{
	unsigned long handle = zram_get_handle(zram, index);
	struct scatterlist sg[2];
	void *dst;
	size_t copied;

	zs_obj_read_sg_begin(zram->mem_pool, handle, sg, size);
	dst = kmap_local_page(page);
	copied = sg_copy_to_buffer(sg, sg_is_last(sg) ? 1 : 2, dst, size);
	memset(dst + size, 0, PAGE_SIZE - size);
	kunmap_local(dst);
	zs_obj_read_sg_end(zram->mem_pool, handle);
	return copied == size ? 0 : -EIO;
}

static int submit_writeback(struct zram *zram, struct zram_wb_req *req, u32 index)
{
	struct zram_backing *entry;
	struct bio *bio;
	unsigned int size = PAGE_SIZE, priority = 0;
	int ret = -ENOMEM;

	if (!req->page)
		req->page = alloc_page(GFP_NOIO | __GFP_HIGHMEM);
	if (!req->page)
		goto cancel;
	zram_slot_lock(zram, index);
	if (!zram_test_flag(zram, index, ZRAM_PP_SLOT)) {
		zram_slot_unlock(zram, index);
		return 0;
	}
	if (zram->compressed_wb && !zram_test_flag(zram, index, ZRAM_HUGE)) {
		priority = zram_priority(zram, index);
		size = zram_get_obj_size(zram, index);
		ret = copy_compressed_slot(zram, index, req->page, size);
	} else {
		ret = read_from_zspool(zram, index, req->page);
	}
	zram_slot_unlock(zram, index);
	if (ret)
		goto cancel;

	ret = -ENOMEM;
	bio = bio_alloc(GFP_NOIO, 1);
	if (!bio)
		goto cancel;
	entry = kmalloc(sizeof(*entry), GFP_NOIO);
	if (!entry)
		goto put_bio;

	/* Limit setters take init_lock for write until the batch has drained. */
	spin_lock(&zram->wb_limit_lock);
	if (zram->wb_limit_enable) {
		if (zram->bd_wb_limit < ZRAM_WB_UNITS) {
			spin_unlock(&zram->wb_limit_lock);
			ret = -EIO;
			goto free_entry;
		}
		zram->bd_wb_limit -= ZRAM_WB_UNITS;
	}
	spin_unlock(&zram->wb_limit_lock);
	entry->block = alloc_block_bdev(zram);
	if (!entry->block) {
		refund_writeback(zram);
		ret = -ENOSPC;
		goto free_entry;
	}
	/* Own the decode metadata even if the slot is overwritten during I/O. */
	entry->size = size;
	entry->priority = priority;
	refcount_set(&entry->refs, 1);
	flush_dcache_page(req->page);
	bio_set_dev(bio, zram->bdev);
	bio->bi_iter.bi_sector = entry->block << SECTORS_PER_PAGE_SHIFT;
	bio->bi_opf = REQ_OP_WRITE | REQ_SYNC;
	bio->bi_end_io = zram_writeback_end_io;
	bio->bi_private = req;
	ret = -EIO;
	if (bio_add_page(bio, req->page, PAGE_SIZE, 0) != PAGE_SIZE) {
		refund_writeback(zram);
		free_block_bdev(zram, entry->block);
		goto free_entry;
	}

	req->entry = entry;
	req->index = index;
	req->bio = bio;
	init_completion(&req->done);
	submit_bio(bio);
	return 1;

free_entry:
	kfree(entry);
put_bio:
	bio_put(bio);
cancel:
	zram_slot_lock(zram, index);
	zram_clear_flag(zram, index, ZRAM_PP_SLOT);
	zram_slot_unlock(zram, index);
	return ret;
}

static int run_writeback(struct zram *zram, struct zram_pp *pp, unsigned long limit)
{
	unsigned int head = 0, inflight = 0, capacity = zram->wb_batch_size;
	struct zram_wb_req *reqs;
	u32 index, i;
	int ret = 0;

	reqs = kcalloc(capacity, sizeof(*reqs), GFP_KERNEL);
	if (!reqs)
		return -ENOMEM;
	while (limit) {
		int submitted;

		cond_resched();
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			break;
		}
		if (inflight == capacity) {
			ret = finish_writeback(zram, &reqs[head]);
			head = (head + 1) % capacity;
			inflight--;
			if (ret)
				break;
		}
		if (!pp_next(pp, &index))
			break;
		i = (head + inflight) % capacity;
		submitted = submit_writeback(zram, &reqs[i], index);
		if (submitted < 0) {
			ret = submitted;
			break;
		}
		inflight += submitted;
		limit -= submitted;
	}
	while (inflight) {
		int err = finish_writeback(zram, &reqs[head]);

		if (!ret)
			ret = err;
		head = (head + 1) % capacity;
		inflight--;
	}
	for (i = 0; i < capacity; i++)
		if (reqs[i].page)
			__free_page(reqs[i].page);
	kfree(reqs);
	return ret;
}

static ssize_t writeback_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_scan scan = { .age = 1 };
	struct zram_pp *pp;
	unsigned long count, limit = ULONG_MAX;
	u32 first = 0;
	int ret;

	if (!strncmp(buf, "idle", 4)) {
		ret = zram_parse_idle(buf, &limit, &scan.age);
		if (ret)
			return ret;
		scan.mode = PP_IDLE;
	} else if (sysfs_streq(buf, "huge")) {
		scan.mode = PP_HUGE;
	} else if (sysfs_streq(buf, "huge_idle")) {
		scan.mode = PP_HUGE | PP_IDLE;
	} else if (!str_has_prefix(buf, PAGE_WB_SIG) ||
		   kstrtou32(buf + strlen(PAGE_WB_SIG), 10, &first)) {
		return -EINVAL;
	}

	down_read(&zram->init_lock);
	count = zram->disksize >> PAGE_SHIFT;
	ret = -EINVAL;
	if (first >= count)
		goto unlock;
	if (!scan.mode)
		count = 1;
	if (!zram->backing_dev) {
		ret = -ENODEV;
		goto unlock;
	}
	if (atomic_cmpxchg(&zram->post_processing, 0, 1)) {
		ret = -EAGAIN;
		goto unlock;
	}

	pp = kzalloc(sizeof(*pp), GFP_KERNEL);
	if (!pp) {
		ret = -ENOMEM;
		goto finish;
	}
	ret = pp_scan(zram, pp, &scan, first, limit ? count : 0);
	if (!ret && limit)
		ret = run_writeback(zram, pp, limit);
finish:
	pp_release(zram, pp);
unlock:
	up_read(&zram->init_lock);
	return ret ?: len;
}

#else
static inline void reset_bdev(struct zram *zram) {}
static inline void drain_backing_reads(struct zram *zram) {}
#endif

static void zram_accessed(struct zram *zram, u32 index)
{
#ifdef CONFIG_ZRAM_MEMORY_TRACKING
	ktime_t now = ktime_get_boottime();

#ifdef CONFIG_ZRAM_SHENG
	if (zram->table[index].ac_time)
		zram_record_life(zram, now - zram->table[index].ac_time);
#endif
	zram->table[index].ac_time = now;
#elif defined(CONFIG_ZRAM_SHENG)
	unsigned long *flags = &zram->table[index].flags;
	u64 before = FIELD_GET(ZRAM_TIME_MASK, *flags);
	u64 now = (ktime_get_boottime_ns() >> ZRAM_TIME_SHIFT) + 1;

	if (before) {
		u64 ticks = (now - before) & FIELD_MAX(ZRAM_TIME_MASK);

		zram_record_life(zram, ticks << ZRAM_TIME_SHIFT);
	}
	*flags = (*flags & ~ZRAM_TIME_MASK) | FIELD_PREP(ZRAM_TIME_MASK, now);
#endif
	zram_clear_idle(zram, index);
}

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
	unsigned long nr_pages;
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

	nr_pages = zram->disksize >> PAGE_SHIFT;
	for (index = *ppos; index < nr_pages; index++) {
		int copied;

		cond_resched();

		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index))
			goto next;

		ts = ktime_to_timespec64(zram->table[index].ac_time);
		copied = snprintf(kbuf + written, count,
			"%12zd %12lld.%06lu %c%c%c%c\n",
			index, (s64)ts.tv_sec,
			ts.tv_nsec / NSEC_PER_USEC,
			zram_test_flag(zram, index, ZRAM_SAME) ? 's' : '.',
			zram_test_flag(zram, index, ZRAM_WB) ? 'w' : '.',
			zram_test_flag(zram, index, ZRAM_HUGE) ? 'h' : '.',
			zram_test_flag(zram, index, ZRAM_IDLE) ? 'i' : '.');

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

static ssize_t comp_algorithm_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	size_t sz;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	sz = zcomp_available_show(zram->params[0].name, buf);
	up_read(&zram->init_lock);

	return sz;
}

static int set_algorithm(struct zram *zram, int prio, const char *name)
{
	struct zcomp_params *params = &zram->params[prio];
	int ret = 0;

	if (!*name || strlen(name) >= sizeof(params->name) ||
	    !zcomp_available_algorithm(name))
		return -EINVAL;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		ret = -EBUSY;
	} else if (strcmp(params->name, name)) {
		zcomp_reset_params(params);
		strscpy(params->name, name, sizeof(params->name));
	}
	up_write(&zram->init_lock);
	return ret;
}

static ssize_t comp_algorithm_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	char compressor[CRYPTO_MAX_ALG_NAME + 1];
	int ret;

	if (strscpy(compressor, buf, sizeof(compressor)) < 0 ||
	    strnlen(buf, len) != len)
		return -EINVAL;
	ret = set_algorithm(dev_to_zram(dev), 0, strim(compressor));
	return ret ?: len;
}

static int find_algorithm(struct zram *zram, int first, int prio, const char *algo)
{
	int i;

	if (prio < 0 && !algo)
		prio = first;
	for (i = first; i < ZRAM_MAX_COMPS; i++) {
		const char *name = zram->params[i].name;

		if (*name && (prio < 0 || i == prio) && (!algo || !strcmp(algo, name)))
			return i;
	}
	return -EINVAL;
}

#ifdef CONFIG_ZRAM_MULTI_COMP
static ssize_t recomp_algorithm_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t len = 0;
	int i;

	down_read(&zram->init_lock);
	for (i = 1; i < ZRAM_MAX_COMPS; i++) {
		if (zram->params[i].name[0])
			len += sysfs_emit_at(buf, len, "#%d: %s\n", i, zram->params[i].name);
	}
	up_read(&zram->init_lock);
	return len;
}

static ssize_t recomp_algorithm_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	char *input, *args, *token, *algo = NULL;
	int prio = -1, ret = -EINVAL;

	if (strnlen(buf, len) != len)
		return -EINVAL;
	input = kstrdup(buf, GFP_KERNEL);
	if (!input)
		return -ENOMEM;

	args = strim(input);
	while ((token = strsep(&args, " \t"))) {
		if (!*token)
			continue;
		if (str_has_prefix(token, "algo=") && !algo) {
			algo = token + strlen("algo=");
		} else if (str_has_prefix(token, "priority=") && prio < 0) {
			if (kstrtoint(token + strlen("priority="), 10, &prio) ||
			    prio < 1 || prio >= ZRAM_MAX_COMPS)
				goto out;
		} else {
			goto out;
		}
	}
	if (algo)
		ret = set_algorithm(dev_to_zram(dev), prio < 0 ? 1 : prio, algo);
out:
	kfree(input);
	return ret ?: len;
}
static DEVICE_ATTR_RW(recomp_algorithm);
#endif

static ssize_t algorithm_params_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	char *input, *args, *token, *value, *algo = NULL, *path = NULL;
	void *dict = NULL;
	int level = 0, priority = -1, size = 0, ret = -EINVAL;

	if (strnlen(buf, len) != len)
		return -EINVAL;
	input = kstrdup(buf, GFP_KERNEL);
	if (!input)
		return -ENOMEM;
	args = strim(input);
	while ((token = strsep(&args, " \t"))) {
		if (!*token)
			continue;
		value = strchr(token, '=');
		if (!value || !*++value)
			goto out;
		value[-1] = '\0';
		if (!strcmp(token, "level") && !level) {
			if (kstrtoint(value, 10, &level) || level <= 0)
				goto out;
		} else if (!strcmp(token, "dict") && !path && *value == '/') {
			path = value;
		} else if (!strcmp(token, "algo") && !algo) {
			algo = value;
		} else if (!strcmp(token, "priority") && priority < 0) {
			if (kstrtoint(value, 10, &priority) || priority < 0 ||
			    priority >= ZRAM_MAX_COMPS)
				goto out;
		} else {
			goto out;
		}
	}
	if (!path && !level)
		goto out;

	/* File I/O may recurse into the block layer. */
	if (path) {
		size = kernel_read_file_from_path(path, 0, &dict, SZ_1M, NULL,
						  READING_POLICY);
		if (size <= 0) {
			ret = size ?: -EINVAL;
			goto out;
		}
	}

	down_write(&zram->init_lock);
	priority = find_algorithm(zram, 0, priority, algo);
	if (init_done(zram))
		ret = -EBUSY;
	else if (priority >= 0)
		ret = zcomp_configure(&zram->params[priority], level, dict, size);
	up_write(&zram->init_lock);
out:
	if (ret)
		vfree(dict);
	kfree(input);
	return ret ?: len;
}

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
			"%8llu %8llu %8llu %8llu\n",
			(u64)atomic64_read(&zram->stats.failed_reads),
			(u64)atomic64_read(&zram->stats.failed_writes),
			(u64)atomic64_read(&zram->stats.invalid_io),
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
			"%8llu %8llu %8llu %8lu %8ld %8llu %8lu %8llu %8llu",
			orig_size << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.compr_data_size),
			mem_used << PAGE_SHIFT,
			zram->limit_pages << PAGE_SHIFT,
			max_used << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.same_pages),
			atomic_long_read(&pool_stats.pages_compacted),
			(u64)atomic64_read(&zram->stats.huge_pages),
			(u64)atomic64_read(&zram->stats.huge_pages_since));
	if (IS_ENABLED(CONFIG_ZRAM_SHENG))
		ret += sysfs_emit_at(buf, ret, " %8llu",
				     (u64)atomic64_read(&zram->stats.lowratio_pages));
	ret += sysfs_emit_at(buf, ret, "\n");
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

	for (index = 0; index < num_pages; index++) {
		cond_resched();
		zram_free_page(zram, index);
	}

	zs_destroy_pool(zram->mem_pool);
	vfree(zram->table);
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
		return false;
	}

	if (!huge_class_size)
		huge_class_size = zs_huge_class_size(zram->mem_pool);
	return true;
}

/* Recompression and writeback change storage, not the logical page. */
static void zram_release_object(struct zram *zram, size_t index)
{
	unsigned long handle;

	zram_clear_idle(zram, index);
#ifdef CONFIG_ZRAM_MULTI_COMP
	zram->table[index].flags &= ~(ZRAM_PRIO_MASK | ZRAM_TRIED_MASK);
#endif
	if (zram_test_flag(zram, index, ZRAM_COMPRESS_LOW)) {
		zram_clear_flag(zram, index, ZRAM_COMPRESS_LOW);
		atomic64_dec(&zram->stats.lowratio_pages);
	}

	if (zram_test_flag(zram, index, ZRAM_HUGE)) {
		zram_clear_flag(zram, index, ZRAM_HUGE);
		atomic64_dec(&zram->stats.huge_pages);
	}

#ifdef CONFIG_ZRAM_WRITEBACK
	if (zram_test_flag(zram, index, ZRAM_WB)) {
		zram_clear_flag(zram, index, ZRAM_WB);
		zram_put_backing(zram, zram->table[index].backing);
		goto out;
	}
#endif

	/*
	 * No memory is allocated for same element filled pages.
	 * Simply clear same page flag.
	 */
	if (zram_test_flag(zram, index, ZRAM_SAME)) {
		zram_clear_flag(zram, index, ZRAM_SAME);
		atomic64_dec(&zram->stats.same_pages);
		goto out;
	}

	handle = zram_get_handle(zram, index);
	if (!handle)
		return;

	zs_free(zram->mem_pool, handle);

	atomic64_sub(zram_get_obj_size(zram, index),
			&zram->stats.compr_data_size);
out:
	zram_set_handle(zram, index, 0);
	zram_set_obj_size(zram, index, 0);
}

/* The slot is locked unless the device is being reset. */
static void zram_free_page(struct zram *zram, size_t index)
{
#ifdef CONFIG_ZRAM_MEMORY_TRACKING
	zram->table[index].ac_time = 0;
#elif defined(CONFIG_ZRAM_SHENG)
	zram->table[index].flags &= ~ZRAM_TIME_MASK;
#endif
	if (zram_allocated(zram, index)) {
		zram_release_object(zram, index);
		atomic64_dec(&zram->stats.pages_stored);
	}
	WARN_ON_ONCE(zram->table[index].flags & ~BIT(ZRAM_LOCK));
}

/* The slot must remain locked until the object is unmapped. */
static int read_from_zspool(struct zram *zram, u32 index, struct page *page)
{
	unsigned long handle = zram_get_handle(zram, index);
	unsigned int size = zram_get_obj_size(zram, index);
	struct scatterlist sg[2];
	int ret;

	zs_obj_read_sg_begin(zram->mem_pool, handle, sg, size);
	if (size == PAGE_SIZE) {
		copy_highpage(page, sg_page(sg));
		ret = 0;
	} else {
		ret = zcomp_decompress(zram->comps[zram_priority(zram, index)],
				       sg, size, page);
	}
	zs_obj_read_sg_end(zram->mem_pool, handle);
	return ret;
}

static int __zram_bvec_read(struct zram *zram, struct page *page, u32 index,
				struct bio *bio, bool partial_io)
{
	unsigned long handle;
	int ret;

	zram_slot_lock(zram, index);
	zram_accessed(zram, index);
#ifdef CONFIG_ZRAM_WRITEBACK
	if (zram_test_flag(zram, index, ZRAM_WB)) {
		struct zram_backing *entry = zram->table[index].backing;

		refcount_inc(&zram->read_refs);
		refcount_inc(&entry->refs);
		zram_slot_unlock(zram, index);
		return zram_read_backing(zram, entry, page, bio, partial_io);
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
		zram_slot_unlock(zram, index);
		return 0;
	}

	ret = read_from_zspool(zram, index, page);
	zram_slot_unlock(zram, index);

	return ret;
}

static int zram_bvec_read(struct zram *zram, struct bio_vec *bvec,
				u32 index, int offset, struct bio *bio)
{
	int ret;
	struct page *page;

	page = bvec->bv_page;
	if (is_partial_io(bvec)) {
		/* Use a temporary buffer to decompress the page */
		page = alloc_page(GFP_NOIO|__GFP_HIGHMEM);
		if (!page)
			return -ENOMEM;
	}

	ret = __zram_bvec_read(zram, page, index, bio, is_partial_io(bvec));
	if (unlikely(ret))
		goto out;

	if (is_partial_io(bvec)) {
		void *dst = kmap_atomic(bvec->bv_page);
		void *src = kmap_atomic(page);

		memcpy(dst + bvec->bv_offset, src + offset, bvec->bv_len);
		kunmap_atomic(src);
		kunmap_atomic(dst);
	}
out:
	if (is_partial_io(bvec))
		__free_page(page);

	return ret;
}

static void store_object(struct zram *zram, u32 index, unsigned long handle,
			 unsigned int size, unsigned int priority)
{
	zram_set_handle(zram, index, handle);
	zram_set_obj_size(zram, index, size);
#ifdef CONFIG_ZRAM_MULTI_COMP
	zram->table[index].flags |= FIELD_PREP(ZRAM_PRIO_MASK, priority);
#endif
	atomic64_add(size, &zram->stats.compr_data_size);
	if (size == PAGE_SIZE) {
		zram_set_flag(zram, index, ZRAM_HUGE);
		atomic64_inc(&zram->stats.huge_pages);
		atomic64_inc(&zram->stats.huge_pages_since);
	}
	if (IS_ENABLED(CONFIG_ZRAM_SHENG) &&
	    100 * (PAGE_SIZE - size) / PAGE_SIZE < READ_ONCE(zram->low_compress_ratio)) {
		zram_set_flag(zram, index, ZRAM_COMPRESS_LOW);
		atomic64_inc(&zram->stats.lowratio_pages);
	}
}

static int __zram_bvec_write(struct zram *zram, struct bio_vec *bvec,
				u32 index, struct bio *bio)
{
	int ret = 0;
	unsigned long handle = 0;
	unsigned int comp_len = 0;
	void *src, *mem;
	struct zcomp_strm *zstrm;
	struct page *page = bvec->bv_page;
	unsigned long element = 0;
	enum zram_pageflags flags = 0;

	mem = kmap_atomic(page);
	if (page_same_filled(mem, &element)) {
		kunmap_atomic(mem);
		/* Free memory associated with this sector now. */
		flags = ZRAM_SAME;
		goto out;
	}
	kunmap_atomic(mem);

	zstrm = zcomp_stream_get(zram->comps[0]);
	src = kmap_local_page(page);
	ret = zcomp_compress(zstrm, src, &comp_len);
	kunmap_local(src);

	if (unlikely(ret)) {
		zcomp_stream_put(zstrm);
		pr_err("Compression failed! err=%d\n", ret);
		return ret;
	}

	if (comp_len >= huge_class_size)
		comp_len = PAGE_SIZE;
	handle = zs_malloc(zram->mem_pool, comp_len,
			   GFP_NOIO | __GFP_NOWARN | __GFP_HIGHMEM |
			   __GFP_MOVABLE | __GFP_CMA);
	if (!handle) {
		zcomp_stream_put(zstrm);
		atomic64_inc(&zram->stats.writestall);
		return -ENOMEM;
	}

	if (zram_over_limit(zram)) {
		zcomp_stream_put(zstrm);
		zs_free(zram->mem_pool, handle);
		return -ENOMEM;
	}

	src = zstrm->buffer;
	if (comp_len == PAGE_SIZE)
		src = kmap_local_page(page);
	zs_obj_write(zram->mem_pool, handle, src, comp_len);
	if (comp_len == PAGE_SIZE)
		kunmap_local(src);

	zcomp_stream_put(zstrm);
out:
	/*
	 * Free memory associated with this sector
	 * before overwriting unused sectors.
	 */
	zram_slot_lock(zram, index);
	zram_free_page(zram, index);

	if (flags) {
		atomic64_inc(&zram->stats.same_pages);
		zram_set_flag(zram, index, flags);
		zram_set_element(zram, index, element);
	} else {
		store_object(zram, index, handle, comp_len, 0);
	}
#ifdef CONFIG_ZRAM_SHENG
	zram_update_average(zram, atomic64_inc_return(&zram->stats.pages_stored));
#else
	atomic64_inc(&zram->stats.pages_stored);
#endif
	zram_accessed(zram, index);
	zram_slot_unlock(zram, index);
	return ret;
}

#ifdef CONFIG_ZRAM_MULTI_COMP
static int recompress_slot(struct zram *zram, u32 index, struct page *page,
			   const struct zram_scan *scan)
{
	unsigned int priority = scan->priority;
	struct zs_pool *pool = zram->mem_pool;
	unsigned int old_size = zram_get_obj_size(zram, index), size;
	struct zcomp_strm *strm;
	unsigned long handle;
	void *src;
	int ret;

	ret = read_from_zspool(zram, index, page);
	if (ret)
		return ret;
	strm = zcomp_stream_get(zram->comps[priority]);
	src = kmap_local_page(page);
	ret = zcomp_compress(strm, src, &size);
	kunmap_local(src);
	if (ret)
		goto out;
	if (size >= huge_class_size || size >= old_size ||
	    zs_lookup_class_index(pool, size) >= zs_lookup_class_index(pool, old_size)) {
		zram->table[index].flags |= ZRAM_TRIED(priority);
		goto out;
	}
	if (scan->threshold && size >= scan->threshold)
		goto out;

	/* Do not enter direct reclaim with the old slot and writer locked. */
	handle = zs_malloc(pool, size, GFP_NOWAIT | __GFP_NOWARN |
			   __GFP_HIGHMEM | __GFP_MOVABLE | __GFP_CMA);
	if (!handle) {
		ret = -ENOMEM;
		goto out;
	}
	if (zram_over_limit(zram)) {
		zs_free(pool, handle);
		ret = -ENOMEM;
		goto out;
	}
	zs_obj_write(pool, handle, strm->buffer, size);
	zram_release_object(zram, index);
	store_object(zram, index, handle, size, priority);
out:
	zcomp_stream_put(strm);
	return ret;
}

#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
#define ZRAM_AUTO_RECOMP_BOOT_DELAY	(120 * HZ)
#define ZRAM_AUTO_RECOMP_POLL_ON	(60 * HZ)
#define ZRAM_AUTO_RECOMP_SETTLE_DELAY	(15 * HZ)
#define ZRAM_AUTO_RECOMP_SETTLE_TICKS	2
#define ZRAM_AUTO_RECOMP_COOLDOWN	(1800 * HZ)
#define ZRAM_AUTO_RECOMP_IDLE_RETRY	(120 * HZ)
#define ZRAM_AUTO_RECOMP_MIN_PAGES	((256ULL << 20) >> PAGE_SHIFT)
#define ZRAM_AUTO_RECOMP_THRESHOLD	0
#define ZRAM_AUTO_RECOMP_IDLE_PAGES	4096
#define ZRAM_AUTO_RECOMP_IDLE_BATCHES	6
#define ZRAM_AUTO_RECOMP_HUGE_PAGES	2048
#define ZRAM_AUTO_RECOMP_HUGE_BATCHES	2
#define ZRAM_AUTO_RECOMP_MAX_BATT_MC	42000
#define ZRAM_AUTO_RECOMP_MAX_SOC_MC	75000

static bool zram_auto_recomp_screen_off(void)
{
#if IS_ENABLED(CONFIG_BACKLIGHT_CLASS_DEVICE)
	struct backlight_device *bd;
	bool off;

	bd = backlight_device_get_by_name("panel0-backlight");
	if (!bd)
		return false;
	off = READ_ONCE(bd->props.brightness) == 0;
	put_device(&bd->dev);
	return off;
#else
	return false;
#endif
}

static bool zram_auto_recomp_thermal_ok(void)
{
#if IS_ENABLED(CONFIG_THERMAL)
	static const char * const batt_zones[] = { "battery", "batt_therm" };
	static const char * const cpu_zones[] = {
		"cpuss-0", "cpuss-1", "cpuss-2", "cpuss-3"
	};
	struct thermal_zone_device *tz;
	int i, temp;
	bool batt_ok = false, cpu_ok = false;

	for (i = 0; i < ARRAY_SIZE(batt_zones); i++) {
		tz = thermal_zone_get_zone_by_name(batt_zones[i]);
		if (IS_ERR(tz) || thermal_zone_get_temp(tz, &temp))
			continue;
		if (temp < 1000 || temp > 150000)
			continue;
		if (temp >= ZRAM_AUTO_RECOMP_MAX_BATT_MC)
			return false;
		batt_ok = true;
	}
	for (i = 0; i < ARRAY_SIZE(cpu_zones); i++) {
		tz = thermal_zone_get_zone_by_name(cpu_zones[i]);
		if (IS_ERR(tz) || thermal_zone_get_temp(tz, &temp))
			continue;
		if (temp < 1000 || temp > 150000)
			continue;
		if (temp >= ZRAM_AUTO_RECOMP_MAX_SOC_MC)
			return false;
		cpu_ok = true;
	}
	return batt_ok && cpu_ok;
#else
	return false;
#endif
}

static bool zram_auto_recomp_should_abort(struct zram *zram)
{
	return !atomic_read(&zram->auto_recomp_enabled) ||
	       !zram_auto_recomp_screen_off();
}
#endif

static int zram_recompress_locked(struct zram *zram, struct zram_scan *scan,
				  u64 limit, bool check_abort)
{
	struct zram_pp *pp;
	struct page *page;
	u64 processed = 0;
	u32 index;
	int ret;

	if (!limit)
		return 0;
	if (atomic_cmpxchg(&zram->post_processing, 0, 1))
		return -EAGAIN;

	pp = kzalloc(sizeof(*pp), GFP_KERNEL);
	page = alloc_page(GFP_KERNEL);
	if (!pp || !page) {
		ret = -ENOMEM;
		goto finish;
	}
	ret = pp_scan(zram, pp, scan, 0, zram->disksize >> PAGE_SHIFT);
	if (ret)
		goto finish;
	while (limit && pp_next(pp, &index)) {
		cond_resched();
#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
		if (check_abort && !(processed & 63) &&
		    zram_auto_recomp_should_abort(zram)) {
			ret = -EINTR;
			break;
		}
#endif
		zram_slot_lock(zram, index);
		if (zram_test_flag(zram, index, ZRAM_PP_SLOT)) {
			zram_clear_flag(zram, index, ZRAM_PP_SLOT);
			limit--;
			processed++;
			ret = recompress_slot(zram, index, page, scan);
		}
		zram_slot_unlock(zram, index);
		if (!ret && !check_abort && fatal_signal_pending(current))
			ret = -EINTR;
		if (ret)
			break;
	}
finish:
	if (page)
		__free_page(page);
	pp_release(zram, pp);
	return ret;
}

static ssize_t recompress_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_scan scan = {};
	char *args, *input, *token, *value, *algo = NULL;
	bool have_limit = false, have_threshold = false;
	int priority = -1, ret = -EINVAL;
	u64 limit = U64_MAX;

	if (strnlen(buf, len) != len)
		return -EINVAL;
	input = kstrdup(buf, GFP_KERNEL);
	if (!input)
		return -ENOMEM;
	args = strim(input);
	if (!*args)
		goto out;
	while ((token = strsep(&args, " \t"))) {
		if (!*token)
			continue;
		value = strchr(token, '=');
		if (!value || !*++value)
			goto out;
		value[-1] = '\0';
		if (!strcmp(token, "type") && !scan.mode) {
			if (!strcmp(value, "idle"))
				scan.mode = PP_IDLE;
			else if (!strcmp(value, "huge"))
				scan.mode = PP_HUGE;
			else if (!strcmp(value, "huge_idle"))
				scan.mode = PP_HUGE | PP_IDLE;
			else
				goto out;
		} else if (!strcmp(token, "priority") && priority < 0) {
			if (kstrtoint(value, 10, &priority) ||
			    priority < 1 || priority >= ZRAM_MAX_COMPS)
				goto out;
		} else if (!strcmp(token, "algo") && !algo) {
			algo = value;
		} else if (!strcmp(token, "threshold") && !have_threshold) {
			if (kstrtouint(value, 10, &scan.threshold))
				goto out;
			have_threshold = true;
		} else if (!strcmp(token, "max_pages") && !have_limit) {
			if (kstrtoull(value, 10, &limit))
				goto out;
			have_limit = true;
		} else {
			goto out;
		}
	}
	down_read(&zram->init_lock);
	priority = find_algorithm(zram, 1, priority, algo);
	if (!init_done(zram) || priority < 1 || !zram->comps[priority] ||
	    scan.threshold >= huge_class_size)
		goto unlock;
	scan.priority = priority;
	ret = zram_recompress_locked(zram, &scan, limit, false);
unlock:
	up_read(&zram->init_lock);
out:
	kfree(input);
	return ret ?: len;
}
static DEVICE_ATTR_WO(recompress);

#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
static void zram_auto_recomp_run_batches(struct zram *zram, int priority,
					 unsigned int mode, u64 max_pages,
					 int max_batches, bool *did_work,
					 bool *aborted)
{
	struct zram_scan scan = {
		.priority = priority,
		.mode = mode,
		.threshold = ZRAM_AUTO_RECOMP_THRESHOLD,
	};
	int batch, ret;
	s64 before, after;

	if (scan.threshold >= huge_class_size)
		return;
	for (batch = 0; batch < max_batches; batch++) {
		if (zram_auto_recomp_should_abort(zram) ||
		    !zram_auto_recomp_thermal_ok()) {
			*aborted = true;
			return;
		}
		before = atomic64_read(&zram->stats.compr_data_size);
		ret = zram_recompress_locked(zram, &scan, max_pages, true);
		if (ret == -EINTR) {
			*aborted = true;
			return;
		}
		if (ret)
			return;
		*did_work = true;
		after = atomic64_read(&zram->stats.compr_data_size);
		if (after >= before)
			return;
	}
}

static void zram_auto_recomp_work_fn(struct work_struct *work)
{
	struct zram *zram = container_of(to_delayed_work(work), struct zram,
					 auto_recomp_work);
	unsigned long next_delay = ZRAM_AUTO_RECOMP_POLL_ON;
	int priority;
	bool did_work = false, aborted = false;

	if (!atomic_read(&zram->auto_recomp_enabled))
		return;
	if (!down_read_trylock(&zram->init_lock)) {
		next_delay = ZRAM_AUTO_RECOMP_SETTLE_DELAY;
		goto reschedule;
	}
	priority = find_algorithm(zram, 1, -1, NULL);
	if (!init_done(zram) || priority < 1 || !zram->comps[priority]) {
		up_read(&zram->init_lock);
		return;
	}
	if (!zram_auto_recomp_screen_off()) {
		zram->auto_recomp_off_ticks = 0;
		next_delay = ZRAM_AUTO_RECOMP_POLL_ON;
		goto unlock;
	}
	if (zram->auto_recomp_has_run &&
	    time_before(jiffies, zram->auto_recomp_last_jiffies +
				 ZRAM_AUTO_RECOMP_COOLDOWN)) {
		next_delay = ZRAM_AUTO_RECOMP_IDLE_RETRY;
		goto unlock;
	}
	if (zram->auto_recomp_off_ticks < ZRAM_AUTO_RECOMP_SETTLE_TICKS) {
		zram->auto_recomp_off_ticks++;
		next_delay = ZRAM_AUTO_RECOMP_SETTLE_DELAY;
		goto unlock;
	}
	if ((u64)atomic64_read(&zram->stats.pages_stored) <
		    ZRAM_AUTO_RECOMP_MIN_PAGES ||
	    !zram_auto_recomp_thermal_ok()) {
		next_delay = ZRAM_AUTO_RECOMP_IDLE_RETRY;
		goto unlock;
	}

	zram_auto_recomp_run_batches(zram, priority, PP_IDLE,
				     ZRAM_AUTO_RECOMP_IDLE_PAGES,
				     ZRAM_AUTO_RECOMP_IDLE_BATCHES,
				     &did_work, &aborted);
	if (!aborted)
		zram_auto_recomp_run_batches(zram, priority, PP_HUGE,
					     ZRAM_AUTO_RECOMP_HUGE_PAGES,
					     ZRAM_AUTO_RECOMP_HUGE_BATCHES,
					     &did_work, &aborted);

	zram->auto_recomp_off_ticks = 0;
	if (did_work && !aborted) {
		zram->auto_recomp_last_jiffies = jiffies;
		zram->auto_recomp_has_run = true;
	}
	next_delay = aborted ? ZRAM_AUTO_RECOMP_POLL_ON
			     : ZRAM_AUTO_RECOMP_IDLE_RETRY;
unlock:
	up_read(&zram->init_lock);
reschedule:
	if (atomic_read(&zram->auto_recomp_enabled))
		queue_delayed_work(system_power_efficient_wq,
				   &zram->auto_recomp_work, next_delay);
}

static ssize_t auto_recompress_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return sysfs_emit(buf, "%d\n",
			  atomic_read(&zram->auto_recomp_enabled) ? 1 : 0);
}

static ssize_t auto_recompress_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	bool enabled;
	bool should_queue = false;

	if (kstrtobool(buf, &enabled))
		return -EINVAL;
	if (!enabled) {
		atomic_set(&zram->auto_recomp_enabled, 0);
		cancel_delayed_work_sync(&zram->auto_recomp_work);
		return len;
	}
	if (atomic_xchg(&zram->auto_recomp_enabled, 1))
		return len;
	down_read(&zram->init_lock);
	WRITE_ONCE(zram->auto_recomp_off_ticks, 0);
	should_queue = init_done(zram) &&
		       find_algorithm(zram, 1, -1, NULL) >= 1;
	up_read(&zram->init_lock);
	if (should_queue)
		queue_delayed_work(system_power_efficient_wq,
				   &zram->auto_recomp_work,
				   ZRAM_AUTO_RECOMP_SETTLE_DELAY);
	return len;
}
static DEVICE_ATTR_RW(auto_recompress);
#endif
#endif

static int zram_bvec_write(struct zram *zram, struct bio_vec *bvec,
				u32 index, int offset, struct bio *bio)
{
	int ret;
	struct page *page = NULL;
	void *src;
	struct bio_vec vec;

	vec = *bvec;
	if (is_partial_io(bvec)) {
		void *dst;
		/*
		 * This is a partial IO. We need to read the full page
		 * before to write the changes.
		 */
		page = alloc_page(GFP_NOIO|__GFP_HIGHMEM);
		if (!page)
			return -ENOMEM;

		ret = __zram_bvec_read(zram, page, index, bio, true);
		if (ret)
			goto out;

		src = kmap_atomic(bvec->bv_page);
		dst = kmap_atomic(page);
		memcpy(dst + offset, src + bvec->bv_offset, bvec->bv_len);
		kunmap_atomic(dst);
		kunmap_atomic(src);

		vec.bv_page = page;
		vec.bv_len = PAGE_SIZE;
		vec.bv_offset = 0;
	}

	ret = __zram_bvec_write(zram, &vec, index, bio);
out:
	if (is_partial_io(bvec))
		__free_page(page);
	return ret;
}

/*
 * zram_bio_discard - handler on discard request
 * @index: physical block index in PAGE_SIZE units
 * @offset: byte offset within physical block
 */
static void zram_bio_discard(struct zram *zram, u32 index,
			     int offset, struct bio *bio)
{
	size_t n = bio->bi_iter.bi_size;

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
}

/*
 * Returns errno if it has some problem. Otherwise return 0 or 1.
 * Returns 0 if IO request was done synchronously
 * Returns 1 if IO request was successfully submitted.
 */
static int zram_bvec_rw(struct zram *zram, struct bio_vec *bvec, u32 index,
			int offset, unsigned int op, struct bio *bio)
{
	int ret;

	if (!op_is_write(op)) {
		atomic64_inc(&zram->stats.num_reads);
		ret = zram_bvec_read(zram, bvec, index, offset, bio);
		if (!ret)
			flush_dcache_page(bvec->bv_page);
	} else {
		atomic64_inc(&zram->stats.num_writes);
		ret = zram_bvec_write(zram, bvec, index, offset, bio);
	}

	if (unlikely(ret < 0)) {
		if (!op_is_write(op))
			atomic64_inc(&zram->stats.failed_reads);
		else
			atomic64_inc(&zram->stats.failed_writes);
	}

	return ret;
}

static void __zram_make_request(struct zram *zram, struct bio *bio)
{
	int offset;
	u32 index;
	struct bio_vec bvec;
	struct bvec_iter iter;
	unsigned long start_time;

	index = bio->bi_iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
	offset = (bio->bi_iter.bi_sector &
		  (SECTORS_PER_PAGE - 1)) << SECTOR_SHIFT;

	switch (bio_op(bio)) {
	case REQ_OP_DISCARD:
	case REQ_OP_WRITE_ZEROES:
		zram_bio_discard(zram, index, offset, bio);
		bio_endio(bio);
		return;
	default:
		break;
	}

	start_time = bio_start_io_acct(bio);
	bio_for_each_segment(bvec, bio, iter) {
		struct bio_vec bv = bvec;
		unsigned int unwritten = bvec.bv_len;

		do {
			bv.bv_len = min_t(unsigned int, PAGE_SIZE - offset,
							unwritten);
			if (zram_bvec_rw(zram, &bv, index, offset,
					 bio_op(bio), bio) < 0) {
				bio->bi_status = BLK_STS_IOERR;
				goto out;
			}

			bv.bv_offset += bv.bv_len;
			unwritten -= bv.bv_len;

			update_position(&index, &offset, &bv);
		} while (unwritten);
	}
out:
	bio_end_io_acct(bio, start_time);
	bio_endio(bio);
}

/*
 * Handler function for all zram I/O requests.
 */
static blk_qc_t zram_submit_bio(struct bio *bio)
{
	struct zram *zram = bio->bi_bdev->bd_disk->private_data;

	if (!valid_io_request(zram, bio->bi_iter.bi_sector,
					bio->bi_iter.bi_size)) {
		atomic64_inc(&zram->stats.invalid_io);
		goto error;
	}

	__zram_make_request(zram, bio);
	return BLK_QC_T_NONE;

error:
	bio_io_error(bio);
	return BLK_QC_T_NONE;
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

static int zram_rw_page(struct block_device *bdev, sector_t sector,
		       struct page *page, unsigned int op)
{
	int offset, ret;
	u32 index;
	struct zram *zram;
	struct bio_vec bv;
	unsigned long start_time;

	if (PageTransHuge(page))
		return -ENOTSUPP;
	zram = bdev->bd_disk->private_data;

	if (!valid_io_request(zram, sector, PAGE_SIZE)) {
		atomic64_inc(&zram->stats.invalid_io);
		ret = -EINVAL;
		goto out;
	}

	index = sector >> SECTORS_PER_PAGE_SHIFT;
	offset = (sector & (SECTORS_PER_PAGE - 1)) << SECTOR_SHIFT;

	bv.bv_page = page;
	bv.bv_len = PAGE_SIZE;
	bv.bv_offset = 0;

	start_time = disk_start_io_acct(bdev->bd_disk, SECTORS_PER_PAGE, op);
	ret = zram_bvec_rw(zram, &bv, index, offset, op, NULL);
	disk_end_io_acct(bdev->bd_disk, op, start_time);
out:
	/*
	 * If I/O fails, just return error(ie, non-zero) without
	 * calling page_endio.
	 * It causes resubmit the I/O with bio request by upper functions
	 * of rw_page(e.g., swap_readpage, __swap_writepage) and
	 * bio->bi_end_io does things to handle the error
	 * (e.g., SetPageError, set_page_dirty and extra works).
	 */
	if (unlikely(ret < 0))
		return ret;

	switch (ret) {
	case 0:
		page_endio(page, op_is_write(op), 0);
		break;
	case 1:
		ret = 0;
		break;
	default:
		WARN_ON(1);
	}
	return ret;
}

static void destroy_compressors(struct zram *zram)
{
	int i;

	for (i = 0; i < ZRAM_MAX_COMPS; i++) {
		if (zram->comps[i]) {
			zcomp_destroy(zram->comps[i]);
			zram->comps[i] = NULL;
		}
	}
}

static void zram_init_default_params(struct zram *zram)
{
	strscpy(zram->params[0].name, default_compressor,
		sizeof(zram->params[0].name));
#ifdef CONFIG_ZRAM_WRITEBACK
	zram->compressed_wb = IS_ENABLED(CONFIG_ZRAM_COMPRESSED_WRITEBACK_DEFAULT);
#endif
#ifdef CONFIG_ZRAM_MULTI_COMP
	if (default_recomp_compressor[0] &&
	    strcmp(default_recomp_compressor, zram->params[0].name) &&
	    zcomp_available_algorithm(default_recomp_compressor))
		strscpy(zram->params[1].name, default_recomp_compressor,
			sizeof(zram->params[1].name));
#endif
#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
	atomic_set(&zram->auto_recomp_enabled, 1);
	zram->auto_recomp_has_run = false;
	zram->auto_recomp_off_ticks = 0;
#endif
}

static void zram_reset_device(struct zram *zram)
{
#ifdef CONFIG_ZRAM_SHENG
	struct zram_lifetime *life;
#endif
	int i;
	u64 disksize;

#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
	atomic_set(&zram->auto_recomp_enabled, 0);
	cancel_delayed_work_sync(&zram->auto_recomp_work);
#endif
	down_write(&zram->init_lock);

	zram->limit_pages = 0;

	if (!init_done(zram))
		goto reset_params;

	disksize = zram->disksize;
	zram->disksize = 0;

	set_capacity_and_notify(zram->disk, 0);
	part_stat_set_all(zram->disk->part0, 0);

#ifdef CONFIG_ZRAM_SHENG
	life = rcu_replace_pointer(zram->life, NULL,
				   lockdep_is_held(&zram->init_lock));
	kfree_rcu(life, rcu);
#endif
	/* End-I/O may still need a backing block or a decoder. */
	drain_backing_reads(zram);
	zram_meta_free(zram, disksize);
	memset(&zram->stats, 0, sizeof(zram->stats));
	destroy_compressors(zram);
reset_params:
#ifdef CONFIG_ZRAM_WRITEBACK
	zram->wb_limit_enable = false;
	zram->wb_batch_size = ZRAM_WB_BATCH_DEFAULT;
	zram->bd_wb_limit = 0;
	zram->nr_pages = 0;
#endif
	for (i = 0; i < ZRAM_MAX_COMPS; i++)
		zcomp_reset_params(&zram->params[i]);
	zram_init_default_params(zram);
	reset_bdev(zram);
	up_write(&zram->init_lock);
}

static ssize_t disksize_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	u64 disksize;
	int i;
	struct zram *zram = dev_to_zram(dev);
#ifdef CONFIG_ZRAM_SHENG
	static const u32 seconds[] = { 60, 120, 180, 300, 600 };
	struct zram_lifetime *life;
#endif
	int err;

	disksize = memparse(buf, NULL);
	if (!disksize)
		return -EINVAL;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		pr_info("Cannot change disksize for initialized device\n");
		err = -EBUSY;
		goto out_unlock;
	}

	if (disksize > (u64)U32_MAX << PAGE_SHIFT) {
		err = -EFBIG;
		goto out_unlock;
	}
	disksize = PAGE_ALIGN(disksize);
	if (!zram_meta_alloc(zram, disksize)) {
		err = -ENOMEM;
		goto out_unlock;
	}

	for (i = 0; i < ZRAM_MAX_COMPS; i++) {
		struct zcomp *comp;

		if (!zram->params[i].name[0])
			continue;
		comp = zcomp_create(&zram->params[i], i != 0);
		if (IS_ERR(comp)) {
			err = PTR_ERR(comp);
			goto out_free_meta;
		}
		zram->comps[i] = comp;
	}

#ifdef CONFIG_ZRAM_SHENG
	life = kzalloc(sizeof(*life), GFP_KERNEL);
	if (!life) {
		err = -ENOMEM;
		goto out_free_meta;
	}
	life->count = ARRAY_SIZE(seconds);
	memcpy(life->seconds, seconds, sizeof(seconds));
	rcu_assign_pointer(zram->life, life);
	zram->first_sample = 0;
	zram->last_sample = 0;
#endif
	zram->disksize = disksize;
	set_capacity_and_notify(zram->disk, zram->disksize >> SECTOR_SHIFT);
#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
	if (atomic_read(&zram->auto_recomp_enabled) &&
	    find_algorithm(zram, 1, -1, NULL) >= 1)
		queue_delayed_work(system_power_efficient_wq,
				   &zram->auto_recomp_work,
				   ZRAM_AUTO_RECOMP_BOOT_DELAY);
#endif
	up_write(&zram->init_lock);

	return len;

out_free_meta:
	destroy_compressors(zram);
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
	struct block_device *bdev;

	ret = kstrtou16(buf, 10, &do_reset);
	if (ret)
		return ret;

	if (!do_reset)
		return -EINVAL;

	zram = dev_to_zram(dev);
	bdev = zram->disk->part0;

	mutex_lock(&bdev->bd_disk->open_mutex);
	/* Do not reset an active device or claimed device */
	if (bdev->bd_openers || zram->claim) {
		mutex_unlock(&bdev->bd_disk->open_mutex);
		return -EBUSY;
	}

	/* From now on, anyone can't open /dev/zram[0-9] */
	zram->claim = true;
	mutex_unlock(&bdev->bd_disk->open_mutex);

	/* Make sure all the pending I/O are finished */
	fsync_bdev(bdev);
	zram_reset_device(zram);

	mutex_lock(&bdev->bd_disk->open_mutex);
	zram->claim = false;
	mutex_unlock(&bdev->bd_disk->open_mutex);

	return len;
}

static int zram_open(struct block_device *bdev, fmode_t mode)
{
	int ret = 0;
	struct zram *zram;

	WARN_ON(!mutex_is_locked(&bdev->bd_disk->open_mutex));

	zram = bdev->bd_disk->private_data;
	/* zram was claimed to reset so open request fails */
	if (zram->claim)
		ret = -EBUSY;

	return ret;
}

static const struct block_device_operations zram_devops = {
	.open = zram_open,
	.submit_bio = zram_submit_bio,
	.swap_slot_free_notify = zram_slot_free_notify,
	.rw_page = zram_rw_page,
	.owner = THIS_MODULE
};

static const struct block_device_operations zram_wb_devops = {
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
static DEVICE_ATTR_WO(algorithm_params);
#ifdef CONFIG_ZRAM_WRITEBACK
static DEVICE_ATTR_RW(backing_dev);
static DEVICE_ATTR_WO(writeback);
static DEVICE_ATTR_RW(writeback_limit);
static DEVICE_ATTR_RW(writeback_limit_enable);
#endif

static struct attribute *zram_disk_attrs[] = {
	&dev_attr_disksize.attr,
	&dev_attr_initstate.attr,
	&dev_attr_reset.attr,
	&dev_attr_compact.attr,
	&dev_attr_mem_limit.attr,
	&dev_attr_mem_used_max.attr,
	&dev_attr_idle.attr,
#ifdef CONFIG_ZRAM_SHENG
	&dev_attr_time_list.attr,
	&dev_attr_pages_life.attr,
	&dev_attr_avg_size.attr,
	&dev_attr_origin_pages_max.attr,
	&dev_attr_wb_pages_max.attr,
	&dev_attr_new.attr,
	&dev_attr_new_stat.attr,
	&dev_attr_idle_stat.attr,
	&dev_attr_low_compress_ratio.attr,
#endif
	&dev_attr_max_comp_streams.attr,
	&dev_attr_comp_algorithm.attr,
	&dev_attr_algorithm_params.attr,
#ifdef CONFIG_ZRAM_MULTI_COMP
	&dev_attr_recomp_algorithm.attr,
	&dev_attr_recompress.attr,
#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
	&dev_attr_auto_recompress.attr,
#endif
#endif
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_backing_dev.attr,
	&dev_attr_writeback.attr,
	&dev_attr_writeback_batch_size.attr,
	&dev_attr_compressed_writeback.attr,
	&dev_attr_writeback_limit.attr,
	&dev_attr_writeback_limit_enable.attr,
#endif
	&dev_attr_io_stat.attr,
	&dev_attr_mm_stat.attr,
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_bd_stat.attr,
#endif
	&dev_attr_debug_stat.attr,
	NULL,
};

static const struct attribute_group zram_disk_attr_group = {
	.attrs = zram_disk_attrs,
};

static const struct attribute_group *zram_disk_attr_groups[] = {
	&zram_disk_attr_group,
	NULL,
};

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

#ifdef CONFIG_ZRAM_SHENG
	spin_lock_init(&zram->sample_lock);
#endif
	zram->low_compress_ratio = 50;
	init_rwsem(&zram->init_lock);
#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
	INIT_DELAYED_WORK(&zram->auto_recomp_work, zram_auto_recomp_work_fn);
#endif
#ifdef CONFIG_ZRAM_WRITEBACK
	spin_lock_init(&zram->wb_limit_lock);
	zram->wb_batch_size = ZRAM_WB_BATCH_DEFAULT;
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
	zram->disk->fops = &zram_devops;
	zram->disk->private_data = zram;
	snprintf(zram->disk->disk_name, 16, "zram%d", device_id);

	/* Actual capacity set using syfs (/sys/block/zram<id>/disksize */
	set_capacity(zram->disk, 0);
	/* zram devices sort of resembles non-rotational disks */
	blk_queue_flag_set(QUEUE_FLAG_NONROT, zram->disk->queue);
	blk_queue_flag_clear(QUEUE_FLAG_ADD_RANDOM, zram->disk->queue);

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
	blk_queue_flag_set(QUEUE_FLAG_DISCARD, zram->disk->queue);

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
	zram_init_default_params(zram);
	ret = device_add_disk(NULL, zram->disk, zram_disk_attr_groups);
	if (ret) {
		blk_cleanup_disk(zram->disk);
		if (ret > 0)
			ret = -EIO;
		goto out_free_idr;
	}

	zram_debugfs_register(zram);
	pr_info("Added device: %s\n", zram->disk->disk_name);
	return device_id;

out_free_idr:
	idr_remove(&zram_index_idr, device_id);
out_free_dev:
	kfree(zram);
	return ret;
}

static int zram_remove(struct zram *zram)
{
	struct block_device *bdev = zram->disk->part0;

	mutex_lock(&bdev->bd_disk->open_mutex);
	if (bdev->bd_openers || zram->claim) {
		mutex_unlock(&bdev->bd_disk->open_mutex);
		return -EBUSY;
	}

	zram->claim = true;
	mutex_unlock(&bdev->bd_disk->open_mutex);

	zram_debugfs_unregister(zram);
	/* Drain I/O and sysfs writers before releasing the last configuration. */
	del_gendisk(zram->disk);
	zram_reset_device(zram);
#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
	atomic_set(&zram->auto_recomp_enabled, 0);
	cancel_delayed_work_sync(&zram->auto_recomp_work);
#endif

	pr_info("Removed device: %s\n", zram->disk->disk_name);
	blk_cleanup_disk(zram->disk);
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
static ssize_t hot_add_show(struct class *class,
			struct class_attribute *attr,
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
static struct class_attribute class_attr_hot_add =
	__ATTR(hot_add, 0400, hot_add_show, NULL);

static ssize_t hot_remove_store(struct class *class,
			struct class_attribute *attr,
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
	.owner		= THIS_MODULE,
	.class_groups	= zram_control_class_groups,
};

static int zram_remove_cb(int id, void *ptr, void *data)
{
	zram_remove(ptr);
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

#if defined(CONFIG_ZRAM_SHENG) && defined(CONFIG_ZRAM)
static bool zram_initialized __ro_after_init;

bool zram_builtin_module(const char *name)
{
	return (zs_initialized && !strcmp(name, "zsmalloc")) ||
	       (zram_initialized && !strcmp(name, "zram"));
}
#endif

static int __init zram_init(void)
{
	int ret;

#if defined(CONFIG_ZRAM_SHENG) && defined(CONFIG_ZRAM)
	if (!zs_initialized) {
		pr_err("zsmalloc is unavailable\n");
		return -ENODEV;
	}
#endif
	BUILD_BUG_ON(__NR_ZRAM_PAGEFLAGS + 4 > BITS_PER_LONG);
#ifdef CONFIG_ZRAM_MULTI_COMP
	BUILD_BUG_ON(__NR_ZRAM_PAGEFLAGS + 9 > BITS_PER_LONG);
#endif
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
		zram_debugfs_destroy();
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

#if defined(CONFIG_ZRAM_SHENG) && defined(CONFIG_ZRAM)
	zram_initialized = true;
#endif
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
MODULE_VERSION("bkk-zram1");
