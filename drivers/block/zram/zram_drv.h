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

#ifndef _ZRAM_DRV_H_
#define _ZRAM_DRV_H_

#include <linux/rwsem.h>
#include <linux/workqueue.h>
#include <linux/zsmalloc.h>
#include <linux/crypto.h>

#include "zcomp.h"

#define SECTORS_PER_PAGE_SHIFT	(PAGE_SHIFT - SECTOR_SHIFT)
#define SECTORS_PER_PAGE	(1 << SECTORS_PER_PAGE_SHIFT)
#define ZRAM_LOGICAL_BLOCK_SHIFT 12
#define ZRAM_LOGICAL_BLOCK_SIZE	(1 << ZRAM_LOGICAL_BLOCK_SHIFT)
#define ZRAM_SECTOR_PER_LOGICAL_BLOCK	\
	(1 << (ZRAM_LOGICAL_BLOCK_SHIFT - SECTOR_SHIFT))


/* The size field must represent an uncompressed page. */
#define ZRAM_FLAG_SHIFT (PAGE_SHIFT + 1)

/* Flags for zram pages (table[page_no].flags) */
enum zram_pageflags {
	/* zram slot is locked */
	ZRAM_LOCK = ZRAM_FLAG_SHIFT,
	ZRAM_SAME,	/* Page consists the same element */
	ZRAM_WB,	/* page is stored on backing_device */
	ZRAM_PP_SLOT,	/* selected for post-processing */
	ZRAM_HUGE,	/* Incompressible page */
	ZRAM_IDLE,	/* not accessed page since last idle marking */
	ZRAM_COMPRESS_LOW,
	__NR_ZRAM_PAGEFLAGS,
};

#ifdef CONFIG_ZRAM_MULTI_COMP
#define ZRAM_MAX_COMPS 4
#define ZRAM_PRIO_MASK GENMASK(__NR_ZRAM_PAGEFLAGS + 5, __NR_ZRAM_PAGEFLAGS + 4)
#define ZRAM_TRIED_MASK GENMASK(__NR_ZRAM_PAGEFLAGS + 8, __NR_ZRAM_PAGEFLAGS + 6)
#define ZRAM_TRIED(prio) BIT(__NR_ZRAM_PAGEFLAGS + 5 + (prio))
#else
#define ZRAM_MAX_COMPS 1
#endif

#define ZRAM_IDLE_MAX 10
#define ZRAM_IDLE_MASK GENMASK(__NR_ZRAM_PAGEFLAGS + 3, __NR_ZRAM_PAGEFLAGS)

#if defined(CONFIG_ZRAM_SHENG) && !defined(CONFIG_ZRAM_MEMORY_TRACKING)
/* Keep the 64-bit slot at two words. At 4 KiB this gives 35 bits of 4 ms ticks. */
#define ZRAM_TIME_MASK GENMASK(BITS_PER_LONG - 1, __NR_ZRAM_PAGEFLAGS + 9)
#define ZRAM_TIME_SHIFT (PAGE_SHIFT + 10)
#endif

/*-- Data structures */

/* Allocated for each disk page */
struct zram_table_entry {
	union {
		unsigned long handle;
		unsigned long element;
		struct zram_backing *backing;
	};
	unsigned long flags;
#ifdef CONFIG_ZRAM_MEMORY_TRACKING
	ktime_t ac_time;
#endif
};

struct zram_stats {
	atomic64_t compr_data_size;	/* compressed size of pages stored */
	atomic64_t num_reads;	/* failed + successful */
	atomic64_t num_writes;	/* --do-- */
	atomic64_t failed_reads;	/* can happen when memory is too low */
	atomic64_t failed_writes;	/* can happen when memory is too low */
	atomic64_t invalid_io;	/* non-page-aligned I/O requests */
	atomic64_t notify_free;	/* no. of swap slot free notifications */
	atomic64_t same_pages;		/* no. of same element filled pages */
	atomic64_t huge_pages;		/* no. of huge pages */
	atomic64_t huge_pages_since;	/* no. of huge pages since zram set up */
	atomic64_t lowratio_pages;
#ifdef CONFIG_ZRAM_SHENG
	atomic64_t avg_size;
	atomic64_t origin_pages_max;
	atomic64_t wb_pages_max;
#endif
	atomic64_t pages_stored;	/* no. of pages currently stored */
	atomic_long_t max_used_pages;	/* no. of maximum pages stored */
	atomic64_t writestall;		/* no. of write slow paths */
	atomic64_t miss_free;		/* no. of missed free */
#ifdef	CONFIG_ZRAM_WRITEBACK
	atomic64_t bd_count;		/* no. of pages in backing device */
	atomic64_t bd_reads;		/* no. of reads from backing device */
	atomic64_t bd_writes;		/* no. of writes from backing device */
#endif
};

struct zram {
	struct zram_table_entry *table;
	struct zs_pool *mem_pool;
	struct zcomp *comps[ZRAM_MAX_COMPS];
	struct gendisk *disk;
	/* Prevent concurrent execution of device init */
	struct rw_semaphore init_lock;
	atomic_t post_processing;
	/*
	 * the number of pages zram can consume for storing compressed data
	 */
	unsigned long limit_pages;

#ifdef CONFIG_ZRAM_SHENG
	struct zram_lifetime __rcu *life;
	spinlock_t sample_lock;
	u64 first_sample;
	u64 last_sample;
#endif
	unsigned int low_compress_ratio;
	struct zram_stats stats;
	/*
	 * This is the limit on amount of *uncompressed* worth of data
	 * we can store in a disk.
	 */
	u64 disksize;	/* bytes */
	struct zcomp_params params[ZRAM_MAX_COMPS];
	/*
	 * zram is claimed so open request will be failed
	 */
	bool claim; /* Protected by disk->open_mutex */
#ifdef CONFIG_ZRAM_WRITEBACK
	struct file *backing_dev;
	struct workqueue_struct *read_wq;
	refcount_t read_refs;
	struct completion reads_done;
	spinlock_t wb_limit_lock;
	bool wb_limit_enable;
	bool compressed_wb;
	u32 wb_batch_size;
	u64 bd_wb_limit;
	struct block_device *bdev;
	unsigned long *bitmap;
	unsigned long nr_pages;
#endif
#ifdef CONFIG_ZRAM_AUTO_RECOMPRESS
	struct delayed_work auto_recomp_work;
	unsigned long auto_recomp_last_jiffies;
	atomic_t auto_recomp_enabled;
	bool auto_recomp_has_run;
	u8 auto_recomp_off_ticks;
#endif
#ifdef CONFIG_ZRAM_MEMORY_TRACKING
	struct dentry *debugfs_dir;
#endif
};
#endif
