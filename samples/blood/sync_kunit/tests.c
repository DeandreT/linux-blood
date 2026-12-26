// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/sync.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/sched/task.h>

extern u64 bk_sync_test_step_v1(u64 event, u64 reply);
BK_DEFINE_SYNC_RUNNER(sync_run, bk_sync_test_step_v1)

enum action_id {
	WAIT_PAIR, UPDATE, PUBLISH, CANCEL, TASK_FLAGS, SHORT_WAIT,
	CAS_SET, CAS_MISS, LOAD_CELL, DECREMENT, READ_COUNT, ADD_MAX,
};

#define RIGHT(op) BK_SYNC_RIGHT(BK_SYNC_##op)

/* The native caller grants rights separately from the policy's channel. */
static const u16 grants[] = {
	[WAIT_PAIR] = RIGHT(TASK) | RIGHT(WAIT),
	[UPDATE] = RIGHT(ADD) | RIGHT(SUB),
	[PUBLISH] = RIGHT(PUBLISH),
	[CANCEL] = RIGHT(CANCEL),
	[TASK_FLAGS] = RIGHT(TASK),
	[SHORT_WAIT] = RIGHT(WAIT),
	[CAS_SET] = RIGHT(CMPXCHG),
	[CAS_MISS] = RIGHT(CMPXCHG),
	[LOAD_CELL] = RIGHT(LOAD),
	[DECREMENT] = RIGHT(SUB),
	[READ_COUNT] = RIGHT(COUNTER),
	[ADD_MAX] = RIGHT(ADD),
};

struct sync_fixture;

struct sync_worker {
	struct sync_fixture *fixture;
	struct task_struct *task;
	struct completion done;
	s32 value;
	int status;
};

struct sync_fixture {
	struct bk_sync service;
	struct bk_sync_ticket ticket;
	struct sync_worker workers[2];
	unsigned int joined;
};

static int invoke(struct sync_fixture *f, enum action_id id, s32 *out)
{
	return sync_run(&f->service, f, &f->ticket, id, grants[id], out);
}

static int run_waiter(void *data)
{
	struct sync_worker *w = data;

	w->status = invoke(w->fixture, WAIT_PAIR, &w->value);
	complete(&w->done);
	return 0;
}

static void close_workers(struct sync_fixture *f)
{
	unsigned int i;

	bk_sync_revoke(&f->service, f);
	for (i = 0; i < ARRAY_SIZE(f->workers); i++) {
		struct sync_worker *w = &f->workers[i];

		if (!w->task)
			continue;
		/* A completed worker can exit before its owner starts the join. */
		kthread_stop_put(w->task);
		w->task = NULL;
		f->joined++;
	}
}

static void release_fixture(void *data)
{
	struct sync_fixture *f = data;

	close_workers(f);
	/* All possible callers are now joined or on this very test thread. */
	mutex_destroy(&f->service.lock);
}

static int sync_fixture_init(struct kunit *test)
{
	struct sync_fixture *f;
	int ret;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	bk_sync_init(&f->service, f);
	/* Register after allocation and before any task exists. KUnit releases
	 * actions in reverse order, including on a fatal assertion.
	 */
	ret = kunit_add_action_or_reset(test, release_fixture, f);
	if (ret)
		return ret;
	test->priv = f;
	return bk_sync_open(&f->service, f, &f->ticket);
}

static int start_pair(struct sync_fixture *f, bool fail_second)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(f->workers); i++) {
		struct sync_worker *w = &f->workers[i];
		struct task_struct *task;

		if (fail_second && i == 1) {
			ret = -ENOMEM;
			goto unwind;
		}
		w->fixture = f;
		w->value = -99;
		w->status = -EINPROGRESS;
		init_completion(&w->done);
		task = kthread_create(run_waiter, w, "bk-sync-%u", i);
		if (IS_ERR(task)) {
			ret = PTR_ERR(task);
			goto unwind;
		}
		get_task_struct(task);
		w->task = task;
		wake_up_process(task);
		if (!wait_for_completion_timeout(i ? &f->service.pair_queued :
						 &f->service.first_queued,
						 msecs_to_jiffies(500))) {
			ret = -ETIMEDOUT;
			goto unwind;
		}
	}
	return 0;
unwind:
	close_workers(f);
	return ret;
}

/* Both completions must precede one shared deadline shorter than either
 * policy's sleep. A stranded waiter cannot pass on its own timeout.
 */
static void expect_pair(struct kunit *test, int status, s32 value)
{
	struct sync_fixture *f = test->priv;
	unsigned long deadline = jiffies + msecs_to_jiffies(500);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(f->workers); i++) {
		struct sync_worker *w = &f->workers[i];
		unsigned long now = jiffies;

		KUNIT_ASSERT_TRUE(test, time_before(now, deadline));
		KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&w->done, deadline - now),
				0UL);
		KUNIT_EXPECT_EQ(test, w->status, status);
		KUNIT_EXPECT_EQ(test, w->value, value);
	}
	close_workers(f);
	KUNIT_EXPECT_EQ(test, f->joined, 2U);
	KUNIT_EXPECT_EQ(test, bk_sync_drain(&f->service, f), 0);
}

static void atomic_and_counter(struct kunit *test)
{
	struct sync_fixture *f = test->priv;
	s32 out = -99;

	KUNIT_EXPECT_EQ(test, sync_run(&f->service, f, &f->ticket, CAS_SET,
				      RIGHT(LOAD), &out), -EACCES);
	KUNIT_EXPECT_EQ(test, out, -99);
	KUNIT_ASSERT_EQ(test, invoke(f, CAS_SET, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_ASSERT_EQ(test, invoke(f, CAS_MISS, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 4095);
	KUNIT_ASSERT_EQ(test, invoke(f, LOAD_CELL, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 4095);
	KUNIT_EXPECT_EQ(test, invoke(f, DECREMENT, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, out, 4095);
	KUNIT_ASSERT_EQ(test, invoke(f, UPDATE, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 42);
	KUNIT_EXPECT_EQ(test, invoke(f, ADD_MAX, &out), -ERANGE);
	KUNIT_ASSERT_EQ(test, invoke(f, READ_COUNT, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 42);
}

static void publish_two(struct kunit *test)
{
	struct sync_fixture *f = test->priv;
	s32 out;

	KUNIT_ASSERT_EQ(test, start_pair(f, false), 0);
	KUNIT_ASSERT_EQ(test, invoke(f, UPDATE, &out), 0);
	KUNIT_ASSERT_EQ(test, invoke(f, PUBLISH, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 42);
	KUNIT_ASSERT_EQ(test, invoke(f, DECREMENT, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 41);
	KUNIT_EXPECT_EQ(test, invoke(f, PUBLISH, &out), -EALREADY);
	KUNIT_ASSERT_EQ(test, invoke(f, SHORT_WAIT, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 42);
	expect_pair(test, 0, 42);
}

static void cancel_two(struct kunit *test)
{
	struct sync_fixture *f = test->priv;
	s32 out;

	KUNIT_ASSERT_EQ(test, start_pair(f, false), 0);
	KUNIT_ASSERT_EQ(test, invoke(f, CANCEL, &out), 0);
	KUNIT_ASSERT_EQ(test, invoke(f, TASK_FLAGS, &out), 0);
	KUNIT_EXPECT_TRUE(test, out & BIT(2));
	KUNIT_EXPECT_EQ(test, invoke(f, PUBLISH, &out), -ECANCELED);
	KUNIT_EXPECT_EQ(test, invoke(f, SHORT_WAIT, &out), -ECANCELED);
	expect_pair(test, -ECANCELED, -99);
}

static void timeout_and_reopen(struct kunit *test)
{
	struct sync_fixture *f = test->priv;
	struct bk_sync_ticket old = f->ticket;
	s32 out = -99;

	KUNIT_EXPECT_EQ(test, invoke(f, SHORT_WAIT, &out), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, out, -99);
	KUNIT_EXPECT_EQ(test, bk_sync_drain(&f->service, f), -EBUSY);
	KUNIT_EXPECT_EQ(test, bk_sync_revoke(&f->service, &old), -ENODEV);
	KUNIT_ASSERT_EQ(test, bk_sync_revoke(&f->service, f), 0);
	KUNIT_EXPECT_EQ(test, invoke(f, READ_COUNT, &out), -ENODEV);
	KUNIT_ASSERT_EQ(test, bk_sync_drain(&f->service, f), 0);
	KUNIT_ASSERT_EQ(test, bk_sync_open(&f->service, f, &f->ticket), 0);
	KUNIT_EXPECT_EQ(test, sync_run(&f->service, f, &old, READ_COUNT,
				      RIGHT(COUNTER), &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, out, -99);
	KUNIT_ASSERT_EQ(test, invoke(f, READ_COUNT, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
}

static void detach_two(struct kunit *test)
{
	struct sync_fixture *f = test->priv;
	s32 out = -99;

	KUNIT_ASSERT_EQ(test, start_pair(f, false), 0);
	KUNIT_ASSERT_EQ(test, bk_sync_revoke(&f->service, f), 0);
	KUNIT_EXPECT_EQ(test, invoke(f, TASK_FLAGS, &out), -ENODEV);
	/* Drain the admitted calls before collecting or stopping either task. */
	KUNIT_ASSERT_EQ(test, bk_sync_drain(&f->service, f), 0);
	expect_pair(test, -ENODEV, -99);
}

static void failed_second_start(struct kunit *test)
{
	struct sync_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, start_pair(f, true), -ENOMEM);
	KUNIT_EXPECT_EQ(test, f->joined, 1U);
	KUNIT_EXPECT_PTR_EQ(test, f->workers[0].task, NULL);
	KUNIT_EXPECT_PTR_EQ(test, f->workers[1].task, NULL);
	KUNIT_EXPECT_TRUE(test, completion_done(&f->workers[0].done));
	KUNIT_EXPECT_EQ(test, f->workers[0].status, -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_sync_drain(&f->service, f), 0);
}

static struct kunit_case sync_cases[] = {
	KUNIT_CASE(atomic_and_counter),
	KUNIT_CASE(publish_two),
	KUNIT_CASE(cancel_two),
	KUNIT_CASE(timeout_and_reopen),
	KUNIT_CASE(detach_two),
	KUNIT_CASE(failed_second_start),
	{}
};

static struct kunit_suite sync_suite = {
	.name = "blood-sync",
	.init = sync_fixture_init,
	.test_cases = sync_cases,
};
kunit_test_suite(sync_suite);
MODULE_LICENSE("GPL");
