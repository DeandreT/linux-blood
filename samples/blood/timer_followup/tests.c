// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/tcg_guest.h>
#include <linux/blood/timing.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/slab.h>

enum verdict { READY_NOW, SAMPLE_AGAIN };

/* This local binding admits a terminal decision only. No timing rights. */
static int accept_verdict(u8 *quality, const struct bk_call *c, const struct bk_request *r)
{
	if (c->entry != BK_TIMING_ENTRY || c->bus != BK_TIMING_BUS ||
	    c->channel != *quality || *quality >= BK_TIMING_STOP ||
	    c->pc || c->saved || c->reply)
		return -EPROTO;
	if (bk_match(r, BK_OP_FINISH, 0, 0, READY_NOW) ||
	    bk_match(r, BK_OP_FINISH, 0, 0, SAMPLE_AGAIN))
		return 0;
	return -EPROTO;
}

extern u64 bk_timer_followup_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(decide_sample, bk_timer_followup_v1, accept_verdict, u8)

struct followup {
	spinlock_t lock;
	struct hrtimer timer;
	struct work_struct sample, stop;
	struct completion done, decided, release, stopping, joined;
	u8 quality[2];
	unsigned int arms, ticks, soft_ticks, entries, exits, retries, denied, publications;
	unsigned int stop_arms, stop_ticks, stop_entries;
	bool closed, pause, gate_timeout, joined_early;
	int error, output;
};

static bool sleepable_worker(void)
{
	return in_task() && !in_atomic() && !irqs_disabled() &&
	       (current->flags & PF_KTHREAD) && !current->mm;
}

/* Closure and both timer starts share this lock. */
static int arm_locked(struct followup *f)
{
	lockdep_assert_held(&f->lock);
	if (f->closed)
		return -ECANCELED;
	if (f->arms >= ARRAY_SIZE(f->quality))
		return -EAGAIN;
	f->arms++;
	hrtimer_start(&f->timer, ms_to_ktime(1), HRTIMER_MODE_REL_SOFT);
	return 0;
}

static int start_once(struct followup *f)
{
	guard(spinlock_bh)(&f->lock);
	if (f->closed)
		return -ECANCELED;
	return f->arms ? -EBUSY : arm_locked(f);
}

static enum hrtimer_restart expired(struct hrtimer *timer)
{
	struct followup *f = container_of(timer, struct followup, timer);

	guard(spinlock_bh)(&f->lock);
	if (!f->closed) {
		f->ticks++;
		if (in_serving_softirq())
			f->soft_ticks++;
		if (!schedule_work(&f->sample)) {
			f->error = -EBUSY;
			complete(&f->done);
		}
	}
	return HRTIMER_NORESTART;
}

static void sample_work(struct work_struct *work)
{
	struct followup *f = container_of(work, struct followup, sample);
	s32 decision = -1;
	u8 quality;
	int ret;

	scoped_guard(spinlock_bh, &f->lock) {
		if (f->closed)
			return;
		if (f->entries >= ARRAY_SIZE(f->quality) || f->entries >= f->ticks) {
			f->error = -EPROTO;
			complete(&f->done);
			return;
		}
		quality = f->quality[f->entries++];
	}
	ret = sleepable_worker() ?
		decide_sample(&quality, BK_TIMING_ENTRY, BK_TIMING_BUS, quality, &decision) :
		-EPERM;
	/* Only the race case pauses, after a genuine retry verdict. */
	if (!ret && decision == SAMPLE_AGAIN && f->pause) {
		complete(&f->decided);
		if (!wait_for_completion_timeout(&f->release, 10 * HZ))
			ret = -ETIMEDOUT;
	}

	guard(spinlock_bh)(&f->lock);
	if (!ret && decision == SAMPLE_AGAIN) {
		f->retries++;
		ret = arm_locked(f);
		if (ret == -ECANCELED)
			f->denied++;
	} else if (!ret) {
		if (f->closed) {
			ret = -ECANCELED;
		} else {
			f->output = quality;
			f->publications++;
		}
	}
	f->exits++;
	if (ret || decision == READY_NOW) {
		f->gate_timeout = ret == -ETIMEDOUT;
		f->error = ret;
		complete(&f->done);
	}
}

static void close_admission(struct followup *f)
{
	guard(spinlock_bh)(&f->lock);
	if (!f->closed) {
		f->closed = true;
		f->stop_arms = f->arms;
		f->stop_ticks = f->ticks;
		f->stop_entries = f->entries;
	}
}

/* Exactly one drainer. Never wait under the callback lock. */
static void drain(struct followup *f)
{
	close_admission(f);
	hrtimer_cancel(&f->timer);
	complete(&f->stopping);
	cancel_work_sync(&f->sample);
	scoped_guard(spinlock_bh, &f->lock)
		f->joined_early = f->entries != f->exits;
	complete(&f->joined);
}

static void stop_work(struct work_struct *work)
{
	drain(container_of(work, struct followup, stop));
}

static int followup_init(struct kunit *test)
{
	struct followup *f;

	if (!sleepable_worker() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	test->priv = f;
	spin_lock_init(&f->lock);
	hrtimer_setup(&f->timer, expired, CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);
	INIT_WORK(&f->sample, sample_work);
	INIT_WORK(&f->stop, stop_work);
	init_completion(&f->done);
	init_completion(&f->decided);
	init_completion(&f->release);
	init_completion(&f->stopping);
	init_completion(&f->joined);
	f->error = -EINPROGRESS;
	f->output = -1;
	return 0;
}

static void check_join(struct kunit *test, unsigned int cycles)
{
	struct followup *f = test->priv;

	KUNIT_EXPECT_EQ(test, start_once(f), -ECANCELED);
	KUNIT_EXPECT_TRUE(test, completion_done(&f->joined));
	KUNIT_EXPECT_FALSE(test, f->joined_early);
	KUNIT_EXPECT_FALSE(test, f->gate_timeout);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&f->timer));
	KUNIT_EXPECT_FALSE(test, work_pending(&f->sample));
	KUNIT_EXPECT_EQ(test, f->arms, cycles);
	KUNIT_EXPECT_EQ(test, f->ticks, cycles);
	KUNIT_EXPECT_EQ(test, f->soft_ticks, cycles);
	KUNIT_EXPECT_EQ(test, f->entries, cycles);
	KUNIT_EXPECT_EQ(test, f->exits, cycles);
	KUNIT_EXPECT_EQ(test, f->arms, f->stop_arms);
	KUNIT_EXPECT_EQ(test, f->ticks, f->stop_ticks);
	KUNIT_EXPECT_EQ(test, f->entries, f->stop_entries);
}

static void check_samples(struct kunit *test, u8 first, u8 second,
			  unsigned int cycles, int expected)
{
	struct followup *f = test->priv;
	bool finished;
	int ret;

	f->quality[0] = first;
	f->quality[1] = second;
	ret = start_once(f);
	finished = !ret && wait_for_completion_timeout(&f->done, 5 * HZ);
	drain(f);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, finished);
	check_join(test, cycles);
	KUNIT_EXPECT_EQ(test, f->denied, 0U);
	KUNIT_EXPECT_EQ(test, f->error, expected < 0 ? expected : 0);
	KUNIT_EXPECT_EQ(test, f->output, expected < 0 ? -1 : expected);
	KUNIT_EXPECT_EQ(test, f->publications, expected < 0 ? 0U : 1U);
	KUNIT_EXPECT_EQ(test, f->retries, expected < 0 ? cycles : cycles - 1);
}

static void first_ready(struct kunit *test)
{
	check_samples(test, 40, 0, 1, 40);
}

static void second_ready(struct kunit *test)
{
	check_samples(test, 39, 52, 2, 52);
}

static void exhausted(struct kunit *test)
{
	check_samples(test, 12, 39, 2, -EAGAIN);
}

static void stop_before_rearm(struct kunit *test)
{
	struct followup *f = test->priv;
	bool decided, queued, stopping, blocked;
	int ret;

	f->quality[0] = 39;
	f->quality[1] = 52;
	f->pause = true;
	ret = start_once(f);
	decided = !ret && wait_for_completion_timeout(&f->decided, 3 * HZ);
	queued = decided && queue_work(system_dfl_wq, &f->stop);
	stopping = queued && wait_for_completion_timeout(&f->stopping, 3 * HZ);
	blocked = stopping && !completion_done(&f->joined) && !completion_done(&f->done);

	/* Also close before release on a failed rendezvous. A queued stopper
	 * owns the join even if the wait expired before it started running.
	 */
	close_admission(f);
	complete_all(&f->release);
	if (queued)
		flush_work(&f->stop);
	else
		drain(f);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, decided);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_TRUE(test, stopping);
	KUNIT_EXPECT_TRUE(test, blocked);
	KUNIT_EXPECT_TRUE(test, completion_done(&f->done));
	check_join(test, 1);
	KUNIT_EXPECT_EQ(test, f->retries, 1U);
	KUNIT_EXPECT_EQ(test, f->denied, 1U);
	KUNIT_EXPECT_EQ(test, f->error, -ECANCELED);
	KUNIT_EXPECT_EQ(test, f->output, -1);
	KUNIT_EXPECT_EQ(test, f->publications, 0U);
}

static struct kunit_case followup_cases[] = {
	KUNIT_CASE(first_ready),
	KUNIT_CASE(second_ready),
	KUNIT_CASE(exhausted),
	KUNIT_CASE(stop_before_rearm),
	{}
};

static struct kunit_suite followup_suite = {
	.name = "blood-timer-followup",
	.init = followup_init,
	.test_cases = followup_cases,
};
kunit_test_suite(followup_suite);
