// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/blood/record_policy.h>
#include <linux/module.h>

BK_DEFINE_RECORD_POLICY(pack_start, bk_packing_step_v1, 9, 3, 10)

static void pack_release(void *data)
{
	bk_f_release(data);
}

static int pack_init(struct kunit *test)
{
	struct bk_f_owner *owner;

	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	owner = kunit_kzalloc(test, sizeof(*owner), GFP_KERNEL);
	if (!owner)
		return -ENOMEM;
	test->priv = owner;
	return kunit_add_action_or_reset(test, pack_release, owner);
}

#define PACK_PARAMS(seed_value, nr, text) \
	((struct bk_f_params){ .seed = (seed_value), .capacity = (nr), \
			       .amount = (text), .extent = sizeof(text) })

static void check_slip(struct kunit *test, struct bk_f_params params,
		       u16 original, u16 approved, u16 latest, u16 chosen,
		       const char *summary)
{
	struct bk_f_owner *o = test->priv;
	struct bk_f_counts old = o->counts;
	struct bk_f_state *s;
	u16 value = 0;

	KUNIT_ASSERT_EQ(test, pack_start(o, params, BK_F_NONE), 0);
	s = o->state;
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_PTR_EQ(test, s->anchor, s);
	KUNIT_EXPECT_EQ(test, s->count, (size_t)3);
	KUNIT_ASSERT_EQ(test, bk_f_inspect(s, 0, &value), 0);
	KUNIT_EXPECT_EQ(test, value, original);
	KUNIT_ASSERT_EQ(test, bk_f_inspect(s, 1, &value), 0);
	KUNIT_EXPECT_EQ(test, value, approved);
	KUNIT_ASSERT_EQ(test, bk_f_inspect(s, 2, &value), 0);
	KUNIT_EXPECT_EQ(test, value, latest);
	KUNIT_EXPECT_EQ(test, bk_f_inspect(s, 3, &value), -ERANGE);
	KUNIT_EXPECT_EQ(test, value, latest);
	KUNIT_EXPECT_EQ(test, s->selected, chosen);
	KUNIT_EXPECT_STREQ(test, s->summary, summary);
	KUNIT_EXPECT_EQ(test, pack_start(o, params, BK_F_NONE), -EBUSY);
	KUNIT_EXPECT_PTR_EQ(test, o->state, s);
	KUNIT_EXPECT_EQ(test, o->counts.transfers, 1U);
	KUNIT_EXPECT_EQ(test, o->counts.arrays, old.arrays + 1);
	KUNIT_EXPECT_EQ(test, o->counts.pins, old.pins + 1);
	KUNIT_EXPECT_EQ(test, o->counts.array_drops, old.array_drops);
	KUNIT_EXPECT_EQ(test, o->counts.pin_drops, old.pin_drops);
	bk_f_release(o);
	bk_f_release(o);
	KUNIT_EXPECT_NULL(test, o->state);
	KUNIT_EXPECT_EQ(test, o->counts.releases, 1U);
	KUNIT_EXPECT_EQ(test, o->counts.array_drops, o->counts.arrays);
	KUNIT_EXPECT_EQ(test, o->counts.pin_drops, o->counts.pins);
}

static void slip_ordinary(struct kunit *test)
{
	check_slip(test, PACK_PARAMS(9, 3, "71"), 80, 84, 80, 84, "value=84");
}

static void slip_fragile(struct kunit *test)
{
	check_slip(test, PACK_PARAMS(9, 3, "72"), 81, 85, 81, 85, "value=85");
}

static void slip_rush(struct kunit *test)
{
	check_slip(test, PACK_PARAMS(9, 3, "73"), 82, 86, 82, 86, "value=86");
}

static void slip_review(struct kunit *test)
{
	check_slip(test, PACK_PARAMS(9, 4, "74"), 83, 87, 91, 91, "value=91");
}

static void slip_maximum(struct kunit *test)
{
	check_slip(test, PACK_PARAMS(0, 3, "65523"), 65523, 65527, 65531, 65531,
		   "value=65531");
}

static void refused(struct kunit *test, struct bk_f_params params,
		    enum bk_f_fault fault, int error, unsigned int pins, unsigned int arrays)
{
	struct bk_f_owner *o = test->priv;
	struct bk_f_counts old = o->counts;

	KUNIT_EXPECT_EQ(test, pack_start(o, params, fault), error);
	KUNIT_EXPECT_NULL(test, o->state);
	bk_f_release(o);
	bk_f_release(o);
	KUNIT_EXPECT_EQ(test, o->counts.pins, old.pins + pins);
	KUNIT_EXPECT_EQ(test, o->counts.arrays, old.arrays + arrays);
	KUNIT_EXPECT_EQ(test, o->counts.pin_drops, old.pin_drops + pins);
	KUNIT_EXPECT_EQ(test, o->counts.array_drops, old.array_drops + arrays);
	KUNIT_EXPECT_EQ(test, o->counts.transfers, 0U);
	KUNIT_EXPECT_EQ(test, o->counts.releases, 0U);
}

static void slip_rejected(struct kunit *test)
{
	refused(test, PACK_PARAMS(9, 3, "75"), BK_F_NONE, -ERANGE, 1, 1);
	refused(test, PACK_PARAMS(9, 3, "79"), BK_F_NONE, -ERANGE, 1, 1);
	refused(test, PACK_PARAMS(0, 3, "0"), BK_F_NONE, -EINVAL, 1, 1);
	refused(test, PACK_PARAMS(0, 3, "3"), BK_F_NONE, -EINVAL, 1, 1);
}

static void slip_rollback(struct kunit *test)
{
	struct bk_f_params p = PACK_PARAMS(9, 3, "74");

	refused(test, p, BK_F_PIN, -ENOMEM, 0, 0);
	refused(test, p, BK_F_ARRAY, -ENOMEM, 1, 0);
	refused(test, PACK_PARAMS(9, 3, "x"), BK_F_NONE, -EINVAL, 1, 0);
	refused(test, PACK_PARAMS(9, 3, "65535"), BK_F_NONE, -EOVERFLOW, 1, 0);
	refused(test, PACK_PARAMS(9, 2, "74"), BK_F_NONE, -ENOSPC, 1, 1);
	refused(test, p, BK_F_COMMIT, -ECANCELED, 1, 1);
	check_slip(test, p, 83, 87, 91, 91, "value=91");
}

static void slip_edges(struct kunit *test)
{
	struct bk_call c = { .entry = BK_F_SCOPE, .bus = BK_F_SCOPE };
	struct bk_request req;
	/* A review, including the parse operand, three writes and chosen index. */
	static const u32 args[] = { 0x030009, 0x0a0009, 83, 87, 91, 2, 91 };
	static const int replies[] = { 9, 83, 83, 87, 91, 91, 0 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(args); i++) {
		KUNIT_ASSERT_EQ(test, bk_decode(bk_packing_step_v1(bk_event(&c), c.reply), &req), 0);
		KUNIT_ASSERT_TRUE(test, bk_match(&req, 0xf0 + i, BK_F_ROLE, i + 1, args[i]));
		bk_resume(&c, &req, replies[i]);
	}
	KUNIT_ASSERT_EQ(test, bk_decode(bk_packing_step_v1(bk_event(&c), c.reply), &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FINISH, 0, 0, 0));
}

static void slip_wire(struct kunit *test)
{
	struct bk_call c = { .entry = BK_F_SCOPE, .bus = BK_F_SCOPE };
	u64 start = bk_event(&c);
	static const u64 changes[] = {
		BIT_ULL(56), BIT_ULL(48), BIT_ULL(40), BIT_ULL(32),
		8ULL << 24, BIT_ULL(8), 1,
	};
	/* Original with approval, missing approval, missing review, wrong
	 * selected disposition, and a nonzero format acknowledgement.
	 */
	static const u32 bad_echo[] = { 84, 80, 83, 87, 1 };
	struct bk_request req;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(changes); i++)
		KUNIT_EXPECT_EQ(test, bk_packing_step_v1(start ^ changes[i], 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_packing_step_v1(start, 1), 0ULL);
	for (i = 1; i <= 7; i++) {
		u64 event = start | ((u64)i << 24);
		u64 reply = ((0xefULL + i) << 56) | ((u64)BK_F_ROLE << 48);
		u64 invalid[] = {
			reply ^ BIT_ULL(56), reply ^ BIT_ULL(48), reply | BIT_ULL(32),
			reply | 65536, reply | (u32)-4096,
		};
		unsigned int j;

		for (j = 0; j < ARRAY_SIZE(invalid); j++) {
			u64 word = bk_packing_step_v1(event, invalid[j]);

			KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
			KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FAIL, 0, 0, EPROTO));
		}
		KUNIT_ASSERT_EQ(test, bk_decode(bk_packing_step_v1(event, reply | (u32)-EIO),
						&req), 0);
		KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FAIL, 0, 0, EIO));
		if (i >= 3) {
			u64 word = bk_packing_step_v1(event, reply | bad_echo[i - 3]);

			KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
			KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FAIL, 0, 0, EPROTO));
		}
	}
}

static struct kunit_case pack_cases[] = {
	KUNIT_CASE(slip_ordinary),
	KUNIT_CASE(slip_fragile),
	KUNIT_CASE(slip_rush),
	KUNIT_CASE(slip_review),
	KUNIT_CASE(slip_maximum),
	KUNIT_CASE(slip_rejected),
	KUNIT_CASE(slip_rollback),
	KUNIT_CASE(slip_edges),
	KUNIT_CASE(slip_wire),
	{}
};

static struct kunit_suite pack_suite = {
	.name = "blood-checked-projection",
	.init = pack_init,
	.test_cases = pack_cases,
};
kunit_test_suite(pack_suite);
MODULE_LICENSE("GPL");
