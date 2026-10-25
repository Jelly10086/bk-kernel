/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2014 Sergey Senozhatsky.
 */

#ifndef _ZCOMP_H_
#define _ZCOMP_H_

#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/crypto.h>

struct scatterlist;
struct page;

struct zcomp_params {
	char name[CRYPTO_MAX_ALG_NAME];
	int level;
	void *dict;
	size_t dict_sz;
	void *drv_data;
};

struct zcomp_ctx {
	void *context;
	void *workspace;
};

struct zcomp_ops {
	int (*setup)(struct zcomp_params *params);
	void (*release)(struct zcomp_params *params);
	int (*create)(const struct zcomp_params *params, struct zcomp_ctx *ctx);
	int (*create_decode)(const struct zcomp_params *params, struct zcomp_ctx *ctx);
	void (*destroy)(struct zcomp_ctx *ctx);
	int (*compress)(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			const void *src, void *dst, unsigned int *len);
	int (*decompress)(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			  const void *src, unsigned int len, void *dst);
};

extern const struct zcomp_ops backend_lzo;
extern const struct zcomp_ops backend_lz4;
extern const struct zcomp_ops backend_lz4hc;
extern const struct zcomp_ops backend_zstd;

struct zcomp_strm {
	struct mutex lock;
	void *buffer;
	struct zcomp *comp;
	struct zcomp_ctx ctx;
};

struct zcomp {
	struct zcomp_strm __percpu *stream;
	struct zcomp_strm *recomp;
	struct zcomp_strm __percpu *dstream;
	wait_queue_head_t dstream_wait;
	const struct zcomp_ops *ops;
	const struct zcomp_params *params;
	struct hlist_node node;
};

int zcomp_cpu_up_prepare(unsigned int cpu, struct hlist_node *node);
int zcomp_cpu_dead(unsigned int cpu, struct hlist_node *node);
ssize_t zcomp_available_show(const char *comp, char *buf);
bool zcomp_available_algorithm(const char *comp);

int zcomp_configure(struct zcomp_params *params, int level, void *dict, size_t size);
void zcomp_reset_params(struct zcomp_params *params);
struct zcomp *zcomp_create(struct zcomp_params *params, bool secondary);
void zcomp_destroy(struct zcomp *comp);

struct zcomp_strm *zcomp_stream_get(struct zcomp *comp);
void zcomp_stream_put(struct zcomp_strm *zstrm);
int zcomp_compress(struct zcomp_strm *zstrm, const void *src, unsigned int *len);
int zcomp_decompress(struct zcomp *comp, struct scatterlist *sg,
		     unsigned int len, struct page *page);
#endif
