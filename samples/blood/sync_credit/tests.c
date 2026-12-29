// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/sync.h>
#include <linux/blood/tcg_guest.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/sched/task.h>

extern u64 bk_credit_urgent_v1(u64 event, u64 reply);
extern u64 bk_credit_idle_v1(u64 event, u64 reply);
extern u64 bk_sync_test_step_v1(u64 event, u64 reply);
BK_DEFINE_SYNC_RUNNER(urgent, bk_credit_urgent_v1)
BK_DEFINE_SYNC_RUNNER(idle_take, bk_credit_idle_v1)
BK_DEFINE_SYNC_RUNNER(legacy, bk_sync_test_step_v1)

#define RIGHT(op) BK_SYNC_RIGHT(BK_SYNC_##op)

/* Existing sync_kunit policy channels. */
enum { SNAPSHOT = 2, CANCEL_WAIT = 3, READ_SNAPSHOT = 5, FILL = 11 };

struct credit_fixture;

struct consumer {
	struct credit_fixture *fixture;
	struct task_struct *task;
	struct completion done;
	bool background;
	int status;
	s32 left;
};

struct credit_fixture {
	struct bk_sync service;
	struct bk_sync_ticket ticket;
	struct consumer users[2];
	struct completion first_done;
};

static int consume(void *data)
{
	struct consumer *u = data;
	struct credit_fixture *f = u->fixture;

	if (u->background)
		u->status = idle_take(&f->service, f, &f->ticket, 0, RIGHT(TAKE), &u->left);
	else
		u->status = urgent(&f->service, f, &f->ticket, 0, RIGHT(TAKE), &u->left);
	complete(&u->done);
	complete(&f->first_done);
	return 0;
}

static int close_users(struct credit_fixture *f)
{
	unsigned int i;

	bk_sync_revoke(&f->service, f);
	for (i = 0; i < ARRAY_SIZE(f->users); i++) {
		struct consumer *u = &f->users[i];

		if (u->task) {
			kthread_stop_put(u->task);
			u->task = NULL;
		}
	}
	return bk_sync_drain(&f->service, f);
}

static void release_credit(void *data)
{
	struct credit_fixture *f = data;

	close_users(f);
	mutex_destroy(&f->service.lock);
}

static int credit_init(struct kunit *test)
{
	struct credit_fixture *f;
	int ret;

	if (!bk_tcg_guest())
		return -EOPNOTSUPP;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	bk_sync_init(&f->service, f);
	init_completion(&f->first_done);
	ret = kunit_add_action_or_reset(test, release_credit, f);
	if (ret)
		return ret;
	test->priv = f;
	return bk_sync_open(&f->service, f, &f->ticket);
}

static bool observed(struct completion *done)
{
	return wait_for_completion_timeout(done, msecs_to_jiffies(1000)) != 0;
}

static int enroll(struct credit_fixture *f, unsigned int index, bool background)
{
	struct consumer *u = &f->users[index];
	struct task_struct *task;

	u->fixture = f;
	u->background = background;
	u->status = -EINPROGRESS;
	u->left = -1;
	init_completion(&u->done);
	task = kthread_create(consume, u, "bk-credit-%u", index);
	if (IS_ERR(task))
		return PTR_ERR(task);
	get_task_struct(task);
	u->task = task;
	wake_up_process(task);
	return observed(index ? &f->service.pair_queued : &f->service.first_queued) ?
		0 : -ETIMEDOUT;
}

static int replenish(struct credit_fixture *f, s32 *out)
{
	return urgent(&f->service, f, &f->ticket, 1, RIGHT(ADD), out);
}

static void one_winner(struct kunit *test)
{
	struct credit_fixture *f = test->priv;
	struct consumer *a = &f->users[0], *b = &f->users[1];
	s32 out;

	KUNIT_ASSERT_EQ(test, enroll(f, 0, false), 0);
	KUNIT_ASSERT_EQ(test, enroll(f, 1, false), 0);
	KUNIT_ASSERT_EQ(test, replenish(f, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 1);
	KUNIT_ASSERT_TRUE(test, observed(&f->first_done));
	KUNIT_ASSERT_EQ(test, bk_sync_revoke(&f->service, f), 0);
	KUNIT_ASSERT_TRUE(test, observed(&a->done));
	KUNIT_ASSERT_TRUE(test, observed(&b->done));
	KUNIT_ASSERT_EQ(test, close_users(f), 0);
	if (a->status)
		swap(a, b);
	KUNIT_EXPECT_EQ(test, a->status, 0);
	KUNIT_EXPECT_EQ(test, a->left, 0);
	KUNIT_EXPECT_EQ(test, b->status, -ENODEV);
	KUNIT_EXPECT_EQ(test, b->left, -1);
	KUNIT_EXPECT_EQ(test, f->service.counter, 0);
	KUNIT_EXPECT_EQ(test, f->service.active, 0U);
	KUNIT_EXPECT_EQ(test, f->service.queued, 0U);
}

static void reserve_and_refill(struct kunit *test)
{
	struct credit_fixture *f = test->priv;
	struct consumer *idle = &f->users[0], *front = &f->users[1];
	s32 out;

	/* The first queued waiter cannot use the first credit. */
	KUNIT_ASSERT_EQ(test, enroll(f, 0, true), 0);
	KUNIT_ASSERT_EQ(test, enroll(f, 1, false), 0);
	KUNIT_ASSERT_EQ(test, replenish(f, &out), 0);
	KUNIT_ASSERT_TRUE(test, observed(&front->done));
	KUNIT_ASSERT_EQ(test, front->status, 0);
	KUNIT_ASSERT_EQ(test, front->left, 0);
	KUNIT_EXPECT_FALSE(test, completion_done(&idle->done));
	KUNIT_ASSERT_EQ(test, replenish(f, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, replenish(f, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 2);
	KUNIT_ASSERT_TRUE(test, observed(&idle->done));
	KUNIT_ASSERT_EQ(test, close_users(f), 0);
	KUNIT_EXPECT_EQ(test, idle->status, 0);
	KUNIT_EXPECT_EQ(test, idle->left, 1);
	KUNIT_EXPECT_EQ(test, f->service.counter, 1);
}

static void preserve_snapshot(struct kunit *test)
{
	struct credit_fixture *f = test->priv;
	struct bk_sync *s = &f->service;
	s32 out;

	KUNIT_ASSERT_EQ(test, replenish(f, &out), 0);
	KUNIT_ASSERT_EQ(test, legacy(s, f, &f->ticket, SNAPSHOT, RIGHT(PUBLISH), &out), 0);
	KUNIT_ASSERT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, urgent(s, f, &f->ticket, 0, BK_SYNC_RIGHTS, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, idle_take(s, f, &f->ticket, 1, RIGHT(TAKE), &out), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, s->counter, 1);
	KUNIT_ASSERT_EQ(test, urgent(s, f, &f->ticket, 0, RIGHT(TAKE), &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_ASSERT_EQ(test, legacy(s, f, &f->ticket, READ_SNAPSHOT, RIGHT(WAIT), &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, s->counter, 0);
}

static void revoke_and_reopen(struct kunit *test)
{
	struct credit_fixture *f = test->priv;
	struct bk_sync_ticket old = f->ticket;
	struct bk_sync *s = &f->service;
	s32 out;

	KUNIT_ASSERT_EQ(test, replenish(f, &out), 0);
	KUNIT_ASSERT_EQ(test, enroll(f, 0, true), 0);
	KUNIT_ASSERT_EQ(test, bk_sync_revoke(s, f), 0);
	KUNIT_ASSERT_TRUE(test, observed(&f->users[0].done));
	KUNIT_ASSERT_EQ(test, close_users(f), 0);
	KUNIT_EXPECT_EQ(test, f->users[0].status, -ENODEV);
	KUNIT_EXPECT_EQ(test, f->users[0].left, -1);
	KUNIT_EXPECT_EQ(test, s->counter, 1);
	KUNIT_EXPECT_EQ(test, urgent(s, f, &old, 0, RIGHT(TAKE), &out), -ENODEV);
	KUNIT_ASSERT_EQ(test, bk_sync_open(s, f, &f->ticket), 0);
	KUNIT_EXPECT_EQ(test, s->counter, 0);
	KUNIT_ASSERT_EQ(test, replenish(f, &out), 0);
	KUNIT_EXPECT_EQ(test, urgent(s, f, &old, 0, RIGHT(TAKE), &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, s->counter, 1);
}

static void cancel_reserved(struct kunit *test)
{
	struct credit_fixture *f = test->priv;
	struct bk_sync *s = &f->service;
	s32 out;

	KUNIT_ASSERT_EQ(test, replenish(f, &out), 0);
	KUNIT_ASSERT_EQ(test, enroll(f, 0, true), 0);
	KUNIT_ASSERT_EQ(test, legacy(s, f, &f->ticket, CANCEL_WAIT, RIGHT(CANCEL), &out), 0);
	KUNIT_ASSERT_TRUE(test, observed(&f->users[0].done));
	KUNIT_ASSERT_EQ(test, close_users(f), 0);
	KUNIT_EXPECT_EQ(test, f->users[0].status, -ECANCELED);
	KUNIT_EXPECT_EQ(test, f->users[0].left, -1);
	KUNIT_EXPECT_EQ(test, s->counter, 1);
}

static void credit_bounds(struct kunit *test)
{
	struct credit_fixture *f = test->priv;
	struct bk_sync *s = &f->service;
	struct bk_sync_call ctx;
	struct bk_call call = { .entry = BK_SYNC_ENTRY, .bus = BK_SYNC_BUS };
	struct bk_request req = { .op = BK_SYNC_TAKE, .role = BK_SYNC_ROLE, .resume = 1 };
	s32 out;

	KUNIT_ASSERT_EQ(test, legacy(s, f, &f->ticket, FILL, RIGHT(ADD), &out), 0);
	KUNIT_EXPECT_EQ(test, replenish(f, &out), -ERANGE);
	KUNIT_ASSERT_EQ(test, bk_sync_begin(&ctx, s, f, &f->ticket, 0,
					    RIGHT(TAKE) | RIGHT(WAIT)), 0);
	/* No fatal assertion between begin and end. */
	KUNIT_EXPECT_EQ(test, bk_sync_dispatch(&ctx, &call, &req), -ERANGE);
	req.arg = BK_SYNC_MAX_MS + 1;
	KUNIT_EXPECT_EQ(test, bk_sync_dispatch(&ctx, &call, &req), -ERANGE);
	KUNIT_EXPECT_EQ(test, s->counter, 65535);
	req.arg = (8191U << 11) | BK_SYNC_MAX_MS;
	KUNIT_EXPECT_EQ(test, bk_sync_dispatch(&ctx, &call, &req), 65534);
	call.pc = 1;
	req.resume = 2;
	KUNIT_EXPECT_EQ(test, bk_sync_dispatch(&ctx, &call, &req), -EPROTO);
	req.op = BK_SYNC_WAIT;
	req.arg = 1;
	KUNIT_EXPECT_EQ(test, bk_sync_dispatch(&ctx, &call, &req), -EPROTO);
	bk_sync_end(&ctx);
	KUNIT_EXPECT_EQ(test, s->counter, 65534);
}

static struct kunit_case credit_cases[] = {
	KUNIT_CASE(one_winner),
	KUNIT_CASE(reserve_and_refill),
	KUNIT_CASE(preserve_snapshot),
	KUNIT_CASE(revoke_and_reopen),
	KUNIT_CASE(cancel_reserved),
	KUNIT_CASE(credit_bounds),
	{}
};

static struct kunit_suite credit_suite = {
	.name = "blood-sync-credit",
	.init = credit_init,
	.test_cases = credit_cases,
};
kunit_test_suite(credit_suite);
