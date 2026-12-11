/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CHARON_SDDC_SIGNATURE_H
#define CHARON_SDDC_SIGNATURE_H
#include "charon_sddc_delta.h"
#define CHARON_SIG_BLOCKS 16U
struct charon_sddc_signature { u32 blocks[CHARON_SIG_BLOCKS]; };
void charon_sddc_signature(const u8 *page, struct charon_sddc_signature *sig);
unsigned int charon_sddc_similarity(const struct charon_sddc_signature *a,
				    const struct charon_sddc_signature *b);
#endif
