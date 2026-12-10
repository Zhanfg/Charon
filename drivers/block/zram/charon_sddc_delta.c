// SPDX-License-Identifier: GPL-2.0-only
/* Experimental Charon SDDC frame v1. Not Sakura/Crystal wire compatible. */
#include "charon_sddc_delta.h"
#ifdef __KERNEL__
#include <linux/crc32.h>
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

#define SDDC_MAGIC 0x31434453U /* SDC1, little endian */
#define SDDC_ALIAS 0U
#define SDDC_XOR_LZ4KD 1U
#define SDDC_XOR_RUNS 2U

static u32 check(const u8 *p, unsigned int n)
{
#ifdef __KERNEL__
	return crc32_le(~0U, p, n) ^ ~0U;
#else
	u32 crc = ~0U;
	unsigned int i, b;
	for (i = 0; i < n; i++) {
		crc ^= p[i];
		for (b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
	}
	return crc ^ ~0U;
#endif
}

static u32 get32(const u8 *p)
{
	return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static void put32(u8 *p, u32 v)
{
	p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

/* Each run is a 16-bit start, 16-bit length, then non-zero XOR bytes.
 * Strict ordering rejects overlaps, and no terminator is needed.
 */
static unsigned int runs_encode(const u8 *x, u8 *out, unsigned int cap)
{
	unsigned int pos = 0, used = 0;
	while (pos < SDDC_PAGE_SIZE) {
		unsigned int start, n;
		if (!x[pos]) { pos++; continue; }
		start = pos;
		while (pos < SDDC_PAGE_SIZE && x[pos])
			pos++;
		n = pos - start;
		if (cap - used < 4 || cap - used - 4 < n)
			return 0;
		out[used] = start; out[used+1] = start >> 8;
		out[used+2] = n; out[used+3] = n >> 8;
		memcpy(out + used + 4, x + start, n);
		used += 4 + n;
	}
	return used;
}

static int runs_apply(const u8 *in, unsigned int n, u8 *x)
{
	unsigned int pos = 0, end = 0;
	while (pos < n) {
		unsigned int start, size, i;
		if (n - pos < 4)
			return -EINVAL;
		start = in[pos] | (unsigned int)in[pos+1] << 8;
		size = in[pos+2] | (unsigned int)in[pos+3] << 8;
		pos += 4;
		if (!size || start < end || start >= SDDC_PAGE_SIZE ||
		    size > SDDC_PAGE_SIZE - start || size > n - pos)
			return -EINVAL;
		for (i = 0; i < size; i++) {
			if (!in[pos + i])
				return -EINVAL;
			x[start + i] ^= in[pos + i];
		}
		end = start + size;
		pos += size;
	}
	return 0;
}

int charon_sddc_encode(const u8 *base, const u8 *page,
		       const struct sddc_codec *codec, u8 *scratch,
		       u8 *frame, unsigned int cap, unsigned int *used)
{
	unsigned int i, n, kind, avail;
	if (!base || !page || !scratch || !frame || !used || cap < SDDC_HEADER_SIZE)
		return -EINVAL;
	*used = 0;
	avail = cap - SDDC_HEADER_SIZE;
	if (avail > SDDC_PAGE_SIZE)
		avail = SDDC_PAGE_SIZE;
	if (!memcmp(base, page, SDDC_PAGE_SIZE)) {
		kind = SDDC_ALIAS; n = 0;
	} else {
		for (i = 0; i < SDDC_PAGE_SIZE; i++)
			scratch[i] = base[i] ^ page[i];
		/* First try a bounded sparse representation; otherwise use
		 * the actual codec callback on a full XOR page. No expansion.
		 */
		n = runs_encode(scratch, frame + SDDC_HEADER_SIZE, avail);
		kind = SDDC_XOR_RUNS;
		/* Avoid codec work for tiny sparse deltas; for larger ones,
		 * test the codec with a strictly smaller budget. A failed
		 * attempt may overwrite the sparse bytes, so regenerate.
		 */
		if (codec && codec->compress && (!n || n >= 128)) {
			unsigned int limit = n ? n - 1 : avail;
			unsigned int trial_len = limit;

			if (!codec->compress(codec->ctx, scratch,
					     frame + SDDC_HEADER_SIZE, &trial_len) &&
			    trial_len && trial_len <= limit) {
				n = trial_len;
				kind = SDDC_XOR_LZ4KD;
			} else if (n) {
				n = runs_encode(scratch, frame + SDDC_HEADER_SIZE, avail);
			}
		}
		if (!n || n > avail || n + SDDC_HEADER_SIZE >= SDDC_PAGE_SIZE)
			return -ENOSPC;
	}
	put32(frame, SDDC_MAGIC);
	put32(frame + 4, kind);
	put32(frame + 8, n);
	put32(frame + 12, check(base, SDDC_PAGE_SIZE));
	put32(frame + 16, check(page, SDDC_PAGE_SIZE));
	*used = n + SDDC_HEADER_SIZE;
	return 0;
}

int charon_sddc_decode(const u8 *base, const struct sddc_codec *codec,
		       const u8 *frame, unsigned int len, u8 *scratch, u8 *page)
{
	unsigned int kind, n, i;
	int ret;
	if (!base || !frame || !scratch || !page || len < SDDC_HEADER_SIZE ||
	    len > SDDC_MAX_FRAME || get32(frame) != SDDC_MAGIC)
		return -EINVAL;
	kind = get32(frame + 4); n = get32(frame + 8);
	if (n != len - SDDC_HEADER_SIZE || check(base, SDDC_PAGE_SIZE) != get32(frame + 12))
		return -EIO;
	switch (kind) {
	case SDDC_ALIAS:
		if (n)
			return -EINVAL;
		memcpy(scratch, base, SDDC_PAGE_SIZE);
		break;
	case SDDC_XOR_RUNS:
		if (!n)
			return -EINVAL;
		memcpy(scratch, base, SDDC_PAGE_SIZE);
		ret = runs_apply(frame + SDDC_HEADER_SIZE, n, scratch);
		if (ret)
			return ret;
		break;
	case SDDC_XOR_LZ4KD:
		if (!n || !codec || !codec->decompress)
			return -EINVAL;
		ret = codec->decompress(codec->ctx, frame + SDDC_HEADER_SIZE, n, scratch);
		if (ret)
			return ret;
		for (i = 0; i < SDDC_PAGE_SIZE; i++)
			scratch[i] ^= base[i];
		break;
	default:
		return -EINVAL;
	}
	/* Never publish a partial or unchecked page. */
	if (check(scratch, SDDC_PAGE_SIZE) != get32(frame + 16))
		return -EIO;
	memcpy(page, scratch, SDDC_PAGE_SIZE);
	return 0;
}

/*
 * The caller owns a disposable decompressed base buffer. It may change
 * on error; the destination must remain unmodified until CRC validation.
 */
int charon_sddc_decode_sparse(const u8 *frame, unsigned int len,
			     u8 *base_work, u8 *page)
{
	unsigned int n;
	int ret;

	if (!frame || !base_work || !page || base_work == page ||
	    len < SDDC_HEADER_SIZE || len > SDDC_MAX_FRAME ||
	    get32(frame) != SDDC_MAGIC)
		return -EINVAL;
	if (get32(frame + 4) != SDDC_XOR_RUNS)
		return -EOPNOTSUPP;
	n = get32(frame + 8);
	if (!n || n != len - SDDC_HEADER_SIZE ||
	    check(base_work, SDDC_PAGE_SIZE) != get32(frame + 12))
		return -EIO;
	ret = runs_apply(frame + SDDC_HEADER_SIZE, n, base_work);
	if (ret)
		return ret;
	if (check(base_work, SDDC_PAGE_SIZE) != get32(frame + 16))
		return -EIO;
	memcpy(page, base_work, SDDC_PAGE_SIZE);
	return 0;
}
