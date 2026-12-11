/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_CHARON_SWAP_OWNER_H
#define _LINUX_CHARON_SWAP_OWNER_H

#include <linux/types.h>

struct bio;
struct block_device;
struct cgroup_subsys_state;
struct folio;
struct page;
struct task_struct;

/* Short-lived synchronous accounting probe, never a slot/app identity. */
struct charon_swap_owner {
	struct bio *bio;
	struct block_device *bdev;
	struct page *page;
	struct cgroup_subsys_state *css;
	struct task_struct *submitter;
	sector_t sector;
};

#ifdef CONFIG_ZRAM_CHARON_SWAP_OWNER
void charon_swap_owner_begin(struct charon_swap_owner *scope, struct bio *bio,
			     struct folio *folio);
void charon_swap_owner_end(struct charon_swap_owner *scope);
#else
static inline void charon_swap_owner_begin(struct charon_swap_owner *scope,
					  struct bio *bio, struct folio *folio)
{
}

static inline void charon_swap_owner_end(struct charon_swap_owner *scope)
{
}
#endif

#endif
