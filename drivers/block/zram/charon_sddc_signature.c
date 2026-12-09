// SPDX-License-Identifier: GPL-2.0-only
/* Positional block fingerprints: search hint only, never alias identity. */
#include "charon_sddc_signature.h"

void charon_sddc_signature(const u8 *page, struct charon_sddc_signature *sig)
{
	unsigned int block, i;
	const unsigned int size = SDDC_PAGE_SIZE / CHARON_SIG_BLOCKS;

	for (block = 0; block < CHARON_SIG_BLOCKS; block++) {
		u32 h = 2166136261U;
		for (i = 0; i < size; i++)
			h = (h ^ page[block * size + i]) * 16777619U;
		sig->blocks[block] = h;
	}
}

unsigned int charon_sddc_similarity(const struct charon_sddc_signature *a,
				    const struct charon_sddc_signature *b)
{
	unsigned int i, equal = 0;
	for (i = 0; i < CHARON_SIG_BLOCKS; i++)
		equal += a->blocks[i] == b->blocks[i];
	return equal;
}
