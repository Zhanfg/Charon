// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "charon_sddc_delta.h"
#include "charon_sddc_lz4kd.h"
#include "charon_sddc_record.h"

struct charon_sddc_record {
	refcount_t refs;
	struct charon_sddc_budget *budget;
	struct charon_sddc_base *base;
	u64 base_generation, domain, source_generation;
	unsigned long charge;
	unsigned int len;
	u8 frame[];
};

int charon_sddc_budget_init(struct charon_sddc_budget *budget, unsigned long limit)
{
	if (!budget || limit > LONG_MAX)
		return -EINVAL;
	atomic_long_set(&budget->bytes, 0);
	budget->limit = limit;
	return 0;
}

static bool reserve(struct charon_sddc_budget *budget, unsigned long charge)
{
	long old = atomic_long_read(&budget->bytes);

	for (;;) {
		if (old < 0 || (unsigned long)old > budget->limit ||
		    charge > budget->limit - (unsigned long)old)
			return false;
		if (atomic_long_try_cmpxchg(&budget->bytes, &old, old + charge))
			return true;
	}
}

/* Caller has already verified the reconstructed page against the source.
 * Allocation happens outside slot and stream locks. Charge the actual
 * slab allocation, not just frame bytes; the base pool is charged separately.
 */
int charon_sddc_record_new(struct charon_sddc_budget *budget,
			  struct charon_sddc_base *base, u64 base_generation,
			  u64 domain, u64 source_generation,
			  const u8 *frame, unsigned int len,
			  struct charon_sddc_record **out)
{
	struct charon_sddc_record *record;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!budget || !base || !frame || !source_generation ||
	    source_generation == U64_MAX ||
	    len < SDDC_HEADER_SIZE || len >= SDDC_PAGE_SIZE)
		return -EINVAL;
	if (!charon_sddc_base_matches(base, domain, base_generation))
		return -ESTALE;

	record = kmalloc(struct_size(record, frame, len), GFP_NOIO | __GFP_NOWARN);
	if (!record)
		return -ENOMEM;
	record->charge = ksize(record);
	if (!reserve(budget, record->charge)) {
		kfree(record);
		return -ENOSPC;
	}
	refcount_set(&record->refs, 1);
	record->budget = budget;
	record->base = base;
	charon_sddc_base_get(base);
	record->base_generation = base_generation;
	record->domain = domain;
	record->source_generation = source_generation;
	record->len = len;
	memcpy(record->frame, frame, len);
	*out = record;
	return 0;
}

void charon_sddc_record_get(struct charon_sddc_record *record)
{
	if (record)
		refcount_inc(&record->refs);
}

void charon_sddc_record_put(struct charon_sddc_record *record)
{
	if (record && refcount_dec_and_test(&record->refs)) {
		charon_sddc_base_put(record->base);
		atomic_long_sub(record->charge, &record->budget->bytes);
		kfree(record);
	}
}

int charon_sddc_record_read(struct charon_sddc_record *record,
			  struct crypto_comp *tfm, u8 *raw, u8 *scratch, u8 *page)
{
	if (!record)
		return -EINVAL;
	return charon_sddc_lz4kd_read_base(tfm, record->base,
			record->base_generation, record->frame, record->len,
			raw, scratch, page);
}

#ifdef CONFIG_ZRAM_CHARON_SDDC_DELTA_FIXTURE
int charon_sddc_record_read_generic(struct charon_sddc_record *record,
				    u8 *raw, u8 *scratch, u8 *page)
{
	if (!record)
		return -EINVAL;
	return charon_sddc_lz4kd_read_base_generic(record->base,
			record->base_generation, record->frame, record->len,
			raw, scratch, page);
}
#endif

struct charon_sddc_record *charon_sddc_slot_snapshot(struct charon_sddc_slot *slot)
{
	charon_sddc_record_get(slot->record);
	return slot->record;
}

int charon_sddc_slot_publish(struct charon_sddc_slot *slot,
			    struct charon_sddc_record *new_record,
			    struct charon_sddc_record **old)
{
	if (!slot || !old || !new_record)
		return -EINVAL;
	*old = NULL;
	if (slot->generation != new_record->source_generation)
		return -ESTALE;
	if (slot->domain != new_record->domain)
		return -EXDEV;
	if (slot->generation == U64_MAX)
		return -EOVERFLOW;
	charon_sddc_record_get(new_record);
	*old = slot->record;
	slot->record = new_record;
	slot->generation++;
	return 0;
}

int charon_sddc_slot_invalidate(struct charon_sddc_slot *slot, u64 domain,
			       struct charon_sddc_record **old)
{
	if (!slot || !old)
		return -EINVAL;
	*old = slot->record;
	slot->record = NULL;
	slot->domain = domain;
	/* Clear even on exhaustion. No future publication is possible at
	 * U64_MAX; never let generation wrap resurrect a stale transaction.
	 */
	if (slot->generation == U64_MAX)
		return -EOVERFLOW;
	slot->generation++;
	return 0;
}
