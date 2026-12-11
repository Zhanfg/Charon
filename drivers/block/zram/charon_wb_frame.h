/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CHARON_WB_FRAME_H
#define CHARON_WB_FRAME_H

#include <asm/unaligned.h>
#include <linux/crc32.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/types.h>

/* Transient disposable writeback format, not a disk ABI. */
#define CHARON_WB_MAGIC 0x3143575aU
#define CHARON_WB_HEADER 16U

static inline bool charon_wb_frame_fits(size_t block, u16 length)
{
	return block > CHARON_WB_HEADER && length &&
		length <= block - CHARON_WB_HEADER;
}

/* Caller has copied exactly length compressed bytes at HEADER already. */
static inline void charon_wb_frame_finish(u8 *block, size_t capacity, u32 index,
					 u16 length, u8 priority)
{
	put_unaligned_le32(CHARON_WB_MAGIC, block);
	put_unaligned_le32(index, block + 4);
	put_unaligned_le16(length, block + 8);
	block[10] = priority;
	block[11] = 0;
	put_unaligned_le32(crc32_le(0, block + CHARON_WB_HEADER, length),
			   block + 12);
	memset(block + CHARON_WB_HEADER + length, 0,
	       capacity - CHARON_WB_HEADER - length);
}

static inline int charon_wb_frame_verify(const u8 *block, size_t capacity,
					u32 index, u16 length, u8 priority)
{
	if (!charon_wb_frame_fits(capacity, length) ||
	    get_unaligned_le32(block) != CHARON_WB_MAGIC ||
	    get_unaligned_le32(block + 4) != index ||
	    get_unaligned_le16(block + 8) != length ||
	    block[10] != priority || block[11] ||
	    get_unaligned_le32(block + 12) !=
			crc32_le(0, block + CHARON_WB_HEADER, length))
		return -EILSEQ;
	return 0;
}

#endif
