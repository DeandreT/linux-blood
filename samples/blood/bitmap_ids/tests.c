// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/collections.h>
#include <linux/blood/tcg_guest.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/sched.h>

extern u64 bk_id_offer_v1(u64 event, u64 reply);
extern u64 bk_id_capacity_v1(u64 event, u64 reply);

BK_DEFINE_COLLECTION_RUNNER(offer_id, bk_id_offer_v1)
BK_DEFINE_COLLECTION_RUNNER(change_capacity, bk_id_capacity_v1)

#define CLAIM	BIT(BK_ACQUIRE)
#define COMPACT	(BIT(BK_RESIZE) | BIT(BK_COUNT))
#define RETIRE	(COMPACT | BIT(BK_SEEK) | BIT(BK_ERASE))
#define EXPAND	(BIT(BK_RESIZE) | CLAIM)

static int id_pool_init(struct kunit *test)
{
	struct bk_collection *pool;

	test->priv = NULL;
	if (!in_task() || in_atomic() || irqs_disabled() ||
	    !(current->flags & PF_KTHREAD) || !bk_tcg_guest())
		return -ENODEV;
	pool = bk_collection_create(BK_BITMAP, 80);
	if (IS_ERR(pool))
		return PTR_ERR(pool);
	test->priv = pool;
	return 0;
}

static void id_pool_exit(struct kunit *test)
{
	if (test->priv)
		bk_collection_destroy(test->priv);
}

/* Separate read-only transaction against committed storage, no policy replay. */
static int observe_id(struct bk_collection *pool, u16 cmd, u8 key)
{
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request req = {
		.op = BK_BITMAP, .role = BK_COLLECTION_ROLE, .resume = 1,
		.saved = cmd, .arg = key << 16,
	};
	int ret;

	ret = bk_collection_begin(pool, 0, BK_COLLECTION_READ, true);
	if (ret)
		return ret;
	ret = bk_collection_dispatch(pool, &call, &req);
	bk_collection_end(pool, ret < 0 ? ret : 0);
	return ret;
}

static void id_offer_test(struct kunit *test)
{
	struct bk_collection *pool = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, offer_id(pool, 1, CLAIM, true, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 1);
	out = -1;
	KUNIT_ASSERT_EQ(test, offer_id(pool, 1, CLAIM, true, &out), -EDQUOT);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_COUNT, 0), 1);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 1), 1);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 2), 0);
	KUNIT_ASSERT_EQ(test, offer_id(pool, 2, CLAIM, true, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_COUNT, 0), 2);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 2), 1);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(pool), 1U);
}

static void expect_pool(struct kunit *test, bool expanded)
{
	struct bk_collection *pool = test->priv;

	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_COUNT, 0), expanded ? 3 : 2);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 1), 1);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 2), 1);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 7), 0);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 8), expanded ? 0 : -ERANGE);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 64), expanded ? 1 : -ERANGE);
	KUNIT_EXPECT_EQ(test, observe_id(pool, BK_LOOKUP, 79), expanded ? 0 : -ERANGE);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(pool), 1U);
}

static void id_capacity_test(struct kunit *test)
{
	struct bk_collection *pool = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, offer_id(pool, 2, CLAIM, true, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, offer_id(pool, 2, CLAIM, true, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 2);
	KUNIT_ASSERT_EQ(test, change_capacity(pool, 0, COMPACT, true, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 2);
	expect_pool(test, false);
	KUNIT_ASSERT_EQ(test, change_capacity(pool, 2, EXPAND, true, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 64);
	expect_pool(test, true);

	out = -1;
	KUNIT_ASSERT_EQ(test, change_capacity(pool, 0, COMPACT, true, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, out, -1);
	expect_pool(test, true);

	/* Refuse the final count after both release and shrink succeeded. */
	KUNIT_ASSERT_EQ(test, change_capacity(pool, 1, RETIRE & ~BIT(BK_COUNT),
					      true, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, out, -1);
	expect_pool(test, true);

	/* Permit the private clone, fail the allocation after release. */
	bk_collection_fail_after(pool, 1);
	KUNIT_ASSERT_EQ(test, change_capacity(pool, 1, RETIRE, true, &out), -ENOMEM);
	KUNIT_EXPECT_EQ(test, out, -1);
	expect_pool(test, true);

	KUNIT_ASSERT_EQ(test, change_capacity(pool, 1, RETIRE, true, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 2);
	expect_pool(test, false);
	KUNIT_ASSERT_EQ(test, change_capacity(pool, 2, EXPAND, true, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 64);
	expect_pool(test, true);
}

static struct kunit_case id_cases[] = {
	KUNIT_CASE(id_offer_test),
	KUNIT_CASE(id_capacity_test),
	{}
};

static struct kunit_suite id_suite = {
	.name = "blood-bitmap-ids",
	.init = id_pool_init,
	.exit = id_pool_exit,
	.test_cases = id_cases,
};
kunit_test_suite(id_suite);

MODULE_DESCRIPTION("Blood decisions on private bitmap IDs");
MODULE_LICENSE("GPL");
