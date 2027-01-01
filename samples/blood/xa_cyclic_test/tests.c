// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/blood/collections.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>

#define CYCLIC BK_COLLECTION_XA_CYCLIC
#define ITEM(k, v) (((k) << 16) | (v))
#define ROW(k, v) (ITEM(k, v) | ((k) << 8))

extern u64 bk_xa_cyclic_v1(u64 event, u64 reply);
BK_DEFINE_COLLECTION_RUNNER(assign_id, bk_xa_cyclic_v1)

/* Withhold the provisional result until collection_end has swapped stores. */
static int register_byte(struct bk_collection *owner, u8 value, s32 *out)
{
	s32 id;
	int ret;

	if (!out)
		return -EINVAL;
	ret = assign_id(owner, value, CYCLIC, false, &id);
	if (!ret)
		*out = id;
	return ret;
}

/* Replace only the terminal policy decision after a real successful insert. */
static u64 decline(u64 event, u64 reply)
{
	if (reply)
		return (u64)BK_OP_FAIL << 56 | ECANCELED;
	return bk_xa_cyclic_v1(event, reply);
}

static u64 wrong_id(u64 event, u64 reply)
{
	if (reply)
		return (u64)BK_OP_FINISH << 56 | 1;
	return bk_xa_cyclic_v1(event, reply);
}

BK_DEFINE_COLLECTION_RUNNER(decline_id, decline)
BK_DEFINE_COLLECTION_RUNNER(forge_id, wrong_id)

static int cyclic_init(struct kunit *test)
{
	struct bk_collection *owner;

	test->priv = NULL;
	if (!bk_tcg_guest())
		return -EPERM;
	owner = bk_collection_create(BK_XARRAY, 3);
	if (IS_ERR(owner))
		return PTR_ERR(owner);
	test->priv = owner;
	return 0;
}

static void cyclic_exit(struct kunit *test)
{
	struct bk_collection *owner = test->priv;

	if (!owner)
		return;
	bk_collection_close(owner);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), 0U);
	test->priv = NULL;
	bk_collection_destroy(owner);
}

/*
 * Native legacy operations and malformed requests use the same dispatcher.
 * Never return a provisional cyclic descriptor from this test helper.
 */
static int one(struct bk_collection *owner, u8 kind, u32 rights, u16 cmd, u32 arg)
{
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request req = {
		.op = kind, .role = BK_COLLECTION_ROLE, .resume = 1, .saved = cmd, .arg = arg,
	};
	int ret, result;

	ret = bk_collection_begin(owner, 0, rights, false);
	if (ret)
		return ret;
	result = bk_collection_dispatch(owner, &call, &req);
	ret = result;
	if (result >= 0) {
		bk_resume(&call, &req, result);
		req = (struct bk_request) { .op = BK_OP_FINISH };
		ret = bk_collection_dispatch(owner, &call, &req);
	}
	bk_collection_end(owner, ret);
	return ret || cmd == BK_XA_ALLOC_CYCLIC ? ret : result;
}

static int legacy(struct bk_collection *owner, u16 cmd, u8 key, u8 value)
{
	return one(owner, BK_XARRAY, BIT(cmd), cmd, ITEM(key, value));
}

static void count_live(struct kunit *test, unsigned int count)
{
	struct bk_collection *owner = test->priv;

	KUNIT_EXPECT_EQ(test, legacy(owner, BK_COUNT, 0, 0), (int)count);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), count);
}

/* The next candidate must be 3 although 1 is free. */
static void make_hole(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, register_byte(owner, 10, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 20, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 2);
	KUNIT_ASSERT_EQ(test, legacy(owner, BK_ERASE, 1, 0), ROW(1, 10));
}

static void check_hole(struct kunit *test)
{
	struct bk_collection *owner = test->priv;

	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 1, 0), -ENOENT);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 2, 0), ROW(2, 20));
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 3, 0), -ENOENT);
	count_live(test, 1);
}

static void cyclic_wrap(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	s32 out = -1;

	make_hole(test);
	check_hole(test);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 255, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 3);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 0, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	out = -17;
	KUNIT_EXPECT_EQ(test, register_byte(owner, 88, &out), -ENOSPC);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 1, 0), ROW(1, 0));
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 2, 0), ROW(2, 20));
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 3, 0), ROW(3, 255));
	count_live(test, 3);
	KUNIT_ASSERT_EQ(test, legacy(owner, BK_ERASE, 1, 0), ROW(1, 0));
	KUNIT_ASSERT_EQ(test, legacy(owner, BK_ERASE, 3, 0), ROW(3, 255));
	/* Next was 2, still occupied. Skip it before considering 1. */
	KUNIT_ASSERT_EQ(test, register_byte(owner, 90, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 3);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 91, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, legacy(owner, BK_ERASE, 1, 0), ROW(1, 91));
	/* Starting at 2 must now skip both 2 and 3 and wrap within this call. */
	KUNIT_ASSERT_EQ(test, register_byte(owner, 92, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 1, 0), ROW(1, 92));
}

static void cyclic_decline(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	s32 out = -17;

	make_hole(test);
	KUNIT_EXPECT_EQ(test, decline_id(owner, 30, CYCLIC, false, &out), -ECANCELED);
	KUNIT_EXPECT_EQ(test, out, -17);
	check_hole(test);
	/* ID 1 is in range and free, but was not the ID assigned. */
	KUNIT_EXPECT_EQ(test, forge_id(owner, 31, CYCLIC, false, &out), -EPROTO);
	KUNIT_EXPECT_EQ(test, out, -17);
	check_hole(test);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 32, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 3);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 3, 0), ROW(3, 32));
	count_live(test, 2);
}

static void cyclic_failure(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	s32 out = -17;
	int i;

	make_hole(test);
	for (i = 0; i < 2; i++) {
		/* Deny the only clone node, then the new candidate after copying. */
		bk_collection_fail_after(owner, i);
		KUNIT_EXPECT_EQ(test, register_byte(owner, 66, &out), -ENOMEM);
		KUNIT_EXPECT_EQ(test, out, -17);
		check_hole(test);
	}
	KUNIT_ASSERT_EQ(test, register_byte(owner, 67, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 3);
	bk_collection_fail_after(owner, 1);
	KUNIT_EXPECT_EQ(test, register_byte(owner, 68, &out), -ENOMEM);
	KUNIT_EXPECT_EQ(test, out, 3);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 2, 0), ROW(2, 20));
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 3, 0), ROW(3, 67));
	count_live(test, 2);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 69, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
}

static void cyclic_explicit(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	s32 out = -17;

	KUNIT_ASSERT_EQ(test, legacy(owner, BK_INSERT, 0, 0), 0);
	KUNIT_ASSERT_EQ(test, legacy(owner, BK_INSERT, 255, 255), 0);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_INSERT, 255, 1), -EEXIST);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 17, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, register_byte(owner, 18, &out), -ENOSPC);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 255, 0), 0xffffff);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_REPLACE, 1, 22), ROW(1, 17));
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 1, 0), ROW(1, 22));
	KUNIT_ASSERT_EQ(test, legacy(owner, BK_ERASE, 255, 0), 0xffffff);
	KUNIT_ASSERT_EQ(test, legacy(owner, BK_ERASE, 1, 0), ROW(1, 22));
	KUNIT_ASSERT_EQ(test, register_byte(owner, 23, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 2, 0), ROW(2, 23));
	count_live(test, 2);
}

static void cyclic_grants(struct kunit *test)
{
	struct bk_collection *owner = test->priv, *other;
	s32 out = -17;

	KUNIT_EXPECT_EQ(test, assign_id(owner, 7, BK_COLLECTION_ALL, false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, assign_id(owner, 7, BK_COLLECTION_READ, false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, assign_id(owner, 7, BIT(BK_INSERT), false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, assign_id(owner, 7, CYCLIC | BIT(BK_INSERT), false, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, one(owner, BK_XARRAY, CYCLIC, BK_INSERT, 7), -EACCES);
	KUNIT_EXPECT_EQ(test, one(owner, BK_XARRAY, CYCLIC, BK_ERASE, 0), -EACCES);
	KUNIT_EXPECT_EQ(test, one(owner, BK_XARRAY, CYCLIC, BK_LOOKUP, 0), -EACCES);
	other = bk_collection_create(BK_RBTREE, 3);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other);
	KUNIT_EXPECT_EQ(test, assign_id(other, 7, CYCLIC, false, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, one(other, BK_RBTREE, BK_COLLECTION_ALL, BK_XA_ALLOC_CYCLIC, 7),
			-EPROTO);
	bk_collection_destroy(other);
	KUNIT_EXPECT_EQ(test, out, -17);
	count_live(test, 0);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 7, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
}

static void cyclic_malformed(struct kunit *test)
{
	struct bk_collection *owner = test->priv;
	u32 bad[] = { 0x100, 0x10000, 0x1000000, 0xffffffff };
	s32 out = -17;
	unsigned int i;

	make_hole(test);
	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		KUNIT_EXPECT_EQ(test, one(owner, BK_XARRAY, CYCLIC, BK_XA_ALLOC_CYCLIC,
					  bad[i]), -EPROTO);
		KUNIT_EXPECT_EQ(test, one(owner, BK_XARRAY, BK_COLLECTION_READ,
					  BK_XA_ALLOC_CYCLIC, bad[i]), -EPROTO);
	}
	KUNIT_EXPECT_EQ(test, one(owner, BK_LIST, CYCLIC, BK_XA_ALLOC_CYCLIC, 7), -EPROTO);
	KUNIT_EXPECT_EQ(test, one(owner, BK_XARRAY, CYCLIC, 22, 0), -EPROTO);
	KUNIT_EXPECT_EQ(test, one(owner, BK_XARRAY, CYCLIC, BK_XA_ALLOC_CYCLIC, 7), -EPROTO);
	check_hole(test);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 44, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 3);
}

static void cyclic_bounds(struct kunit *test)
{
	struct bk_collection *owner = test->priv, *big;
	s32 out = -17;
	int i;

	big = bk_collection_create(BK_XARRAY, 32);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, big);
	for (i = 1; i <= 32; i++) {
		KUNIT_EXPECT_EQ(test, register_byte(big, i, &out), 0);
		KUNIT_EXPECT_EQ(test, out, i);
	}
	KUNIT_EXPECT_EQ(test, register_byte(big, 33, &out), -ENOSPC);
	KUNIT_EXPECT_EQ(test, out, 32);
	KUNIT_EXPECT_EQ(test, legacy(big, BK_LOOKUP, 32, 0), ROW(32, 32));
	bk_collection_close(big);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(big), 0U);
	bk_collection_destroy(big);
	KUNIT_ASSERT_EQ(test, register_byte(owner, 90, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	bk_collection_close(owner);
	KUNIT_EXPECT_EQ(test, register_byte(owner, 91, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), 0U);
}

static struct kunit_case cyclic_cases[] = {
	KUNIT_CASE(cyclic_wrap),
	KUNIT_CASE(cyclic_decline),
	KUNIT_CASE(cyclic_failure),
	KUNIT_CASE(cyclic_explicit),
	KUNIT_CASE(cyclic_grants),
	KUNIT_CASE(cyclic_malformed),
	KUNIT_CASE(cyclic_bounds),
	{}
};

static struct kunit_suite cyclic_suite = {
	.name = "blood-xa-cyclic",
	.init = cyclic_init,
	.exit = cyclic_exit,
	.test_cases = cyclic_cases,
};
kunit_test_suite(cyclic_suite);

MODULE_LICENSE("GPL");
