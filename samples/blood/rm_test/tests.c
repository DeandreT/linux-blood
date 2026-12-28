// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/regmap_test.h>
#include <linux/blood/tcg_guest.h>
#include <linux/completion.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/workqueue.h>

static int guest_only(struct kunit *test)
{
	return bk_tcg_guest() ? 0 : -EOPNOTSUPP;
}

#ifdef CONFIG_BLOOD_GUEST_REGMAP
extern u64 bk_rm_gain_v1(u64 event, u64 reply);
extern u64 bk_rm_alarm_v1(u64 event, u64 reply);

#define GAIN_RIGHTS (BK_RM_RIGHT(BK_RM_RAW) | BK_RM_RIGHT(BK_RM_GAIN_WRITE) | \
		     BK_RM_RIGHT(BK_RM_GAIN_READ))
#define ALARM_RIGHTS (BK_RM_RIGHT(BK_RM_ALARM_READ) | BK_RM_RIGHT(BK_RM_ALARM_UPDATE) | \
		      BK_RM_RIGHT(BK_RM_CACHE_ONLY) | BK_RM_RIGHT(BK_RM_SYNC))

BK_DEFINE_REGMAP(run_gain, bk_rm_gain_v1, GAIN_RIGHTS)
BK_DEFINE_REGMAP(run_alarm, bk_rm_alarm_v1, ALARM_RIGHTS)

KUNIT_DEFINE_ACTION_WRAPPER(drop_map, bk_rm_destroy, struct bk_rm *)

static struct bk_rm *fixture(struct kunit *test)
{
	struct bk_rm *o = bk_rm_create(test);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, o);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, drop_map, o), 0);
	return o;
}

static void views(struct kunit *test, struct bk_rm *o, unsigned int cache, unsigned int ram)
{
	unsigned int a, b;

	KUNIT_ASSERT_EQ(test, bk_rm_test_views(o, &a, &b), 0);
	KUNIT_EXPECT_EQ(test, a, cache);
	KUNIT_EXPECT_EQ(test, b, ram);
}

static void retired(struct kunit *test, struct bk_rm *o)
{
	struct bk_rm_stats s;

	bk_rm_close(o);
	bk_rm_close(o);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_TRUE(test, s.closed);
	KUNIT_EXPECT_EQ(test, s.maps, 1U);
	KUNIT_EXPECT_EQ(test, s.exits, 1U);
	KUNIT_EXPECT_EQ(test, s.fields, 2U);
	KUNIT_EXPECT_EQ(test, s.frees, 2U);
	KUNIT_EXPECT_EQ(test, s.freed_at_exit, 2U);
}

static void rm_configuration(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm *bad = bk_rm_create(NULL);
	struct bk_rm_sample v = {};
	struct bk_rm_stats s;
	int ret;

	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(bad), -EINVAL);
	if (!IS_ERR_OR_NULL(bad))
		bk_rm_destroy(bad);
	preempt_disable();
	ret = bk_rm_sample(o, test, &v);
	preempt_enable();
	KUNIT_EXPECT_EQ(test, ret, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, v.raw, 0);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_TRUE(test, s.configured);
	KUNIT_EXPECT_EQ(test, s.reads, 0U);
	KUNIT_EXPECT_EQ(test, s.writes, 0U);
	KUNIT_ASSERT_EQ(test, bk_rm_sample(o, test, &v), 0);
	KUNIT_EXPECT_EQ(test, v.raw, 42);
	KUNIT_EXPECT_EQ(test, v.gain, 1);
	KUNIT_EXPECT_EQ(test, v.alarm_mask, 2);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.reads, 1U);
	views(test, o, 0xa9, 0xa9);
	retired(test, o);
}

static void rm_gain_test(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm_stats s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, run_gain(o, test, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 5);
	KUNIT_ASSERT_EQ(test, run_gain(o, test, &out), 0);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.reads, 2U);
	KUNIT_EXPECT_EQ(test, s.writes, 1U);
	KUNIT_EXPECT_EQ(test, s.stored, 1U);
	views(test, o, 0xad, 0xad);
	retired(test, o);
}

static void rm_independent_samples(struct kunit *test)
{
	struct bk_rm *a = fixture(test);
	struct bk_rm *b = fixture(test);
	struct bk_rm_sample v;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_rm_test_input(a, 63), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_test_input(b, 64), 0);
	KUNIT_ASSERT_EQ(test, run_gain(a, test, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 5);
	KUNIT_ASSERT_EQ(test, run_gain(b, test, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2);
	views(test, a, 0xad, 0xad);
	views(test, b, 0xaa, 0xaa);
	retired(test, a);
	KUNIT_ASSERT_EQ(test, bk_rm_sample(b, test, &v), 0);
	KUNIT_EXPECT_EQ(test, v.raw, 64);
	KUNIT_EXPECT_EQ(test, v.gain, 2);
	retired(test, b);
}

static void rm_alarm_test(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm_stats s;
	struct bk_rm_sample v;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, run_gain(o, test, &out), 0);
	KUNIT_ASSERT_EQ(test, run_alarm(o, test, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 5);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.staged, 1U);
	KUNIT_EXPECT_EQ(test, s.writes_at_stage, 1U);
	KUNIT_EXPECT_EQ(test, s.ram_at_stage, 0xad);
	KUNIT_EXPECT_EQ(test, s.cache_at_stage, 0xdd);
	KUNIT_EXPECT_EQ(test, s.changes, 1U);
	KUNIT_EXPECT_EQ(test, s.unchanged, 1U);
	KUNIT_EXPECT_EQ(test, s.syncs, 1U);
	KUNIT_EXPECT_EQ(test, s.writes, 2U);
	KUNIT_EXPECT_FALSE(test, s.pending);
	views(test, o, 0xdd, 0xdd);
	KUNIT_ASSERT_EQ(test, bk_rm_sample(o, test, &v), 0);
	KUNIT_EXPECT_EQ(test, v.gain, 5);
	KUNIT_EXPECT_EQ(test, v.alarm_mask, 5);
	KUNIT_ASSERT_EQ(test, run_alarm(o, test, &out), 0);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.unchanged, 3U);
	KUNIT_EXPECT_EQ(test, s.writes, 2U);
	retired(test, o);
}

static void rm_dirty_reset(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm_stats s;
	struct bk_rm_sample v = { .raw = 99 };
	s32 out = -1;

	/* A true reset at the default needs no writeback. */
	KUNIT_ASSERT_EQ(test, bk_rm_reset(o, test), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_sync(o, test), 0);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.writes, 0U);
	KUNIT_ASSERT_EQ(test, run_alarm(o, test, &out), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_reset(o, test), 0);
	views(test, o, 0xd9, 0xa9);
	KUNIT_EXPECT_EQ(test, bk_rm_sample(o, test, &v), -EAGAIN);
	KUNIT_EXPECT_EQ(test, v.raw, 99);
	KUNIT_EXPECT_EQ(test, run_gain(o, test, &out), -EAGAIN);
	KUNIT_ASSERT_EQ(test, bk_rm_sync(o, test), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_sync(o, test), 0);
	views(test, o, 0xd9, 0xd9);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.writes, 2U);
	KUNIT_EXPECT_EQ(test, s.resets, 2U);
	KUNIT_EXPECT_EQ(test, s.syncs, 4U);
	retired(test, o);
}

static void rm_callback_errors(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm_stats s;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(o, false), 0);
	KUNIT_EXPECT_EQ(test, run_gain(o, test, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -9);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.reads, 1U);
	KUNIT_EXPECT_EQ(test, s.writes, 0U);
	KUNIT_EXPECT_FALSE(test, s.pending);
	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(o, true), 0);
	KUNIT_EXPECT_EQ(test, run_gain(o, test, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -9);
	views(test, o, 0xad, 0xa9);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.errors, 2U);
	KUNIT_EXPECT_EQ(test, s.writes, 1U);
	KUNIT_EXPECT_EQ(test, s.stored, 0U);
	KUNIT_EXPECT_TRUE(test, s.pending);
	KUNIT_EXPECT_EQ(test, run_alarm(o, test, &out), -EAGAIN);
	KUNIT_EXPECT_EQ(test, bk_rm_sync(o, o), -EACCES);
	KUNIT_ASSERT_EQ(test, bk_rm_sync(o, test), 0);
	views(test, o, 0xad, 0xad);
	KUNIT_ASSERT_EQ(test, run_gain(o, test, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 5);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.writes, 2U);
	KUNIT_EXPECT_EQ(test, s.stored, 1U);
	retired(test, o);
}

static void rm_sync_failure(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm_stats s;
	s32 out = -7;

	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(o, true), 0);
	KUNIT_EXPECT_EQ(test, run_alarm(o, test, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -7);
	views(test, o, 0xd9, 0xa9);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.writes_at_stage, 0U);
	KUNIT_EXPECT_EQ(test, s.writes, 1U);
	KUNIT_EXPECT_EQ(test, s.errors, 1U);
	KUNIT_EXPECT_EQ(test, s.syncs, 1U);
	KUNIT_EXPECT_TRUE(test, s.pending);
	KUNIT_ASSERT_EQ(test, bk_rm_sync(o, test), 0);
	views(test, o, 0xd9, 0xd9);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.writes, 2U);
	KUNIT_EXPECT_EQ(test, s.stored, 1U);
	KUNIT_EXPECT_EQ(test, s.syncs, 2U);
	KUNIT_EXPECT_FALSE(test, s.pending);
	retired(test, o);
}

/* Raw probes use nonfatal checks between successful begin and end. */
static int step(struct bk_rm_tx *tx, u8 op, u32 arg)
{
	struct bk_call c = tx->expected;
	struct bk_request r = { .op = op, .role = BK_RM_ROLE, .resume = c.pc + 1, .arg = arg };

	return bk_rm_dispatch(tx, &c, &r);
}

static void rm_default_retry(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm_tx tx;
	s32 out = -1;
	int ret;

	KUNIT_ASSERT_EQ(test, run_gain(o, test, &out), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(o, true), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_begin(&tx, o, test, GAIN_RIGHTS), 0);
	ret = step(&tx, BK_RM_GAIN_WRITE, 1);
	KUNIT_EXPECT_EQ(test, bk_rm_end(&tx, ret), -EIO);
	views(test, o, 0xa9, 0xad);
	KUNIT_ASSERT_EQ(test, bk_rm_sync(o, test), 0);
	views(test, o, 0xa9, 0xa9);
	retired(test, o);
}

static void rm_authority(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm_stats s;
	struct bk_rm_tx tx;
	struct bk_call c;
	struct bk_request r = { .op = BK_RM_GAIN_READ, .role = BK_RM_ROLE, .resume = 1 };
	s32 out = -5;

	KUNIT_EXPECT_EQ(test, run_gain(o, o, &out), -EACCES);
	KUNIT_ASSERT_EQ(test, bk_rm_begin(&tx, o, test, BK_RM_RIGHT(BK_RM_RAW)), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_RAW, 0), 42);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_GAIN_WRITE, 5), -EACCES);
	KUNIT_EXPECT_EQ(test, bk_rm_end(&tx, -EACCES), -EACCES);
	KUNIT_EXPECT_EQ(test, out, -5);
	KUNIT_EXPECT_EQ(test, bk_rm_begin(&tx, o, test, BIT(9)), -EINVAL);
	KUNIT_ASSERT_EQ(test, bk_rm_begin(&tx, o, test, BK_RM_ALL), 0);
	c = tx.expected;
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_GAIN_WRITE, 8), -ERANGE);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_ALARM_UPDATE, 0x100), -ERANGE);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_RAW, 1), -EPROTO);
	r.role--;
	KUNIT_EXPECT_EQ(test, bk_rm_dispatch(&tx, &c, &r), -EPROTO);
	r.role++;
	KUNIT_EXPECT_EQ(test, bk_rm_dispatch(&tx, &c, &r), 1);
	KUNIT_EXPECT_EQ(test, bk_rm_dispatch(&tx, &c, &r), -EPROTO);
	c = tx.expected;
	r = (struct bk_request){ .op = BK_OP_FINISH, .arg = 2 };
	KUNIT_EXPECT_EQ(test, bk_rm_dispatch(&tx, &c, &r), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_rm_end(&tx, 0), -EPROTO);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_RAW, 0), -ESTALE);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.writes, 0U);
	views(test, o, 0xa9, 0xa9);
	retired(test, o);
}

static void rm_interrupted_batch(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct bk_rm_tx tx;
	struct bk_rm_stats s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_rm_begin(&tx, o, test, BK_RM_ALL), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_CACHE_ONLY, 0), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_CACHE_ONLY, 0), -EALREADY);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_GAIN_UPDATE, 7), 1);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_ALARM_WRITE, 7), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_RAW, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, bk_rm_end(&tx, -EBUSY), -EBUSY);
	views(test, o, 0xff, 0xa9);
	KUNIT_EXPECT_EQ(test, run_alarm(o, test, &out), -EAGAIN);
	KUNIT_ASSERT_EQ(test, bk_rm_sync(o, test), 0);
	KUNIT_ASSERT_EQ(test, run_alarm(o, test, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 7);
	views(test, o, 0xff, 0xff);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.staged, 2U);
	KUNIT_EXPECT_EQ(test, s.writes, 1U);
	retired(test, o);
}

static void rm_partial_setup(struct kunit *test)
{
	struct bk_rm_stats s = {};
	struct bk_rm *o;

	KUNIT_ASSERT_EQ(test, bk_rm_test_partial(&s), -ECANCELED);
	KUNIT_EXPECT_EQ(test, s.maps, 1U);
	KUNIT_EXPECT_EQ(test, s.exits, 1U);
	KUNIT_EXPECT_EQ(test, s.fields, 1U);
	KUNIT_EXPECT_EQ(test, s.freed_at_exit, 1U);
	KUNIT_EXPECT_FALSE(test, s.configured);
	o = fixture(test);
	views(test, o, 0xa9, 0xa9);
	retired(test, o);
}

struct rm_close_job {
	struct work_struct work;
	struct completion stopped;
	struct bk_rm *owner;
};

static void close_work(struct work_struct *work)
{
	struct rm_close_job *job = container_of(work, struct rm_close_job, work);

	bk_rm_stop(job->owner);
	complete(&job->stopped);
	bk_rm_close(job->owner);
}

static void rm_teardown(struct kunit *test)
{
	struct bk_rm *o = fixture(test);
	struct rm_close_job job = { .owner = o };
	struct bk_rm_tx tx;
	struct bk_rm_stats s;
	struct bk_rm_sample v = { .raw = 99 };
	unsigned long seen = 0;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_rm_begin(&tx, o, test, BK_RM_ALL), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_CACHE_ONLY, 0), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_GAIN_WRITE, 3), 0);
	init_completion(&job.stopped);
	INIT_WORK_ONSTACK(&job.work, close_work);
	if (schedule_work(&job.work))
		seen = wait_for_completion_timeout(&job.stopped, 5 * HZ);
	if (seen)
		KUNIT_EXPECT_EQ(test, step(&tx, BK_RM_SYNC, 0), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_rm_end(&tx, -ENODEV), -ENODEV);
	flush_work(&job.work);
	destroy_work_on_stack(&job.work);
	KUNIT_EXPECT_NE(test, seen, 0UL);
	bk_rm_test_stats(o, &s);
	KUNIT_EXPECT_TRUE(test, s.closed);
	KUNIT_EXPECT_EQ(test, s.freed_at_exit, 2U);
	KUNIT_EXPECT_EQ(test, s.writes, 0U);
	KUNIT_EXPECT_EQ(test, run_gain(o, test, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, bk_rm_sample(o, test, &v), -ENODEV);
	KUNIT_EXPECT_EQ(test, v.raw, 99);
	KUNIT_EXPECT_EQ(test, bk_rm_sync(o, test), -ENODEV);
	retired(test, o);
}
#else
static void rm_disabled(struct kunit *test)
{
	struct bk_rm_sample v = { .raw = 99 };

	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(bk_rm_create(test)), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, bk_rm_sample(NULL, test, &v), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, v.raw, 99);
}
#endif

static struct kunit_case rm_cases[] = {
#ifdef CONFIG_BLOOD_GUEST_REGMAP
	KUNIT_CASE(rm_configuration),
	KUNIT_CASE(rm_gain_test),
	KUNIT_CASE(rm_independent_samples),
	KUNIT_CASE(rm_alarm_test),
	KUNIT_CASE(rm_dirty_reset),
	KUNIT_CASE(rm_callback_errors),
	KUNIT_CASE(rm_sync_failure),
	KUNIT_CASE(rm_default_retry),
	KUNIT_CASE(rm_authority),
	KUNIT_CASE(rm_interrupted_batch),
	KUNIT_CASE(rm_partial_setup),
	KUNIT_CASE(rm_teardown),
#else
	KUNIT_CASE(rm_disabled),
#endif
	{}
};

static struct kunit_suite rm_suite = {
	.name = "blood-regmap",
	.init = guest_only,
	.test_cases = rm_cases,
};
kunit_test_suite(rm_suite);
MODULE_LICENSE("GPL");
