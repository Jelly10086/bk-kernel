/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2014 Sergey Senozhatsky.
 */

#ifndef _ZCOMP_H_
#define _ZCOMP_H_

#include <linux/local_lock.h>

struct scatterlist;

struct zcomp_params {
	const char *name;
	int level;
	void *drv_data;
};

struct zcomp_ctx {
	void *context;
};

struct zcomp_ops {
	int (*setup)(struct zcomp_params *params);
	void (*release)(struct zcomp_params *params);
	int (*create)(const struct zcomp_params *params, struct zcomp_ctx *ctx);
	void (*destroy)(struct zcomp_ctx *ctx);
	int (*compress)(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			const void *src, void *dst, unsigned int *len);
	int (*decompress)(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			  const void *src, unsigned int len, void *dst);
};

extern const struct zcomp_ops backend_lzo;
extern const struct zcomp_ops backend_lz4;
extern const struct zcomp_ops backend_zstd;

struct zcomp_strm {
	local_lock_t lock;
	void *buffer;
	struct zcomp *comp;
	struct zcomp_ctx ctx;
};

struct zcomp {
	struct zcomp_strm __percpu *stream;
	const struct zcomp_ops *ops;
	struct zcomp_params params;
	struct hlist_node node;
};

int zcomp_cpu_up_prepare(unsigned int cpu, struct hlist_node *node);
int zcomp_cpu_dead(unsigned int cpu, struct hlist_node *node);
ssize_t zcomp_available_show(const char *comp, char *buf);
bool zcomp_available_algorithm(const char *comp);

struct zcomp *zcomp_create(const char *comp);
void zcomp_destroy(struct zcomp *comp);

struct zcomp_strm *zcomp_stream_get(struct zcomp *comp);
void zcomp_stream_put(struct zcomp *comp);
int zcomp_compress(struct zcomp_strm *zstrm, const void *src, unsigned int *len);
int zcomp_decompress(struct zcomp_strm *zstrm, struct scatterlist *sg,
		     unsigned int len, void *dst);
#endif
