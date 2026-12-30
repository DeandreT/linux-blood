// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/tcg_guest.h>
#include <linux/completion.h>
#include <linux/irqflags.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/preempt.h>
#include <linux/workqueue.h>

extern u32 bk_stock_order(u32 stock, u32 target);

struct stock_pair {
	u32 stock;
	u32 target;
};

/* Stable storage, sleepable producers, one teardown owner. */
struct stock_updates {
	struct mutex lock;
	struct delayed_work work;
	struct stock_pair next, published;
	bool dirty, closed;
	u32 order;
	int status;
	unsigned int publications;
};

enum stock_mode {
	STOCK_FLUSH,
	STOCK_DISCARD,
};

static int stock_update(struct stock_updates *u, struct stock_pair pair, unsigned long delay)
{
	guard(mutex)(&u->lock);
	if (u->closed)
		return -ESHUTDOWN;

	u->next = pair;
	u->dirty = true;
	u->status = -EINPROGRESS;
	/* Both a new queueing and retiming a pending item are success. */
	mod_delayed_work(system_percpu_wq, &u->work, delay);
	return 0;
}

/* Return true only when this invocation consumed a pair. */
static bool stock_publish(struct stock_updates *u)
{
	u32 decision;

	guard(mutex)(&u->lock);
	/*
	 * A producer may have rearmed us after this callback started.
	 * The same work item on the same queue cannot run concurrently:
	 * leave the entire pair for that later invocation and its deadline.
	 */
	if (!u->dirty || delayed_work_pending(&u->work))
		return false;

	u->dirty = false;
	decision = bk_stock_order(u->next.stock, u->next.target);
	if (!decision) {
		u->status = -ERANGE;
		return true;
	}
	u->published = u->next;
	u->order = decision - 1;
	u->publications++;
	u->status = 0;
	return true;
}

static void stock_seal(struct stock_updates *u, enum stock_mode mode)
{
	guard(mutex)(&u->lock);
	u->closed = true;
	if (mode == STOCK_DISCARD && u->dirty) {
		u->dirty = false;
		u->status = -ECANCELED;
	}
}

static void stock_join(struct stock_updates *u, enum stock_mode mode)
{
	/* No more producers can queue. Never wait under the publication lock. */
	if (mode == STOCK_FLUSH)
		flush_delayed_work(&u->work);
	else
		cancel_delayed_work_sync(&u->work);
}

/*
 * The fixture can park the first callback before publication. This makes
 * the running + requeued case observable even on a single CPU.
 */
struct update_fixture {
	struct stock_updates updates;
	struct completion started, resume;
	bool park, timed_out, joined;
	unsigned int calls, consumed_at;
};

#define UPDATE_DELAY	msecs_to_jiffies(60000)
#define UPDATE_WAIT	msecs_to_jiffies(3000)

static void update_work(struct work_struct *work)
{
	struct stock_updates *u = container_of(to_delayed_work(work), struct stock_updates, work);
	struct update_fixture *f = container_of(u, struct update_fixture, updates);

	f->calls++;
	if (f->park && f->calls == 1) {
		complete(&f->started);
		if (!wait_for_completion_timeout(&f->resume, msecs_to_jiffies(10000)))
			f->timed_out = true;
	}
	if (stock_publish(u))
		f->consumed_at = f->calls;
}

static void update_close(struct update_fixture *f, enum stock_mode mode)
{
	if (f->joined)
		return;
	stock_seal(&f->updates, mode);
	complete_all(&f->resume);
	stock_join(&f->updates, mode);
	f->joined = true;
}

static void update_cleanup(void *data)
{
	update_close(data, STOCK_DISCARD);
}

static int update_init(struct kunit *test)
{
	struct update_fixture *f;

	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	mutex_init(&f->updates.lock);
	INIT_DELAYED_WORK(&f->updates.work, update_work);
	init_completion(&f->started);
	init_completion(&f->resume);
	test->priv = f;
	return kunit_add_action_or_reset(test, update_cleanup, f);
}

static void update_done(struct kunit *test, int status, unsigned int publications)
{
	struct update_fixture *f = test->priv;
	struct stock_updates *u = &f->updates;

	kunit_release_action(test, update_cleanup, f);
	KUNIT_EXPECT_TRUE(test, f->joined);
	KUNIT_EXPECT_FALSE(test, f->timed_out);
	KUNIT_EXPECT_TRUE(test, u->closed);
	KUNIT_EXPECT_FALSE(test, u->dirty);
	KUNIT_EXPECT_EQ(test, stock_update(u, (struct stock_pair){}, 0), -ESHUTDOWN);
	KUNIT_EXPECT_FALSE(test, timer_pending(&u->work.timer));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&u->work));
	KUNIT_EXPECT_EQ(test, work_busy(&u->work.work), 0U);
	KUNIT_EXPECT_EQ(test, u->status, status);
	KUNIT_EXPECT_EQ(test, u->publications, publications);
}

static void update_retime_flush(struct kunit *test)
{
	struct update_fixture *f = test->priv;
	struct stock_updates *u = &f->updates;
	struct stock_pair first = { 2, 18 }, last = { 13, 40 };

	KUNIT_ASSERT_EQ(test, stock_update(u, first, UPDATE_DELAY), 0);
	KUNIT_ASSERT_TRUE(test, timer_pending(&u->work.timer));
	KUNIT_ASSERT_EQ(test, stock_update(u, last, UPDATE_DELAY), 0);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&u->work));
	update_close(f, STOCK_FLUSH);
	update_done(test, 0, 1);
	KUNIT_EXPECT_EQ(test, f->calls, 1U);
	KUNIT_EXPECT_EQ(test, u->published.stock, last.stock);
	KUNIT_EXPECT_EQ(test, u->published.target, last.target);
	KUNIT_EXPECT_EQ(test, u->order, 27U);
}

static void update_running_replace(struct kunit *test)
{
	struct update_fixture *f = test->priv;
	struct stock_updates *u = &f->updates;
	struct stock_pair first = { 7, 100 }, last = { 24, 23 };

	f->park = true;
	KUNIT_ASSERT_EQ(test, stock_update(u, first, UPDATE_DELAY), 0);
	/* Pull the pending timer forward, then replace while work is running. */
	KUNIT_ASSERT_EQ(test, stock_update(u, first, 0), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&f->started, UPDATE_WAIT), 0UL);
	KUNIT_ASSERT_EQ(test, stock_update(u, last, UPDATE_DELAY), 0);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&u->work));
	update_close(f, STOCK_FLUSH);
	update_done(test, 0, 1);
	KUNIT_EXPECT_EQ(test, f->calls, 2U);
	KUNIT_EXPECT_EQ(test, f->consumed_at, 2U);
	KUNIT_EXPECT_EQ(test, u->published.stock, last.stock);
	KUNIT_EXPECT_EQ(test, u->published.target, last.target);
	KUNIT_EXPECT_EQ(test, u->order, 0U);
}

static void update_running_discard(struct kunit *test)
{
	struct update_fixture *f = test->priv;
	struct stock_updates *u = &f->updates;
	struct stock_pair pair = { 1, 99 };

	f->park = true;
	KUNIT_ASSERT_EQ(test, stock_update(u, pair, 0), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&f->started, UPDATE_WAIT), 0UL);
	update_close(f, STOCK_DISCARD);
	update_done(test, -ECANCELED, 0);
	KUNIT_EXPECT_EQ(test, f->calls, 1U);
	KUNIT_EXPECT_EQ(test, f->consumed_at, 0U);
}

static void update_keep_committed(struct kunit *test)
{
	struct update_fixture *f = test->priv;
	struct stock_updates *u = &f->updates;
	struct stock_pair first = { 4, 30 }, last = { 2, 18 };

	KUNIT_ASSERT_EQ(test, stock_update(u, first, 0), 0);
	flush_delayed_work(&u->work);
	KUNIT_ASSERT_EQ(test, u->publications, 1U);
	KUNIT_ASSERT_EQ(test, stock_update(u, last, UPDATE_DELAY), 0);
	KUNIT_ASSERT_TRUE(test, timer_pending(&u->work.timer));
	update_close(f, STOCK_DISCARD);
	update_done(test, -ECANCELED, 1);
	KUNIT_EXPECT_EQ(test, f->calls, 1U);
	KUNIT_EXPECT_EQ(test, u->published.stock, first.stock);
	KUNIT_EXPECT_EQ(test, u->published.target, first.target);
	KUNIT_EXPECT_EQ(test, u->order, 26U);
}

static void update_invalid_latest(struct kunit *test)
{
	struct update_fixture *f = test->priv;
	struct stock_updates *u = &f->updates;
	struct stock_pair first = { 4, 30 }, last = { 65536, 10 };

	KUNIT_ASSERT_EQ(test, stock_update(u, first, UPDATE_DELAY), 0);
	KUNIT_ASSERT_EQ(test, stock_update(u, last, UPDATE_DELAY), 0);
	update_close(f, STOCK_FLUSH);
	update_done(test, -ERANGE, 0);
	KUNIT_EXPECT_EQ(test, f->calls, 1U);
}

static struct kunit_case update_cases[] = {
	KUNIT_CASE(update_retime_flush),
	KUNIT_CASE(update_running_replace),
	KUNIT_CASE(update_running_discard),
	KUNIT_CASE(update_keep_committed),
	KUNIT_CASE(update_invalid_latest),
	{}
};

static struct kunit_suite update_suite = {
	.name = "blood-deferred-update",
	.init = update_init,
	.test_cases = update_cases,
};
kunit_test_suite(update_suite);
MODULE_LICENSE("GPL");
