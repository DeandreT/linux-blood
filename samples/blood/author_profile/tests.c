// SPDX-License-Identifier: GPL-2.0-only
/* Independent product expectations for the two linked Blood consumers. */
#include <kunit/test.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/platform_device.h>
#include <linux/sched/task.h>

#include "fixture.h"

#define SENTINEL	0xdeadbeefU
#define STEP_TIMEOUT	msecs_to_jiffies(3000)

struct bk_job {
	struct task_struct *task;
	struct completion done;
	int ret;
	u32 out;
};

struct bk_test {
	struct platform_device *pdev;
	struct bk_pair *pair;
	struct bk_job alarm;
	struct bk_job budget;
	struct bk_job remove;
};

static void join_job(struct bk_job *job)
{
	if (job->task)
		kthread_stop_put(job->task);
}

static void destroy_fixture(void *data)
{
	struct bk_test *t = data;

	/* Open both gates before joining a potentially blocked device removal. */
	if (t->pair) {
		complete_all(&t->pair->alarm.state.resume);
		complete_all(&t->pair->budget.state.resume);
	}
	join_job(&t->remove);
	join_job(&t->budget);
	join_job(&t->alarm);
	platform_device_unregister(t->pdev);
	if (t->pair)
		bk_pair_put(t->pair);
}

static struct bk_test *make_fixture(struct kunit *test, bool fail_probe)
{
	struct bk_test *t;
	struct bk_pair *pair;
	int ret;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	if (!t)
		return ERR_PTR(-ENOMEM);
	t->pdev = bk_pair_create(fail_probe);
	if (IS_ERR(t->pdev))
		return ERR_CAST(t->pdev);
	ret = kunit_add_action_or_reset(test, destroy_fixture, t);
	if (ret)
		return ERR_PTR(ret);
	pair = bk_pair_get(t->pdev);
	if (IS_ERR(pair)) {
		if (fail_probe && PTR_ERR(pair) == -ENODEV)
			return t;
		return ERR_CAST(pair);
	}
	t->pair = pair;
	return t;
}

static u32 alarm_oracle(u32 sample)
{
	return sample > 2999;
}

static u32 budget_oracle(u32 sample)
{
	if (sample > 2047)
		return 90;
	return sample > 511 ? 40 : 10;
}

static void expect_commits(struct kunit *test, struct bk_cell *cell, u32 count)
{
	KUNIT_EXPECT_EQ(test, cell->counts.starts, count);
	KUNIT_EXPECT_EQ(test, cell->counts.snapshots, count);
	KUNIT_EXPECT_EQ(test, cell->counts.proposals, count);
	KUNIT_EXPECT_EQ(test, cell->counts.commits, count);
	KUNIT_EXPECT_EQ(test, cell->counts.revokes, count);
}

static void value_all_inputs(struct kunit *test)
{
	struct bk_test *t = make_fixture(test, false);
	struct bk_cell *a, *b;
	u32 sample, out;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	a = &t->pair->alarm.state;
	b = &t->pair->budget.state;
	for (sample = 0; sample <= 4095; sample++) {
		a->sample = sample;
		b->sample = sample;
		out = SENTINEL;
		KUNIT_ASSERT_EQ(test, bk_alarm_invoke_v3(&t->pair->alarm, &out), 0);
		KUNIT_ASSERT_EQ_MSG(test, out, alarm_oracle(sample), "alarm input %u", sample);
		KUNIT_ASSERT_EQ(test, a->output, out);
		KUNIT_ASSERT_EQ(test, a->counts.commits, sample + 1);
		KUNIT_ASSERT_EQ(test, b->counts.commits, sample);
		out = SENTINEL;
		KUNIT_ASSERT_EQ(test, bk_budget_invoke_v3(&t->pair->budget, &out), 0);
		KUNIT_ASSERT_EQ_MSG(test, out, budget_oracle(sample), "budget input %u", sample);
		KUNIT_ASSERT_EQ(test, b->output, out);
		KUNIT_ASSERT_EQ(test, b->counts.commits, sample + 1);
		KUNIT_ASSERT_EQ(test, a->output, alarm_oracle(sample));
	}
	expect_commits(test, a, 4096);
	expect_commits(test, b, 4096);
}

static void value_read_denied(struct kunit *test)
{
	struct bk_test *t = make_fixture(test, false);
	struct bk_cell *a;
	u32 out = SENTINEL;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	a = &t->pair->alarm.state;
	a->sample = 4095;
	a->may_read = false;
	KUNIT_EXPECT_EQ(test, bk_alarm_invoke_v3(&t->pair->alarm, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, a->policy_status, (s64)-EACCES);
	KUNIT_EXPECT_EQ(test, a->counts.snapshots, 1U);
	KUNIT_EXPECT_EQ(test, a->counts.proposals, 0U);
	KUNIT_EXPECT_EQ(test, a->counts.commits, 0U);
	KUNIT_EXPECT_EQ(test, a->counts.revokes, 1U);
	KUNIT_EXPECT_EQ(test, a->output, 0U);
	KUNIT_EXPECT_EQ(test, out, SENTINEL);
}

static void value_update_denied(struct kunit *test)
{
	struct bk_test *t = make_fixture(test, false);
	struct bk_cell *b;
	u32 out;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	b = &t->pair->budget.state;
	KUNIT_ASSERT_EQ(test, bk_budget_invoke_v3(&t->pair->budget, &out), 0);
	b->sample = 4095;
	b->may_update = false;
	out = SENTINEL;
	KUNIT_EXPECT_EQ(test, bk_budget_invoke_v3(&t->pair->budget, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, b->policy_status, (s64)-EACCES);
	KUNIT_EXPECT_EQ(test, b->counts.snapshots, 2U);
	KUNIT_EXPECT_EQ(test, b->counts.proposals, 2U);
	KUNIT_EXPECT_EQ(test, b->counts.commits, 1U);
	KUNIT_EXPECT_EQ(test, b->counts.revokes, 2U);
	KUNIT_EXPECT_EQ(test, b->output, budget_oracle(0));
	KUNIT_EXPECT_EQ(test, out, SENTINEL);
}

static void value_bad_sample(struct kunit *test)
{
	struct bk_test *t = make_fixture(test, false);
	struct bk_cell *b;
	u32 out = SENTINEL;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	b = &t->pair->budget.state;
	b->sample = 4096;
	KUNIT_EXPECT_EQ(test, bk_budget_invoke_v3(&t->pair->budget, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, b->policy_status, (s64)-ERANGE);
	KUNIT_EXPECT_EQ(test, b->counts.proposals, 0U);
	KUNIT_EXPECT_EQ(test, b->counts.commits, 0U);
	KUNIT_EXPECT_EQ(test, b->counts.revokes, 1U);
	KUNIT_EXPECT_EQ(test, b->output, 0U);
	KUNIT_EXPECT_EQ(test, out, SENTINEL);
}

static void value_session_denials(struct kunit *test)
{
	struct bk_test *t = make_fixture(test, false);
	struct bk_denials errors = { };
	struct bk_cell *a, *b;
	u32 out = SENTINEL;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	a = &t->pair->alarm.state;
	b = &t->pair->budget.state;
	KUNIT_ASSERT_EQ(test, bk_test_denials(t->pair, &errors, &out), 0);
	KUNIT_EXPECT_EQ(test, errors.recursive, -EBUSY);
	KUNIT_EXPECT_EQ(test, errors.nested, -EBUSY);
	KUNIT_EXPECT_TRUE(test, errors.advanced);
	KUNIT_EXPECT_EQ(test, errors.wrong_domain, -EPROTO);
	KUNIT_EXPECT_EQ(test, errors.reordered, -EPROTO);
	KUNIT_EXPECT_EQ(test, errors.stale, -ESTALE);
	KUNIT_EXPECT_EQ(test, errors.duplicate_snapshot, -EPROTO);
	KUNIT_EXPECT_EQ(test, errors.alarm_range, -ERANGE);
	KUNIT_EXPECT_EQ(test, errors.budget_range, -ERANGE);
	KUNIT_EXPECT_EQ(test, errors.duplicate_proposal, -EPROTO);
	KUNIT_EXPECT_EQ(test, errors.bad_return, -EPROTO);
	KUNIT_EXPECT_EQ(test, errors.exhausted, -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, out, SENTINEL);
	KUNIT_EXPECT_EQ(test, a->counts.revokes, 3U);
	KUNIT_EXPECT_EQ(test, b->counts.revokes, 3U);
	KUNIT_EXPECT_EQ(test, a->counts.commits, 0U);
	KUNIT_EXPECT_EQ(test, b->counts.commits, 0U);
	KUNIT_EXPECT_EQ(test, a->output, 0U);
	KUNIT_EXPECT_EQ(test, b->output, 0U);
	KUNIT_EXPECT_EQ(test, bk_budget_invoke_v3(&t->pair->budget, &out), 0);
	KUNIT_EXPECT_EQ(test, out, budget_oracle(0));
}

static int alarm_task(void *data)
{
	struct bk_test *t = data;

	t->alarm.ret = bk_alarm_invoke_v3(&t->pair->alarm, &t->alarm.out);
	complete(&t->alarm.done);
	return 0;
}

static int budget_task(void *data)
{
	struct bk_test *t = data;

	t->budget.ret = bk_budget_invoke_v3(&t->pair->budget, &t->budget.out);
	complete(&t->budget.done);
	return 0;
}

static int unbind_task(void *data)
{
	struct bk_test *t = data;

	device_release_driver(&t->pdev->dev);
	complete(&t->remove.done);
	return 0;
}

static int start_job(struct bk_test *t, struct bk_job *job, int (*fn)(void *))
{
	struct task_struct *task;

	init_completion(&job->done);
	job->out = SENTINEL;
	task = kthread_create(fn, t, "bk-value");
	if (IS_ERR(task))
		return PTR_ERR(task);
	job->task = get_task_struct(task);
	wake_up_process(task);
	return 0;
}

static void value_overlapping_tasks(struct kunit *test)
{
	struct bk_test *t = make_fixture(test, false);
	struct bk_cell *a, *b;
	u32 out = SENTINEL;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	a = &t->pair->alarm.state;
	b = &t->pair->budget.state;
	a->sample = 4095;
	b->sample = 1024;
	a->pause = true;
	b->pause = true;
	KUNIT_ASSERT_EQ(test, start_job(t, &t->alarm, alarm_task), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&a->proposed, STEP_TIMEOUT), 0UL);
	KUNIT_ASSERT_EQ(test, start_job(t, &t->budget, budget_task), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&b->proposed, STEP_TIMEOUT), 0UL);
	KUNIT_EXPECT_EQ(test, bk_test_foreign(&t->pair->alarm), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_alarm_invoke_v3(&t->pair->alarm, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, bk_budget_invoke_v3(&t->pair->budget, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, out, SENTINEL);
	KUNIT_EXPECT_EQ(test, a->output, 0U);
	KUNIT_EXPECT_EQ(test, b->output, 0U);
	complete(&b->resume);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->budget.done, STEP_TIMEOUT), 0UL);
	KUNIT_EXPECT_EQ(test, t->budget.ret, 0);
	KUNIT_EXPECT_EQ(test, t->budget.out, budget_oracle(1024));
	KUNIT_EXPECT_EQ(test, b->output, t->budget.out);
	KUNIT_EXPECT_EQ(test, a->output, 0U);
	complete(&a->resume);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->alarm.done, STEP_TIMEOUT), 0UL);
	KUNIT_EXPECT_EQ(test, t->alarm.ret, 0);
	KUNIT_EXPECT_EQ(test, t->alarm.out, alarm_oracle(4095));
	KUNIT_EXPECT_EQ(test, a->output, t->alarm.out);
	expect_commits(test, a, 1);
	expect_commits(test, b, 1);
	a->pause = false;
	a->sample = 0;
	KUNIT_EXPECT_EQ(test, bk_alarm_invoke_v3(&t->pair->alarm, &out), 0);
	KUNIT_EXPECT_EQ(test, out, alarm_oracle(0));
	expect_commits(test, a, 2);
}

static void expect_unbind(struct kunit *test, int error)
{
	struct bk_test *t = make_fixture(test, false);
	struct bk_cell *a;
	u32 out = SENTINEL;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	a = &t->pair->alarm.state;
	a->sample = 4095;
	a->proposal_error = error;
	a->pause = true;
	KUNIT_ASSERT_EQ(test, start_job(t, &t->alarm, alarm_task), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&a->proposed, STEP_TIMEOUT), 0UL);
	KUNIT_ASSERT_EQ(test, start_job(t, &t->remove, unbind_task), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->pair->closing, STEP_TIMEOUT), 0UL);
	KUNIT_EXPECT_FALSE(test, completion_done(&t->pair->drained));
	KUNIT_EXPECT_FALSE(test, completion_done(&t->remove.done));
	KUNIT_EXPECT_EQ(test, bk_alarm_invoke_v3(&t->pair->alarm, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_budget_invoke_v3(&t->pair->budget, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, SENTINEL);
	complete(&a->resume);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->alarm.done, STEP_TIMEOUT), 0UL);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->remove.done, STEP_TIMEOUT), 0UL);
	KUNIT_EXPECT_TRUE(test, completion_done(&t->pair->drained));
	KUNIT_EXPECT_FALSE(test, a->timed_out);
	KUNIT_EXPECT_EQ(test, a->policy_status, (s64)error);
	KUNIT_EXPECT_EQ(test, t->alarm.ret, error ?: -ENODEV);
	KUNIT_EXPECT_EQ(test, t->alarm.out, SENTINEL);
	KUNIT_EXPECT_EQ(test, a->output, 0U);
	KUNIT_EXPECT_EQ(test, a->counts.snapshots, 1U);
	KUNIT_EXPECT_EQ(test, a->counts.proposals, 1U);
	KUNIT_EXPECT_EQ(test, a->counts.commits, 0U);
	KUNIT_EXPECT_EQ(test, a->counts.revokes, 1U);
	KUNIT_EXPECT_EQ(test, t->pair->budget.state.counts.starts, 0U);
	KUNIT_EXPECT_EQ(test, bk_pair_releases(t->pdev), 1U);
	KUNIT_EXPECT_EQ(test, bk_alarm_invoke_v3(&t->pair->alarm, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, SENTINEL);
}

static void value_remove_pending(struct kunit *test)
{
	expect_unbind(test, 0);
}

static void value_first_error(struct kunit *test)
{
	expect_unbind(test, -EIO);
}

static void value_failed_probe(struct kunit *test)
{
	struct bk_test *t = make_fixture(test, true);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	KUNIT_EXPECT_NULL(test, t->pair);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(t->pdev));
	KUNIT_EXPECT_EQ(test, bk_pair_releases(t->pdev), 1U);
}

static void value_shutdown_remove(struct kunit *test)
{
	struct bk_test *t = make_fixture(test, false);
	struct device *dev;
	u32 out = SENTINEL;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	dev = &t->pdev->dev;
	device_lock(dev);
	if (dev->driver)
		to_platform_driver(dev->driver)->shutdown(t->pdev);
	device_unlock(dev);
	KUNIT_EXPECT_TRUE(test, completion_done(&t->pair->drained));
	KUNIT_EXPECT_EQ(test, bk_pair_releases(t->pdev), 0U);
	KUNIT_EXPECT_EQ(test, bk_budget_invoke_v3(&t->pair->budget, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, SENTINEL);
	device_release_driver(dev);
	KUNIT_EXPECT_EQ(test, bk_pair_releases(t->pdev), 1U);
}

static struct kunit_case value_cases[] = {
	KUNIT_CASE(value_all_inputs),
	KUNIT_CASE(value_read_denied),
	KUNIT_CASE(value_update_denied),
	KUNIT_CASE(value_bad_sample),
	KUNIT_CASE(value_session_denials),
	KUNIT_CASE(value_overlapping_tasks),
	KUNIT_CASE(value_remove_pending),
	KUNIT_CASE(value_first_error),
	KUNIT_CASE(value_failed_probe),
	KUNIT_CASE(value_shutdown_remove),
	{ }
};

static struct kunit_suite value_suite = {
	.name = "blood-scoped-value",
	.test_cases = value_cases,
};
kunit_test_suite(value_suite);
