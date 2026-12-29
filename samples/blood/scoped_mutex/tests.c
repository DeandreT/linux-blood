// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/workqueue.h>

#include "owner.h"

extern u64 bk_mutex_update_v1(u64 event, u64 reply);
extern u64 bk_mutex_sample_v1(u64 event, u64 reply);

CELL_RUNNER(update_count, bk_mutex_update_v1, true)
CELL_RUNNER(sample_count, bk_mutex_sample_v1, false)

static int guest_only(struct kunit *test)
{
	return cell_context() ? 0 : -EPERM;
}

static void expect_hit(struct kunit *test, struct counter_cell *cell, int expected)
{
	struct cell_stats stats;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, sample_count(cell, false, &stats, &out), 0);
	KUNIT_EXPECT_EQ(test, out, expected);
	KUNIT_EXPECT_EQ(test, stats.mode, CELL_TRY);
	KUNIT_EXPECT_EQ(test, stats.acquired, 1);
	KUNIT_EXPECT_EQ(test, stats.reads, 1);
	KUNIT_EXPECT_EQ(test, stats.writes, 0);
	KUNIT_EXPECT_EQ(test, stats.released, 1);
}

struct peer_sample {
	struct work_struct work;
	struct completion done;
	struct counter_cell *cell;
	struct cell_stats stats;
	s32 out;
	int status;
};

static void sample_work(struct work_struct *work)
{
	struct peer_sample *p = container_of(work, struct peer_sample, work);

	p->status = sample_count(p->cell, false, &p->stats, &p->out);
	complete(&p->done);
}

static void busy_then_hit(struct kunit *test)
{
	struct counter_cell cell = { .count = 41 };
	struct peer_sample p = { .cell = &cell, .out = -1 };
	struct cell_stats stats;
	bool finished;
	s32 out = -1;

	mutex_init(&cell.lock);
	init_completion(&p.done);
	INIT_WORK_ONSTACK(&p.work, sample_work);
	/* The case task already owns the mutex when the peer becomes runnable.
	 * Even a mistaken blocking reader can drain after the watchdog fires.
	 */
	mutex_lock(&cell.lock);
	finished = schedule_work(&p.work) && wait_for_completion_timeout(&p.done, 10 * HZ);
	mutex_unlock(&cell.lock);
	flush_work(&p.work);
	destroy_work_on_stack(&p.work);

	KUNIT_EXPECT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test, p.status, 0);
	KUNIT_EXPECT_EQ(test, p.out, 256);
	KUNIT_EXPECT_EQ(test, p.stats.mode, CELL_TRY);
	KUNIT_EXPECT_EQ(test, p.stats.acquired, 0);
	KUNIT_EXPECT_EQ(test, p.stats.reads, 0);
	KUNIT_EXPECT_EQ(test, p.stats.writes, 0);
	KUNIT_EXPECT_EQ(test, p.stats.released, 0);
	expect_hit(test, &cell, 41);
	KUNIT_EXPECT_EQ(test, update_count(&cell, true, &stats, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 42);
	KUNIT_EXPECT_EQ(test, stats.mode, CELL_LOCK);
	KUNIT_EXPECT_EQ(test, stats.acquired, 1);
	KUNIT_EXPECT_EQ(test, stats.reads, 1);
	KUNIT_EXPECT_EQ(test, stats.writes, 1);
	KUNIT_EXPECT_EQ(test, stats.released, 1);
	expect_hit(test, &cell, 42);
	mutex_destroy(&cell.lock);
}

static void expect_refusal(struct kunit *test, u8 count, bool writable, int error)
{
	struct counter_cell cell = { .count = count };
	struct cell_stats stats;
	s32 out = -1;

	mutex_init(&cell.lock);
	KUNIT_EXPECT_EQ(test, update_count(&cell, writable, &stats, &out), error);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, stats.mode, CELL_LOCK);
	KUNIT_EXPECT_EQ(test, stats.acquired, 1);
	KUNIT_EXPECT_EQ(test, stats.reads, 1);
	KUNIT_EXPECT_EQ(test, stats.writes, 0);
	KUNIT_EXPECT_EQ(test, stats.released, 1);
	expect_hit(test, &cell, count);
	mutex_destroy(&cell.lock);
}

static void denied_edit(struct kunit *test)
{
	expect_refusal(test, 17, false, -EACCES);
}

static void full_counter(struct kunit *test)
{
	expect_refusal(test, 255, true, -EOVERFLOW);
}

/* Native protocol controls only. Use the real acquisition reply. */
static void invalid_order(struct kunit *test)
{
	struct counter_cell cell = { .count = 7 };
	struct bk_call call = { .entry = CELL_SCOPE, .bus = CELL_SCOPE };
	struct cell_run r = { .cell = &cell, .expected = call, .writable = true };
	struct bk_request read = { .op = CELL_READ, .role = CELL_ROLE, .resume = 2 };
	struct bk_request edit = { .op = CELL_WRITE, .role = CELL_ROLE, .resume = 3, .arg = 8 };
	struct bk_request take = { .op = CELL_LOCK, .role = CELL_ROLE, .resume = 1 };
	int acquired, duplicate = 0;

	mutex_init(&cell.lock);
	KUNIT_EXPECT_EQ(test, cell_dispatch(&r, &call, &read), -EPROTO);
	KUNIT_EXPECT_EQ(test, cell_dispatch(&r, &call, &edit), -EPROTO);
	acquired = cell_dispatch(&r, &call, &take);
	if (acquired == 1) {
		bk_resume(&call, &take, acquired);
		duplicate = cell_dispatch(&r, &call, &take);
	}
	cell_end(&r);
	KUNIT_EXPECT_EQ(test, acquired, 1);
	KUNIT_EXPECT_EQ(test, duplicate, -EPROTO);
	KUNIT_EXPECT_EQ(test, r.stats.reads, 0);
	KUNIT_EXPECT_EQ(test, r.stats.writes, 0);
	KUNIT_EXPECT_EQ(test, r.stats.released, 1);
	expect_hit(test, &cell, 7);
	mutex_destroy(&cell.lock);
}

static struct kunit_case mutex_cases[] = {
	KUNIT_CASE(busy_then_hit),
	KUNIT_CASE(denied_edit),
	KUNIT_CASE(full_counter),
	KUNIT_CASE(invalid_order),
	{}
};

static struct kunit_suite mutex_suite = {
	.name = "blood-scoped-mutex",
	.init = guest_only,
	.test_cases = mutex_cases,
};
kunit_test_suite(mutex_suite);

MODULE_DESCRIPTION("Blood scoped mutex decisions");
MODULE_LICENSE("GPL");
