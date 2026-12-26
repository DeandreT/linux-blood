// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/execution.h>
#include <linux/blood/tcg_guest.h>
#include <linux/cpumask.h>
#include <linux/module.h>
#include <linux/smp.h>

static int guest_only(struct kunit *test)
{
	if (!bk_tcg_guest()) {
		kunit_err(test, "requires opted-in isolated x86 QEMU TCG guest");
		return -EOPNOTSUPP;
	}
	return 0;
}

static void balanced(struct kunit *test, const struct bk_exec_stats *s)
{
	KUNIT_EXPECT_EQ(test, s->retained, s->joined);
	KUNIT_EXPECT_EQ(test, s->masks, s->freed);
	KUNIT_EXPECT_EQ(test, s->refs, s->puts);
}

static void exec_mask_clone(struct kunit *test)
{
	struct bk_exec_stats s = {};
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_exec_run(1, BK_EXEC_CPU, BK_EXEC_NORMAL, &s, &out), 0);
	KUNIT_EXPECT_TRUE(test, s.pinned);
	KUNIT_EXPECT_TRUE(test, s.restored);
	KUNIT_EXPECT_EQ(test, s.masks, 1U);
	KUNIT_EXPECT_EQ(test, s.retained, 1U);
	KUNIT_EXPECT_EQ(test, s.relaxed, 64U);
	KUNIT_EXPECT_GT(test, out, 0);
	KUNIT_EXPECT_EQ(test, out, (s32)s.initial_count);
	KUNIT_EXPECT_EQ(test, s.refs, 0U);
	balanced(test, &s);
}

static void exec_mask_bounds(struct kunit *test)
{
	struct bk_exec_stats s = {};
	s32 out = -7;

	KUNIT_ASSERT_EQ(test, bk_exec_run(2, BK_EXEC_RIGHT(BK_CPU_TEST),
					  BK_EXEC_NORMAL, &s, &out), -ERANGE);
	KUNIT_EXPECT_TRUE(test, s.pinned);
	KUNIT_EXPECT_TRUE(test, s.restored);
	KUNIT_EXPECT_EQ(test, out, -7);
	balanced(test, &s);
	KUNIT_ASSERT_EQ(test, bk_exec_run(1, BK_EXEC_CPU, BK_EXEC_FAIL_MASK, &s, &out),
			-ENOMEM);
	KUNIT_EXPECT_EQ(test, s.retained, 1U);
	KUNIT_EXPECT_EQ(test, s.masks, 0U);
	KUNIT_EXPECT_FALSE(test, s.pinned);
	KUNIT_EXPECT_EQ(test, out, -7);
	balanced(test, &s);
}

static void exec_mask_abort(struct kunit *test)
{
	struct bk_exec_stats s = {};
	u16 rights = BK_EXEC_CPU & ~BK_EXEC_RIGHT(BK_CPU_RESTORE);
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_exec_run(1, rights, BK_EXEC_NORMAL, &s, &out), -EACCES);
	KUNIT_EXPECT_TRUE(test, s.pinned);
	KUNIT_EXPECT_FALSE(test, s.restored);
	KUNIT_EXPECT_EQ(test, s.freed, 1U);
	KUNIT_EXPECT_EQ(test, out, -1);
	balanced(test, &s);
	KUNIT_ASSERT_EQ(test, bk_exec_run(1, BK_EXEC_CPU, BK_EXEC_NORMAL, &s, &out), 0);
	KUNIT_EXPECT_TRUE(test, s.restored);
	balanced(test, &s);
}

static void exec_wake(struct kunit *test)
{
	struct bk_exec_stats s = {};
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_exec_run(3, BK_EXEC_TASK, BK_EXEC_NORMAL, &s, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, s.retained, 2U);
	KUNIT_EXPECT_EQ(test, s.refs, 2U);
	KUNIT_EXPECT_TRUE(test, s.same_group);
	KUNIT_EXPECT_TRUE(test, s.rescheduled);
	KUNIT_EXPECT_TRUE(test, s.queried);
	KUNIT_EXPECT_TRUE(test, s.staged);
	KUNIT_EXPECT_EQ(test, s.peer_runs, 1U);
	KUNIT_EXPECT_FALSE(test, s.peer_stopped_before_start);
	balanced(test, &s);
}

static void exec_pending(struct kunit *test)
{
	struct bk_exec_stats s = {};
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_exec_run(5, BK_EXEC_RIGHT(BK_SELF_PENDING),
					  BK_EXEC_NORMAL, &s, &out), 0);
	KUNIT_EXPECT_TRUE(test, s.queried);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, s.retained, 1U);
	KUNIT_EXPECT_EQ(test, s.peer_runs, 0U);
	balanced(test, &s);
}

static void exec_wake_rollback(struct kunit *test)
{
	struct bk_exec_stats s = {};
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, bk_exec_run(4, BK_EXEC_TASK, BK_EXEC_NORMAL, &s, &out),
			-ECANCELED);
	KUNIT_EXPECT_TRUE(test, s.staged);
	KUNIT_EXPECT_TRUE(test, s.peer_stopped_before_start);
	KUNIT_EXPECT_EQ(test, s.peer_runs, 0U);
	KUNIT_EXPECT_EQ(test, s.joined, 2U);
	KUNIT_EXPECT_EQ(test, out, -9);
	balanced(test, &s);
	KUNIT_ASSERT_EQ(test, bk_exec_run(3, BK_EXEC_TASK, BK_EXEC_FAIL_WORKER, &s, &out),
			-ENOMEM);
	KUNIT_EXPECT_EQ(test, s.retained, 1U);
	KUNIT_EXPECT_TRUE(test, s.peer_stopped_before_start);
	KUNIT_EXPECT_EQ(test, s.peer_runs, 0U);
	KUNIT_EXPECT_EQ(test, out, -9);
	balanced(test, &s);
	KUNIT_ASSERT_EQ(test, bk_exec_run(3, BK_EXEC_TASK, BK_EXEC_FAIL_REFS, &s, &out),
			-ENOMEM);
	KUNIT_EXPECT_EQ(test, s.retained, 2U);
	KUNIT_EXPECT_EQ(test, s.refs, 2U);
	KUNIT_EXPECT_TRUE(test, s.peer_stopped_before_start);
	KUNIT_EXPECT_EQ(test, s.peer_runs, 0U);
	KUNIT_EXPECT_EQ(test, out, -9);
	balanced(test, &s);
}

static void exec_stop_held(struct kunit *test)
{
	struct bk_exec_stats s = {};
	s32 out = -13;

	KUNIT_ASSERT_EQ(test, bk_exec_run(3, BK_EXEC_TASK, BK_EXEC_STOP_HELD, &s, &out),
			-ECANCELED);
	KUNIT_EXPECT_TRUE(test, s.held);
	KUNIT_EXPECT_TRUE(test, s.peer_stopped_before_start);
	KUNIT_EXPECT_EQ(test, s.refs, 2U);
	KUNIT_EXPECT_EQ(test, s.joined, 2U);
	KUNIT_EXPECT_FALSE(test, s.staged);
	KUNIT_EXPECT_EQ(test, s.peer_runs, 0U);
	KUNIT_EXPECT_EQ(test, out, -13);
	balanced(test, &s);
}

static void exec_permissions(struct kunit *test)
{
	struct bk_exec_stats s = {};
	u16 rights = BK_EXEC_TASK & ~BK_EXEC_RIGHT(BK_PEER_WAKE);
	bool pinned_can_schedule;
	s32 out = -11;

	KUNIT_ASSERT_TRUE(test, bk_exec_schedulable());
	preempt_disable();
	pinned_can_schedule = bk_exec_schedulable();
	preempt_enable();
	KUNIT_EXPECT_FALSE(test, pinned_can_schedule);
	KUNIT_EXPECT_TRUE(test, bk_exec_schedulable());
	KUNIT_EXPECT_EQ(test, bk_exec_run(0, 0, BK_EXEC_NORMAL, &s, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_exec_run(6, 0, BK_EXEC_NORMAL, &s, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_exec_run(1, BK_EXEC_TASK, BK_EXEC_NORMAL, &s, &out),
			-EACCES);
	KUNIT_EXPECT_EQ(test, bk_exec_run(3, BK_EXEC_CPU, BK_EXEC_NORMAL, &s, &out),
			-EACCES);
	KUNIT_ASSERT_EQ(test, bk_exec_run(3, rights, BK_EXEC_NORMAL, &s, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, s.retained, 1U);
	KUNIT_EXPECT_TRUE(test, s.queried);
	KUNIT_EXPECT_FALSE(test, s.staged);
	KUNIT_EXPECT_EQ(test, out, -11);
	balanced(test, &s);
}

static void exec_wire(struct kunit *test)
{
	struct bk_call expected = { .entry = BK_EXEC_ID, .bus = BK_EXEC_ID, .channel = 1 };
	struct bk_call call = expected;
	struct bk_request req = { .op = BK_CPU_RELAX, .role = BK_EXEC_ROLE, .resume = 1 };
	static const struct {
		u8 op;
		u32 arg;
		int error;
	} cases[] = {
		{ BK_CPU_RELAX, 0, -ERANGE },
		{ BK_CPU_RELAX, 1, 0 },
		{ BK_CPU_RELAX, 64, 0 },
		{ BK_CPU_RELAX, 65, -ERANGE },
		{ BK_CPU_REMOVE, 1, -EPROTO },
		{ BK_CPU_TEST, 0xffffff, -ERANGE },
		{ BK_SELF_RESCHED, 0, -EACCES },
		{ BK_PEER_WAKE, 0, -EACCES },
		{ 0xff, 0, -EPROTO },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		req.op = cases[i].op;
		req.arg = cases[i].arg;
		KUNIT_EXPECT_EQ(test, bk_exec_check(BK_EXEC_CPU, &expected, &call, &req),
				cases[i].error);
	}
	req.op = BK_CPU_TEST;
	req.arg = nr_cpu_ids;
	KUNIT_EXPECT_EQ(test, bk_exec_check(BK_EXEC_CPU, &expected, &call, &req), -ERANGE);
	req.arg = nr_cpu_ids - 1;
	KUNIT_EXPECT_EQ(test, bk_exec_check(BK_EXEC_CPU, &expected, &call, &req), 0);
	req.role--;
	KUNIT_EXPECT_EQ(test, bk_exec_check(BK_EXEC_CPU, &expected, &call, &req), -EPROTO);
	req.role++;
	req.resume++;
	KUNIT_EXPECT_EQ(test, bk_exec_check(BK_EXEC_CPU, &expected, &call, &req), -EPROTO);
	req.resume--;
	call.reply = 1;
	KUNIT_EXPECT_EQ(test, bk_exec_check(BK_EXEC_CPU, &expected, &call, &req), -EPROTO);
	call = expected;
	call.channel = 3;
	KUNIT_EXPECT_EQ(test, bk_exec_check(BK_EXEC_CPU, &expected, &call, &req), -EPROTO);
}

static struct kunit_case exec_cases[] = {
	KUNIT_CASE(exec_mask_clone),
	KUNIT_CASE(exec_mask_bounds),
	KUNIT_CASE(exec_mask_abort),
	KUNIT_CASE(exec_wake),
	KUNIT_CASE(exec_pending),
	KUNIT_CASE(exec_wake_rollback),
	KUNIT_CASE(exec_stop_held),
	KUNIT_CASE(exec_permissions),
	KUNIT_CASE(exec_wire),
	{}
};

static struct kunit_suite exec_suite = {
	.name = "blood-execution",
	.init = guest_only,
	.test_cases = exec_cases,
};
kunit_test_suite(exec_suite);
MODULE_LICENSE("GPL");
