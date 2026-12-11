/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CHARON_SDDC_RECORD_H
#define CHARON_SDDC_RECORD_H
#include <linux/atomic.h>
#include <linux/types.h>
#include "charon_sddc_pool.h"

struct crypto_comp;
struct charon_sddc_record;
struct charon_sddc_budget {
	atomic_long_t bytes;
	unsigned long limit;
};

/* The containing ZRAM owner supplies the slot lock. A slot starts at
 * generation 1, advances on every invalidation/publication, never wraps.
 */
struct charon_sddc_slot {
	u64 generation, domain;
	struct charon_sddc_record *record;
};

int charon_sddc_budget_init(struct charon_sddc_budget *budget, unsigned long limit);
int charon_sddc_record_new(struct charon_sddc_budget *budget,
			  struct charon_sddc_base *base, u64 base_generation,
			  u64 domain, u64 source_generation,
			  const u8 *frame, unsigned int len,
			  struct charon_sddc_record **out);
void charon_sddc_record_get(struct charon_sddc_record *record);
void charon_sddc_record_put(struct charon_sddc_record *record);
int charon_sddc_record_read(struct charon_sddc_record *record,
			  struct crypto_comp *tfm, u8 *raw, u8 *scratch, u8 *page);
#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
/* NULL scratch selects the one-page, sparse-only decoder. */
int charon_sddc_record_read_generic(struct charon_sddc_record *record,
				    u8 *raw, u8 *scratch, u8 *page);
#endif
/* Caller holds slot lock. Return an owned snapshot or NULL. */
struct charon_sddc_record *charon_sddc_slot_snapshot(struct charon_sddc_slot *slot);
/* New record remains caller-owned. The slot gains a separate ref only
 * on success. Release *old outside the slot lock. budget must outlive
 * every slot and reader; reset is allowed only after all refs drain.
 */
int charon_sddc_slot_publish(struct charon_sddc_slot *slot,
			    struct charon_sddc_record *new_record,
			    struct charon_sddc_record **old);
int charon_sddc_slot_invalidate(struct charon_sddc_slot *slot, u64 domain,
			       struct charon_sddc_record **old);
#endif
