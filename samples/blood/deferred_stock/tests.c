// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/deferred.h>
#include <linux/blood/tcg_guest.h>
#include <linux/irqflags.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/sched/task.h>

BK_DEFINE_DEFERRED(stock_worker, bk_stock_order)

#define STOCK_WAIT msecs_to_jiffies(3000)

struct stock_fixture {
	struct bk_deferred job;
	struct bk_record_input *first, *second;
	struct task_struct *closer;
	struct completion returned;
};

static int stock_close(void *data)
{
	struct stock_fixture *f = data;

	bk_deferred_close(&f->job);
	complete(&f->returned);
	return 0;
}

static void stock_cleanup(void *data)
{
	struct stock_fixture *f = data;

	bk_deferred_abort(&f->job);
	if (f->closer) {
		kthread_stop_put(f->closer);
		f->closer = NULL;
	}
	bk_deferred_close(&f->job);
	kfree(f->first);
	kfree(f->second);
	f->first = f->second = NULL;
}

static int stock_init(struct kunit *test)
{
	struct stock_fixture *f;

	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	bk_deferred_init(&f->job, stock_worker);
	init_completion(&f->returned);
	test->priv = f;
	return kunit_add_action_or_reset(test, stock_cleanup, f);
}

static int stock_start(struct stock_fixture *f, u32 stock)
{
	f->first = kmalloc(sizeof(*f->first), GFP_KERNEL);
	if (!f->first)
		return -ENOMEM;
	f->first->value = stock;
	return bk_deferred_submit(&f->job, &f->first);
}

static int stock_start_closer(struct stock_fixture *f)
{
	struct task_struct *task = kthread_create(stock_close, f, "bk-stock-close");

	if (IS_ERR(task))
		return PTR_ERR(task);
	get_task_struct(task);
	f->closer = task;
	wake_up_process(task);
	return 0;
}

static void stock_done(struct kunit *test, int status, unsigned int releases,
		       unsigned int publications, u32 result)
{
	struct stock_fixture *f = test->priv;
	struct bk_deferred *d = &f->job;

	kunit_release_action(test, stock_cleanup, f);
	KUNIT_EXPECT_TRUE(test, d->closed);
	KUNIT_EXPECT_NULL(test, f->closer);
	KUNIT_EXPECT_NULL(test, d->pending);
	KUNIT_EXPECT_FALSE(test, d->held);
	KUNIT_EXPECT_FALSE(test, timer_pending(&d->work.timer));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&d->work));
	KUNIT_EXPECT_EQ(test, work_busy(&d->work.work), 0U);
	KUNIT_EXPECT_EQ(test, d->releases, releases);
	KUNIT_EXPECT_EQ(test, d->status, status);
	KUNIT_EXPECT_EQ(test, d->publications, publications);
	KUNIT_EXPECT_EQ(test, d->result, result);
	KUNIT_EXPECT_EQ(test, bk_deferred_supply(d, 3), -ENOENT);
}

static void stock_refill(struct kunit *test)
{
	struct stock_fixture *f = test->priv;
	struct bk_deferred *d = &f->job;
	struct bk_record_input *other;

	KUNIT_ASSERT_EQ(test, stock_start(f, 13), 0);
	KUNIT_ASSERT_NULL(test, f->first);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&d->admitted, STOCK_WAIT), 0UL);
	other = kmalloc(sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	f->second = other;
	other->value = 99;
	KUNIT_ASSERT_EQ(test, bk_deferred_submit(d, &f->second), -EALREADY);
	KUNIT_ASSERT_PTR_EQ(test, f->second, other);
	KUNIT_EXPECT_EQ(test, other->value, 99U);
	KUNIT_ASSERT_EQ(test, bk_deferred_supply(d, 40), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&d->finished, STOCK_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, d->releases, 1U);
	KUNIT_EXPECT_EQ(test, d->publications, 1U);
	KUNIT_EXPECT_EQ(test, bk_deferred_submit(d, &f->second), -EALREADY);
	bk_deferred_close(d);
	KUNIT_EXPECT_EQ(test, bk_deferred_submit(d, &f->second), -ESHUTDOWN);
	KUNIT_EXPECT_PTR_EQ(test, f->second, other);
	stock_done(test, 0, 1, 1, 27);
}

static void stock_close_admitted(struct kunit *test)
{
	struct stock_fixture *f = test->priv;
	struct bk_deferred *d = &f->job;
	bool retained;

	KUNIT_ASSERT_EQ(test, stock_start(f, 8), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&d->admitted, STOCK_WAIT), 0UL);
	KUNIT_ASSERT_EQ(test, stock_start_closer(f), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&d->disabled, STOCK_WAIT), 0UL);
	scoped_guard(mutex, &d->lock) {
		retained = d->stopping && d->held && !d->pending && !d->supplied &&
			   !d->closed && !d->releases && !d->publications &&
			   d->status == -EINPROGRESS;
	}
	KUNIT_ASSERT_TRUE(test, retained);
	KUNIT_EXPECT_EQ(test, work_busy(&d->work.work), (unsigned int)WORK_BUSY_RUNNING);
	KUNIT_EXPECT_FALSE(test, completion_done(&d->finished));
	KUNIT_EXPECT_FALSE(test, completion_done(&f->returned));
	KUNIT_ASSERT_EQ(test, bk_deferred_supply(d, 42), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&f->returned, STOCK_WAIT), 0UL);
	KUNIT_EXPECT_TRUE(test, completion_done(&d->finished));
	KUNIT_EXPECT_TRUE(test, d->supplied);
	KUNIT_EXPECT_EQ(test, d->releases, 1U);
	f->second = kmalloc(sizeof(*f->second), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f->second);
	f->second->value = 17;
	KUNIT_EXPECT_EQ(test, bk_deferred_submit(d, &f->second), -ESHUTDOWN);
	KUNIT_ASSERT_NOT_NULL(test, f->second);
	KUNIT_EXPECT_EQ(test, f->second->value, 17U);
	stock_done(test, -ECANCELED, 1, 0, 0);
}

static void stock_invalid(struct kunit *test)
{
	struct stock_fixture *f = test->priv;
	struct bk_deferred *d = &f->job;

	KUNIT_EXPECT_EQ(test, bk_stock_order(0, 65535), 65536U);
	KUNIT_EXPECT_EQ(test, bk_stock_order(23, 23), 1U);
	KUNIT_EXPECT_EQ(test, bk_stock_order(24, 23), 1U);
	KUNIT_EXPECT_EQ(test, bk_stock_order(0, 65536), 0U);
	KUNIT_ASSERT_EQ(test, stock_start(f, 65536), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&d->admitted, STOCK_WAIT), 0UL);
	KUNIT_ASSERT_EQ(test, bk_deferred_supply(d, 7), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&d->finished, STOCK_WAIT), 0UL);
	stock_done(test, -ERANGE, 1, 0, 0);
}

static void stock_partial(struct kunit *test)
{
	struct stock_fixture *f = test->priv;

	f->first = kmalloc(sizeof(*f->first), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f->first);
	stock_done(test, 0, 0, 0, 0);
	KUNIT_EXPECT_NULL(test, f->first);
	KUNIT_EXPECT_FALSE(test, f->job.accepted);
}

static void stock_early_exit(struct kunit *test)
{
	struct stock_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, stock_start(f, 5), 0);
	/* Either side of admission is legal. No assumed timer ordering. */
	stock_done(test, -ECANCELED, 1, 0, 0);
}

static void stock_abandon_closer(struct kunit *test)
{
	struct stock_fixture *f = test->priv;
	struct bk_deferred *d = &f->job;

	KUNIT_ASSERT_EQ(test, stock_start(f, 6), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&d->admitted, STOCK_WAIT), 0UL);
	KUNIT_ASSERT_EQ(test, stock_start_closer(f), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&d->disabled, STOCK_WAIT), 0UL);
	stock_done(test, -ECANCELED, 1, 0, 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&f->returned));
	KUNIT_EXPECT_FALSE(test, d->supplied);
}

static struct kunit_case stock_cases[] = {
	KUNIT_CASE(stock_refill),
	KUNIT_CASE(stock_close_admitted),
	KUNIT_CASE(stock_invalid),
	KUNIT_CASE(stock_partial),
	KUNIT_CASE(stock_early_exit),
	KUNIT_CASE(stock_abandon_closer),
	{}
};

static struct kunit_suite stock_suite = {
	.name = "blood-deferred-stock",
	.init = stock_init,
	.test_cases = stock_cases,
};
kunit_test_suite(stock_suite);
MODULE_LICENSE("GPL");
