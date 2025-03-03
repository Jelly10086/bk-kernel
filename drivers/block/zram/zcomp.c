// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2014 Sergey Senozhatsky.
 */

#include <linux/kernel.h>
#include <linux/scatterlist.h>
#include <linux/highmem.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/cpu.h>
#include <linux/crypto.h>
#include <linux/vmalloc.h>

#include "zcomp.h"

static int crypto_create(const struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	struct crypto_comp *tfm = crypto_alloc_comp(params->name, 0, 0);

	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	ctx->context = tfm;
	return 0;
}

static void crypto_destroy(struct zcomp_ctx *ctx)
{
	crypto_free_comp(ctx->context);
}

static int crypto_compress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			   const void *src, void *dst, unsigned int *len)
{
	return crypto_comp_compress(ctx->context, src, PAGE_SIZE, dst, len);
}

static int crypto_decompress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			     const void *src, unsigned int len, void *dst)
{
	unsigned int size = PAGE_SIZE;
	int ret = crypto_comp_decompress(ctx->context, src, len, dst, &size);

	return ret ?: (size == PAGE_SIZE ? 0 : -EIO);
}

static const struct zcomp_ops crypto_ops = {
	.create = crypto_create,
	.destroy = crypto_destroy,
	.compress = crypto_compress,
	.decompress = crypto_decompress,
};

static const struct {
	const char *name;
	const struct zcomp_ops *ops;
} backends[] = {
#if IS_REACHABLE(CONFIG_CRYPTO_LZO)
	{ "lzo", &backend_lzo },
	{ "lzo-rle", &backend_lzo },
#endif
#if IS_REACHABLE(CONFIG_CRYPTO_LZ4)
	{ "lz4", &backend_lz4 },
#endif
#if defined(CONFIG_ZRAM_BACKEND_LZ4HC) && IS_REACHABLE(CONFIG_CRYPTO_LZ4)
	{ "lz4hc", &backend_lz4hc },
#elif IS_ENABLED(CONFIG_CRYPTO_LZ4HC)
	{ "lz4hc", &crypto_ops },
#endif
#if IS_ENABLED(CONFIG_CRYPTO_842)
	{ "842", &crypto_ops },
#endif
#if IS_REACHABLE(CONFIG_CRYPTO_ZSTD)
	{ "zstd", &backend_zstd },
#endif
};

static const struct zcomp_ops *lookup_backend(const char *name)
{
	int i;

	BUILD_BUG_ON(!ARRAY_SIZE(backends));
	for (i = 0; i < ARRAY_SIZE(backends); i++)
		if (!strcmp(name, backends[i].name))
			return backends[i].ops;

	return &crypto_ops;
}

static void zcomp_strm_free(struct zcomp_strm *zstrm)
{
	zstrm->comp->ops->destroy(&zstrm->ctx);
	memset(&zstrm->ctx, 0, sizeof(zstrm->ctx));
	vfree(zstrm->buffer);
	zstrm->buffer = NULL;
}

static int zcomp_strm_init(struct zcomp_strm *zstrm, struct zcomp *comp)
{
	int ret;

	zstrm->comp = comp;
	ret = comp->ops->create(comp->params, &zstrm->ctx);
	if (ret)
		return ret;

	/* Crypto backends may expand an incompressible page. */
	zstrm->buffer = vzalloc(2 * PAGE_SIZE);
	if (!zstrm->buffer) {
		zcomp_strm_free(zstrm);
		return -ENOMEM;
	}
	return 0;
}

bool zcomp_available_algorithm(const char *comp)
{
	return lookup_backend(comp) != &crypto_ops || crypto_has_comp(comp, 0, 0);
}

ssize_t zcomp_available_show(const char *comp, char *buf)
{
	bool known = false;
	ssize_t sz = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(backends); i++) {
		const char *name = backends[i].name;
		bool selected = !strcmp(comp, name);

		known |= selected;
		sz += sysfs_emit_at(buf, sz, selected ? "[%s] " : "%s ", name);
	}
	if (!known)
		sz += sysfs_emit_at(buf, sz, "[%s] ", comp);
	return sz + sysfs_emit_at(buf, sz, "\n");
}

struct zcomp_strm *zcomp_stream_get(struct zcomp *comp)
{
	for (;;) {
		struct zcomp_strm *zstrm = raw_cpu_ptr(comp->stream);

		/* Hotplug may tear down the old CPU between lookup and lock. */
		mutex_lock(&zstrm->lock);
		if (likely(zstrm->buffer))
			return zstrm;
		mutex_unlock(&zstrm->lock);
	}
}

void zcomp_stream_put(struct zcomp_strm *zstrm)
{
	mutex_unlock(&zstrm->lock);
}

int zcomp_compress(struct zcomp_strm *zstrm, const void *src, unsigned int *len)
{
	struct zcomp *comp = zstrm->comp;

	*len = PAGE_SIZE * 2;
	return comp->ops->compress(comp->params, &zstrm->ctx, src, zstrm->buffer, len);
}

int zcomp_decompress(struct zcomp_strm *zstrm, struct scatterlist *sg,
		     unsigned int len, void *dst)
{
	struct zcomp *comp = zstrm->comp;
	void *base, *src;
	int ret;

	if (!sg_is_last(sg)) {
		src = zstrm->buffer;
		memcpy_from_page(src, sg_page(sg), sg->offset, sg->length);
		memcpy_from_page(src + sg->length, sg_page(sg_next(sg)), 0,
				 len - sg->length);
		return comp->ops->decompress(comp->params, &zstrm->ctx, src, len, dst);
	}

	base = kmap_local_page(sg_page(sg));
	ret = comp->ops->decompress(comp->params, &zstrm->ctx,
				   base + sg->offset, len, dst);
	kunmap_local(base);
	return ret;
}

int zcomp_cpu_up_prepare(unsigned int cpu, struct hlist_node *node)
{
	struct zcomp *comp = hlist_entry(node, struct zcomp, node);
	struct zcomp_strm *zstrm;
	int ret;

	zstrm = per_cpu_ptr(comp->stream, cpu);
	mutex_lock(&zstrm->lock);
	ret = zcomp_strm_init(zstrm, comp);
	mutex_unlock(&zstrm->lock);
	if (ret)
		pr_err("Can't allocate a compression stream\n");
	return ret;
}

int zcomp_cpu_dead(unsigned int cpu, struct hlist_node *node)
{
	struct zcomp *comp = hlist_entry(node, struct zcomp, node);
	struct zcomp_strm *zstrm;

	zstrm = per_cpu_ptr(comp->stream, cpu);
	mutex_lock(&zstrm->lock);
	zcomp_strm_free(zstrm);
	mutex_unlock(&zstrm->lock);
	return 0;
}

static int zcomp_init(struct zcomp *comp)
{
	int ret, cpu;

	comp->stream = alloc_percpu(struct zcomp_strm);
	if (!comp->stream)
		return -ENOMEM;

	for_each_possible_cpu(cpu)
		mutex_init(&per_cpu_ptr(comp->stream, cpu)->lock);

	ret = cpuhp_state_add_instance(CPUHP_ZCOMP_PREPARE, &comp->node);
	if (ret < 0)
		goto cleanup;
	return 0;

cleanup:
	free_percpu(comp->stream);
	return ret;
}

void zcomp_destroy(struct zcomp *comp)
{
	cpuhp_state_remove_instance(CPUHP_ZCOMP_PREPARE, &comp->node);
	free_percpu(comp->stream);
	kfree(comp);
}

void zcomp_reset_params(struct zcomp_params *params)
{
	const struct zcomp_ops *ops = lookup_backend(params->name);

	if (ops->release && params->drv_data)
		ops->release(params);
	vfree(params->dict);
	memset(params, 0, sizeof(*params));
}

/* The caller transfers ownership of the dictionary only on success. */
int zcomp_configure(struct zcomp_params *params, int level, void *dict, size_t size)
{
	const struct zcomp_ops *ops = lookup_backend(params->name);
	struct zcomp_params next = {
		.level = level,
		.dict = dict,
		.dict_sz = size,
	};
	int ret;

	if (!ops->setup)
		return -EOPNOTSUPP;
	strscpy(next.name, params->name, sizeof(next.name));
	ret = ops->setup(&next);
	if (ret)
		return ret;
	zcomp_reset_params(params);
	*params = next;
	return 0;
}

struct zcomp *zcomp_create(struct zcomp_params *params)
{
	struct zcomp *comp;
	int error;

	/*
	 * Crypto API will execute /sbin/modprobe if the compression module
	 * is not loaded yet. We must do it here, otherwise we are about to
	 * call /sbin/modprobe under CPU hot-plug lock.
	 */
	if (!zcomp_available_algorithm(params->name))
		return ERR_PTR(-EINVAL);

	comp = kzalloc(sizeof(struct zcomp), GFP_KERNEL);
	if (!comp)
		return ERR_PTR(-ENOMEM);

	comp->ops = lookup_backend(params->name);
	comp->params = params;
	if (comp->ops->setup && !params->drv_data) {
		error = comp->ops->setup(params);
		if (error)
			goto free_comp;
	}
	error = zcomp_init(comp);
	if (!error)
		return comp;
free_comp:
	kfree(comp);
	return ERR_PTR(error);
}
