// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/zstd.h>

#include "zcomp.h"

struct zstd_ctx {
	ZSTD_CCtx *cctx;
	ZSTD_DCtx *dctx;
	void *cwksp;
	void *dwksp;
};

struct zstd_params {
	ZSTD_parameters params;
	size_t csize;
	void *cdict_buf;
	void *ddict_buf;
	ZSTD_CDict *cdict;
	ZSTD_DDict *ddict;
};

static void zstd_free_params(struct zstd_params *zp)
{
	vfree(zp->cdict_buf);
	vfree(zp->ddict_buf);
	kfree(zp);
}

static int zstd_setup(struct zcomp_params *params)
{
	struct zstd_params *zp;
	size_t csize, dsize;
	int ret = -ENOMEM;

	if (params->level < 0 || params->level > ZSTD_maxCLevel())
		return -EINVAL;
	zp = kzalloc(sizeof(*zp), GFP_KERNEL);
	if (!zp)
		return -ENOMEM;

	zp->params = ZSTD_getParams(params->level ?: 3, PAGE_SIZE, params->dict_sz);
	zp->csize = ZSTD_CCtxWorkspaceBound(zp->params.cParams);
	if (params->dict_sz) {
		csize = ZSTD_CDictWorkspaceBound(zp->params.cParams);
		dsize = ZSTD_DDictWorkspaceBound();
		zp->cdict_buf = vzalloc(csize);
		zp->ddict_buf = vzalloc(dsize);
		if (!zp->cdict_buf || !zp->ddict_buf)
			goto error;

		/* Both 5.15 dictionary contexts reference the original bytes. */
		zp->cdict = ZSTD_initCDict(params->dict, params->dict_sz,
					   zp->params, zp->cdict_buf, csize);
		zp->ddict = ZSTD_initDDict(params->dict, params->dict_sz,
					   zp->ddict_buf, dsize);
		ret = -EINVAL;
		if (!zp->cdict || !zp->ddict)
			goto error;
	}
	params->drv_data = zp;
	return 0;
error:
	zstd_free_params(zp);
	return ret;
}

static void zstd_release(struct zcomp_params *params)
{
	zstd_free_params(params->drv_data);
}

static void zstd_destroy(struct zcomp_ctx *ctx)
{
	struct zstd_ctx *zctx = ctx->context;

	vfree(zctx->cwksp);
	vfree(zctx->dwksp);
	kfree(zctx);
}

static int zstd_create(const struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	const struct zstd_params *zp = params->drv_data;
	size_t dsize = ZSTD_DCtxWorkspaceBound();
	struct zstd_ctx *zctx;

	zctx = kzalloc(sizeof(*zctx), GFP_KERNEL);
	if (!zctx)
		return -ENOMEM;
	ctx->context = zctx;
	zctx->cwksp = vzalloc(zp->csize);
	zctx->dwksp = vzalloc(dsize);
	if (!zctx->cwksp || !zctx->dwksp)
		goto error;

	zctx->cctx = ZSTD_initCCtx(zctx->cwksp, zp->csize);
	zctx->dctx = ZSTD_initDCtx(zctx->dwksp, dsize);
	if (!zctx->cctx || !zctx->dctx)
		goto error;
	return 0;
error:
	zstd_destroy(ctx);
	return -ENOMEM;
}

static int zstd_compress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			 const void *src, void *dst, unsigned int *len)
{
	const struct zstd_params *zp = params->drv_data;
	struct zstd_ctx *zctx = ctx->context;
	size_t size;

	if (zp->cdict)
		size = ZSTD_compress_usingCDict(zctx->cctx, dst, *len, src,
						PAGE_SIZE, zp->cdict);
	else
		size = ZSTD_compressCCtx(zctx->cctx, dst, *len, src, PAGE_SIZE,
					 zp->params);
	if (ZSTD_isError(size))
		return -EIO;
	*len = size;
	return 0;
}

static int zstd_decompress(const struct zcomp_params *params, struct zcomp_ctx *ctx,
			   const void *src, unsigned int len, void *dst)
{
	const struct zstd_params *zp = params->drv_data;
	struct zstd_ctx *zctx = ctx->context;
	size_t size;

	if (zp->ddict)
		size = ZSTD_decompress_usingDDict(zctx->dctx, dst, PAGE_SIZE,
						  src, len, zp->ddict);
	else
		size = ZSTD_decompressDCtx(zctx->dctx, dst, PAGE_SIZE, src, len);

	return size == PAGE_SIZE ? 0 : -EIO;
}

const struct zcomp_ops backend_zstd = {
	.setup = zstd_setup,
	.release = zstd_release,
	.create = zstd_create,
	.destroy = zstd_destroy,
	.compress = zstd_compress,
	.decompress = zstd_decompress,
};
