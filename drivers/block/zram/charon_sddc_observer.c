// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "charon_sddc_observer.h"

static bool same_job(const struct charon_observe_job *a,
		     const struct charon_observe_job *b)
{
	return a->slot == b->slot && a->generation == b->generation &&
	       a->domain == b->domain;
}

static void observe_work(struct work_struct *work)
{
	struct charon_observer *o = container_of(work, struct charon_observer, work);
	struct charon_observe_job job;
	unsigned long flags;
	unsigned int i;
	int ret;

	for (i = 0; i < CHARON_OBSERVE_BUDGET; i++) {
		spin_lock_irqsave(&o->lock, flags);
		if (o->stopped || !o->count) {
			spin_unlock_irqrestore(&o->lock, flags);
			return;
		}
		job = o->jobs[o->head];
		o->head = (o->head + 1) % CHARON_OBSERVE_DEPTH;
		o->count--;
		spin_unlock_irqrestore(&o->lock, flags);

		ret = o->observe(o->owner, &job);
		spin_lock_irqsave(&o->lock, flags);
		if (!ret)
			o->completed++;
		else if (ret == -ESTALE)
			o->stale++;
		else
			o->failed++;
		spin_unlock_irqrestore(&o->lock, flags);
	}

	/* Yield to the scheduler after a bounded batch. Queue while holding
	 * the same lock used by stop so no producer races with destruction.
	 */
	spin_lock_irqsave(&o->lock, flags);
	if (!o->stopped && o->count)
		queue_work(o->wq, &o->work);
	spin_unlock_irqrestore(&o->lock, flags);
}

int charon_observer_init(struct charon_observer *o, void *owner,
			 int (*observe)(void *, const struct charon_observe_job *))
{
	if (!o || !observe)
		return -EINVAL;
	memset(o, 0, sizeof(*o));
	spin_lock_init(&o->lock);
	INIT_WORK(&o->work, observe_work);
	o->owner = owner;
	o->observe = observe;
	/* Background optimization is optional, not required for reclaim
	 * progress. No WQ_MEM_RECLAIM rescuer or foreground blocking.
	 */
	o->wq = alloc_ordered_workqueue("charon_sddc", WQ_FREEZABLE);
	if (!o->wq) {
		o->stopped = true;
		return -ENOMEM;
	}
	return 0;
}

int charon_observer_submit(struct charon_observer *o,
			    const struct charon_observe_job *job)
{
	unsigned long flags;
	unsigned int i, idx;
	int ret = 0;

	if (!job || !job->generation)
		return -EINVAL;
	spin_lock_irqsave(&o->lock, flags);
	if (o->stopped) {
		ret = -ESHUTDOWN;
		goto out;
	}
	/* A small fixed ring bounds the cost, even for malicious pressure.
	 * Coalesce only identical queued identities, not different generations.
	 */
	for (i = 0; i < o->count; i++) {
		idx = (o->head + i) % CHARON_OBSERVE_DEPTH;
		if (same_job(&o->jobs[idx], job)) {
			o->duplicate++;
			ret = -EALREADY;
			goto out;
		}
	}
	if (o->count == CHARON_OBSERVE_DEPTH) {
		o->full++;
		ret = -ENOSPC;
		goto out;
	}
	idx = (o->head + o->count) % CHARON_OBSERVE_DEPTH;
	o->jobs[idx] = *job;
	o->count++;
	o->accepted++;
	queue_work(o->wq, &o->work);
out:
	spin_unlock_irqrestore(&o->lock, flags);
	return ret;
}

void charon_observer_stop(struct charon_observer *o)
{
	unsigned long flags;

	spin_lock_irqsave(&o->lock, flags);
	o->stopped = true;
	o->count = 0;
	spin_unlock_irqrestore(&o->lock, flags);
	if (!o->wq)
		return;
	cancel_work_sync(&o->work);
	destroy_workqueue(o->wq);
	o->wq = NULL;
}
