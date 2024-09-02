// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/mm.h>
#include <linux/lz4.h>
#include <linux/vmalloc.h>

#include "zcomp.h"

static int lz4_setup(struct zcomp_params *params)
{
	if (params->dict_sz)
		return -EOPNOTSUPP;
	if (params->level < 0 || params->level > 65537)
		return -EINVAL;
	return 0;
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
	int size = LZ4_compress_fast(src, dst, PAGE_SIZE, *len,
				     params->level, ctx->context);

	if (!size)
		return -EIO;
	*len = size;
	return 0;
}

static int lz4_decompress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			  const void *src, unsigned int len, void *dst)
{
	return LZ4_decompress_safe(src, dst, len, PAGE_SIZE) == PAGE_SIZE ? 0 : -EIO;
}

const struct zcomp_ops backend_lz4 = {
	.setup = lz4_setup,
	.create = lz4_create,
	.destroy = lz4_destroy,
	.compress = lz4_compress,
	.decompress = lz4_decompress,
};
