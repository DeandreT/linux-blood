// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/timing.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/overflow.h>
#include <linux/preempt.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>

int bk_instant_read(enum bk_clock_domain domain, struct bk_instant *out)
{
	ktime_t ns;

	switch (domain) {
	case BK_TM_MONO:
		ns = ktime_get();
		break;
	case BK_TM_BOOT:
		ns = ktime_get_boottime();
		break;
	case BK_TM_RAW:
		ns = ktime_get_raw();
		break;
	default:
		return -EINVAL;
	}
	if (ns < 0)
		return -ERANGE;
	*out = (struct bk_instant){ .domain = domain, .ns = ns };
	return 0;
}

int bk_delta_us(const struct bk_instant *from, const struct bk_instant *to)
{
	s64 us;

	if (from->domain < BK_TM_MONO || from->domain > BK_TM_RAW ||
	    to->domain != from->domain)
		return -EINVAL;
	if (from->ns < 0 || to->ns < from->ns)
		return -ERANGE;
	us = ktime_us_delta(to->ns, from->ns);
	if (us > BK_TM_MAX_RESULT)
		return -EOVERFLOW;
	return us;
}

int bk_deadline_us(const struct bk_instant *mark, u32 us, ktime_t *out)
{
	ktime_t expiry;

	if (mark->domain != BK_TM_MONO)
		return -EINVAL;
	if (mark->ns < 0 || us < 1000 || us > BK_TM_MAX_US)
		return -ERANGE;
	if (check_add_overflow(mark->ns, (ktime_t)us * NSEC_PER_USEC, &expiry))
		return -EOVERFLOW;
	*out = expiry;
	return 0;
}

/* These two softirq callbacks execute only the prevalidated C actions. */
static enum hrtimer_restart tick(struct hrtimer *timer)
{
	struct bk_timing *t = container_of(timer, struct bk_timing, timer);
	ktime_t now, step;

	guard(spinlock_bh)(&t->lock);
	if (t->state != BK_TM_LIVE)
		return HRTIMER_NORESTART;
	t->ticks++;
	now = hrtimer_cb_get_time(timer);
	step = max_t(ktime_t, t->interval, READ_ONCE(hrtimer_resolution));
	if (t->remaining && now <= KTIME_MAX - step && hrtimer_forward(timer, now, step)) {
		t->remaining--;
		t->forwards++;
		return HRTIMER_RESTART;
	}
	complete(&t->expired);
	return HRTIMER_NORESTART;
}

static void stamp_bottom(struct work_struct *work)
{
	struct bk_timing *t = container_of(work, struct bk_timing, bottom);

	guard(spinlock_bh)(&t->lock);
	if (t->state == BK_TM_LIVE) {
		t->bottom_stamp = ktime_get();
		complete(&t->bottom_done);
	}
}

int bk_timing_init(struct bk_timing *t, const void *owner, work_func_t now, work_func_t later)
{
	if (!t || !owner || !now || !later || object_is_on_stack(t))
		return -EINVAL;
	memset(t, 0, sizeof(*t));
	t->owner = owner;
	mutex_init(&t->control);
	spin_lock_init(&t->lock);
	hrtimer_setup(&t->timer, tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);
	INIT_WORK(&t->immediate, now);
	INIT_DELAYED_WORK(&t->delayed, later);
	INIT_WORK(&t->bottom, stamp_bottom);
	init_completion(&t->expired);
	init_completion(&t->bottom_done);
	init_completion(&t->results[0].done);
	init_completion(&t->results[1].done);
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
	init_completion(&t->entered);
	init_completion(&t->release);
	init_completion(&t->stopping);
#endif
	return 0;
}

struct bk_timing *bk_timing_alloc(const void *owner, work_func_t now, work_func_t later)
{
	struct bk_timing *t;
	int ret;

	t = kmalloc(sizeof(*t), GFP_KERNEL);
	if (!t)
		return ERR_PTR(-ENOMEM);
	ret = bk_timing_init(t, owner, now, later);
	if (ret) {
		kfree(t);
		return ERR_PTR(ret);
	}
	t->allocated = true;
	return t;
}

static int owner_check(struct bk_timing *t, const void *owner)
{
	struct work_struct *work;

	if (!t || !owner || t->owner != owner)
		return -EACCES;
	if (!in_task())
		return -EWOULDBLOCK;
	/* Test before the mutex: another task may already be draining us. */
	work = current_work();
	if (work == &t->immediate || work == &t->delayed.work || work == &t->bottom)
		return -EDEADLK;
	return 0;
}

static void mark_stopping(struct bk_timing *t)
{
	lockdep_assert_held(&t->lock);
	if (t->state == BK_TM_STOPPING)
		return;
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
	t->stop_ticks = t->ticks;
	t->stop_entries[0] = t->entries[0];
	t->stop_entries[1] = t->entries[1];
	t->expired_at_stop = completion_done(&t->expired);
#endif
	t->state = BK_TM_STOPPING;
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
	complete(&t->stopping);
#endif
}

static void drain_locked(struct bk_timing *t)
{
	lockdep_assert_held(&t->control);
	scoped_guard(spinlock_bh, &t->lock) {
		if (t->state == BK_TM_IDLE || t->state == BK_TM_DEAD)
			return;
		mark_stopping(t);
	}
	/* Producers are closed. No callback ever waits for control. */
	hrtimer_cancel(&t->timer);
	cancel_work_sync(&t->bottom);
	cancel_delayed_work_sync(&t->delayed);
	cancel_work_sync(&t->immediate);
	scoped_guard(spinlock_bh, &t->lock)
		t->state = BK_TM_IDLE;
}

int bk_timing_drain(struct bk_timing *t, const void *owner)
{
	int ret = owner_check(t, owner);

	if (ret)
		return ret;
	guard(mutex)(&t->control);
	drain_locked(t);
	return 0;
}

/* The owner must exclude and join all external submitters before destroy. */
int bk_timing_destroy(struct bk_timing *t, const void *owner)
{
	int ret = owner_check(t, owner);

	if (ret)
		return ret;
	scoped_guard(mutex, &t->control) {
		drain_locked(t);
		t->state = BK_TM_DEAD;
	}
	if (t->allocated)
		kfree(t);
	return 0;
}

static void init_call(struct bk_timing_call *ctx, struct bk_timing *t, u8 channel, u16 rights)
{
	ctx->service = t;
	ctx->expected.bus = BK_TIMING_BUS;
	ctx->expected.entry = BK_TIMING_ENTRY;
	ctx->expected.channel = channel;
	ctx->rights = rights;
}

int bk_timing_begin(struct bk_timing_call *ctx, struct bk_timing *t, const void *owner,
		    u8 channel, u16 rights, u16 worker_rights)
{
	int ret = owner_check(t, owner);

	if (ret)
		return ret;
	if (channel > BK_TIMING_STOP || (worker_rights & ~BK_TM_WORKER_RIGHTS))
		return -EINVAL;
	if (channel == BK_TIMING_STOP) {
		if (rights != BK_TM_RIGHT(BK_TM_DRAIN) || worker_rights)
			return -EACCES;
	} else if (rights & ~BK_TM_START_RIGHTS) {
		return -EACCES;
	}
	mutex_lock(&t->control);
	scoped_guard(spinlock_bh, &t->lock) {
		if (t->state == BK_TM_DEAD)
			ret = -ENODEV;
		else if (t->state != BK_TM_IDLE && channel != BK_TIMING_STOP)
			ret = -EBUSY;
	}
	if (ret) {
		mutex_unlock(&t->control);
		return ret;
	}
	init_call(ctx, t, channel, rights);
	ctx->worker_rights = worker_rights;
	return 0;
}

/* Exact ceiling even when HZ does not divide one million. */
static unsigned long rounded_ticks(u32 us)
{
	return DIV_ROUND_UP((u64)us * HZ, USEC_PER_SEC);
}

static int plan_job(struct bk_timing_call *ctx, u8 op, u32 arg)
{
	u16 bit = BK_TM_RIGHT(op);
	int ret;

	if (ctx->jobs & bit)
		return -EALREADY;
	switch (op) {
	case BK_TM_AFTER:
	case BK_TM_AT:
		if (ctx->jobs & BK_TM_TIMERS)
			return -EALREADY;
		if (arg < 1000 || arg > BK_TM_MAX_US)
			return -ERANGE;
		ctx->interval = (ktime_t)arg * NSEC_PER_USEC;
		ctx->expiry = ctx->interval;
		if (op == BK_TM_AT) {
			ret = bk_deadline_us(&ctx->mark, arg, &ctx->expiry);
			if (ret)
				return ret;
		}
		break;
	case BK_TM_FORWARD:
		if (!(ctx->jobs & BK_TM_TIMERS))
			return -EPROTO;
		if (!arg || arg > 7)
			return -ERANGE;
		ctx->repeats = arg;
		break;
	case BK_TM_DELAYED:
		if (!arg || arg > BK_TM_MAX_US)
			return -ERANGE;
		ctx->delay = rounded_ticks(arg);
		break;
	case BK_TM_QUEUE:
	case BK_TM_BH:
	case BK_TM_DRAIN:
		if (arg)
			return -EPROTO;
		break;
	default:
		return -EPROTO;
	}
	ctx->jobs |= bit;
	return 0;
}

static int timing_step(struct bk_timing_call *ctx, u8 op, u32 arg)
{
	struct bk_instant now;
	unsigned long ticks;
	int ret;

	switch (op) {
	case BK_TM_MARK:
		return bk_instant_read(arg, &ctx->mark);
	case BK_TM_ELAPSED:
		ret = bk_instant_read(arg, &now);
		if (ret)
			return ret;
		return bk_delta_us(&ctx->mark, &now);
	case BK_TM_JIFFIES:
		if (arg > BK_TM_MAX_US)
			return -ERANGE;
		ticks = rounded_ticks(arg);
		if (ticks > BK_TM_MAX_RESULT)
			return -EOVERFLOW;
		return ticks;
	case BK_TM_SLEEP:
		if (!arg || arg > 50000 || ctx->slept)
			return -ERANGE;
		ctx->slept = true;
		fsleep(arg);
		return 0;
	case BK_TM_BUSY:
		if (!arg || arg > 10 || ctx->spun)
			return -ERANGE;
		ctx->spun = true;
		udelay(arg);
		return 0;
	case BK_TM_CANCEL:
		if (arg)
			return -EPROTO;
		ctx->cancel = true;
		return 0;
	default:
		return plan_job(ctx, op, arg);
	}
}

static bool active(struct bk_timing *t)
{
	guard(spinlock_bh)(&t->lock);
	return t->state == BK_TM_LIVE;
}

int bk_timing_dispatch(struct bk_timing_call *ctx, const struct bk_call *call,
		       const struct bk_request *req)
{
	struct bk_call *expected = &ctx->expected;
	bool worker = expected->channel >= BK_TIMING_NOW;
	int ret;

	if (call->entry != expected->entry || call->bus != expected->bus ||
	    call->channel != expected->channel || call->pc != expected->pc ||
	    call->saved || call->reply != expected->reply)
		return -EPROTO;
	if (worker && !active(ctx->service))
		return -ECANCELED;
	if (req->op == BK_OP_FINISH) {
		if (!call->pc || bk_value(req) != (s32)call->reply)
			return -EPROTO;
		return 0;
	}
	if (ctx->cancel || req->op < BK_TM_MARK || req->op > BK_TM_CANCEL ||
	    req->role != BK_TIMING_ROLE || req->saved || req->resume != call->pc + 1)
		return -EPROTO;
	if (worker && req->op == BK_TM_DRAIN)
		return -EDEADLK;
	if (!(ctx->rights & BK_TM_RIGHT(req->op)))
		return -EACCES;
	ret = timing_step(ctx, req->op, req->arg);
	if (ret >= 0)
		bk_resume(expected, req, ret);
	return ret;
}

/*
 * Commit only after a valid Finish. Keep callbacks behind the lock until
 * all requested starts succeed or the whole set is marked stopping.
 */
static int publish(struct bk_timing_call *ctx)
{
	struct bk_timing *t = ctx->service;
	enum hrtimer_mode mode = HRTIMER_MODE_REL_PINNED_SOFT;
	int ret = -EBUSY;

	lockdep_assert_held(&t->control);
	guard(spinlock_bh)(&t->lock);
	if (ctx->jobs & BK_TM_TIMERS) {
		if (ktime_get() > KTIME_MAX - ctx->interval)
			return -EOVERFLOW;
		if (ctx->jobs & BK_TM_RIGHT(BK_TM_AT))
			mode = HRTIMER_MODE_ABS_PINNED_SOFT;
	}
	reinit_completion(&t->expired);
	reinit_completion(&t->bottom_done);
	reinit_completion(&t->results[0].done);
	reinit_completion(&t->results[1].done);
	t->results[0].error = -EINPROGRESS;
	t->results[1].error = -EINPROGRESS;
	t->bottom_stamp = 0;
	t->ticks = 0;
	t->forwards = 0;
	t->interval = ctx->interval;
	t->remaining = ctx->repeats;
	t->worker_rights = ctx->worker_rights;
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
	reinit_completion(&t->stopping);
	t->entries[0] = t->entries[1] = 0;
	t->timer_started = false;
	t->delayed_queued = false;
	t->delayed_pending_at_publish = false;
#endif
	t->state = BK_TM_LIVE;
	if (ctx->jobs & BK_TM_TIMERS) {
		hrtimer_start(&t->timer, ctx->expiry, mode);
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
		t->timer_started = hrtimer_active(&t->timer);
#endif
	}
	if (ctx->jobs & BK_TM_RIGHT(BK_TM_QUEUE)) {
		if (!schedule_work(&t->immediate))
			goto rollback;
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
		if (t->fail_after_queue) {
			ret = -EIO;
			goto rollback;
		}
#endif
	}
	if (ctx->jobs & BK_TM_RIGHT(BK_TM_DELAYED)) {
		if (!schedule_delayed_work(&t->delayed, ctx->delay))
			goto rollback;
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
		t->delayed_queued = true;
		t->delayed_pending_at_publish = delayed_work_pending(&t->delayed);
#endif
	}
	if ((ctx->jobs & BK_TM_RIGHT(BK_TM_BH)) && !queue_work(system_bh_wq, &t->bottom))
		goto rollback;
	return 0;

rollback:
	mark_stopping(t);
	return ret;
}

int bk_timing_end(struct bk_timing_call *ctx, int ret, s32 value, s32 *out)
{
	struct bk_timing *t = ctx->service;

	lockdep_assert_held(&t->control);
	if (!ret && ctx->jobs) {
		if (ctx->jobs == BK_TM_RIGHT(BK_TM_DRAIN)) {
			drain_locked(t);
		} else {
			ret = publish(ctx);
			if (ret)
				drain_locked(t);
		}
	}
	if (!ret)
		*out = value;
	mutex_unlock(&t->control);
	return ret;
}

int bk_timing_worker_begin(struct bk_timing_call *ctx, struct bk_timing *t, u8 channel)
{
	init_call(ctx, t, channel, 0);
	scoped_guard(spinlock_bh, &t->lock) {
		if (t->state != BK_TM_LIVE)
			return -ECANCELED;
		ctx->rights = t->worker_rights;
	}
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
	if (t->hold_worker && channel == BK_TIMING_NOW) {
		t->self_drain = bk_timing_drain(t, t->owner);
		complete(&t->entered);
		if (!wait_for_completion_timeout(&t->release, msecs_to_jiffies(10000))) {
			t->gate_timeout = true;
			return -ETIMEDOUT;
		}
	}
#endif
	guard(spinlock_bh)(&t->lock);
	if (t->state != BK_TM_LIVE)
		return -ECANCELED;
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
	t->entries[channel == BK_TIMING_LATER]++;
#endif
	return 0;
}

void bk_timing_worker_end(struct bk_timing_call *ctx, int ret, s32 value)
{
	struct bk_timing *t = ctx->service;
	struct bk_work_result *result = &t->results[ctx->expected.channel == BK_TIMING_LATER];

	guard(spinlock_bh)(&t->lock);
	if (!ret && t->state != BK_TM_LIVE)
		ret = -ECANCELED;
	if (!ret) {
		result->value = value;
		if (ctx->cancel)
			mark_stopping(t);
	}
	result->error = ret;
	complete(&result->done);
}
