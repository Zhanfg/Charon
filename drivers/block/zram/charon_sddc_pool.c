// SPDX-License-Identifier: GPL-2.0-only
/* Bounded immutable base cache for experimental Charon SDDC. */
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "charon_sddc_delta.h"
#include "charon_sddc_pool.h"

struct charon_sddc_base {
	struct list_head link;
	refcount_t refs;
	u64 domain, generation;
	u32 tag, crc;
	bool has_signature;
	struct charon_sddc_signature signature;
	unsigned int len;
	size_t charge;
	u8 payload[];
};

void charon_sddc_base_get(struct charon_sddc_base *base)
{
	if (base)
		refcount_inc(&base->refs);
}

void charon_sddc_base_put(struct charon_sddc_base *base)
{
	if (base && refcount_dec_and_test(&base->refs))
		kfree(base);
}

void charon_sddc_pool_init(struct charon_sddc_pool *pool, size_t limit)
{
	spin_lock_init(&pool->lock);
	INIT_LIST_HEAD(&pool->bases);
	pool->bytes = 0;
	pool->count = 0;
	pool->limit = limit;
	pool->next_generation = 1;
	pool->closed = false;
}

/* Allocation outside all slot/stream locks; caller must be sleepable.
 * Caller validates that payload decodes exactly to the original full page.
 * Pool retains one reference and returns a separate caller reference.
 */
int charon_sddc_pool_insert_signed(struct charon_sddc_pool *pool, u64 domain,
			    u32 tag, u32 crc, const u8 *payload,
			    unsigned int len, const struct charon_sddc_signature *sig,
			    struct charon_sddc_base **out)
{
	struct charon_sddc_base *base;
	unsigned long flags;
	int ret = 0;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!payload || !len || len >= SDDC_PAGE_SIZE)
		return -EINVAL;
	base = kmalloc(struct_size(base, payload, len), GFP_NOIO | __GFP_NOWARN);
	if (!base)
		return -ENOMEM;
	INIT_LIST_HEAD(&base->link);
	refcount_set(&base->refs, 1);
	base->domain = domain;
	base->tag = tag;
	base->crc = crc;
	base->has_signature = !!sig;
	if (sig)
		base->signature = *sig;
	base->len = len;
	base->charge = ksize(base);
	memcpy(base->payload, payload, len);

	spin_lock_irqsave(&pool->lock, flags);
	if (pool->closed)
		ret = -ESHUTDOWN;
	else if (pool->next_generation == U64_MAX)
		ret = -EOVERFLOW;
	else if (pool->count >= CHARON_SDDC_POOL_MAX ||
		 base->charge > pool->limit - pool->bytes)
		ret = -ENOSPC;
	else {
		base->generation = pool->next_generation++;
		list_add(&base->link, &pool->bases);
		pool->bytes += base->charge;
		pool->count++;
		charon_sddc_base_get(base);
		*out = base;
	}
	spin_unlock_irqrestore(&pool->lock, flags);
	if (ret)
		charon_sddc_base_put(base);
	return ret;
}

int charon_sddc_pool_insert(struct charon_sddc_pool *pool, u64 domain,
			    u32 tag, u32 crc, const u8 *payload,
			    unsigned int len, struct charon_sddc_base **out)
{
	return charon_sddc_pool_insert_signed(pool, domain, tag, crc, payload,
					      len, NULL, out);
}

/* Tag is only a similarity hint, never an identity proof. The returned
 * references keep bytes alive after the pool lock is released.
 */
unsigned int charon_sddc_pool_candidates(struct charon_sddc_pool *pool,
					u64 domain, u32 tag,
					struct charon_sddc_base **out,
					unsigned int max)
{
	struct charon_sddc_base *base;
	unsigned long flags;
	unsigned int n = 0;

	if (!out || !max)
		return 0;
	max = min(max, CHARON_SDDC_CANDIDATES);
	spin_lock_irqsave(&pool->lock, flags);
	if (!pool->closed)
		list_for_each_entry(base, &pool->bases, link) {
			if (base->domain != domain || base->tag != tag)
				continue;
			charon_sddc_base_get(base);
			out[n++] = base;
			if (n == max)
				break;
		}
	spin_unlock_irqrestore(&pool->lock, flags);
	return n;
}

/* Only pool-owned bases can be trimmed; pinned bases remain charged.
 * A reader cannot obtain a new reference to a pool-only object except
 * through candidates(), which holds the same lock.
 */
unsigned int charon_sddc_pool_trim(struct charon_sddc_pool *pool)
{
	struct charon_sddc_base *base, *tmp;
	unsigned long flags;
	unsigned int n = 0;
	LIST_HEAD(dead);

	spin_lock_irqsave(&pool->lock, flags);
	list_for_each_entry_safe(base, tmp, &pool->bases, link) {
		if (refcount_read(&base->refs) != 1)
			continue;
		list_move(&base->link, &dead);
		pool->bytes -= base->charge;
		pool->count--;
		n++;
	}
	spin_unlock_irqrestore(&pool->lock, flags);
	list_for_each_entry_safe(base, tmp, &dead, link) {
		list_del(&base->link);
		charon_sddc_base_put(base);
	}
	return n;
}

/* Owner must quiesce insert/lookup producers before releasing pool storage.
 * Closing prevents new admissions; return EBUSY until all pins are released.
 */
int charon_sddc_pool_close(struct charon_sddc_pool *pool)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&pool->lock, flags);
	pool->closed = true;
	spin_unlock_irqrestore(&pool->lock, flags);
	charon_sddc_pool_trim(pool);
	spin_lock_irqsave(&pool->lock, flags);
	ret = pool->count ? -EBUSY : 0;
	spin_unlock_irqrestore(&pool->lock, flags);
	return ret;
}

const u8 *charon_sddc_base_payload(const struct charon_sddc_base *base,
				  unsigned int *len, u32 *crc, u64 *generation)
{
	/* Caller holds a pin for the duration of the returned pointer use. */
	*len = base->len;
	*crc = base->crc;
	*generation = base->generation;
	return base->payload;
}

int charon_sddc_slot_replace(struct charon_sddc_slot_ref *slot,
			     u64 expected, u64 domain,
			     struct charon_sddc_base *new_base,
			     struct charon_sddc_base **old)
{
	if (!old)
		return -EINVAL;
	*old = NULL;
	if (slot->generation != expected)
		return -ESTALE;
	if (expected == U64_MAX)
		return -EOVERFLOW;
	if (new_base && new_base->domain != domain)
		return -EXDEV;
	charon_sddc_base_get(new_base);
	*old = slot->base;
	slot->base = new_base;
	slot->generation++;
	return 0;
}

/* Rank by matching positional blocks, tie-break by existing tag and recency.
 * Fixed bounds: 64 cached objects, 16 blocks each, at most four pins.
 * Nonmatching or unverified bases cannot enter ranked candidates.
 */
unsigned int charon_sddc_pool_ranked(struct charon_sddc_pool *pool,
				    u64 domain, u32 tag,
				    const struct charon_sddc_signature *sig,
				    struct charon_sddc_base **out,
				    unsigned int max)
{
	struct charon_sddc_base *base;
	unsigned int scores[CHARON_SDDC_CANDIDATES];
	unsigned int n = 0, i, j, score;
	unsigned long flags;

	if (!sig || !out || !max)
		return 0;
	max = min(max, CHARON_SDDC_CANDIDATES);
	spin_lock_irqsave(&pool->lock, flags);
	if (!pool->closed)
		list_for_each_entry(base, &pool->bases, link) {
			if (base->domain != domain || !base->has_signature)
				continue;
			score = charon_sddc_similarity(sig, &base->signature);
			/* Initial experimental threshold, not an identity test. */
			if (score < 8)
				continue;
			score = score * 2 + (base->tag == tag);
			for (i = 0; i < n && scores[i] >= score; i++)
				;
			if (i >= max)
				continue;
			if (n < max)
				n++;
			for (j = n - 1; j > i; j--) {
				out[j] = out[j - 1];
				scores[j] = scores[j - 1];
			}
			out[i] = base;
			scores[i] = score;
		}
	/* No candidate pin exists until the final ranking is known.
	 * The pool lock keeps all cache-owned objects alive meanwhile.
	 */
	for (i = 0; i < n; i++)
		charon_sddc_base_get(out[i]);
	spin_unlock_irqrestore(&pool->lock, flags);
	return n;
}

bool charon_sddc_base_matches(const struct charon_sddc_base *base, u64 domain, u64 generation)
{
	return base && base->domain == domain && base->generation == generation;
}
