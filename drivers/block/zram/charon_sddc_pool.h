/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CHARON_SDDC_POOL_H
#define CHARON_SDDC_POOL_H
#include <linux/list.h>
#include <linux/refcount.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include "charon_sddc_signature.h"

#define CHARON_SDDC_POOL_MAX 64U
#define CHARON_SDDC_CANDIDATES 4U

/* Only independently compressed, immutable full-page bases are admitted. */
struct charon_sddc_base;
struct charon_sddc_pool {
	spinlock_t lock;
	struct list_head bases;
	size_t bytes, limit;
	unsigned int count;
	u64 next_generation;
	bool closed;
};

struct charon_sddc_slot_ref {
	u64 generation;
	struct charon_sddc_base *base;
};

void charon_sddc_pool_init(struct charon_sddc_pool *pool, size_t limit);
int charon_sddc_pool_insert(struct charon_sddc_pool *pool, u64 domain,
			    u32 tag, u32 crc, const u8 *payload,
			    unsigned int len, struct charon_sddc_base **out);
int charon_sddc_pool_insert_signed(struct charon_sddc_pool *pool, u64 domain,
			    u32 tag, u32 crc, const u8 *payload,
			    unsigned int len, const struct charon_sddc_signature *sig,
			    struct charon_sddc_base **out);
unsigned int charon_sddc_pool_ranked(struct charon_sddc_pool *pool,
				    u64 domain, u32 tag,
				    const struct charon_sddc_signature *sig,
				    struct charon_sddc_base **out,
				    unsigned int max);
unsigned int charon_sddc_pool_candidates(struct charon_sddc_pool *pool,
					u64 domain, u32 tag,
					struct charon_sddc_base **out,
					unsigned int max);
unsigned int charon_sddc_pool_trim(struct charon_sddc_pool *pool);
int charon_sddc_pool_close(struct charon_sddc_pool *pool);
void charon_sddc_base_get(struct charon_sddc_base *base);
void charon_sddc_base_put(struct charon_sddc_base *base);
const u8 *charon_sddc_base_payload(const struct charon_sddc_base *base,
				  unsigned int *len, u32 *crc, u64 *generation);
/* Slot owner holds the slot lock. new_base must be pinned by the caller.
 * Returns old owned reference for release outside that lock.
 * A stale expected generation must not mutate any state.
 */
int charon_sddc_slot_replace(struct charon_sddc_slot_ref *slot,
			     u64 expected, u64 domain,
			     struct charon_sddc_base *new_base,
			     struct charon_sddc_base **old);
bool charon_sddc_base_matches(const struct charon_sddc_base *base, u64 domain, u64 generation);
#endif
