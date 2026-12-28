// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/atomic.h>
#include <linux/blood/tcg_guest.h>
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/irqflags.h>
#include <linux/jump_label.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/stddef.h>

extern u32 blood_batch_decision(u32 express, u32 percent);

enum batch_result { BATCH_WAIT, BATCH_RELEASE, BATCH_INVALID };

struct batch_fixture {
	u64 sentinel;
	struct static_key_false express;
};

static_assert(offsetof(struct batch_fixture, express) > 0);
static_assert(offsetof(struct batch_fixture, express) % __alignof__(struct static_key_false) == 0);

static struct batch_fixture batch = {
	.sentinel = 0x42544348ULL,
	.express = STATIC_KEY_FALSE_INIT,
};
static atomic_t claimed = ATOMIC_INIT(0);

/* Keep the same constant-address branch site across every transition. */
static noinline bool express_enabled(void)
{
	return static_branch_unlikely(&batch.express);
}

static int batch_init(struct kunit *test)
{
	if (in_atomic() || irqs_disabled() || !bk_tcg_guest() || !static_key_initialized)
		return -EPERM;
	return 0;
}

static void expect_mode(struct kunit *test, bool enabled)
{
	u32 observed = express_enabled();

	KUNIT_EXPECT_EQ(test, batch.sentinel, 0x42544348ULL);
	KUNIT_EXPECT_EQ(test, static_key_count(&batch.express.key), (int)enabled);
	KUNIT_EXPECT_EQ(test, observed, (u32)enabled);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(observed, 39), BATCH_WAIT);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(observed, 40),
			enabled ? BATCH_RELEASE : BATCH_WAIT);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(observed, 79),
			enabled ? BATCH_RELEASE : BATCH_WAIT);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(observed, 80), BATCH_RELEASE);
}

static void reset_batch(void *data)
{
	struct kunit *test = data;

	static_branch_disable(&batch.express);
	expect_mode(test, false);
	atomic_set_release(&claimed, 0);
}

static void batch_transitions(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, atomic_cmpxchg_acquire(&claimed, 0, 1), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, reset_batch, test), 0);
	expect_mode(test, false);
	static_branch_enable(&batch.express);
	expect_mode(test, true);
	static_branch_enable(&batch.express);
	expect_mode(test, true);
	static_branch_disable(&batch.express);
	expect_mode(test, false);
	static_branch_disable(&batch.express);
	expect_mode(test, false);
	static_branch_enable(&batch.express);
	expect_mode(test, true);
	kunit_release_action(test, reset_batch, test);
}

static void batch_inputs(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, blood_batch_decision(0, 0), BATCH_WAIT);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(1, 100), BATCH_RELEASE);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(2, 80), BATCH_INVALID);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(~0U, 0), BATCH_INVALID);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(0, 101), BATCH_INVALID);
	KUNIT_EXPECT_EQ(test, blood_batch_decision(1, ~0U), BATCH_INVALID);
}

static struct kunit_case batch_cases[] = {
	KUNIT_CASE(batch_transitions),
	KUNIT_CASE(batch_inputs),
	{}
};

static struct kunit_suite batch_suite = {
	.name = "blood-static-branch",
	.init = batch_init,
	.test_cases = batch_cases,
};
kunit_test_suite(batch_suite);
MODULE_LICENSE("GPL");
