/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CHARON_WB_PACK_H
#define CHARON_WB_PACK_H

#include <asm/unaligned.h>
#include <linux/crc32.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/types.h>

/* Experimental transient format. Do not write it to backing yet. */
#define CHARON_PACK_BLOCK 4096U
#define CHARON_PACK_MAGIC 0x3150575aU /* ZWP1 */
#define CHARON_PACK_HEADER 8U
#define CHARON_PACK_ENTRY 12U
#define CHARON_PACK_LIMIT 8U
#define CHARON_PACK_CRC (CHARON_PACK_BLOCK - sizeof(u32))

struct charon_pack_item {
	const u8 *data;
	u32 index;
	u16 size;
	u8 priority;
};

static inline bool charon_pack_count_valid(unsigned int count)
{
	return count >= 2 && count <= CHARON_PACK_LIMIT;
}

/*
 * Inputs are immutable snapshots disjoint from the private destination.
 * Validate the entire layout before touching the destination.
 */
static inline int charon_pack_encode(u8 *block, size_t capacity,
				    const struct charon_pack_item *items,
				    unsigned int count, u8 priorities)
{
	size_t payload;
	unsigned int i, j;

	if (capacity != CHARON_PACK_BLOCK || !charon_pack_count_valid(count))
		return -EINVAL;
	payload = CHARON_PACK_HEADER + count * CHARON_PACK_ENTRY;
	for (i = 0; i < count; i++) {
		const struct charon_pack_item *p = &items[i];

		if (!p->data || !p->size || p->priority >= priorities)
			return -EINVAL;
		if (p->size > CHARON_PACK_CRC - payload)
			return -ENOSPC;
		for (j = 0; j < i; j++)
			if (items[j].index == p->index)
				return -EINVAL;
		payload += p->size;
	}

	memset(block, 0, capacity);
	put_unaligned_le32(CHARON_PACK_MAGIC, block);
	block[4] = count;
	payload = CHARON_PACK_HEADER + count * CHARON_PACK_ENTRY;
	for (i = 0; i < count; i++) {
		const struct charon_pack_item *p = &items[i];
		u8 *entry = block + CHARON_PACK_HEADER + i * CHARON_PACK_ENTRY;

		put_unaligned_le32(p->index, entry);
		put_unaligned_le16(payload, entry + 4);
		put_unaligned_le16(p->size, entry + 6);
		entry[8] = p->priority;
		memcpy(block + payload, p->data, p->size);
		payload += p->size;
	}
	put_unaligned_le32(crc32_le(0, block, CHARON_PACK_CRC), block + CHARON_PACK_CRC);
	return 0;
}

/*
 * Verify the full immutable block before exposing a payload pointer.
 * The caller must retain backing/block ownership for the pointer lifetime.
 */
static inline int charon_pack_lookup(const u8 *block, size_t capacity,
				    u32 index, u16 size, u8 priority,
				    u8 priorities, const u8 **data)
{
	size_t position;
	unsigned int count, i, j;
	const u8 *found = NULL;

	*data = NULL;
	if (capacity != CHARON_PACK_BLOCK ||
	    get_unaligned_le32(block) != CHARON_PACK_MAGIC ||
	    !charon_pack_count_valid(block[4]) || block[5] || block[6] || block[7] ||
	    crc32_le(0, block, CHARON_PACK_CRC) != get_unaligned_le32(block + CHARON_PACK_CRC))
		return -EILSEQ;
	count = block[4];
	position = CHARON_PACK_HEADER + count * CHARON_PACK_ENTRY;
	for (i = 0; i < count; i++) {
		const u8 *entry = block + CHARON_PACK_HEADER + i * CHARON_PACK_ENTRY;
		u32 id = get_unaligned_le32(entry);
		u16 offset = get_unaligned_le16(entry + 4);
		u16 length = get_unaligned_le16(entry + 6);

		if (offset != position || !length || length > CHARON_PACK_CRC - position ||
		    entry[8] >= priorities || entry[9] || entry[10] || entry[11])
			return -EILSEQ;
		for (j = 0; j < i; j++)
			if (id == get_unaligned_le32(block + CHARON_PACK_HEADER +
						    j * CHARON_PACK_ENTRY))
				return -EILSEQ;
		if (id == index && length == size && entry[8] == priority)
			found = block + offset;
		position += length;
	}
	if (!found || memchr_inv(block + position, 0, CHARON_PACK_CRC - position))
		return -EILSEQ;
	*data = found;
	return 0;
}

#endif
