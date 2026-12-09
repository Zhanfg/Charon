// SPDX-License-Identifier: GPL-2.0-only
/* LZ4KD adapter for Charon's experimental SDDC frame format. */
#include <linux/crypto.h>
#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/string.h>
#include "charon_sddc_delta.h"
#include "charon_sddc_lz4kd.h"

static int compress_page(void *ctx, const u8 *src, u8 *dst,
			 unsigned int *len)
{
	/* The frame helper supplies only the remaining frame capacity.
	 * Incompressible or expanding output is a normal fallback.
	 */
	return crypto_comp_compress(ctx, src, SDDC_PAGE_SIZE, dst, len);
}

static int decompress_page(void *ctx, const u8 *src, unsigned int len,
			   u8 *dst)
{
	unsigned int out = SDDC_PAGE_SIZE;
	int ret = crypto_comp_decompress(ctx, src, len, dst, &out);

	return ret ? ret : out == SDDC_PAGE_SIZE ? 0 : -EIO;
}

static int init_codec(struct sddc_codec *codec, struct crypto_comp *tfm)
{
	if (PAGE_SIZE != SDDC_PAGE_SIZE || !tfm)
		return -EINVAL;
	if (strcmp(crypto_tfm_alg_name(crypto_comp_tfm(tfm)), "lz4kd"))
		return -EINVAL;
	codec->ctx = tfm;
	codec->compress = compress_page;
	codec->decompress = decompress_page;
	return 0;
}

/*
 * The caller has already compressed the page independently. Only admit a
 * delta if it also wins against that baseline after per-object metadata and
 * an explicit minimum gain. This is a byte-budget check, not yet a physical
 * zsmalloc class calculation. base residency and domain remain caller-owned.
 */
int charon_sddc_lz4kd_try(struct crypto_comp *tfm, const u8 *base,
			  const u8 *page, u8 *scratch, u8 *frame,
			  unsigned int cap, unsigned int independent_len,
			  unsigned int extra_metadata, unsigned int min_gain,
			  unsigned int *used)
{
	struct sddc_codec codec;
	unsigned int budget;
	int ret;

	if (!used)
		return -EINVAL;
	*used = 0;
	if (!independent_len || independent_len > PAGE_SIZE ||
	    extra_metadata >= independent_len ||
	    min_gain >= independent_len - extra_metadata)
		return -ENOSPC;
	budget = independent_len - extra_metadata - min_gain;
	if (cap > budget)
		cap = budget;
	if (cap < SDDC_HEADER_SIZE)
		return -ENOSPC;
	ret = init_codec(&codec, tfm);
	if (ret)
		return ret;
	return charon_sddc_encode(base, page, &codec, scratch, frame, cap, used);
}

int charon_sddc_lz4kd_restore(struct crypto_comp *tfm, const u8 *base,
			      const u8 *frame, unsigned int len,
			      u8 *scratch, u8 *page)
{
	struct sddc_codec codec;
	int ret = init_codec(&codec, tfm);

	if (ret)
		return ret;
	return charon_sddc_decode(base, &codec, frame, len, scratch, page);
}
