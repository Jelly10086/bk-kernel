// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/mm.h>
#include <linux/lzo.h>
#include <linux/vmalloc.h>

#include "zcomp.h"

static int lzo_create(const struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	ctx->context = vzalloc(LZO1X_1_MEM_COMPRESS);
	return ctx->context ? 0 : -ENOMEM;
}

static void lzo_destroy(struct zcomp_ctx *ctx)
{
	vfree(ctx->context);
}

static int lzo_compress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			const void *src, void *dst, unsigned int *len)
{
	size_t size = *len;
	int ret;

	if (!strcmp(params->name, "lzo-rle"))
		ret = lzorle1x_1_compress_safe(src, PAGE_SIZE, dst, &size, ctx->context);
	else
		ret = lzo1x_1_compress_safe(src, PAGE_SIZE, dst, &size, ctx->context);
	if (ret != LZO_E_OK)
		return -EIO;
	*len = size;
	return 0;
}

static int lzo_decompress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			  const void *src, unsigned int len, void *dst)
{
	size_t size = PAGE_SIZE;
	int ret = lzo1x_decompress_safe(src, len, dst, &size);

	return ret == LZO_E_OK && size == PAGE_SIZE ? 0 : -EIO;
}

const struct zcomp_ops backend_lzo = {
	.create = lzo_create,
	.destroy = lzo_destroy,
	.compress = lzo_compress,
	.decompress = lzo_decompress,
};
