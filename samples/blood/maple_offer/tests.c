// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/collections.h>
#include <linux/blood/tcg_guest.h>

extern u64 bk_maple_relocate_v1(u64 event, u64 reply);
extern u64 bk_maple_decline_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(move_pump, bk_maple_relocate_v1, bk_offer_dispatch, struct bk_offer)
BK_DEFINE_RUNNER(fixed_pump, bk_maple_decline_v1, bk_offer_dispatch, struct bk_offer)

#define RANGE_ARG(lo, hi, v) (((lo) << 16) | ((hi) << 8) | (v))
#define SEED_RANGE RANGE_ARG(10, 15, 7)
#define PROPOSAL RANGE_ARG(14, 17, 42)
#define ALTERNATE RANGE_ARG(20, 23, 0)

static struct bk_call start_call(void)
{
	return (struct bk_call) { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
}

/* Use the original dispatcher for setup and independent committed reads. */
static int legacy(struct bk_collection *owner, u16 cmd, u32 arg)
{
	struct bk_call call = start_call();
	struct bk_request req = { .op = BK_MAPLE, .role = BK_COLLECTION_ROLE,
				  .resume = 1, .saved = cmd, .arg = arg };
	struct bk_request finish = { .op = BK_OP_FINISH };
	int ret, value;

	ret = bk_collection_begin(owner, 0, BK_COLLECTION_ALL & BIT(cmd), false);
	if (ret)
		return ret;
	value = bk_collection_dispatch(owner, &call, &req);
	ret = value;
	if (value >= 0) {
		bk_resume(&call, &req, value);
		ret = bk_collection_dispatch(owner, &call, &finish);
	}
	bk_collection_end(owner, ret);
	return ret ? ret : value;
}

static int run_policy(struct bk_collection *owner, bool movable, bool grant, s32 *out)
{
	struct bk_offer tx = {};
	int ret;

	ret = bk_offer_begin(&tx, owner, grant);
	if (ret)
		return ret;
	if (movable)
		ret = move_pump(&tx, BK_COLLECTION_ENTRY, BK_COLLECTION_BUS, 0, out);
	else
		ret = fixed_pump(&tx, BK_COLLECTION_ENTRY, BK_COLLECTION_BUS, 0, out);
	return bk_offer_end(&tx, ret);
}

static int offer_init(struct kunit *test)
{
	struct bk_collection *owner;
	int ret;

	if (!bk_tcg_guest())
		return -EOPNOTSUPP;
	owner = bk_collection_create(BK_MAPLE, 3);
	if (IS_ERR(owner))
		return PTR_ERR(owner);
	ret = legacy(owner, BK_INSERT, SEED_RANGE);
	if (ret) {
		bk_collection_destroy(owner);
		return ret;
	}
	test->priv = owner;
	return 0;
}

static void offer_exit(struct kunit *test)
{
	struct bk_collection *owner = test->priv;

	bk_collection_close(owner);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), 0U);
	bk_collection_destroy(owner);
}

static void check_seed(struct kunit *test, unsigned int count)
{
	struct bk_collection *owner = test->priv;
	int i;

	for (i = 10; i <= 15; i++)
		KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, i << 16), SEED_RANGE);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 16 << 16), -ENOENT);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_LOOKUP, 17 << 16), -ENOENT);
	KUNIT_EXPECT_EQ(test, legacy(owner, BK_COUNT, 0), (int)count);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), count);
}

static void move_window(struct kunit *test)
{
	s32 out = -1;
	int i;

	KUNIT_EXPECT_EQ(test, run_policy(test->priv, true, true, &out), 0);
	KUNIT_EXPECT_EQ(test, out, BK_INSERTED);
	check_seed(test, 2);
	for (i = 20; i <= 23; i++)
		KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, i << 16),
				RANGE_ARG(20, 23, 42));
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, 19 << 16), -ENOENT);
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, 24 << 16), -ENOENT);
}

static void fixed_window(struct kunit *test)
{
	s32 out = -1;

	/* The grant permits relocation. The author chooses to abandon. */
	KUNIT_EXPECT_EQ(test, run_policy(test->priv, false, true, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	check_seed(test, 1);
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, 20 << 16), -ENOENT);
}

static void fallback_busy(struct kunit *test)
{
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, legacy(test->priv, BK_INSERT, RANGE_ARG(23, 23, 8)), 0);
	KUNIT_EXPECT_EQ(test, run_policy(test->priv, true, true, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	check_seed(test, 2);
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, 23 << 16), RANGE_ARG(23, 23, 8));
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, 20 << 16), -ENOENT);
}

static void primary_free(struct kunit *test)
{
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, legacy(test->priv, BK_ERASE, 10 << 16), SEED_RANGE);
	KUNIT_EXPECT_EQ(test, run_policy(test->priv, true, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, BK_INSERTED);
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, 14 << 16), PROPOSAL);
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, 17 << 16), PROPOSAL);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(test->priv), 1U);
}

/* Hand-built edges use the same continuation and lock as the two pumps.
 * No fatal assertions between a successful begin and end.
 */
static int step(struct bk_offer *tx, struct bk_call *call, u16 cmd, u32 arg)
{
	struct bk_request req = { .op = BK_MAPLE, .role = BK_COLLECTION_ROLE,
				  .resume = call->pc + 1, .saved = cmd, .arg = arg };
	int ret = bk_offer_dispatch(tx, call, &req);

	if (ret >= 0)
		bk_resume(call, &req, ret);
	return ret;
}

static int finish_offer(struct bk_offer *tx, struct bk_call *call, u32 value)
{
	struct bk_request finish = { .op = BK_OP_FINISH, .arg = value };

	return bk_offer_dispatch(tx, call, &finish);
}

static void same_candidate(struct kunit *test)
{
	struct bk_offer tx = {};
	struct bk_call call = start_call();
	const struct bk_record *rejected;
	int ret;

	KUNIT_ASSERT_EQ(test, bk_offer_begin(&tx, test->priv, true), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_OFFER, PROPOSAL), BK_OCCUPIED);
	rejected = tx.pending;
	KUNIT_EXPECT_NOT_NULL(test, rejected);
	KUNIT_EXPECT_FALSE(test, bk_offer_stored(&tx, 14, rejected));
	KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_RELOCATE, ALTERNATE), BK_INSERTED);
	KUNIT_EXPECT_PTR_EQ(test, tx.pending, NULL);
	KUNIT_EXPECT_TRUE(test, bk_offer_stored(&tx, 20, rejected));
	KUNIT_EXPECT_TRUE(test, bk_offer_stored(&tx, 23, rejected));
	ret = finish_offer(&tx, &call, BK_INSERTED);
	KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, ret), 0);
	check_seed(test, 2);
}

static void inclusive_edges(struct kunit *test)
{
	const u32 args[] = { RANGE_ARG(0, 0, 0), RANGE_ARG(255, 255, 255) };
	struct bk_offer tx = {};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(args); i++) {
		struct bk_call call = start_call();
		int ret;

		KUNIT_ASSERT_EQ(test, bk_offer_begin(&tx, test->priv, false), 0);
		KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_OFFER, args[i]), BK_INSERTED);
		ret = finish_offer(&tx, &call, BK_INSERTED);
		KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, ret), 0);
		KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, args[i] & 0xff0000),
				(int)args[i]);
	}
	check_seed(test, 3);
}

static void retry_denied(struct kunit *test)
{
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, run_policy(test->priv, true, false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, out, -1);
	check_seed(test, 1);
}

static void allocation_refused(struct kunit *test)
{
	s32 out = -1;

	/* Permit the seed copy, then refuse the new candidate. */
	bk_collection_fail_after(test->priv, 1);
	KUNIT_EXPECT_EQ(test, run_policy(test->priv, true, true, &out), -ENOMEM);
	KUNIT_EXPECT_EQ(test, out, -1);
	check_seed(test, 1);
}

static void capacity_refused(struct kunit *test)
{
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, legacy(test->priv, BK_INSERT, RANGE_ARG(1, 1, 8)), 0);
	KUNIT_ASSERT_EQ(test, legacy(test->priv, BK_INSERT, RANGE_ARG(2, 2, 9)), 0);
	KUNIT_EXPECT_EQ(test, run_policy(test->priv, true, true, &out), -ENOSPC);
	KUNIT_EXPECT_EQ(test, out, -1);
	check_seed(test, 3);
}

static void refused(struct kunit *test, bool pending, u16 cmd, u32 arg, int error)
{
	struct bk_call call = start_call();
	struct bk_offer tx = {};
	int ret;

	KUNIT_ASSERT_EQ(test, bk_offer_begin(&tx, test->priv, true), 0);
	if (pending)
		KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_OFFER, PROPOSAL), BK_OCCUPIED);
	ret = step(&tx, &call, cmd, arg);
	KUNIT_EXPECT_EQ(test, ret, error);
	KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, ret), error);
	KUNIT_EXPECT_PTR_EQ(test, tx.pending, NULL);
	check_seed(test, 1);
}

static void invalid_offer(struct kunit *test)
{
	struct bk_call call = start_call();
	struct bk_offer tx = {};
	struct bk_request bad = { .op = BK_MAPLE, .role = BK_COLLECTION_ROLE + 1,
				  .resume = 1, .saved = BK_OFFER, .arg = PROPOSAL };
	int ret;

	KUNIT_ASSERT_EQ(test, bk_offer_begin(&tx, test->priv, true), 0);
	ret = bk_offer_dispatch(&tx, &call, &bad);
	KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, ret), -EPROTO);
	check_seed(test, 1);
	refused(test, false, BK_OFFER, RANGE_ARG(4, 3, 42), -ERANGE);
	refused(test, true, BK_RELOCATE, RANGE_ARG(22, 21, 0), -ERANGE);
	refused(test, true, BK_RELOCATE, ALTERNATE | 99, -EPROTO);
	refused(test, true, BK_ABANDON, 1, -EPROTO);
	refused(test, false, BK_INSERT, PROPOSAL, -EPROTO);
}

static void order_and_duplicates(struct kunit *test)
{
	struct bk_call call = start_call();
	struct bk_offer tx = {};
	int ret;

	refused(test, false, BK_RELOCATE, ALTERNATE, -EPROTO);
	refused(test, false, BK_ABANDON, 0, -EPROTO);
	refused(test, true, BK_OFFER, PROPOSAL, -EALREADY);
	KUNIT_ASSERT_EQ(test, bk_offer_begin(&tx, test->priv, true), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_OFFER, PROPOSAL), BK_OCCUPIED);
	KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_RELOCATE, RANGE_ARG(8, 10, 0)),
			BK_OCCUPIED);
	ret = step(&tx, &call, BK_RELOCATE, ALTERNATE);
	KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, ret), -EALREADY);
	check_seed(test, 1);
}

static void finish_rollback(struct kunit *test)
{
	struct bk_offer tx = {};
	int i;

	for (i = 0; i < 2; i++) {
		struct bk_call call = start_call();
		int ret;

		KUNIT_ASSERT_EQ(test, bk_offer_begin(&tx, test->priv, true), 0);
		KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_OFFER, PROPOSAL), BK_OCCUPIED);
		if (i)
			KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_RELOCATE, ALTERNATE),
					BK_INSERTED);
		ret = finish_offer(&tx, &call, BK_OCCUPIED);
		KUNIT_EXPECT_EQ(test, ret, -EPROTO);
		KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, ret), -EPROTO);
		check_seed(test, 1);
		KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_LOOKUP, 20 << 16), -ENOENT);
	}
}

static void wrong_owner(struct kunit *test)
{
	struct bk_collection *other = bk_collection_create(BK_MAPLE, 2);
	struct bk_offer tx = {}, foreign = {};
	struct bk_call call = start_call();
	int ret;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other);
	ret = bk_offer_begin(&foreign, other, true);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (!ret) {
		KUNIT_EXPECT_EQ(test, step(&foreign, &call, BK_OFFER, PROPOSAL), BK_INSERTED);
		KUNIT_EXPECT_EQ(test, bk_offer_end(&foreign, -ECANCELED), -ECANCELED);
	}
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(other), 0U);
	bk_collection_destroy(other);

	call = start_call();
	KUNIT_ASSERT_EQ(test, bk_offer_begin(&tx, test->priv, true), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_OFFER, PROPOSAL), BK_OCCUPIED);
	/* Even a forged context with the right owner and continuation is foreign. */
	foreign = tx;
	KUNIT_EXPECT_EQ(test, step(&foreign, &call, BK_RELOCATE, ALTERNATE), -EACCES);
	KUNIT_EXPECT_EQ(test, bk_offer_end(&foreign, 0), -EACCES);
	KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, -ECANCELED), -ECANCELED);
	check_seed(test, 1);
}

static void stale_offer(struct kunit *test)
{
	struct bk_call call = start_call(), old;
	struct bk_offer tx = {};
	int ret;

	KUNIT_ASSERT_EQ(test, bk_offer_begin(&tx, test->priv, true), 0);
	KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_OFFER, PROPOSAL), BK_OCCUPIED);
	old = call;
	KUNIT_EXPECT_EQ(test, step(&tx, &call, BK_ABANDON, 0), 0);
	KUNIT_EXPECT_PTR_EQ(test, tx.pending, NULL);
	ret = step(&tx, &old, BK_RELOCATE, ALTERNATE);
	KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, ret), -EPROTO);
	KUNIT_EXPECT_EQ(test, step(&tx, &old, BK_ABANDON, 0), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_offer_end(&tx, 0), -ESTALE);
	check_seed(test, 1);
	bk_collection_close(test->priv);
	KUNIT_EXPECT_EQ(test, bk_offer_begin(&tx, test->priv, true), -ENODEV);
}

static void legacy_overlap(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_INSERT, PROPOSAL), -EEXIST);
	KUNIT_EXPECT_EQ(test, legacy(test->priv, BK_INSERT, RANGE_ARG(9, 8, 1)), -ERANGE);
	check_seed(test, 1);
}

static struct kunit_case offer_cases[] = {
	KUNIT_CASE(move_window),
	KUNIT_CASE(fixed_window),
	KUNIT_CASE(fallback_busy),
	KUNIT_CASE(primary_free),
	KUNIT_CASE(same_candidate),
	KUNIT_CASE(inclusive_edges),
	KUNIT_CASE(retry_denied),
	KUNIT_CASE(allocation_refused),
	KUNIT_CASE(capacity_refused),
	KUNIT_CASE(invalid_offer),
	KUNIT_CASE(order_and_duplicates),
	KUNIT_CASE(finish_rollback),
	KUNIT_CASE(wrong_owner),
	KUNIT_CASE(stale_offer),
	KUNIT_CASE(legacy_overlap),
	{}
};

static struct kunit_suite offer_suite = {
	.name = "blood-maple-offer",
	.init = offer_init,
	.exit = offer_exit,
	.test_cases = offer_cases,
};
kunit_test_suite(offer_suite);
