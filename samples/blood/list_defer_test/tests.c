// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/blood/collections.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>

extern u64 bk_list_defer_v1(u64 event, u64 reply);
BK_DEFINE_COLLECTION_RUNNER(defer_head, bk_list_defer_v1)

#define MOVE_RIGHT BK_COLLECTION_LIST_DEFER
#define POLICY_RIGHTS (BIT(BK_SEEK) | MOVE_RIGHT)
#define ITEM(k, v) (((k) << 16) | (v))
#define ROW(k, v) (ITEM(k, v) | ((k) << 8))
#define MOVE_KEY(k) { BK_LIST_MOVE_BACK, ITEM(k, 0) }

static int defer_init(struct kunit *test)
{
	struct bk_collection *q;

	test->priv = NULL;
	if (!bk_tcg_guest())
		return -EPERM;
	q = bk_collection_create(BK_LIST, 3);
	if (IS_ERR(q))
		return PTR_ERR(q);
	test->priv = q;
	return 0;
}

static void defer_exit(struct kunit *test)
{
	struct bk_collection *q = test->priv;

	if (!q)
		return;
	bk_collection_close(q);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 0U);
	test->priv = NULL;
	bk_collection_destroy(q);
}

struct defer_step {
	u16 cmd;
	u32 arg;
};

/* Compare only within the active copy. Never export a pointer to a policy. */
static int sequence(struct bk_collection *q, u8 kind, u32 rights, bool commit,
		    const struct defer_step *steps, unsigned int nr)
{
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request req;
	unsigned int i;
	int ret, last = 0;

	if (!nr || nr >= BK_MAX_STEPS)
		return -EINVAL;
	ret = bk_collection_begin(q, 0, rights, false);
	if (ret)
		return ret;
	for (i = 0; i < nr; i++) {
		const struct bk_record *before = NULL;
		u8 key = steps[i].arg >> 16;

		req = (struct bk_request) {
			.op = kind, .role = BK_COLLECTION_ROLE, .resume = i + 1,
			.saved = steps[i].cmd, .arg = steps[i].arg,
		};
		if (req.saved == BK_LIST_MOVE_BACK && (rights & MOVE_RIGHT))
			before = bk_list_test_node(q, key);
		ret = bk_collection_dispatch(q, &call, &req);
		if (ret < 0)
			goto out;
		if (req.saved == BK_LIST_MOVE_BACK &&
		    (ret || !before || before != bk_list_test_node(q, key))) {
			ret = -EUCLEAN;
			goto out;
		}
		last = ret;
		bk_resume(&call, &req, ret);
	}
	if (!commit) {
		ret = -ECANCELED;
		goto out;
	}
	req = (struct bk_request) { .op = BK_OP_FINISH };
	ret = bk_collection_dispatch(q, &call, &req);
out:
	bk_collection_end(q, ret);
	return ret ?: last;
}

#define RUN(q, rights, ...) ({						\
	const struct defer_step steps[] = { __VA_ARGS__ };		\
	sequence(q, BK_LIST, rights, true, steps, ARRAY_SIZE(steps));	\
})

static int fill(struct bk_collection *q)
{
	return RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(8, 80) },
		   { BK_INSERT, ITEM(2, 20) }, { BK_INSERT, ITEM(4, 40) });
}

/* Read through a fresh grant after commit or rollback, without cloning. */
static void order(struct kunit *test, int first, int second, int third)
{
	struct bk_collection *q = test->priv;

	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_COUNT }), 3);
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_SEEK }), first);
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_SEEK }, { BK_NEXT }), second);
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_SEEK }, { BK_NEXT },
				  { BK_NEXT }), third);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 3U);
}

static void defer_budget(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, defer_head(q, 30, POLICY_RIGHTS, false, &out), -ENOENT);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_ASSERT_EQ(test, fill(q), 0);
	KUNIT_ASSERT_EQ(test, defer_head(q, 30, POLICY_RIGHTS, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	order(test, ROW(2, 20), ROW(4, 40), ROW(8, 80));
	KUNIT_ASSERT_EQ(test, defer_head(q, 20, POLICY_RIGHTS, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	order(test, ROW(2, 20), ROW(4, 40), ROW(8, 80));
}

static void defer_identity(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(255, 255) }), 0);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, MOVE_KEY(255)), 0);
	KUNIT_ASSERT_EQ(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(0, 0) },
				  { BK_INSERT, ITEM(3, 1) }), 0);
	KUNIT_ASSERT_EQ(test, defer_head(q, 254, POLICY_RIGHTS, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	order(test, ROW(0, 0), ROW(3, 1), ROW(255, 255));
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, MOVE_KEY(3)), 0);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, MOVE_KEY(3)), 0);
	order(test, ROW(0, 0), ROW(255, 255), ROW(3, 1));
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, MOVE_KEY(0)), 0);
	order(test, ROW(255, 255), ROW(3, 1), ROW(0, 0));
}

static void defer_staged(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	u32 rights = MOVE_RIGHT | BIT(BK_STAGE) | BIT(BK_SPLICE);

	KUNIT_ASSERT_EQ(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(8, 80) }), 0);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_STAGE, ITEM(2, 20) }, MOVE_KEY(2)), -ENOENT);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_STAGE, ITEM(2, 20) }, MOVE_KEY(8)), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 1U);
	KUNIT_ASSERT_EQ(test, RUN(q, rights, { BK_STAGE, ITEM(2, 20) },
				  { BK_STAGE, ITEM(4, 40) }, MOVE_KEY(8), { BK_SPLICE }), 0);
	order(test, ROW(8, 80), ROW(2, 20), ROW(4, 40));
	KUNIT_ASSERT_EQ(test, RUN(q, rights | BIT(BK_ERASE), { BK_ERASE, ITEM(2, 0) },
				  { BK_STAGE, ITEM(2, 20) }, MOVE_KEY(8), { BK_SPLICE },
				  MOVE_KEY(4)), 0);
	order(test, ROW(8, 80), ROW(2, 20), ROW(4, 40));
}

static void defer_cursor(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	u32 rights = MOVE_RIGHT | BK_COLLECTION_READ | BIT(BK_UNLINK);

	KUNIT_ASSERT_EQ(test, fill(q), 0);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_SEEK }, MOVE_KEY(8), { BK_NEXT }), -ESTALE);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_SEEK }, MOVE_KEY(4), { BK_UNLINK }), -ESTALE);
	order(test, ROW(8, 80), ROW(2, 20), ROW(4, 40));
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_SEEK }, MOVE_KEY(8), { BK_SEEK }), ROW(2, 20));
	order(test, ROW(2, 20), ROW(4, 40), ROW(8, 80));
}

static void defer_grants(struct kunit *test)
{
	struct bk_collection *q = test->priv, *other;
	const struct defer_step op = MOVE_KEY(8);
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, fill(q), 0);
	KUNIT_EXPECT_EQ(test, defer_head(q, 30, BK_COLLECTION_ALL, false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, defer_head(q, 30, MOVE_RIGHT, false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, MOVE_KEY(8)), -EACCES);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, { BK_ERASE, ITEM(8, 0) }), -EACCES);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, { BK_INSERT, ITEM(9, 1) }), -EACCES);
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_LIST_MOVE_BACK, 1 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, { BK_LIST_MOVE_BACK, 0x100 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, { BK_LIST_MOVE_BACK, 0x1000000 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, { 21 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, sequence(q, BK_RBTREE, MOVE_RIGHT, true, &op, 1), -EPROTO);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT | BK_COLLECTION_BITMAP_RUN, MOVE_KEY(8)), -EINVAL);
	other = bk_collection_create(BK_RBTREE, 1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other);
	KUNIT_EXPECT_EQ(test, sequence(other, BK_RBTREE, MOVE_RIGHT, true, &op, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, sequence(other, BK_RBTREE, BK_COLLECTION_ALL, true, &op, 1), -EPROTO);
	bk_collection_destroy(other);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_LIST_TAIL_KUNIT_TEST)
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_LIST_TAIL, MOVE_KEY(8)), -EACCES);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, { BK_LIST_POP_BACK }), -EACCES);
#else
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_LIST_TAIL, MOVE_KEY(8)), -EINVAL);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, { BK_LIST_POP_BACK }), -EPROTO);
#endif
	KUNIT_EXPECT_EQ(test, out, -1);
	order(test, ROW(8, 80), ROW(2, 20), ROW(4, 40));
}

static void defer_rollback(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	const struct defer_step op = MOVE_KEY(8);
	s32 out = -1;
	int i;

	KUNIT_ASSERT_EQ(test, fill(q), 0);
	for (i = 0; i < 3; i++) {
		bk_collection_fail_after(q, i);
		KUNIT_EXPECT_EQ(test, defer_head(q, 30, POLICY_RIGHTS, false, &out), -ENOMEM);
		KUNIT_EXPECT_EQ(test, out, -1);
		order(test, ROW(8, 80), ROW(2, 20), ROW(4, 40));
	}
	KUNIT_EXPECT_EQ(test, sequence(q, BK_LIST, MOVE_RIGHT, false, &op, 1), -ECANCELED);
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, MOVE_KEY(8), MOVE_KEY(9)), -ENOENT);
	order(test, ROW(8, 80), ROW(2, 20), ROW(4, 40));
	bk_collection_close(q);
	KUNIT_EXPECT_EQ(test, defer_head(q, 30, POLICY_RIGHTS, false, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, -1);
}

static void defer_allocation(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	u32 replace = BIT(BK_ERASE) | BIT(BK_INSERT);
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, fill(q), 0);
	/* Three successful clone nodes. Replacement needs a fourth node. */
	bk_collection_fail_after(q, 3);
	KUNIT_EXPECT_EQ(test, RUN(q, replace, { BK_ERASE, ITEM(8, 0) },
				  { BK_INSERT, ITEM(8, 80) }), -ENOMEM);
	order(test, ROW(8, 80), ROW(2, 20), ROW(4, 40));
	bk_collection_fail_after(q, 3);
	KUNIT_ASSERT_EQ(test, defer_head(q, 30, POLICY_RIGHTS, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	order(test, ROW(2, 20), ROW(4, 40), ROW(8, 80));
	/* Read grants did not copy. The next clone still hits that fourth node. */
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, MOVE_KEY(2)), -ENOMEM);
	order(test, ROW(2, 20), ROW(4, 40), ROW(8, 80));
	KUNIT_EXPECT_EQ(test, RUN(q, MOVE_RIGHT, MOVE_KEY(2)), 0);
	order(test, ROW(4, 40), ROW(8, 80), ROW(2, 20));
}

static struct kunit_case defer_cases[] = {
	KUNIT_CASE(defer_budget),
	KUNIT_CASE(defer_identity),
	KUNIT_CASE(defer_staged),
	KUNIT_CASE(defer_cursor),
	KUNIT_CASE(defer_grants),
	KUNIT_CASE(defer_rollback),
	KUNIT_CASE(defer_allocation),
	{}
};

static struct kunit_suite defer_suite = {
	.name = "blood-list-defer",
	.init = defer_init,
	.exit = defer_exit,
	.test_cases = defer_cases,
};
kunit_test_suite(defer_suite);

MODULE_LICENSE("GPL");
