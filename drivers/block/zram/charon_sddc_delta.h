/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CHARON_SDDC_DELTA_H
#define CHARON_SDDC_DELTA_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint32_t u32;
#endif

#define SDDC_PAGE_SIZE 4096U
#define SDDC_HEADER_SIZE 20U
#define SDDC_MAX_FRAME (SDDC_PAGE_SIZE + SDDC_HEADER_SIZE)

/*
 * Caller owns non-overlapping buffers and an immutable, pinned base page.
 * The codec callbacks use the same per-stream LZ4KD context for a full
 * page. Return 0 on success, negative errno otherwise. No allocation,
 * locks or I/O are performed here.
 */
struct sddc_codec {
	void *ctx;
	int (*compress)(void *ctx, const u8 *src, u8 *dst, unsigned int *len);
	int (*decompress)(void *ctx, const u8 *src, unsigned int len, u8 *dst);
};

int charon_sddc_encode(const u8 *base, const u8 *page,
		       const struct sddc_codec *codec, u8 *scratch,
		       u8 *frame, unsigned int cap, unsigned int *used);
int charon_sddc_decode(const u8 *base, const struct sddc_codec *codec,
		       const u8 *frame, unsigned int len, u8 *scratch, u8 *page);
/* Disposable decompressed base; output is unchanged on error. Buffers disjoint. */
int charon_sddc_decode_sparse(const u8 *frame, unsigned int len,
			     u8 *base_work, u8 *page);
#endif
