// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/blood/rcu_view.h>
#include <linux/blood/tcg_guest.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/sched/task.h>

BK_VIEW_BIND(overlap_route, bk_view_route_v1, BK_VIEW_SRCU)

struct route_overlap {
	struct bk_rcu_view view;
	struct bk_view_pause gate;
	struct task_struct *reader;
	int decision;
	int joined;
};

static bool sleepable_task(void)
{
	return in_task() && !irqs_disabled() && !in_atomic() &&
	       !preempt_count() && !rcu_preempt_depth();
}

static int decide_route(void *data)
{
	struct route_overlap *f = data;

	if (!sleepable_task())
		return -EPERM;
	f->decision = overlap_route(&f->view, 1, &f->gate);
	return sleepable_task() ? 0 : -EUCLEAN;
}

/* Registered before opening. The worker can already have exited on timeout. */
static void finish_overlap(void *data)
{
	struct route_overlap *f = data;

	if (f->reader) {
		complete(&f->gate.resume);
		f->joined = kthread_stop_put(f->reader);
		f->reader = NULL;
	}
	bk_view_close(&f->view);
}

static int overlap_init(struct kunit *test)
{
	struct route_overlap *f;

	if (!sleepable_task() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	init_completion(&f->gate.entered);
	init_completion(&f->gate.resume);
	test->priv = f;
	return kunit_add_action_or_reset(test, finish_overlap, f);
}

static void observe_revoke(struct kunit *test, bool cancel)
{
	struct route_overlap *f = test->priv;
	struct bk_rcu_view *v = &f->view;
	struct task_struct *reader;
	unsigned long entered;
	int first = -EINVAL, second = -EINVAL, fresh = 0, drops = -1;

	KUNIT_ASSERT_EQ(test, bk_view_open(v, BK_VIEW_SRCU, 0x2507), 0);
	KUNIT_ASSERT_EQ(test, overlap_route(v, 0, NULL), 7);
	f->gate.cancel = cancel;
	reader = kthread_create(decide_route, f, "bk-srcu-reader");
	KUNIT_ASSERT_FALSE(test, IS_ERR(reader));
	get_task_struct(reader);
	f->reader = reader;
	wake_up_process(reader);

	/* entered follows dereference and precedes the protected word copy. */
	entered = wait_for_completion_timeout(&f->gate.entered, 2 * HZ);
	if (entered) {
		first = bk_view_revoke(v);
		second = bk_view_revoke(v);
		fresh = overlap_route(v, 1, NULL);
		drops = atomic_read(&v->drops);
	}
	/* No assertion, join or grace-period wait with the gate closed. */
	kunit_release_action(test, finish_overlap, f);
	KUNIT_ASSERT_NE(test, entered, 0UL);
	KUNIT_EXPECT_EQ(test, first, 0);
	KUNIT_EXPECT_EQ(test, second, -EALREADY);
	KUNIT_EXPECT_EQ(test, fresh, -ENOENT);
	KUNIT_EXPECT_EQ(test, drops, 0);
	KUNIT_EXPECT_PTR_EQ(test, f->reader, NULL);
	KUNIT_EXPECT_EQ(test, f->joined, 0);
	KUNIT_EXPECT_EQ(test, f->decision, cancel ? -ECANCELED : 37);
	KUNIT_EXPECT_EQ(test, atomic_read(&v->drops), 1);
	KUNIT_EXPECT_PTR_EQ(test, v->retired, NULL);
	KUNIT_EXPECT_FALSE(test, v->live);
	KUNIT_EXPECT_EQ(test, overlap_route(v, 1, NULL), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, bk_view_revoke(v), -ESHUTDOWN);
	KUNIT_EXPECT_TRUE(test, sleepable_task());
}

static void retained_route(struct kunit *test)
{
	observe_revoke(test, false);
}

static void cancelled_route(struct kunit *test)
{
	observe_revoke(test, true);
}

static struct kunit_case overlap_cases[] = {
	KUNIT_CASE(retained_route),
	KUNIT_CASE(cancelled_route),
	{}
};

static struct kunit_suite overlap_suite = {
	.name = "blood-srcu-overlap",
	.init = overlap_init,
	.test_cases = overlap_cases,
};
kunit_test_suite(overlap_suite);
MODULE_LICENSE("GPL");
