// SPDX-License-Identifier: GPL-2.0-only
/*
 * Page-sized Zstandard profile for the legacy compression API.
 * Based on the public ZRAM source-size-hint approach and the existing
 * crypto/zstd.c implementation. Standard Zstandard frames are retained.
 */
#include <linux/crypto.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/vmalloc.h>
#include <linux/zstd.h>
#include <crypto/algapi.h>

#define CHARON_ZSTD_LEVEL 3

struct zstd_page_ctx {
	zstd_parameters params;
	zstd_cctx *cctx;
	zstd_dctx *dctx;
	void *cwksp;
	void *dwksp;
};

static void zstd_page_exit(struct crypto_tfm *tfm)
{
	struct zstd_page_ctx *ctx = crypto_tfm_ctx(tfm);

	vfree(ctx->cwksp);
	vfree(ctx->dwksp);
	ctx->cwksp = NULL;
	ctx->dwksp = NULL;
	ctx->cctx = NULL;
	ctx->dctx = NULL;
}

static int zstd_page_init(struct crypto_tfm *tfm)
{
	struct zstd_page_ctx *ctx = crypto_tfm_ctx(tfm);
	size_t csize, dsize;
	int ret = -ENOMEM;

	/* Allocate against the same fixed parameters used for every write. */
	ctx->params = zstd_get_params(CHARON_ZSTD_LEVEL, PAGE_SIZE);
	csize = zstd_cctx_workspace_bound(&ctx->params.cParams);
	dsize = zstd_dctx_workspace_bound();
	if (!csize || !dsize || zstd_is_error(csize) || zstd_is_error(dsize))
		return -EINVAL;
	ctx->cwksp = vzalloc(csize);
	if (!ctx->cwksp)
		goto fail;
	ctx->dwksp = vzalloc(dsize);
	if (!ctx->dwksp)
		goto fail;
	ctx->cctx = zstd_init_cctx(ctx->cwksp, csize);
	ctx->dctx = zstd_init_dctx(ctx->dwksp, dsize);
	if (!ctx->cctx || !ctx->dctx) {
		ret = -EINVAL;
		goto fail;
	}
	return 0;
fail:
	zstd_page_exit(tfm);
	return ret;
}

static int zstd_page_compress(struct crypto_tfm *tfm, const u8 *src,
			      unsigned int slen, u8 *dst, unsigned int *dlen)
{
	struct zstd_page_ctx *ctx = crypto_tfm_ctx(tfm);
	size_t n;

	if (slen != PAGE_SIZE || !*dlen)
		return -EINVAL;
	n = zstd_compress_cctx(ctx->cctx, dst, *dlen, src, slen, &ctx->params);
	if (zstd_is_error(n) || !n || n > *dlen)
		return -EINVAL;
	*dlen = n;
	return 0;
}

static int zstd_page_decompress(struct crypto_tfm *tfm, const u8 *src,
				unsigned int slen, u8 *dst, unsigned int *dlen)
{
	struct zstd_page_ctx *ctx = crypto_tfm_ctx(tfm);
	size_t n;

	if (!slen || *dlen < PAGE_SIZE)
		return -EINVAL;
	n = zstd_decompress_dctx(ctx->dctx, dst, PAGE_SIZE, src, slen);
	if (zstd_is_error(n) || n != PAGE_SIZE)
		return -EINVAL;
	*dlen = n;
	return 0;
}

static struct crypto_alg zstd_page_alg = {
	.cra_name = "zstd-page",
	.cra_driver_name = "zstd-page-generic",
	.cra_flags = CRYPTO_ALG_TYPE_COMPRESS,
	.cra_ctxsize = sizeof(struct zstd_page_ctx),
	.cra_module = THIS_MODULE,
	.cra_init = zstd_page_init,
	.cra_exit = zstd_page_exit,
	.cra_u = { .compress = {
		.coa_compress = zstd_page_compress,
		.coa_decompress = zstd_page_decompress,
	} },
};

static int __init zstd_page_mod_init(void)
{
	zstd_parameters page = zstd_get_params(CHARON_ZSTD_LEVEL, PAGE_SIZE);
	zstd_parameters generic = zstd_get_params(CHARON_ZSTD_LEVEL, 0);
	int ret;

	if (PAGE_SIZE != 4096)
		return -EINVAL;
	ret = crypto_register_alg(&zstd_page_alg);
	if (!ret)
		pr_info("zstd-page: cctx=%zu generic-cctx=%zu dctx=%zu bytes per transform\n",
			zstd_cctx_workspace_bound(&page.cParams),
			zstd_cctx_workspace_bound(&generic.cParams),
			zstd_dctx_workspace_bound());
	return ret;
}

static void __exit zstd_page_mod_exit(void)
{
	crypto_unregister_alg(&zstd_page_alg);
}

module_init(zstd_page_mod_init);
module_exit(zstd_page_mod_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Experimental single-page Zstandard profile");
MODULE_ALIAS_CRYPTO("zstd-page");
