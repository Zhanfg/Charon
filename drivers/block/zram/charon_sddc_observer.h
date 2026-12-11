/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CHARON_SDDC_OBSERVER_H
#define CHARON_SDDC_OBSERVER_H
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#define CHARON_OBSERVE_DEPTH 128U
#define CHARON_OBSERVE_BUDGET 16U

/* Scalar identity only: no unpinned page, handle or memcg pointer.
 * Owner is responsible for allocating non-reused isolation domains.
 */
struct charon_observe_job {
	u64 domain, generation;
	u32 slot;
};

struct charon_observer {
	spinlock_t lock;
	struct work_struct work;
	struct workqueue_struct *wq;
	void *owner;
	int (*observe)(void *, const struct charon_observe_job *);
	struct charon_observe_job jobs[CHARON_OBSERVE_DEPTH];
	unsigned int head, count;
	bool stopped;
	u64 accepted, duplicate, full, completed, stale, failed;
};

/* Observe callback must snapshot under the owner's slot lock, pin objects,
 * release the lock before processing and validate generation again before
 * commit. A return of -ESTALE is expected on slot reuse. No retry loop.
 */
int charon_observer_init(struct charon_observer *o, void *owner,
			 int (*observe)(void *, const struct charon_observe_job *));
int charon_observer_submit(struct charon_observer *o,
			    const struct charon_observe_job *job);
/* Sleepable. Owner quiesces submitters before stop and storage release.
 * Do not call from observe callback or while holding owner locks.
 */
void charon_observer_stop(struct charon_observer *o);
#endif
