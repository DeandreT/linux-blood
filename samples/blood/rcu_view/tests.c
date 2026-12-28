// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/bits.h>
#include <linux/blood/rcu_view.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/workqueue.h>

BK_VIEW_BIND(read_band, bk_view_band_v1, BK_VIEW_RCU)
BK_VIEW_BIND(read_route, bk_view_route_v1, BK_VIEW_SRCU)

struct view_fixture {
	struct bk_rcu_view view;
	struct bk_view_pause pause;
	struct work_struct reader;
	int decision;
	bool started;
};

static void view_reader(struct work_struct *work)
{
	struct view_fixture *f = container_of(work, struct view_fixture, reader);

	f->decision = read_route(&f->view, 1, &f->pause);
}

/* Also runs on assertion abort. A timeout never authorizes early free. */
static void view_finish(void *data)
{
	struct view_fixture *f = data;

	if (f->started) {
		complete(&f->pause.resume);
		flush_work(&f->reader);
		f->started = false;
	}
	bk_view_close(&f->view);
}

static int view_init(struct kunit *test)
{
	struct view_fixture *f;

	if (!bk_tcg_guest() || irqs_disabled() || in_atomic())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	init_completion(&f->pause.entered);
	init_completion(&f->pause.resume);
	INIT_WORK(&f->reader, view_reader);
	test->priv = f;
	return kunit_add_action_or_reset(test, view_finish, f);
}

static void band_limits(struct kunit *test)
{
	struct view_fixture *f = test->priv;
	struct bk_rcu_view *v = &f->view;
	int depth = preempt_count();

	KUNIT_ASSERT_EQ(test, bk_view_open(v, BK_VIEW_RCU, 0x2810), 0);
	KUNIT_EXPECT_EQ(test, read_band(v, 15, NULL), 0);
	KUNIT_EXPECT_EQ(test, read_band(v, 16, NULL), 1);
	KUNIT_EXPECT_EQ(test, read_band(v, 40, NULL), 1);
	KUNIT_EXPECT_EQ(test, read_band(v, 41, NULL), 2);
	KUNIT_EXPECT_EQ(test, read_route(v, 0, NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, read_band(v, 1, &f->pause), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_view_revoke(v), 0);
	KUNIT_EXPECT_EQ(test, read_band(v, 16, NULL), -ENOENT);
	KUNIT_EXPECT_EQ(test, preempt_count(), depth);
	view_finish(f);
	KUNIT_EXPECT_EQ(test, atomic_read(&v->drops), 1);
	KUNIT_EXPECT_EQ(test, read_band(v, 16, NULL), -ESHUTDOWN);
}

static void invalid_band(struct kunit *test)
{
	struct view_fixture *f = test->priv;
	int depth = preempt_count();

	KUNIT_ASSERT_EQ(test, bk_view_open(&f->view, BK_VIEW_RCU, 0x0102), 0);
	KUNIT_EXPECT_EQ(test, read_band(&f->view, 2, NULL), -ERANGE);
	KUNIT_EXPECT_EQ(test, preempt_count(), depth);
	view_finish(f); /* Implicit revoke after policy failure. */
	KUNIT_EXPECT_EQ(test, atomic_read(&f->view.drops), 1);
}

static void route_filter(struct kunit *test)
{
	struct view_fixture *f = test->priv;
	struct bk_rcu_view *v = &f->view;

	KUNIT_ASSERT_EQ(test, bk_view_open(v, BK_VIEW_SRCU, 0x00fe), 0);
	KUNIT_EXPECT_EQ(test, read_route(v, 0, NULL), 254);
	KUNIT_EXPECT_EQ(test, read_route(v, 1, NULL), -ENODEV);
	KUNIT_EXPECT_EQ(test, read_route(v, 2, NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, read_band(v, 0, NULL), -EINVAL);
	view_finish(f);
	KUNIT_EXPECT_EQ(test, atomic_read(&v->drops), 1);
	KUNIT_EXPECT_EQ(test, bk_view_open(v, BK_VIEW_SRCU, 1), -EINVAL);
}

static void view_overlap(struct kunit *test, bool cancel)
{
	struct view_fixture *f = test->priv;
	struct bk_rcu_view *v = &f->view;
	unsigned long entered;
	int revoked = -EINVAL, again = -EINVAL, fresh = 0, drops = -1;

	KUNIT_ASSERT_EQ(test, bk_view_open(v, BK_VIEW_SRCU, 0x2507), 0);
	KUNIT_ASSERT_EQ(test, read_route(v, 0, NULL), 7);
	f->pause.cancel = cancel;
	f->started = schedule_work(&f->reader);
	KUNIT_ASSERT_TRUE(test, f->started);
	entered = wait_for_completion_timeout(&f->pause.entered, 2 * HZ);
	if (entered) {
		revoked = bk_view_revoke(v);
		again = bk_view_revoke(v);
		fresh = read_route(v, 1, NULL);
		drops = atomic_read(&v->drops);
	}
	/* No assertion, grace-period wait or work join before releasing the gate. */
	view_finish(f);
	KUNIT_ASSERT_NE(test, entered, 0UL);
	KUNIT_EXPECT_EQ(test, revoked, 0);
	KUNIT_EXPECT_EQ(test, again, -EALREADY);
	KUNIT_EXPECT_EQ(test, fresh, -ENOENT);
	KUNIT_EXPECT_EQ(test, drops, 0);
	KUNIT_EXPECT_EQ(test, f->decision, cancel ? -ECANCELED : 37);
	KUNIT_EXPECT_EQ(test, atomic_read(&v->drops), 1);
	KUNIT_EXPECT_EQ(test, read_route(v, 1, NULL), -ESHUTDOWN);
	view_finish(f);
	KUNIT_EXPECT_EQ(test, atomic_read(&v->drops), 1);
}

static void old_reader(struct kunit *test)
{
	view_overlap(test, false);
}

static void aborted_reader(struct kunit *test)
{
	view_overlap(test, true);
}

static void wire_refusals(struct kunit *test)
{
	struct bk_call c = { .entry = 0xc5, .bus = 0xc5 };
	struct bk_request req;
	u64 event;

	KUNIT_ASSERT_EQ(test, bk_decode(bk_view_route_v1(bk_event(&c), 0), &req), 0);
	KUNIT_ASSERT_TRUE(test, bk_match(&req, BK_VIEW_SRCU, 69, 1, 0));
	bk_resume(&c, &req, 7);
	event = bk_event(&c);
	KUNIT_EXPECT_EQ(test, bk_view_band_v1(event, c.reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_view_route_v1(event, c.reply ^ BIT_ULL(48)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_view_route_v1(event, c.reply | BIT_ULL(32)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_view_route_v1(event, c.reply | BIT_ULL(16)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_view_result(bk_view_route_v1(event,
			(c.reply & GENMASK_ULL(63, 32)) | (u32)-ENOENT)), -ENOENT);
	c.bus = 0xa3;
	KUNIT_EXPECT_EQ(test, bk_view_route_v1(bk_event(&c), c.reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_view_result(0), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_view_result(BIT_ULL(56) | 256), -EPROTO);
}

static struct kunit_case view_cases[] = {
	KUNIT_CASE(band_limits),
	KUNIT_CASE(invalid_band),
	KUNIT_CASE(route_filter),
	KUNIT_CASE(old_reader),
	KUNIT_CASE(aborted_reader),
	KUNIT_CASE(wire_refusals),
	{}
};

static struct kunit_suite view_suite = {
	.name = "blood-rcu-view",
	.init = view_init,
	.test_cases = view_cases,
};
kunit_test_suite(view_suite);
MODULE_LICENSE("GPL");
