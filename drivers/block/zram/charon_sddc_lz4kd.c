// SPDX-License-Identifier: GPL-2.0-only
/* LZ4KD adapter for Charon's experimental SDDC frame format. */
#include <linux/crypto.h>
#include <linux/crc32.h>
#include <linux/kernel.h>
#include <linux/zsmalloc.h>
#include "charon_sddc_pool.h"
#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/string.h>
#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
#include <linux/lz4kd.h>
#endif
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
static int frame_budget(unsigned int *cap, unsigned int independent_len,
			unsigned int extra_metadata, unsigned int min_gain,
			unsigned int *used)
{
	unsigned int budget;

	if (!used)
		return -EINVAL;
	*used = 0;
	if (!independent_len || independent_len > PAGE_SIZE ||
	    extra_metadata >= independent_len ||
	    min_gain >= independent_len - extra_metadata)
		return -ENOSPC;
	budget = independent_len - extra_metadata - min_gain;
	if (*cap > budget)
		*cap = budget;
	return *cap < SDDC_HEADER_SIZE ? -ENOSPC : 0;
}

int charon_sddc_lz4kd_try(struct crypto_comp *tfm, const u8 *base,
			  const u8 *page, u8 *scratch, u8 *frame,
			  unsigned int cap, unsigned int independent_len,
			  unsigned int extra_metadata, unsigned int min_gain,
			  unsigned int *used)
{
	struct sddc_codec codec;
	int ret;

	ret = frame_budget(&cap, independent_len, extra_metadata, min_gain, used);
	if (ret)
		return ret;
	ret = init_codec(&codec, tfm);
	if (ret)
		return ret;
	return charon_sddc_encode(base, page, &codec, scratch, frame, cap, used);
}

#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
struct sddc_fixture_encode {
	struct crypto_comp *tfm;
	u8 *trial;
};

static int fixture_compress_page(void *arg, const u8 *src, u8 *dst,
				 unsigned int *len)
{
	struct sddc_fixture_encode *ctx = arg;
	unsigned int encoded = 2 * SDDC_PAGE_SIZE;
	int ret;

	/*
	 * The vendor codec needs its worst-case output room even for a small
	 * result. This is temporary capacity, never the admitted frame budget.
	 */
	ret = crypto_comp_compress(ctx->tfm, src, SDDC_PAGE_SIZE,
				   ctx->trial, &encoded);
	if (ret)
		return ret;
	if (!encoded || encoded > *len)
		return -ENOSPC;
	memcpy(dst, ctx->trial, encoded);
	*len = encoded;
	return 0;
}

int charon_sddc_lz4kd_try_fixture(struct crypto_comp *tfm, const u8 *base,
				  const u8 *page, u8 *scratch, u8 *frame,
				  u8 *trial, unsigned int cap,
				  unsigned int independent_len,
				  unsigned int extra_metadata,
				  unsigned int min_gain, unsigned int *used)
{
	struct sddc_fixture_encode ctx = { .tfm = tfm, .trial = trial };
	struct sddc_codec codec;
	int ret;

	ret = frame_budget(&cap, independent_len, extra_metadata, min_gain, used);
	if (ret)
		return ret;
	ret = init_codec(&codec, tfm);
	if (ret || !trial)
		return ret ? ret : -EINVAL;
	codec.ctx = &ctx;
	codec.compress = fixture_compress_page;
	codec.decompress = NULL;
	return charon_sddc_encode(base, page, &codec, scratch, frame, cap, used);
}
#endif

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

/* Validate compressed bytes against the original full page before publishing
 * an immutable base. A private transform (or a sleepable owner lock) is
 * required: pool_insert may allocate. Never call while holding a ZRAM
 * slot spinlock or a per-CPU compression stream local_lock.
 */
int charon_sddc_lz4kd_admit(struct charon_sddc_pool *pool,
			     struct crypto_comp *tfm, u64 domain, u32 tag,
			     const u8 *page, const u8 *payload,
			     unsigned int len, u8 *scratch,
			     struct charon_sddc_base **out)
{
	struct sddc_codec codec;
	struct charon_sddc_signature sig;
	int ret;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!page || !payload || !scratch || !len || len >= PAGE_SIZE)
		return -EINVAL;
	ret = init_codec(&codec, tfm);
	if (ret)
		return ret;
	ret = decompress_page(tfm, payload, len, scratch);
	if (ret)
		return ret;
	if (memcmp(page, scratch, PAGE_SIZE))
		return -EIO;
	charon_sddc_signature(page, &sig);
	return charon_sddc_pool_insert_signed(pool, domain, tag,
			crc32_le(~0U, page, PAGE_SIZE) ^ ~0U,
			payload, len, &sig, out);
}

static int load_base(const struct sddc_codec *codec, struct charon_sddc_base *base,
		     u8 *raw, u64 *generation)
{
	unsigned int len;
	u32 crc;
	const u8 *payload;
	int ret;

	payload = charon_sddc_base_payload(base, &len, &crc, generation);
	if (!len || len >= PAGE_SIZE)
		return -EIO;
	ret = codec->decompress(codec->ctx, payload, len, raw);
	if (ret)
		return ret;
	if ((crc32_le(~0U, raw, PAGE_SIZE) ^ ~0U) != crc)
		return -EIO;
	return 0;
}

/* Evaluate a bounded set of pinned candidates. Each candidate is decoded
 * and verified; tags are only search hints. Compare real encoded lengths
 * plus explicit metadata/minimum gain, and require a smaller zsmalloc
 * class if the proposed frame will be stored there. The winning pin is
 * transferred to the caller. All scratch/output buffers must be disjoint.
 * No allocation, no I/O, no slot lock acquisition.
 */
int charon_sddc_lz4kd_select(struct charon_sddc_pool *pool,
			      struct zs_pool *zs, struct crypto_comp *tfm,
			      u64 domain, u32 tag, const u8 *page,
			      u8 *raw, u8 *scratch, u8 *trial, u8 *frame,
			      unsigned int cap, unsigned int independent_len,
			      unsigned int extra_metadata, unsigned int min_gain,
			      unsigned int *used, struct charon_sddc_base **chosen,
			      u64 *base_generation)
{
	struct charon_sddc_base *candidates[CHARON_SDDC_CANDIDATES];
	struct charon_sddc_signature sig;
	struct sddc_codec codec;
	unsigned int n, i, length, best = 0;
	u64 gen, best_gen = 0;
	int ret;

	if (!used || !chosen || !base_generation)
		return -EINVAL;
	*used = 0;
	*chosen = NULL;
	*base_generation = 0;
	if (!pool || !page || !raw || !scratch || !trial || !frame ||
	    !independent_len || independent_len > PAGE_SIZE ||
	    cap < SDDC_HEADER_SIZE)
		return -EINVAL;
	ret = init_codec(&codec, tfm);
	if (ret)
		return ret;

	charon_sddc_signature(page, &sig);
	n = charon_sddc_pool_ranked(pool, domain, tag, &sig, candidates,
				    ARRAY_SIZE(candidates));
	for (i = 0; i < n; i++) {
		ret = load_base(&codec, candidates[i], raw, &gen);
		if (ret)
			goto fail;
		ret = charon_sddc_lz4kd_try(tfm, raw, page, scratch, trial,
					   cap, independent_len,
					   extra_metadata, min_gain, &length);
		if (ret == -ENOSPC)
			continue;
		if (ret)
			goto fail;
		if (zs && zs_lookup_class_index(zs, length) >=
			  zs_lookup_class_index(zs, independent_len))
			continue;
		if (best && length >= best)
			continue;
		charon_sddc_base_put(*chosen);
		*chosen = candidates[i];
		charon_sddc_base_get(*chosen);
		best = length;
		best_gen = gen;
		memcpy(frame, trial, length);
	}
	for (i = 0; i < n; i++)
		charon_sddc_base_put(candidates[i]);
	if (!best)
		return -ENOSPC;
	*used = best;
	*base_generation = best_gen;
	return 0;

fail:
	for (i = 0; i < n; i++)
		charon_sddc_base_put(candidates[i]);
	charon_sddc_base_put(*chosen);
	*chosen = NULL;
	return ret;
}

static int read_base_with_codec(const struct sddc_codec *codec,
				struct charon_sddc_base *base, u64 expected_gen,
				const u8 *frame, unsigned int len,
				u8 *raw, u8 *scratch, u8 *page)
{
	u64 gen;
	int ret;

	if (!base || !raw || !page || !frame)
		return -EINVAL;
	ret = load_base(codec, base, raw, &gen);
	if (ret)
		return ret;
	if (gen != expected_gen)
		return -ESTALE;
	if (!scratch)
		return charon_sddc_decode_sparse(frame, len, raw, page);
	return charon_sddc_decode(raw, codec, frame, len, scratch, page);
}

int charon_sddc_lz4kd_read_base(struct crypto_comp *tfm,
				struct charon_sddc_base *base, u64 expected_gen,
				const u8 *frame, unsigned int len,
				u8 *raw, u8 *scratch, u8 *page)
{
	struct sddc_codec codec;
	int ret = init_codec(&codec, tfm);

	if (ret)
		return ret;
	if (!scratch)
		return -EINVAL;
	return read_base_with_codec(&codec, base, expected_gen, frame, len,
				    raw, scratch, page);
}

#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
/*
 * Match the in-tree generic crypto decoder's framing. The decoder itself
 * needs no encode state; keep the same length and output-size checks.
 */
static int decode_generic(void *ctx, const u8 *src, unsigned int len, u8 *dst)
{
	if (!len)
		return -EINVAL;
	if (src[0] == 0xff) {
		if (len != SDDC_PAGE_SIZE + 1)
			return -EINVAL;
		memcpy(dst, src + 1, SDDC_PAGE_SIZE);
		return 0;
	}
	if (src[0] != 0)
		return -EINVAL;
	return lz4kd_decode(src, dst, len, SDDC_PAGE_SIZE) == SDDC_PAGE_SIZE ?
		0 : -EINVAL;
}

int charon_sddc_lz4kd_read_base_generic(struct charon_sddc_base *base,
					u64 expected_gen, const u8 *frame,
					unsigned int len, u8 *raw, u8 *scratch, u8 *page)
{
	static const struct sddc_codec codec = {
		.decompress = decode_generic,
	};

	return read_base_with_codec(&codec, base, expected_gen, frame, len,
				    raw, scratch, page);
}
#endif
