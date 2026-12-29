// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/srcu_pair.h>
#include <linux/blood/tcg_guest.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/sched/task.h>

BK_VIEW_BIND(pair_route, bk_view_route_v1, BK_VIEW_SRCU)

struct route_pair {
	struct bk_srcu_pair pair;
	struct bk_view_pause gate;
	struct task_struct *reader;
	u16 *offer;
	int retained, joined;
};

static bool pair_sleepable(void)
{
	return in_task() && !irqs_disabled() && !in_atomic() &&
	       !preempt_count() && !rcu_preempt_depth();
}

static int pair_reader(void *data)
{
	struct route_pair *f = data;

	if (!pair_sleepable())
		return -EPERM;
	f->retained = pair_route(&f->pair.view, 1, &f->gate);
	return pair_sleepable() ? 0 : -EUCLEAN;
}

static void pair_join(struct route_pair *f)
{
	if (!f->reader)
		return;
	complete(&f->gate.resume);
	f->joined = kthread_stop_put(f->reader);
	f->reader = NULL;
}

static void pair_cleanup(void *data)
{
	struct route_pair *f = data;

	pair_join(f);
	bk_view_close(&f->pair.view);
	kfree(f->offer);
	f->offer = NULL;
}

static int pair_init(struct kunit *test)
{
	struct route_pair *f;

	if (!pair_sleepable() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	init_completion(&f->gate.entered);
	init_completion(&f->gate.resume);
	test->priv = f;
	return kunit_add_action_or_reset(test, pair_cleanup, f);
}

static int pair_open(struct route_pair *f)
{
	f->offer = kmalloc(sizeof(*f->offer), GFP_KERNEL);
	if (!f->offer)
		return -ENOMEM;
	*f->offer = 0x4b00;
	return bk_view_open(&f->pair.view, BK_VIEW_SRCU, 0x2507);
}

static void pair_final(struct kunit *test)
{
	struct route_pair *f = test->priv;
	struct bk_rcu_view *v = &f->pair.view;

	KUNIT_EXPECT_NULL(test, f->reader);
	KUNIT_EXPECT_NULL(test, f->offer);
	KUNIT_EXPECT_NULL(test, f->pair.old);
	KUNIT_EXPECT_NULL(test, v->retired);
	KUNIT_EXPECT_FALSE(test, v->live);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->pair.old_drops), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&v->drops), 1);
	KUNIT_EXPECT_EQ(test, pair_route(v, 1, NULL), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, bk_view_revoke(v), -ESHUTDOWN);
	KUNIT_EXPECT_TRUE(test, pair_sleepable());
}

static void pair_overlap(struct kunit *test, bool abort)
{
	struct route_pair *f = test->priv;
	struct bk_rcu_view *v = &f->pair.view;
	struct task_struct *reader;
	int ret = -ETIMEDOUT, fresh = 0, old_drops = -1, last_drops = -1;
	bool moved = false;

	KUNIT_ASSERT_EQ(test, pair_open(f), 0);
	KUNIT_ASSERT_EQ(test, pair_route(v, 0, NULL), 7);
	f->gate.cancel = abort;
	reader = kthread_create(pair_reader, f, "bk-route-pair");
	KUNIT_ASSERT_FALSE(test, IS_ERR(reader));
	get_task_struct(reader);
	f->reader = reader;
	wake_up_process(reader);

	/* The gate follows SRCU dereference and precedes the actual copy.
	 * Do not assert or wait for a grace period while holding the reader.
	 */
	if (wait_for_completion_timeout(&f->gate.entered, 2 * HZ)) {
		ret = bk_srcu_replace(&f->pair, &f->offer);
		moved = !f->offer;
		fresh = pair_route(v, 1, NULL);
		old_drops = atomic_read(&f->pair.old_drops);
		last_drops = atomic_read(&v->drops);
	}
	if (abort)
		kunit_release_action(test, pair_cleanup, f);
	else
		pair_join(f);

	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, moved);
	KUNIT_EXPECT_EQ(test, fresh, 75);
	KUNIT_EXPECT_EQ(test, old_drops, 0);
	KUNIT_EXPECT_EQ(test, last_drops, 0);
	KUNIT_EXPECT_EQ(test, f->joined, 0);
	KUNIT_EXPECT_EQ(test, f->retained, abort ? -ECANCELED : 37);
	if (!abort) {
		/* Drain A only. B remains published in the same live domain. */
		srcu_barrier(&v->srcu);
		KUNIT_EXPECT_NULL(test, f->pair.old);
		KUNIT_EXPECT_EQ(test, atomic_read(&f->pair.old_drops), 1);
		KUNIT_EXPECT_EQ(test, atomic_read(&v->drops), 0);
		KUNIT_EXPECT_EQ(test, pair_route(v, 1, NULL), 75);
		KUNIT_EXPECT_EQ(test, pair_route(v, 0, NULL), -ENODEV);
		KUNIT_EXPECT_EQ(test, bk_view_revoke(v), 0);
		KUNIT_EXPECT_EQ(test, pair_route(v, 1, NULL), -ENOENT);
		kunit_release_action(test, pair_cleanup, f);
	}
	pair_final(test);
}

static void live_route(struct kunit *test)
{
	pair_overlap(test, false);
}

static void abort_route(struct kunit *test)
{
	pair_overlap(test, true);
}

static void refused_route(struct kunit *test)
{
	struct route_pair *f = test->priv;
	struct bk_rcu_view *v = &f->pair.view;
	u16 *third;

	KUNIT_ASSERT_EQ(test, pair_open(f), 0);
	KUNIT_ASSERT_EQ(test, bk_srcu_replace(&f->pair, &f->offer), 0);
	KUNIT_ASSERT_NULL(test, f->offer);
	third = kmalloc(sizeof(*third), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, third);
	*third = 0x6301;
	f->offer = third;
	KUNIT_EXPECT_EQ(test, bk_srcu_replace(&f->pair, &f->offer), -EALREADY);
	KUNIT_ASSERT_PTR_EQ(test, f->offer, third);
	KUNIT_EXPECT_EQ(test, pair_route(v, 1, NULL), 75);
	KUNIT_ASSERT_EQ(test, bk_view_revoke(v), 0);
	KUNIT_EXPECT_EQ(test, bk_srcu_replace(&f->pair, &f->offer), -ESHUTDOWN);
	KUNIT_ASSERT_PTR_EQ(test, f->offer, third);
	KUNIT_EXPECT_EQ(test, *third, 0x6301);
	kunit_release_action(test, pair_cleanup, f);
	pair_final(test);
}

static struct kunit_case pair_cases[] = {
	KUNIT_CASE(live_route),
	KUNIT_CASE(abort_route),
	KUNIT_CASE(refused_route),
	{}
};

static struct kunit_suite pair_suite = {
	.name = "blood-srcu-replace",
	.init = pair_init,
	.test_cases = pair_cases,
};
kunit_test_suite(pair_suite);
MODULE_LICENSE("GPL");
