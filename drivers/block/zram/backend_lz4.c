// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/mm.h>
#include <linux/lz4.h>
#include <linux/vmalloc.h>

#include "zcomp.h"

static int lz4_setup(struct zcomp_params *params)
{
	LZ4_stream_t *stream;

	if (params->level < 0 || params->level > 65537 || params->dict_sz > SZ_64K)
		return -EINVAL;
	if (!params->dict_sz)
		return 0;

	stream = vzalloc(sizeof(*stream));
	if (!stream)
		return -ENOMEM;
	if (LZ4_loadDict(stream, params->dict, params->dict_sz) != params->dict_sz) {
		vfree(stream);
		return -EINVAL;
	}
	params->drv_data = stream;
	return 0;
}

static void lz4_release(struct zcomp_params *params)
{
	vfree(params->drv_data);
}

static int lz4_create(const struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	ctx->context = vzalloc(LZ4_MEM_COMPRESS);
	return ctx->context ? 0 : -ENOMEM;
}

static void lz4_destroy(struct zcomp_ctx *ctx)
{
	vfree(ctx->context);
}

static int lz4_compress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			const void *src, void *dst, unsigned int *len)
{
	int size;

	if (params->dict_sz) {
		memcpy(ctx->context, params->drv_data, sizeof(LZ4_stream_t));
		size = LZ4_compress_fast_continue(ctx->context, src, dst,
						  PAGE_SIZE, *len, params->level);
	} else {
		size = LZ4_compress_fast(src, dst, PAGE_SIZE, *len,
					 params->level, ctx->context);
	}
	if (!size)
		return -EIO;
	*len = size;
	return 0;
}

static int lz4_decompress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			  const void *src, unsigned int len, void *dst)
{
	int size;

	if (params->dict_sz)
		size = LZ4_decompress_safe_usingDict(src, dst, len, PAGE_SIZE,
						     params->dict, params->dict_sz);
	else
		size = LZ4_decompress_safe(src, dst, len, PAGE_SIZE);
	return size == PAGE_SIZE ? 0 : -EIO;
}

const struct zcomp_ops backend_lz4 = {
	.setup = lz4_setup,
	.release = lz4_release,
	.create = lz4_create,
	.destroy = lz4_destroy,
	.compress = lz4_compress,
	.decompress = lz4_decompress,
};

#ifdef CONFIG_ZRAM_BACKEND_LZ4HC
static int lz4hc_setup(struct zcomp_params *params)
{
	LZ4_streamHC_t *stream;

	if (params->level < 0 || params->level > LZ4HC_MAX_CLEVEL ||
	    params->dict_sz > SZ_64K || (params->dict_sz && params->dict_sz < 4))
		return -EINVAL;
	if (!params->level)
		params->level = LZ4HC_DEFAULT_CLEVEL;
	if (!params->dict_sz)
		return 0;

	stream = vzalloc(sizeof(*stream));
	if (!stream)
		return -ENOMEM;
	LZ4_resetStreamHC(stream, params->level);
	if (LZ4_loadDictHC(stream, params->dict, params->dict_sz) != params->dict_sz) {
		vfree(stream);
		return -EINVAL;
	}
	params->drv_data = stream;
	return 0;
}

static int lz4hc_create(const struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	ctx->context = vzalloc(LZ4HC_MEM_COMPRESS);
	return ctx->context ? 0 : -ENOMEM;
}

static int lz4hc_compress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			  const void *src, void *dst, unsigned int *len)
{
	LZ4_streamHC_t *stream = ctx->context;
	int size;

	if (params->dict_sz) {
		memcpy(stream, params->drv_data, sizeof(*stream));
		size = LZ4_compress_HC_continue(stream, src, dst, PAGE_SIZE, *len);
	} else {
		size = LZ4_compress_HC(src, dst, PAGE_SIZE, *len, params->level, stream);
	}
	if (!size)
		return -EIO;
	*len = size;
	return 0;
}

const struct zcomp_ops backend_lz4hc = {
	.setup = lz4hc_setup,
	.release = lz4_release,
	.create = lz4hc_create,
	.destroy = lz4_destroy,
	.compress = lz4hc_compress,
	.decompress = lz4_decompress,
};
#endif
