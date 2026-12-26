// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/timing.h>
#include <linux/jiffies.h>
#include <linux/module.h>

#define CLOCK_WAIT	msecs_to_jiffies(3000)
#define STOP_RIGHT	BK_TM_RIGHT(BK_TM_DRAIN)

extern u64 bk_timing_clock_step_v1(u64 event, u64 reply);
BK_DEFINE_TIMING_RUNNER(clock_run, bk_timing_clock_step_v1)

static void release_clock(void *data)
{
	struct kunit *test = data;

	bk_timing_destroy(test->priv, test);
}

static int clock_init_case(struct kunit *test)
{
	struct bk_timing *t = clock_run_alloc(test);

	if (IS_ERR(t))
		return PTR_ERR(t);
	test->priv = t;
	return kunit_add_action_or_reset(test, release_clock, test);
}

static void clock_domains(struct kunit *test)
{
	struct bk_timing *t = test->priv;
	s32 value = -1;
	int ch;

	for (ch = 1; ch <= 3; ch++) {
		KUNIT_ASSERT_EQ(test, clock_run(t, test, ch, BK_TM_CLOCKS, 0, &value), 0);
		KUNIT_EXPECT_GE(test, value, 0);
	}
	value = -1;
	KUNIT_EXPECT_EQ(test, clock_run(t, test, 4, BK_TM_CLOCKS, 0, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, value, -1);
	KUNIT_EXPECT_EQ(test, clock_run(t, test, 5, 0, 0, &value), -EACCES);
	KUNIT_EXPECT_EQ(test, value, -1);
	KUNIT_ASSERT_EQ(test, clock_run(t, test, 5, BK_TM_CLOCKS, 0, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 1);
}

static void clock_bounds(struct kunit *test)
{
	struct bk_instant from = { .domain = BK_TM_MONO, .ns = 1000 };
	struct bk_instant to = { .domain = BK_TM_MONO, .ns = 2999 };
	ktime_t deadline = 17;

	KUNIT_EXPECT_EQ(test, bk_delta_us(&from, &to), 1);
	KUNIT_EXPECT_EQ(test, bk_delta_us(&to, &from), -ERANGE);
	to.ns = KTIME_MAX;
	KUNIT_EXPECT_EQ(test, bk_delta_us(&from, &to), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, bk_deadline_us(&to, 1000, &deadline), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, bk_deadline_us(&from, 999, &deadline), -ERANGE);
	KUNIT_EXPECT_EQ(test, bk_deadline_us(&from, BK_TM_MAX_US + 1, &deadline), -ERANGE);
	to.domain = BK_TM_RAW;
	KUNIT_EXPECT_EQ(test, bk_deadline_us(&to, 1000, &deadline), -EINVAL);
	KUNIT_EXPECT_EQ(test, deadline, (ktime_t)17);
	KUNIT_EXPECT_EQ(test, bk_deadline_us(&from, 1000, &deadline), 0);
	KUNIT_EXPECT_EQ(test, deadline, (ktime_t)1001000);
}

/* Bypass Blood constructors to check the C authority independently. */
static void clock_wire_limits(struct kunit *test)
{
	struct bk_timing_call ctx = { };
	struct bk_call call = { .entry = 0x95, .bus = 0x95, .channel = 1 };
	struct bk_request req = { .role = 21, .resume = 1 };
	static const struct {
		u8 op;
		u32 arg;
		int error;
	} cases[] = {
		{ 0xf0, 4, -EINVAL },
		{ 0xf1, 1, -EINVAL },
		{ 0xf2, 16000001, -ERANGE },
		{ 0xf3, 50001, -ERANGE },
		{ 0xf4, 11, -ERANGE },
		{ 0xf5, 999, -ERANGE },
		{ 0xf7, 1, -EPROTO },
		{ 0xf9, 0, -ERANGE },
		{ 0xfb, 0, -EACCES },
		{ 0xfc, 0, -EACCES },
		{ 0xff, 0, -EPROTO },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		ctx = (struct bk_timing_call){
			.service = test->priv, .expected = call, .rights = BK_TM_START_RIGHTS,
		};
		req.op = cases[i].op;
		req.arg = cases[i].arg;
		KUNIT_EXPECT_EQ(test, bk_timing_dispatch(&ctx, &call, &req), cases[i].error);
		KUNIT_EXPECT_EQ(test, ctx.expected.pc, 0);
		KUNIT_EXPECT_EQ(test, ctx.jobs, 0);
	}
}

static void clock_bad_envelope(struct kunit *test)
{
	struct bk_timing *t = test->priv;
	struct bk_call base = { .entry = 0x95, .bus = 0x95, .channel = 1 };
	s32 out = -17;
	int i;

	for (i = 0; i < 9; i++) {
		struct bk_timing_call ctx = {
			.service = t, .expected = base, .rights = BK_TM_START_RIGHTS,
		};
		struct bk_call call = base;
		struct bk_request req = { .op = 0xf8, .role = 21, .resume = 1 };

		switch (i) {
		case 0: call.channel++; break;
		case 1: call.pc++; req.resume++; break;
		case 2: call.reply = 1; break;
		case 3: call.saved = 1; break;
		case 4: req.saved = 1; break;
		case 5: req.role--; break;
		case 6: req.resume++; break;
		case 7: call.entry--; break;
		case 8: call.bus--; break;
		}
		KUNIT_EXPECT_EQ(test, bk_timing_dispatch(&ctx, &call, &req), -EPROTO);
		KUNIT_EXPECT_EQ(test, ctx.jobs, 0);
		KUNIT_EXPECT_EQ(test, ctx.expected.pc, 0);
	}
	for (i = BK_TIMING_NOW; i <= BK_TIMING_LATER; i++)
		KUNIT_EXPECT_EQ(test, clock_run(t, test, i, BK_TM_WORK, 0, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, t->state, BK_TM_IDLE);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&t->timer));
	KUNIT_EXPECT_FALSE(test, work_pending(&t->immediate));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->delayed));
}

static void timer_repeat(struct kunit *test)
{
	struct bk_timing *t = test->priv;
	s32 out = -1;
	int i;

	for (i = 0; i < 2; i++) {
		KUNIT_ASSERT_EQ(test, clock_run(t, test, 7, BK_TM_TIMERS | BK_TM_CLOCKS,
						0, &out), 0);
		KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->expired, CLOCK_WAIT), 0UL);
		KUNIT_ASSERT_EQ(test, clock_run(t, test, BK_TIMING_STOP, STOP_RIGHT, 0, &out), 0);
		KUNIT_EXPECT_EQ(test, t->ticks, 3);
		KUNIT_EXPECT_EQ(test, t->forwards, 2);
		KUNIT_EXPECT_FALSE(test, hrtimer_active(&t->timer));
	}
}

static void timer_cancel(struct kunit *test)
{
	struct bk_timing *t = test->priv;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, clock_run(t, test, 8, BK_TM_TIMERS, 0, &out), -EALREADY);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&t->timer));
	KUNIT_ASSERT_EQ(test, clock_run(t, test, 6, BK_TM_TIMERS, 0, &out), 0);
	KUNIT_EXPECT_TRUE(test, t->timer_started);
	KUNIT_EXPECT_EQ(test, clock_run(t, test, 6, BK_TM_TIMERS, 0, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, bk_timing_drain(t, &out), -EACCES);
	KUNIT_ASSERT_EQ(test, clock_run(t, test, BK_TIMING_STOP, STOP_RIGHT, 0, &out), 0);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&t->timer));
	KUNIT_EXPECT_EQ(test, t->ticks, t->stop_ticks);
	KUNIT_EXPECT_EQ(test, t->ticks, t->expired_at_stop ? 1 : 0);
	kunit_info(test, "expired_at_stop=%d stop_ticks=%u\n",
		   t->expired_at_stop, (unsigned int)t->stop_ticks);
}

static void timer_worker_cancel(struct kunit *test)
{
	struct bk_timing *t = test->priv;
	s32 out;

	KUNIT_ASSERT_EQ(test, clock_run(t, test, 9, BK_TM_TIMERS | BK_TM_WORK,
					BK_TM_RIGHT(BK_TM_CANCEL), &out), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->results[1].done, CLOCK_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, t->results[1].error, 0);
	{
		enum bk_timing_state state;

		scoped_guard(spinlock_bh, &t->lock)
			state = t->state;
		KUNIT_EXPECT_EQ(test, state, BK_TM_STOPPING);
	}
	KUNIT_ASSERT_EQ(test, bk_timing_drain(t, test), 0);
	KUNIT_EXPECT_TRUE(test, t->timer_started);
	KUNIT_EXPECT_EQ(test, t->ticks, t->stop_ticks);
	KUNIT_EXPECT_EQ(test, t->ticks, t->expired_at_stop ? 1 : 0);
	kunit_info(test, "expired_at_stop=%d stop_ticks=%u\n",
		   t->expired_at_stop, (unsigned int)t->stop_ticks);
	KUNIT_EXPECT_EQ(test, t->stop_entries[1], 1);
	KUNIT_EXPECT_EQ(test, t->entries[1], t->stop_entries[1]);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&t->timer));
	KUNIT_ASSERT_EQ(test, clock_run(t, test, 10, BK_TM_WORK, 0, &out), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->results[0].done, CLOCK_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, t->results[0].error, -EDEADLK);
}

static struct kunit_case clock_cases[] = {
	KUNIT_CASE(clock_domains),
	KUNIT_CASE(clock_bounds),
	KUNIT_CASE(clock_wire_limits),
	KUNIT_CASE(clock_bad_envelope),
	KUNIT_CASE(timer_repeat),
	KUNIT_CASE(timer_cancel),
	KUNIT_CASE(timer_worker_cancel),
	{ }
};

static struct kunit_suite clock_suite = {
	.name = "blood-timing-clock",
	.init = clock_init_case,
	.test_cases = clock_cases,
};
kunit_test_suite(clock_suite);

MODULE_LICENSE("GPL");
