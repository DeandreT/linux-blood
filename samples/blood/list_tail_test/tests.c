// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/blood/collections.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>

extern u64 bk_list_tail_v1(u64 event, u64 reply);
BK_DEFINE_COLLECTION_RUNNER(pop_tail, bk_list_tail_v1)

#define TAIL BK_COLLECTION_LIST_TAIL
#define ITEM(k, v) (((k) << 16) | (v))
#define ROW(k, v) (ITEM(k, v) | ((k) << 8))

static int tail_init(struct kunit *test)
{
	struct bk_collection *q;

	test->priv = NULL;
	if (!bk_tcg_guest())
		return -EPERM;
	q = bk_collection_create(BK_LIST, 32);
	if (IS_ERR(q))
		return PTR_ERR(q);
	test->priv = q;
	return 0;
}

static void tail_exit(struct kunit *test)
{
	struct bk_collection *q = test->priv;

	if (!q)
		return;
	bk_collection_close(q);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 0U);
	test->priv = NULL;
	bk_collection_destroy(q);
}

struct tail_step {
	u16 cmd;
	u32 arg;
};

/* Exercise native setup and malformed requests without holding a lock at assertion. */
static int sequence(struct bk_collection *q, u8 kind, u32 rights,
		    const struct tail_step *steps, unsigned int nr)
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
		req = (struct bk_request) {
			.op = kind, .role = BK_COLLECTION_ROLE, .resume = i + 1,
			.saved = steps[i].cmd, .arg = steps[i].arg,
		};
		ret = bk_collection_dispatch(q, &call, &req);
		if (ret < 0)
			goto out;
		last = ret;
		bk_resume(&call, &req, ret);
	}
	req = (struct bk_request) { .op = BK_OP_FINISH };
	ret = bk_collection_dispatch(q, &call, &req);
out:
	bk_collection_end(q, ret);
	return ret ?: last;
}

#define RUN(q, rights, ...) ({						\
	const struct tail_step steps[] = { __VA_ARGS__ };		\
	sequence(q, BK_LIST, rights, steps, ARRAY_SIZE(steps));		\
})

static void tail_empty(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, pop_tail(q, 0, TAIL, false, &out), -ENOENT);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_ASSERT_GE(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(255, 255) }), 0);
	KUNIT_ASSERT_EQ(test, pop_tail(q, 0, TAIL, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 65535);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 0U);
	KUNIT_EXPECT_EQ(test, pop_tail(q, 0, TAIL, false, &out), -ENOENT);
	KUNIT_EXPECT_EQ(test, out, 65535);
}

static void tail_order(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_GE(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(8, 80) },
				  { BK_INSERT, ITEM(2, 20) }, { BK_INSERT, ITEM(0, 0) }), 0);
	KUNIT_ASSERT_EQ(test, pop_tail(q, 0, TAIL, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_SEEK }), ROW(8, 80));
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_SEEK }, { BK_NEXT }), ROW(2, 20));
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_COUNT }), 2);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 2U);
}

static void tail_deep(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	s32 out = -1;
	int i;

	KUNIT_ASSERT_EQ(test, BK_MAX_STEPS, 8);
	for (i = 0; i < 32; i++)
		KUNIT_ASSERT_GE(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(31 - i, i) }), 0);
	for (i = 31; i >= 0; i--) {
		KUNIT_ASSERT_EQ(test, pop_tail(q, 0, TAIL, false, &out), 0);
		KUNIT_EXPECT_EQ(test, out, ((31 - i) << 8) | i);
		KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), (unsigned int)i);
	}
}

static void tail_staging(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	u32 rights = TAIL | BIT(BK_STAGE) | BIT(BK_SPLICE);
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_STAGE, ITEM(7, 70) },
				  { BK_LIST_POP_BACK }), -ENOENT);
	KUNIT_ASSERT_GE(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(1, 10) }), 0);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_STAGE, ITEM(7, 70) },
				  { BK_LIST_POP_BACK }), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 1U);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_STAGE, ITEM(7, 70) },
				  { BK_LIST_POP_BACK }, { BK_SPLICE }), 0);
	KUNIT_ASSERT_EQ(test, pop_tail(q, 0, TAIL, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0x0746);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_STAGE, ITEM(8, 80) }, { BK_SPLICE },
				  { BK_LIST_POP_BACK }), ROW(8, 80));
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 0U);
	/* The allocation list ends in 4, but the spliced main list ends in 2. */
	KUNIT_ASSERT_EQ(test, RUN(q, rights | BIT(BK_INSERT), { BK_STAGE, ITEM(8, 80) },
				  { BK_STAGE, ITEM(2, 20) }, { BK_INSERT, ITEM(4, 40) },
				  { BK_SPLICE }), 0);
	KUNIT_ASSERT_EQ(test, pop_tail(q, 0, TAIL, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0x0214);
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_SEEK }), ROW(4, 40));
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_SEEK }, { BK_NEXT }), ROW(8, 80));
}

static void tail_cursor(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	u32 rights = TAIL | BK_COLLECTION_READ | BIT(BK_UNLINK);

	KUNIT_ASSERT_GE(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(3, 30) },
				  { BK_INSERT, ITEM(1, 10) }), 0);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_SEEK }, { BK_LIST_POP_BACK },
				  { BK_NEXT }), -ESTALE);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_SEEK }, { BK_LIST_POP_BACK },
				  { BK_UNLINK }), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 2U);
	KUNIT_EXPECT_EQ(test, RUN(q, rights, { BK_SEEK }, { BK_LIST_POP_BACK },
				  { BK_SEEK }), ROW(3, 30));
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 1U);
}

static void tail_grant(struct kunit *test)
{
	struct bk_collection *q = test->priv, *other;
	const struct tail_step op = { BK_LIST_POP_BACK };
	s32 out = -1;

	KUNIT_ASSERT_GE(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(9, 30) }), 0);
	KUNIT_EXPECT_EQ(test, pop_tail(q, 0, BK_COLLECTION_ALL, false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, pop_tail(q, 0, BK_COLLECTION_READ, false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, RUN(q, TAIL, { BK_ERASE, ITEM(9, 0) }), -EACCES);
	KUNIT_EXPECT_EQ(test, RUN(q, TAIL, { BK_LIST_POP_BACK, 1 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, RUN(q, TAIL, { BK_LIST_POP_BACK, 0xff0000 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, sequence(q, BK_RBTREE, TAIL, &op, 1), -EPROTO);
	other = bk_collection_create(BK_RBTREE, 1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other);
	KUNIT_EXPECT_EQ(test, pop_tail(other, 0, TAIL, false, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, sequence(other, BK_RBTREE, BK_COLLECTION_ALL, &op, 1), -EPROTO);
	bk_collection_destroy(other);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 1U);
}

static void tail_rollback(struct kunit *test)
{
	struct bk_collection *q = test->priv;
	s32 out = -1;
	int i;

	KUNIT_ASSERT_GE(test, RUN(q, BIT(BK_INSERT), { BK_INSERT, ITEM(4, 40) },
				  { BK_INSERT, ITEM(2, 20) }), 0);
	for (i = 0; i < 2; i++) {
		bk_collection_fail_after(q, i);
		KUNIT_EXPECT_EQ(test, pop_tail(q, 0, TAIL, false, &out), -ENOMEM);
		KUNIT_EXPECT_EQ(test, out, -1);
		KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 2U);
	}
	bk_collection_fail_after(q, 2);
	KUNIT_EXPECT_EQ(test, RUN(q, TAIL | BIT(BK_INSERT), { BK_LIST_POP_BACK },
				  { BK_INSERT, ITEM(6, 60) }), -ENOMEM);
	KUNIT_EXPECT_EQ(test, pop_tail(q, 1, TAIL, false, &out), -ECANCELED);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 2U);
	KUNIT_EXPECT_EQ(test, RUN(q, BK_COLLECTION_READ, { BK_SEEK }), ROW(4, 40));
	KUNIT_ASSERT_EQ(test, pop_tail(q, 0, TAIL, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0x0214);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(q), 1U);
	bk_collection_close(q);
	KUNIT_EXPECT_EQ(test, pop_tail(q, 0, TAIL, false, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, 0x0214);
}

static struct kunit_case tail_cases[] = {
	KUNIT_CASE(tail_empty),
	KUNIT_CASE(tail_order),
	KUNIT_CASE(tail_deep),
	KUNIT_CASE(tail_staging),
	KUNIT_CASE(tail_cursor),
	KUNIT_CASE(tail_grant),
	KUNIT_CASE(tail_rollback),
	{}
};

static struct kunit_suite tail_suite = {
	.name = "blood-list-tail",
	.init = tail_init,
	.exit = tail_exit,
	.test_cases = tail_cases,
};
kunit_test_suite(tail_suite);

MODULE_LICENSE("GPL");
