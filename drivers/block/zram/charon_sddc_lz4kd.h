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
#endif
