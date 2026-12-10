/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CHARON_SDDC_LZ4KD_H
#define CHARON_SDDC_LZ4KD_H
#include <linux/types.h>
struct crypto_comp;
/* All buffers must be disjoint. Caller owns the transform, lock, scratch,
 * stable base reference and domain/generation validation. No I/O or allocation.
 */
int charon_sddc_lz4kd_try(struct crypto_comp *tfm, const u8 *base,
			  const u8 *page, u8 *scratch, u8 *frame,
			  unsigned int cap, unsigned int independent_len,
			  unsigned int extra_metadata, unsigned int min_gain,
			  unsigned int *used);
int charon_sddc_lz4kd_restore(struct crypto_comp *tfm, const u8 *base,
			      const u8 *frame, unsigned int len,
			      u8 *scratch, u8 *page);

struct charon_sddc_pool;
struct charon_sddc_base;
struct zs_pool;
/* Admission requires a private transform or sleepable ownership. Payload
 * and page are immutable during validation. All buffers are disjoint.
 */
int charon_sddc_lz4kd_admit(struct charon_sddc_pool *pool,
			     struct crypto_comp *tfm, u64 domain, u32 tag,
			     const u8 *page, const u8 *payload,
			     unsigned int len, u8 *scratch,
			     struct charon_sddc_base **out);
/* Selection transfers one pinned reference on success. Slot publication
 * and domain/generation validation are still the caller's responsibility.
 */
int charon_sddc_lz4kd_select(struct charon_sddc_pool *pool,
			      struct zs_pool *zs, struct crypto_comp *tfm,
			      u64 domain, u32 tag, const u8 *page,
			      u8 *raw, u8 *scratch, u8 *trial, u8 *frame,
			      unsigned int cap, unsigned int independent_len,
			      unsigned int extra_metadata, unsigned int min_gain,
			      unsigned int *used, struct charon_sddc_base **chosen,
			      u64 *base_generation);
int charon_sddc_lz4kd_read_base(struct crypto_comp *tfm,
				struct charon_sddc_base *base, u64 expected_gen,
				const u8 *frame, unsigned int len,
				u8 *raw, u8 *scratch, u8 *page);

#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
/* trial is disjoint temporary workspace of at least 2 * PAGE_SIZE bytes. */
int charon_sddc_lz4kd_try_fixture(struct crypto_comp *tfm, const u8 *base,
				  const u8 *page, u8 *scratch, u8 *frame,
				  u8 *trial, unsigned int cap,
				  unsigned int independent_len,
				  unsigned int extra_metadata,
				  unsigned int min_gain, unsigned int *used);
/* NULL scratch selects the one-page, sparse-only decoder. */
int charon_sddc_lz4kd_read_base_generic(struct charon_sddc_base *base,
					u64 expected_gen, const u8 *frame,
					unsigned int len, u8 *raw, u8 *scratch, u8 *page);
#endif
#endif
