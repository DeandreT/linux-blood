// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/spin_cell.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>
#include <linux/preempt.h>

BK_SPIN_CELL_BIND(budget, bk_spin_budget_v1, false)
BK_SPIN_CELL_BIND(latch, bk_spin_latch_v1, true)

static int cell_init(struct kunit *test)
{
	return bk_tcg_guest() && !irqs_disabled() ? 0 : -EPERM;
}

/* Each cell is private to this test. Inspect its state only when quiescent. */
static void ordinary_budget(struct kunit *test)
{
	struct budget b;

	budget_init(&b, 10);
	KUNIT_ASSERT_EQ(test, budget_apply(&b, BK_CELL_WAIT, 4), 0);
	KUNIT_EXPECT_FALSE(test, b.cell.masked);
	KUNIT_EXPECT_EQ(test, b.cell.value, 6);
	KUNIT_EXPECT_EQ(test, budget_apply(&b, BK_CELL_TRY, 7), -ENOSPC);
	KUNIT_EXPECT_EQ(test, b.cell.value, 6);
	KUNIT_EXPECT_EQ(test, budget_apply(&b, BK_CELL_TRY, 6), 0);
	KUNIT_EXPECT_EQ(test, b.cell.value, 0);
	KUNIT_EXPECT_FALSE(test, b.cell.masked);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
}

static void irq_latch(struct kunit *test)
{
	struct latch l;

	latch_init(&l, 0);
	KUNIT_ASSERT_EQ(test, latch_apply(&l, BK_CELL_WAIT, 1), 0);
	KUNIT_EXPECT_TRUE(test, l.cell.masked);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
	KUNIT_EXPECT_EQ(test, latch_apply(&l, BK_CELL_WAIT, 3), -EEXIST);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
	KUNIT_EXPECT_EQ(test, l.cell.value, 1);
	KUNIT_EXPECT_EQ(test, latch_apply(&l, BK_CELL_TRY, 4), 0);
	KUNIT_EXPECT_TRUE(test, l.cell.masked);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
	KUNIT_EXPECT_EQ(test, l.cell.value, 5);
}

/* Nest IRQ masks only. Each apply returns before the next lock is taken. */
static void nested_restore(struct kunit *test)
{
	struct latch l;
	struct budget b;
	unsigned long outer;
	int plain, wait, fail, retry;
	bool after_plain, after_wait, after_fail, after_retry;
	int depth = preempt_count();

	latch_init(&l, 0);
	budget_init(&b, 2);
	local_irq_save(outer);
	plain = budget_apply(&b, BK_CELL_TRY, 1);
	after_plain = irqs_disabled();
	wait = latch_apply(&l, BK_CELL_WAIT, 2);
	after_wait = irqs_disabled();
	fail = latch_apply(&l, BK_CELL_TRY, 0);
	after_fail = irqs_disabled();
	retry = latch_apply(&l, BK_CELL_TRY, 8);
	after_retry = irqs_disabled();
	local_irq_restore(outer);

	KUNIT_EXPECT_TRUE(test, after_plain);
	KUNIT_EXPECT_TRUE(test, after_wait);
	KUNIT_EXPECT_TRUE(test, after_fail);
	KUNIT_EXPECT_TRUE(test, after_retry);
	KUNIT_EXPECT_EQ(test, preempt_count(), depth);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
	KUNIT_EXPECT_EQ(test, plain, 0);
	KUNIT_EXPECT_TRUE(test, b.cell.masked);
	KUNIT_EXPECT_EQ(test, wait, 0);
	KUNIT_EXPECT_EQ(test, fail, -EINVAL);
	KUNIT_EXPECT_EQ(test, retry, 0);
	KUNIT_EXPECT_EQ(test, l.cell.value, 10);
}

#ifdef CONFIG_SMP
/* Probe occupied words once. Never wait on a lock held by this task. */
static void occupied_try(struct kunit *test)
{
	struct budget b;
	struct latch l;
	unsigned long outer;
	int plain, irq, nested;
	bool enabled, masked;
	int depth = preempt_count();

	budget_init(&b, 5);
	latch_init(&l, 4);
	raw_spin_lock(&b.cell.lock);
	plain = budget_apply(&b, BK_CELL_TRY, 1);
	raw_spin_unlock(&b.cell.lock);
	/* Private fixture: no interrupt handler can acquire this lock. */
	raw_spin_lock(&l.cell.lock);
	irq = latch_apply(&l, BK_CELL_TRY, 1);
	enabled = !irqs_disabled();
	local_irq_save(outer);
	nested = latch_apply(&l, BK_CELL_TRY, 2);
	masked = irqs_disabled();
	local_irq_restore(outer);
	raw_spin_unlock(&l.cell.lock);

	KUNIT_EXPECT_EQ(test, plain, -EBUSY);
	KUNIT_EXPECT_EQ(test, irq, -EBUSY);
	KUNIT_EXPECT_EQ(test, nested, -EBUSY);
	KUNIT_EXPECT_TRUE(test, enabled && masked);
	KUNIT_EXPECT_EQ(test, preempt_count(), depth);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
	KUNIT_EXPECT_EQ(test, b.cell.value, 5);
	KUNIT_EXPECT_EQ(test, l.cell.value, 4);
	KUNIT_EXPECT_EQ(test, latch_apply(&l, BK_CELL_TRY, 1), 0);
}
#endif

static void reject_invalid(struct kunit *test)
{
	struct latch l;
	unsigned long flags;
	int invalid, wide;

	latch_init(&l, 9);
	KUNIT_EXPECT_EQ(test, latch_apply(&l, BK_CELL_WAIT, 128), -EINVAL);
	raw_spin_lock_irqsave(&l.cell.lock, flags);
	invalid = bk_cell_commit(&l.cell, 0);
	wide = bk_cell_commit(&l.cell, (1ULL << 56) | 65536);
	raw_spin_unlock_irqrestore(&l.cell.lock, flags);
	KUNIT_EXPECT_EQ(test, invalid, -EPROTO);
	KUNIT_EXPECT_EQ(test, wide, -EPROTO);
	KUNIT_EXPECT_EQ(test, l.cell.value, 9);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
}

static struct kunit_case cell_cases[] = {
	KUNIT_CASE(ordinary_budget),
	KUNIT_CASE(irq_latch),
	KUNIT_CASE(nested_restore),
#ifdef CONFIG_SMP
	KUNIT_CASE(occupied_try),
#endif
	KUNIT_CASE(reject_invalid),
	{}
};

static struct kunit_suite cell_suite = {
	.name = "blood-spin-cell",
	.init = cell_init,
	.test_cases = cell_cases,
};
kunit_test_suite(cell_suite);
MODULE_LICENSE("GPL");
