// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/timing.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/sched/task.h>

#define JOB_WAIT	msecs_to_jiffies(3000)
#define STOP_RIGHT	BK_TM_RIGHT(BK_TM_DRAIN)

extern u64 bk_timing_jobs_step_v1(u64 event, u64 reply);
BK_DEFINE_TIMING_RUNNER(jobs_run, bk_timing_jobs_step_v1)

struct jobs_fixture {
	struct bk_timing timing;
	struct task_struct *closer;
	struct completion stopped;
	bool destroy;
	bool destroyed;
	int status;
};

static void release_jobs(void *data)
{
	struct jobs_fixture *f = data;

	complete_all(&f->timing.release);
	if (f->closer)
		kthread_stop_put(f->closer);
	if (!f->destroyed)
		bk_timing_destroy(&f->timing, f);
}

static int jobs_init(struct kunit *test)
{
	struct jobs_fixture *f;
	int ret;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	ret = jobs_run_init(&f->timing, f);
	if (ret)
		return ret;
	init_completion(&f->stopped);
	test->priv = f;
	return kunit_add_action_or_reset(test, release_jobs, f);
}

static void expect_quiet(struct kunit *test, struct bk_timing *t)
{
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&t->timer));
	KUNIT_EXPECT_EQ(test, work_busy(&t->immediate), 0U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->delayed));
	KUNIT_EXPECT_EQ(test, work_busy(&t->delayed.work), 0U);
	KUNIT_EXPECT_EQ(test, work_busy(&t->bottom), 0U);
}

static void expect_idle(struct kunit *test, struct bk_timing *t)
{
	KUNIT_EXPECT_EQ(test, t->state, BK_TM_IDLE);
	expect_quiet(test, t);
}

static void jobs_complete(struct kunit *test)
{
	struct jobs_fixture *f = test->priv;
	struct bk_timing *t = &f->timing;
	ktime_t before = ktime_get();
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, jobs_run(t, f, 1, BK_TM_WORK, BK_TM_CLOCKS, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->bottom_done, JOB_WAIT), 0UL);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->results[0].done, JOB_WAIT), 0UL);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->results[1].done, JOB_WAIT), 0UL);
	KUNIT_ASSERT_EQ(test, jobs_run(t, f, BK_TIMING_STOP, STOP_RIGHT, 0, &out), 0);
	KUNIT_EXPECT_GE(test, t->bottom_stamp, before);
	KUNIT_EXPECT_LE(test, t->bottom_stamp, ktime_get());
	KUNIT_EXPECT_EQ(test, t->results[0].error, 0);
	KUNIT_EXPECT_EQ(test, t->results[0].value, HZ);
	KUNIT_EXPECT_EQ(test, t->results[1].error, 0);
	KUNIT_EXPECT_GE(test, t->results[1].value, 0);
	expect_idle(test, t);
}

static void jobs_denied(struct kunit *test)
{
	struct jobs_fixture *f = test->priv;
	struct bk_timing *t = &f->timing;
	s32 out = -7;

	KUNIT_EXPECT_EQ(test, jobs_run(t, f, 3, BK_TM_WORK, 0, &out), -EALREADY);
	KUNIT_EXPECT_EQ(test, jobs_run(t, f, 1, BK_TM_RIGHT(BK_TM_QUEUE), 0, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, out, -7);
	expect_idle(test, t);
	KUNIT_ASSERT_EQ(test, jobs_run(t, f, 5, BK_TM_WORK, BK_TM_RIGHT(BK_TM_MARK), &out), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->results[1].done, JOB_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, t->results[1].error, -EACCES);
	KUNIT_ASSERT_EQ(test, bk_timing_drain(t, f), 0);
	expect_idle(test, t);
}

static void jobs_rollback(struct kunit *test)
{
	struct jobs_fixture *f = test->priv;
	struct bk_timing *t = &f->timing;
	s32 out = -7;

	t->fail_after_queue = true;
	KUNIT_EXPECT_EQ(test, jobs_run(t, f, 2, BK_TM_TIMERS | BK_TM_WORK, BK_TM_CLOCKS,
				      &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -7);
	KUNIT_EXPECT_EQ(test, t->ticks, 0);
	KUNIT_EXPECT_TRUE(test, t->timer_started);
	KUNIT_EXPECT_EQ(test, t->entries[0], 0);
	KUNIT_EXPECT_EQ(test, t->entries[1], 0);
	KUNIT_EXPECT_NE(test, t->results[0].error, 0);
	expect_idle(test, t);
	t->fail_after_queue = false;
	KUNIT_ASSERT_EQ(test, jobs_run(t, f, 4, BK_TM_WORK, BK_TM_CLOCKS, &out), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->results[0].done, JOB_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, t->results[0].error, 0);
	KUNIT_EXPECT_EQ(test, t->results[0].value, HZ);
	KUNIT_EXPECT_EQ(test, t->entries[0], 1);
}

static int stop_jobs(void *data)
{
	struct jobs_fixture *f = data;
	s32 out;

	if (f->destroy) {
		f->status = bk_timing_destroy(&f->timing, f);
		f->destroyed = !f->status;
	} else {
		f->status = jobs_run(&f->timing, f, BK_TIMING_STOP, STOP_RIGHT, 0, &out);
	}
	complete(&f->stopped);
	return 0;
}

static void exercise_join(struct kunit *test, bool destroy)
{
	struct jobs_fixture *f = test->priv;
	struct bk_timing *t = &f->timing;
	struct task_struct *task;
	s32 out;

	t->hold_worker = true;
	KUNIT_ASSERT_EQ(test, jobs_run(t, f, 2, BK_TM_TIMERS | BK_TM_WORK, BK_TM_CLOCKS,
				       &out), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->entered, JOB_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, t->self_drain, -EDEADLK);
	KUNIT_EXPECT_TRUE(test, t->delayed_queued);
	KUNIT_EXPECT_TRUE(test, t->timer_started);
	kunit_info(test, "delayed pending at publication: %d", t->delayed_pending_at_publish);
	/* Transfer exclusive control; the test touches only the rendezvous until join. */
	f->destroy = destroy;
	task = kthread_create(stop_jobs, f, "bk-timing-stop");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	f->closer = get_task_struct(task);
	wake_up_process(task);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->stopping, JOB_WAIT), 0UL);
	KUNIT_EXPECT_FALSE(test, completion_done(&f->stopped));
	complete(&t->release);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&f->stopped, JOB_WAIT), 0UL);
	kthread_stop_put(f->closer);
	f->closer = NULL;
	KUNIT_EXPECT_EQ(test, f->status, 0);
	KUNIT_EXPECT_EQ(test, f->destroyed, destroy);
	/* Embedded storage belongs to the fixture through case exit. */
	KUNIT_EXPECT_EQ(test, t->state, destroy ? BK_TM_DEAD : BK_TM_IDLE);
	KUNIT_EXPECT_FALSE(test, t->gate_timeout);
	KUNIT_EXPECT_EQ(test, t->results[0].error, -ECANCELED);
	KUNIT_EXPECT_EQ(test, t->stop_entries[0], 0);
	KUNIT_EXPECT_EQ(test, t->entries[0], t->stop_entries[0]);
	KUNIT_EXPECT_EQ(test, t->entries[1], t->stop_entries[1]);
	KUNIT_EXPECT_LE(test, t->entries[1], 1);
	if (t->entries[1])
		KUNIT_EXPECT_TRUE(test, completion_done(&t->results[1].done));
	else if (completion_done(&t->results[1].done))
		KUNIT_EXPECT_EQ(test, t->results[1].error, -ECANCELED);
	KUNIT_EXPECT_EQ(test, t->ticks, t->stop_ticks);
	KUNIT_EXPECT_EQ(test, t->ticks, t->expired_at_stop ? 1 : 0);
	expect_quiet(test, t);
}

static void jobs_inflight(struct kunit *test)
{
	exercise_join(test, false);
}

static void jobs_destroy_inflight(struct kunit *test)
{
	exercise_join(test, true);
}

static struct kunit_case jobs_cases[] = {
	KUNIT_CASE(jobs_complete),
	KUNIT_CASE(jobs_denied),
	KUNIT_CASE(jobs_rollback),
	KUNIT_CASE(jobs_inflight),
	KUNIT_CASE(jobs_destroy_inflight),
	{ }
};

static struct kunit_suite jobs_suite = {
	.name = "blood-timing-jobs",
	.init = jobs_init,
	.test_cases = jobs_cases,
};
kunit_test_suite(jobs_suite);

MODULE_LICENSE("GPL");
