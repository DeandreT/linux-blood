// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/collections.h>
#include <linux/blood/tcg_guest.h>

extern u64 bk_rb_expiry_v1(u64 event, u64 reply);
extern u64 bk_rb_depleted_v1(u64 event, u64 reply);
BK_DEFINE_COLLECTION_RUNNER(expire, bk_rb_expiry_v1)
BK_DEFINE_COLLECTION_RUNNER(depleted, bk_rb_depleted_v1)

#define WALK (BIT(BK_SEEK) | BIT(BK_NEXT) | BK_COLLECTION_RB_PRUNE)
#define KEY(k) ((k) << 16)
#define ROW(k, v) (KEY(k) | ((k) << 8) | (v))

/* Only native setup and observations use the legacy keyed commands. */
static int step(struct bk_collection *owner, struct bk_call *call, u16 cmd, u32 arg)
{
	struct bk_request req = {
		.op = BK_RBTREE, .role = BK_COLLECTION_ROLE, .saved = cmd,
		.resume = call->pc + 1, .arg = arg,
	};
	int ret = bk_collection_dispatch(owner, call, &req);

	if (ret >= 0)
		bk_resume(call, &req, ret);
	return ret;
}

static int single(struct bk_collection *owner, u16 cmd, u32 arg)
{
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request finish = { .op = BK_OP_FINISH };
	int value, ret;

	ret = bk_collection_begin(owner, 0, BIT(cmd), false);
	if (ret)
		return ret;
	value = step(owner, &call, cmd, arg);
	ret = value < 0 ? value : bk_collection_dispatch(owner, &call, &finish);
	bk_collection_end(owner, ret);
	return ret ? ret : value;
}

/* Insertion order deliberately differs from traversal order. */
static const u8 keys[] = { 12, 3, 255, 8, 19, 24 };
static const u8 balances[] = { 0, 0, 0, 7, 0, 9 };

static int prune_init(struct kunit *test)
{
	struct bk_collection *owner;
	int i, ret;

	if (!bk_tcg_guest())
		return -EOPNOTSUPP;
	owner = bk_collection_create(BK_RBTREE, 7);
	if (IS_ERR(owner))
		return PTR_ERR(owner);
	for (i = 0; i < ARRAY_SIZE(keys); i++) {
		ret = single(owner, BK_INSERT, KEY(keys[i]) | balances[i]);
		if (ret) {
			bk_collection_destroy(owner);
			return ret;
		}
	}
	test->priv = owner;
	return 0;
}

static void prune_exit(struct kunit *test)
{
	struct bk_collection *owner = test->priv;

	bk_collection_close(owner);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), 0U);
	bk_collection_destroy(owner);
}

static void retained(struct kunit *test, unsigned int mask)
{
	struct bk_collection *owner = test->priv;
	int i, count = 0;

	for (i = 0; i < ARRAY_SIZE(keys); i++) {
		int expected = -ENOENT;

		if (mask & BIT(i)) {
			expected = ROW(keys[i], balances[i]);
			count++;
		}
		KUNIT_EXPECT_EQ(test, single(owner, BK_LOOKUP, KEY(keys[i])), expected);
	}
	KUNIT_EXPECT_EQ(test, single(owner, BK_COUNT, 0), count);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), (unsigned int)count);
}

static void expiry_prefix(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, expire(owner, 19, WALK, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 24);
	retained(test, BIT(5) | BIT(2));
	KUNIT_ASSERT_EQ(test, expire(owner, 255, WALK, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 256);
	retained(test, 0);
	KUNIT_ASSERT_EQ(test, expire(owner, 0, WALK, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 256);
}

static void mixed_buckets(struct kunit *test)
{
	s32 out = -1;

	/* Seek, erase 3, next 8, erase 12 and 19, next 24, erase 255, Finish. */
	KUNIT_ASSERT_EQ(test, depleted(test->priv, 0, WALK, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 6);
	retained(test, BIT(3) | BIT(5));
}

static void bounded_suffix(struct kunit *test)
{
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, depleted(test->priv, 9, WALK, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 4);
	retained(test, BIT(1) | BIT(3) | BIT(5));
}

static void successor_chain(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	int ret;

	KUNIT_ASSERT_EQ(test, bk_collection_begin(owner, 0, WALK, false), 0);
	KUNIT_EXPECT_EQ(test, step(owner, &call, BK_SEEK, KEY(9)), ROW(12, 0));
	KUNIT_EXPECT_EQ(test, step(owner, &call, BK_RB_ERASE_ADVANCE, 0), ROW(19, 0));
	KUNIT_EXPECT_EQ(test, step(owner, &call, BK_RB_ERASE_ADVANCE, 0), ROW(24, 9));
	KUNIT_EXPECT_EQ(test, step(owner, &call, BK_NEXT, 0), ROW(255, 0));
	KUNIT_EXPECT_EQ(test, step(owner, &call, BK_RB_ERASE_ADVANCE, 0), BK_COLLECTION_END);
	ret = step(owner, &call, BK_RB_ERASE_ADVANCE, 0);
	bk_collection_end(owner, ret);
	KUNIT_EXPECT_EQ(test, ret, -ESTALE);
	retained(test, 63);
}

static void stale_cursor(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	int i;

	KUNIT_EXPECT_EQ(test, single(owner, BK_RB_ERASE_ADVANCE, 0), -ESTALE);
	for (i = 0; i < 2; i++) {
		struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
		int ret;

		KUNIT_ASSERT_EQ(test, bk_collection_begin(owner, 0, WALK | BIT(BK_ERASE), false), 0);
		KUNIT_EXPECT_EQ(test, step(owner, &call, BK_SEEK, KEY(4)), ROW(8, 7));
		KUNIT_EXPECT_EQ(test, step(owner, &call, BK_ERASE, KEY(8)), ROW(8, 7));
		ret = step(owner, &call, i ? BK_NEXT : BK_RB_ERASE_ADVANCE, 0);
		bk_collection_end(owner, ret);
		KUNIT_EXPECT_EQ(test, ret, -ESTALE);
		retained(test, 63);
	}
}

static void refused_rights(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	struct bk_collection *list;
	s32 out = -1;
	int ret;

	list = bk_collection_create(BK_LIST, 1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, list);
	ret = bk_collection_begin(list, 0, WALK, false);
	if (!ret)
		bk_collection_end(list, -ECANCELED);
	bk_collection_destroy(list);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_EQ(test, expire(owner, 19, BK_COLLECTION_ALL, false, &out), -EACCES);
	/* The first removal succeeds in the copy; the retained bucket needs NEXT. */
	KUNIT_EXPECT_EQ(test, depleted(owner, 0, WALK & ~BIT(BK_NEXT), false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, out, -1);
	retained(test, 63);
}

static void malformed_request(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	int i;

	for (i = 0; i < 4; i++) {
		struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
		struct bk_request finish = { .op = BK_OP_FINISH, .saved = 1 };
		int ret;

		KUNIT_ASSERT_EQ(test, bk_collection_begin(owner, 0, WALK, false), 0);
		KUNIT_EXPECT_EQ(test, step(owner, &call, BK_SEEK, 0), ROW(3, 0));
		KUNIT_EXPECT_EQ(test, step(owner, &call, BK_RB_ERASE_ADVANCE, 0), ROW(8, 7));
		if (i == 0)
			ret = step(owner, &call, BK_RB_ERASE_ADVANCE, KEY(19));
		else if (i == 1) {
			call.reply ^= 1;
			ret = step(owner, &call, BK_RB_ERASE_ADVANCE, 0);
		} else if (i == 2) {
			ret = step(owner, &call, 15, 0);
		} else {
			ret = bk_collection_dispatch(owner, &call, &finish);
		}
		bk_collection_end(owner, ret);
		KUNIT_EXPECT_EQ(test, ret, -EPROTO);
		retained(test, 63);
	}
}

static void bounded_failure(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	s32 out = -1;

	bk_collection_fail_after(owner, 2);
	KUNIT_EXPECT_EQ(test, expire(owner, 19, WALK, false, &out), -ENOMEM);
	retained(test, 63);
	KUNIT_ASSERT_EQ(test, single(owner, BK_INSERT, KEY(1)), 0);
	KUNIT_EXPECT_EQ(test, depleted(owner, 0, WALK, false, &out), -E2BIG);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, single(owner, BK_LOOKUP, KEY(1)), ROW(1, 0));
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), 7U);
	KUNIT_ASSERT_EQ(test, single(owner, BK_ERASE, KEY(1)), ROW(1, 0));
	retained(test, 63);
}

static void invalid_reply(struct kunit *test)
{
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS,
				.pc = 2, .saved = BK_RB_ERASE_ADVANCE };
	u64 reply = (u64)BK_RBTREE << 56 | (u64)BK_COLLECTION_ROLE << 48 | ROW(8, 7);

	KUNIT_EXPECT_EQ(test, bk_rb_expiry_v1(bk_event(&call), reply ^ BIT_ULL(8)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_rb_depleted_v1(bk_event(&call), reply | BIT_ULL(32)), 0ULL);
	call.saved = BK_ERASE;
	KUNIT_EXPECT_EQ(test, bk_rb_depleted_v1(bk_event(&call), reply), 0ULL);
}

static struct kunit_case prune_cases[] = {
	KUNIT_CASE(expiry_prefix),
	KUNIT_CASE(mixed_buckets),
	KUNIT_CASE(bounded_suffix),
	KUNIT_CASE(successor_chain),
	KUNIT_CASE(stale_cursor),
	KUNIT_CASE(refused_rights),
	KUNIT_CASE(malformed_request),
	KUNIT_CASE(bounded_failure),
	KUNIT_CASE(invalid_reply),
	{}
};

static struct kunit_suite prune_suite = {
	.name = "blood-rb-prune",
	.init = prune_init,
	.exit = prune_exit,
	.test_cases = prune_cases,
};
kunit_test_suite(prune_suite);
