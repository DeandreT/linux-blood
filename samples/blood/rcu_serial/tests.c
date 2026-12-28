// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/blood/rcu_view.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/sched.h>

BK_VIEW_BIND(serial_route, bk_view_route_v1, BK_VIEW_SRCU)
BK_VIEW_BIND(serial_band, bk_view_band_v1, BK_VIEW_RCU)

static void serial_close(void *data)
{
	bk_view_close(data);
}

static int serial_init(struct kunit *test)
{
	struct bk_rcu_view *v;

	if (!in_task() || irqs_disabled() || in_atomic() || rcu_preempt_depth() ||
	    !bk_tcg_guest())
		return -EPERM;
	v = kunit_kzalloc(test, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	test->priv = v;
	/* The close action precedes owner deallocation even on assertion abort. */
	return kunit_add_action_or_reset(test, serial_close, v);
}

static void balanced(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
	KUNIT_EXPECT_EQ(test, preempt_count(), 0);
	KUNIT_EXPECT_EQ(test, rcu_preempt_depth(), 0);
}

static void serial_release(struct kunit *test)
{
	struct bk_rcu_view *v = test->priv;

	/* All reads have returned. The callback may already have run. */
	kunit_release_action(test, serial_close, v);
	KUNIT_EXPECT_FALSE(test, v->live);
	KUNIT_EXPECT_PTR_EQ(test, v->retired, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&v->drops), 1);
	KUNIT_EXPECT_EQ(test, bk_view_revoke(v), -ESHUTDOWN);
	balanced(test);
}

static void srcu_route(struct kunit *test)
{
	struct bk_rcu_view *v = test->priv;

	KUNIT_ASSERT_EQ(test, bk_view_open(v, BK_VIEW_SRCU, 0x00fe), 0);
	KUNIT_EXPECT_EQ(test, serial_route(v, 0, NULL), 254);
	balanced(test);
	KUNIT_EXPECT_EQ(test, serial_route(v, 1, NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, serial_route(v, 2, NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, serial_band(v, 0, NULL), -EINVAL);
	balanced(test);
	KUNIT_ASSERT_EQ(test, bk_view_revoke(v), 0);
	KUNIT_EXPECT_EQ(test, bk_view_revoke(v), -EALREADY);
	KUNIT_EXPECT_EQ(test, serial_route(v, 0, NULL), -ENOENT);
	balanced(test);
	serial_release(test);
	KUNIT_EXPECT_EQ(test, serial_route(v, 0, NULL), -ESHUTDOWN);
	balanced(test);
}

static void classic_band(struct kunit *test)
{
	struct bk_rcu_view *v = test->priv;

	KUNIT_ASSERT_EQ(test, bk_view_open(v, BK_VIEW_RCU, 0x2810), 0);
	KUNIT_EXPECT_EQ(test, serial_band(v, 15, NULL), 0);
	KUNIT_EXPECT_EQ(test, serial_band(v, 16, NULL), 1);
	KUNIT_EXPECT_EQ(test, serial_band(v, 40, NULL), 1);
	KUNIT_EXPECT_EQ(test, serial_band(v, 41, NULL), 2);
	balanced(test);
	KUNIT_EXPECT_EQ(test, serial_route(v, 0, NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_view_open(v, BK_VIEW_RCU, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, serial_band(v, 16, NULL), 1);
	balanced(test);
	KUNIT_ASSERT_EQ(test, bk_view_revoke(v), 0);
	KUNIT_EXPECT_EQ(test, bk_view_revoke(v), -EALREADY);
	KUNIT_EXPECT_EQ(test, serial_band(v, 16, NULL), -ENOENT);
	balanced(test);
	serial_release(test);
	KUNIT_EXPECT_EQ(test, serial_band(v, 16, NULL), -ESHUTDOWN);
	balanced(test);
}

static struct kunit_case serial_cases[] = {
	KUNIT_CASE(srcu_route),
	KUNIT_CASE(classic_band),
	{}
};

static struct kunit_suite serial_suite = {
	.name = "blood-rcu-serial",
	.init = serial_init,
	.test_cases = serial_cases,
};
kunit_test_suite(serial_suite);
MODULE_LICENSE("GPL");
