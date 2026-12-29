/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_DEFERRED_H
#define _LINUX_BLOOD_DEFERRED_H

#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

struct bk_record_input {
	u32 value;
};

/* One shot, zero-initialized stable storage through close and producer
 * shutdown. All callers are sleepable.
 * One teardown owner; the independent producer must still resolve an
 * admitted request during close. The deadline bounds producer failure.
 */
struct bk_deferred {
	struct delayed_work work;
	struct mutex lock;
	struct completion admitted, ready, finished, disabled;
	struct bk_record_input *pending;
	bool accepted, held, supplied, stopping, closed;
	u32 operand, result;
	int status;
	unsigned int releases, publications;
};

static inline void bk_deferred_init(struct bk_deferred *d, work_func_t worker)
{
	mutex_init(&d->lock);
	init_completion(&d->admitted);
	init_completion(&d->ready);
	init_completion(&d->finished);
	init_completion(&d->disabled);
	INIT_DELAYED_WORK(&d->work, worker);
}

/* Move a unique kmalloc record only on successful queueing. */
static inline int bk_deferred_submit(struct bk_deferred *d, struct bk_record_input **input)
{
	guard(mutex)(&d->lock);
	if (d->stopping)
		return -ESHUTDOWN;
	if (d->accepted)
		return -EALREADY;
	if (!*input)
		return -EINVAL;
	d->pending = *input;
	if (!schedule_delayed_work(&d->work, 1)) {
		d->pending = NULL;
		return -EBUSY;
	}
	*input = NULL;
	d->accepted = true;
	d->status = -EINPROGRESS;
	return 0;
}

/*
 * Success acknowledges only the producer handoff. The worker's wait may
 * expire before it takes the lock. Wait for finished and check status
 * to determine whether the worker published the result.
 */
static inline int bk_deferred_supply(struct bk_deferred *d, u32 operand)
{
	guard(mutex)(&d->lock);
	if (!d->held)
		return -ENOENT;
	if (d->supplied)
		return -EALREADY;
	d->operand = operand;
	d->supplied = true;
	complete(&d->ready);
	return 0;
}

static inline void bk_deferred_release(struct bk_deferred *d, struct bk_record_input *input)
{
	lockdep_assert_held(&d->lock);
	kfree(input);
	d->releases++;
}

static inline struct bk_record_input *bk_deferred_claim(struct bk_deferred *d)
{
	struct bk_record_input *input;

	guard(mutex)(&d->lock);
	if (d->stopping)
		return NULL; /* Pending ownership stays with close. */
	input = d->pending;
	d->pending = NULL;
	d->held = true;
	complete(&d->admitted);
	return input;
}

/* Caller holds the lock after waiting. Zero rejects, n+1 publishes n. */
static inline void bk_deferred_finish(struct bk_deferred *d, struct bk_record_input *input,
				      int error, u32 decision)
{
	lockdep_assert_held(&d->lock);
	if (!error && d->stopping)
		error = -ECANCELED;
	if (!error && !decision)
		error = -ERANGE;
	if (!error) {
		d->result = decision - 1;
		d->publications++;
	}
	d->status = error;
	bk_deferred_release(d, input);
	d->held = false;
	complete(&d->finished);
}

/* Only the process-context work function waits. The completion carries
 * producer data; no owner lock is held while waiting.
 */
#define BK_DEFINE_DEFERRED(worker, policy)					\
extern u32 policy(u32 value, u32 operand);					\
static void worker(struct work_struct *work)					\
{										\
	struct bk_deferred *d = container_of(to_delayed_work(work),		\
					     struct bk_deferred, work);		\
	struct bk_record_input *input = bk_deferred_claim(d);			\
	unsigned long ready;							\
	u32 decision = 0;							\
										\
	if (!input)								\
		return;								\
	ready = wait_for_completion_timeout(&d->ready, msecs_to_jiffies(10000));	\
	guard(mutex)(&d->lock);							\
	if (ready && !d->stopping)						\
		decision = policy(input->value, d->operand);			\
	bk_deferred_finish(d, input, ready ? 0 : -ETIMEDOUT, decision);		\
}

/* Abandon a missing producer before joining any outstanding closer. */
static inline void bk_deferred_abort(struct bk_deferred *d)
{
	guard(mutex)(&d->lock);
	d->stopping = true;
	complete_all(&d->ready);
}

static inline void bk_deferred_close(struct bk_deferred *d)
{
	scoped_guard(mutex, &d->lock) {
		if (d->closed)
			return;
		d->stopping = true;
	}
	/* Permanently cancel timer/pending work before reporting shutdown.
	 * A callback already running retains its record through the flush.
	 */
	disable_delayed_work(&d->work);
	complete(&d->disabled);
	flush_work(&d->work.work);
	guard(mutex)(&d->lock);
	if (d->pending) {
		bk_deferred_release(d, d->pending);
		d->pending = NULL;
		d->status = -ECANCELED;
		complete(&d->finished);
	}
	d->closed = true;
}

#endif /* _LINUX_BLOOD_DEFERRED_H */
