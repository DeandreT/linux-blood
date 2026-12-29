// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/sync.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/sched/signal.h>

#ifdef CONFIG_BLOOD_SYNC_CREDIT
#define BK_SYNC_LAST_OP BK_SYNC_TAKE
#else
#define BK_SYNC_LAST_OP BK_SYNC_CANCEL
#endif

void bk_sync_init(struct bk_sync *s, const void *owner)
{
	*s = (struct bk_sync) { .owner = owner };
	mutex_init(&s->lock);
	init_waitqueue_head(&s->queue);
#ifdef CONFIG_BLOOD_SYNC_CREDIT
	init_waitqueue_head(&s->credits);
#endif
	init_completion(&s->drained);
#ifdef CONFIG_BLOOD_SYNC_KUNIT_TEST
	init_completion(&s->first_queued);
	init_completion(&s->pair_queued);
#endif
}

int bk_sync_open(struct bk_sync *s, const void *owner, struct bk_sync_ticket *ticket)
{
	int ret = 0;

	if (!owner || owner != s->owner || !ticket)
		return -EINVAL;
	mutex_lock(&s->lock);
	if (s->live || s->active) {
		ret = -EBUSY;
		goto out;
	}
	if (s->generation == U64_MAX) {
		ret = -EOVERFLOW;
		goto out;
	}
	reinit_completion(&s->drained);
#ifdef CONFIG_BLOOD_SYNC_KUNIT_TEST
	reinit_completion(&s->first_queued);
	reinit_completion(&s->pair_queued);
#endif
	s->cancelled = false;
	s->ready = false;
	s->counter = 0;
	s->snapshot = 0;
	atomic_set(&s->cell, 0);
	s->live = true;
	ticket->service = s;
	ticket->generation = ++s->generation;
out:
	mutex_unlock(&s->lock);
	return ret;
}

static void wake_all_waiters(struct bk_sync *s)
{
	wake_up_all(&s->queue);
#ifdef CONFIG_BLOOD_SYNC_CREDIT
	wake_up_all(&s->credits);
#endif
}

int bk_sync_revoke(struct bk_sync *s, const void *owner)
{
	if (!owner || owner != s->owner)
		return -ENODEV;
	mutex_lock(&s->lock);
	s->live = false;
	wake_all_waiters(s);
	if (!s->active)
		complete_all(&s->drained);
	mutex_unlock(&s->lock);
	return 0;
}

int bk_sync_drain(struct bk_sync *s, const void *owner)
{
	int ret;

	if (!owner || owner != s->owner)
		return -ENODEV;
	mutex_lock(&s->lock);
	ret = s->live ? -EBUSY : 0;
	mutex_unlock(&s->lock);
	if (ret)
		return ret;
	if (!wait_for_completion_timeout(&s->drained, msecs_to_jiffies(BK_SYNC_MAX_MS)))
		return -ETIMEDOUT;
	/* The last caller completes while locked; wait for its final unlock. */
	mutex_lock(&s->lock);
	ret = s->active || s->live ? -EBUSY : 0;
	mutex_unlock(&s->lock);
	return ret;
}

int bk_sync_begin(struct bk_sync_call *ctx, struct bk_sync *s, const void *owner,
		  const struct bk_sync_ticket *ticket, u8 channel, u16 rights)
{
	int ret = 0;

	if (!owner || s->owner != owner || !ticket || ticket->service != s)
		return -ESTALE;
	if (!rights || (rights & ~GENMASK(BK_SYNC_LAST_OP - BK_SYNC_LOAD, 0)))
		return -EINVAL;
	mutex_lock(&s->lock);
	if (s->generation != ticket->generation)
		ret = -ESTALE;
	else if (!s->live)
		ret = -ENODEV;
	else if (s->active >= BK_SYNC_MAX_ACTIVE)
		ret = -EBUSY;
	else {
		s->active++;
		*ctx = (struct bk_sync_call) {
			.service = s, .rights = rights, .channel = channel,
		};
	}
	mutex_unlock(&s->lock);
	return ret;
}

void bk_sync_end(struct bk_sync_call *ctx)
{
	struct bk_sync *s = ctx->service;

	mutex_lock(&s->lock);
	if (!--s->active && !s->live)
		complete_all(&s->drained);
	mutex_unlock(&s->lock);
	ctx->service = NULL;
}

/* A negative reserve selects immutable snapshot notification. Queue before
 * releasing the predicate lock and always return with it held.
 */
static int bk_sync_wait_locked(struct bk_sync *s, unsigned int ms, int reserve)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(ms);
	wait_queue_head_t *queue = &s->queue;
	DEFINE_WAIT(wait);

	lockdep_assert_held(&s->lock);
#ifdef CONFIG_BLOOD_SYNC_CREDIT
	if (reserve >= 0)
		queue = &s->credits;
#endif
	for (;;) {
		unsigned long now = jiffies;
		long remaining = 1;

		if (!s->live)
			return -ENODEV;
		if (s->cancelled)
			return -ECANCELED;
		if (reserve < 0 && s->ready)
			return s->snapshot;
		if (signal_pending(current))
			return -EINTR;
		if (time_after_eq(now, deadline))
			return -ETIMEDOUT;
		if (reserve >= 0 && s->counter > reserve)
			return --s->counter;
		prepare_to_wait_exclusive(queue, &wait, TASK_INTERRUPTIBLE);
#ifdef CONFIG_BLOOD_SYNC_KUNIT_TEST
		if (++s->queued == 1)
			complete(&s->first_queued);
		else if (s->queued == 2)
			complete(&s->pair_queued);
#endif
		mutex_unlock(&s->lock);
		if (!signal_pending(current))
			remaining = schedule_timeout(deadline - now);
		finish_wait(queue, &wait);
		mutex_lock(&s->lock);
#ifdef CONFIG_BLOOD_SYNC_KUNIT_TEST
		s->queued--;
#endif
		/* Do not turn an expired sleep into success on a late publish. */
		if (!remaining)
			return -ETIMEDOUT;
	}
}

static int bk_sync_apply(struct bk_sync_call *ctx, u8 op, u32 arg)
{
	struct bk_sync *s = ctx->service;

	lockdep_assert_held(&s->lock);
	if (s->cancelled && op != BK_SYNC_TASK && op != BK_SYNC_CANCEL)
		return -ECANCELED;
	switch (op) {
	case BK_SYNC_LOAD:
		return arg ? -EPROTO : atomic_read(&s->cell);
	case BK_SYNC_CMPXCHG:
		return atomic_cmpxchg(&s->cell, arg >> 12, arg & 0xfff);
	case BK_SYNC_COUNTER:
		return arg ? -EPROTO : s->counter;
	case BK_SYNC_ADD:
		if (!arg || arg > U16_MAX - s->counter)
			return -ERANGE;
		s->counter += arg;
#ifdef CONFIG_BLOOD_SYNC_CREDIT
		/* The first waiter may need a larger reserve than its peers. */
		wake_up_all(&s->credits);
#endif
		return s->counter;
	case BK_SYNC_SUB:
		if (!arg || arg > s->counter)
			return -ERANGE;
		s->counter -= arg;
		return s->counter;
	case BK_SYNC_TASK:
		if (arg)
			return -EPROTO;
		return (!!(current->flags & PF_KTHREAD)) |
		       (!!signal_pending(current) << 1) |
		       (s->cancelled << 2) | (s->ready << 3);
	case BK_SYNC_PUBLISH:
		if (arg)
			return -EPROTO;
		if (s->ready)
			return -EALREADY;
		s->snapshot = s->counter;
		s->ready = true;
		wake_up_all(&s->queue);
		return s->snapshot;
	case BK_SYNC_TAKE:
	case BK_SYNC_WAIT: {
		int reserve = -1;

		if (ctx->waited)
			return -EPROTO;
		if (op == BK_SYNC_TAKE) {
			reserve = arg >> 11;
			arg &= GENMASK(10, 0);
		}
		if (!arg || arg > BK_SYNC_MAX_MS)
			return -ERANGE;
		ctx->waited = true;
		return bk_sync_wait_locked(s, arg, reserve);
	}
	case BK_SYNC_CANCEL:
		if (arg)
			return -EPROTO;
		s->cancelled = true;
		wake_all_waiters(s);
		return 0;
	default:
		return -EPROTO;
	}
}

int bk_sync_dispatch(struct bk_sync_call *ctx, const struct bk_call *call,
		     const struct bk_request *req)
{
	struct bk_sync *s = ctx->service;
	int ret;

	if (call->entry != BK_SYNC_ENTRY || call->bus != BK_SYNC_BUS ||
	    call->channel != ctx->channel || call->pc != ctx->pc || call->saved)
		return -EPROTO;
	mutex_lock(&s->lock);
	if (!s->live)
		ret = -ENODEV;
	else if (req->op == BK_OP_FINISH)
		ret = ctx->pc && bk_match(req, BK_OP_FINISH, 0, 0, ctx->last) ? 0 : -EPROTO;
	else if (req->op < BK_SYNC_LOAD || req->op > BK_SYNC_LAST_OP ||
		 req->role != BK_SYNC_ROLE || req->saved || req->arg > 0xffffff ||
		 req->resume != ctx->pc + 1 || ctx->pc >= BK_MAX_STEPS - 1)
		ret = -EPROTO;
	else if (!(ctx->rights & BK_SYNC_RIGHT(req->op)))
		ret = -EACCES;
	else {
		ret = bk_sync_apply(ctx, req->op, req->arg);
		if (ret >= 0) {
			ctx->last = ret;
			ctx->pc++;
		}
	}
	mutex_unlock(&s->lock);
	return ret;
}
