/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only by the built-in blood_numbers sample. */
#include <kunit/test.h>

static struct bk_f_params bf_params(void)
{
	return (struct bk_f_params) {
		.seed = 1, .capacity = 3, .amount = "71", .extent = sizeof("71"),
	};
}

static void bf_expect_failure(struct kunit *test, struct bk_f_params params,
			      enum bk_f_fault fault, int error, u32 pins, u32 arrays)
{
	struct bk_f_owner owner = {};
	int ret = bk_f_start(&owner, params, fault);

	KUNIT_EXPECT_EQ(test, ret, error);
	KUNIT_EXPECT_NULL(test, owner.state);
	bk_f_release(&owner);
	KUNIT_EXPECT_EQ(test, owner.counts.pins, pins);
	KUNIT_EXPECT_EQ(test, owner.counts.arrays, arrays);
	KUNIT_EXPECT_EQ(test, owner.counts.transfers, 0U);
	KUNIT_EXPECT_EQ(test, owner.counts.releases, 0U);
	KUNIT_EXPECT_EQ(test, owner.counts.array_drops, arrays);
	KUNIT_EXPECT_EQ(test, owner.counts.pin_drops, pins);
}

static void bf_minimal_test(struct kunit *test)
{
	struct bk_f_owner owner = {};
	struct bk_f_params p = bf_params();
	struct bk_f_state *s;
	const u8 expected[] = { 108, 0, 1, 0 };
	u8 bytes[4] = {};
	u16 value = 0;

	KUNIT_ASSERT_EQ(test, bk_f_start(&owner, p, BK_F_NONE), 0);
	s = owner.state;
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_PTR_EQ(test, s->anchor, s);
	KUNIT_EXPECT_EQ(test, s->count, (size_t)3);
	KUNIT_EXPECT_EQ(test, bk_f_inspect(s, 0, &value), 0);
	KUNIT_EXPECT_EQ(test, value, (u16)72);
	KUNIT_EXPECT_EQ(test, bk_f_project(s, 1, bytes, sizeof(bytes)), 0);
	KUNIT_EXPECT_MEMEQ(test, bytes, expected, sizeof(bytes));
	KUNIT_EXPECT_EQ(test, bk_f_project(s, 1, bytes, 3), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_inspect(s, SIZE_MAX, &value), -ERANGE);
	KUNIT_EXPECT_EQ(test, s->selected, (u16)200);
	KUNIT_EXPECT_STREQ(test, s->summary, "value=200");
	KUNIT_EXPECT_EQ(test, bk_f_start(&owner, p, BK_F_NONE), -EBUSY);
	KUNIT_EXPECT_PTR_EQ(test, owner.state, s);
	KUNIT_EXPECT_EQ(test, owner.counts.transfers, 1U);
	KUNIT_EXPECT_EQ(test, owner.counts.pin_drops, 0U);
	KUNIT_EXPECT_EQ(test, owner.counts.array_drops, 0U);
	bk_f_release(&owner);
	bk_f_release(&owner);
	KUNIT_EXPECT_NULL(test, owner.state);
	KUNIT_EXPECT_EQ(test, owner.counts.releases, 1U);
	KUNIT_EXPECT_EQ(test, owner.counts.array_drops, 1U);
	KUNIT_EXPECT_EQ(test, owner.counts.pin_drops, 1U);
}

static void bf_parameters_test(struct kunit *test)
{
	struct bk_f_owner owner = {};
	char amount[4] = {};
	struct bk_f_params p = { 0, 8, amount, sizeof(amount) };
	const struct kparam_string storage = { .maxlen = sizeof(amount), .string = amount };
	const struct kernel_param text = { .name = "bf.amount", .str = &storage };
	const struct kernel_param seed = { .name = "bf.seed", .arg = &p.seed };
	u16 value = 0;

	KUNIT_ASSERT_EQ(test, param_set_uint("9", &seed), 0);
	KUNIT_EXPECT_EQ(test, param_set_uint("4294967296", &seed), -ERANGE);
	KUNIT_ASSERT_EQ(test, param_set_copystring("21", &text), 0);
	KUNIT_EXPECT_EQ(test, param_set_copystring("1234", &text), -ENOSPC);
	KUNIT_ASSERT_EQ(test, bk_f_start(&owner, p, BK_F_NONE), 0);
	KUNIT_ASSERT_NOT_NULL(test, owner.state);
	amount[0] = '8';
	KUNIT_EXPECT_STREQ(test, owner.state->input, "21");
	KUNIT_EXPECT_EQ(test, owner.state->seed, (u16)9);
	KUNIT_EXPECT_EQ(test, owner.state->capacity, (size_t)8);
	KUNIT_EXPECT_EQ(test, bk_f_inspect(owner.state, 3, &value), -ERANGE);
	KUNIT_EXPECT_STREQ(test, owner.state->summary, "value=158");
	bk_f_release(&owner);
}

static void bf_unwind_test(struct kunit *test)
{
	struct bk_f_params p = bf_params();

	bf_expect_failure(test, p, BK_F_PIN, -ENOMEM, 0, 0);
	bf_expect_failure(test, p, BK_F_ARRAY, -ENOMEM, 1, 0);
	bf_expect_failure(test, p, BK_F_COMMIT, -ECANCELED, 1, 1);
	p.capacity = 2;
	bf_expect_failure(test, p, BK_F_NONE, -ENOSPC, 1, 1);
	p.capacity = 33;
	bf_expect_failure(test, p, BK_F_NONE, -ERANGE, 0, 0);
}

static void bf_overflow_test(struct kunit *test)
{
	struct bk_f_params p = bf_params();

	p.seed = 65536;
	bf_expect_failure(test, p, BK_F_NONE, -ERANGE, 0, 0);
	p.seed = U16_MAX;
	bf_expect_failure(test, p, BK_F_NONE, -EOVERFLOW, 1, 0);
	/* Native sum fits, then Blood rejects the second or third append. */
	p.seed = 65464;
	bf_expect_failure(test, p, BK_F_NONE, -EOVERFLOW, 1, 1);
	p.seed = 65428;
	bf_expect_failure(test, p, BK_F_NONE, -EOVERFLOW, 1, 1);
	p = bf_params();
	p.amount = "65536";
	p.extent = sizeof("65536");
	bf_expect_failure(test, p, BK_F_NONE, -ERANGE, 1, 0);
	p.extent = 3;
	bf_expect_failure(test, p, BK_F_NONE, -ENAMETOOLONG, 1, 0);
}

static void bf_text_test(struct kunit *test)
{
	const u8 bad[] = { '1', 0, '2' };
	const u8 hex[] = "ffff";
	char dst[BK_F_TEXT] = "kept";
	u16 value = 0;
	bool enabled = false;

	KUNIT_EXPECT_EQ(test, bk_f_cstring(dst, sizeof(dst), bad, 3), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_parse(bad, 3, 10, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_parse(hex, 4, 16, &value), 0);
	KUNIT_EXPECT_EQ(test, value, (u16)65535);
	KUNIT_EXPECT_EQ(test, bk_f_parse(hex, 4, 10, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_parse(hex, 4, 3, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_bool((const u8 *)"on", 2, &enabled), 0);
	KUNIT_EXPECT_TRUE(test, enabled);
	KUNIT_EXPECT_EQ(test, bk_f_bool((const u8 *)"off", 3, &enabled), 0);
	KUNIT_EXPECT_FALSE(test, enabled);
	KUNIT_EXPECT_EQ(test, bk_f_bool((const u8 *)"on!", 3, &enabled), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_format(dst, 11, U16_MAX), -ENOSPC);
	KUNIT_EXPECT_STREQ(test, dst, "kept");
	KUNIT_EXPECT_EQ(test, bk_f_format(dst, 12, U16_MAX), 0);
	KUNIT_EXPECT_STREQ(test, dst, "value=65535");
}

static void bf_numeric_test(struct kunit *test)
{
	size_t size = 0;
	u32 word = 0;

	KUNIT_EXPECT_EQ(test, bk_f_size(U64_MAX, &size), 0);
	KUNIT_EXPECT_EQ(test, size, SIZE_MAX);
	KUNIT_EXPECT_EQ(test, bk_f_align(17, 16, &size), 0);
	KUNIT_EXPECT_EQ(test, size, (size_t)32);
	KUNIT_EXPECT_EQ(test, bk_f_align(SIZE_MAX, 2, &size), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, bk_f_align(0, 0, &size), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_align(1, 3, &size), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_field(0xa55a, 4, 4, 3, &word), 0);
	KUNIT_EXPECT_EQ(test, word, 0xa53aU);
	KUNIT_EXPECT_EQ(test, bk_f_field(0, 32, 1, 0, &word), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_field(0, 31, 2, 0, &word), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_field(0, 0, 0, 0, &word), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_f_field(0, 0, 3, 8, &word), -ERANGE);
	KUNIT_EXPECT_EQ(test, word, 0xa53aU);
	KUNIT_EXPECT_EQ(test, bk_f_field(0, 0, 32, U32_MAX, &word), 0);
	KUNIT_EXPECT_EQ(test, word, U32_MAX);
}

static void bf_wire_test(struct kunit *test)
{
	struct bk_call call = { .entry = BK_F_SCOPE, .bus = BK_F_SCOPE };
	struct bk_request req;
	struct bk_f_init tx = {};
	u64 word = BK_F_POLICY(bk_event(&call), 0);

	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, 0xf0, 22, 1, 0x30001));
	call.bus = BK_BUS_SPI;
	KUNIT_EXPECT_EQ(test, BK_F_POLICY(bk_event(&call), 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_f_dispatch(&tx, &call, &req), -EPROTO);
	call.bus = BK_F_SCOPE;
	req.role--;
	KUNIT_EXPECT_EQ(test, bk_f_dispatch(&tx, &call, &req), -EPROTO);
	req.role++;
	bk_resume(&call, &req, -ENOMEM);
	word = BK_F_POLICY(bk_event(&call), call.reply);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FAIL, 0, 0, ENOMEM));
	/* Success from a different operation cannot be decoded as the seed. */
	call.reply = (0xf1ULL << 56) | (22ULL << 48) | 1;
	word = BK_F_POLICY(bk_event(&call), call.reply);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FAIL, 0, 0, EPROTO));
}

static void bf_composition_test(struct kunit *test)
{
	struct bk_f_owner high = {}, other = {};
	struct bk_f_params p = bf_params();
	int ret;

	/* 65336 + 71 + 36 + 92 is the final representable result. */
	p.seed = 65336;
	p.capacity = 32;
	KUNIT_ASSERT_EQ(test, bk_f_start(&high, p, BK_F_NONE), 0);
	KUNIT_ASSERT_NOT_NULL(test, high.state);
	KUNIT_EXPECT_EQ(test, high.state->selected, (u16)U16_MAX);
	KUNIT_EXPECT_STREQ(test, high.state->summary, "value=65535");
	p.seed++;
	ret = bk_f_start(&other, p, BK_F_NONE);
	KUNIT_EXPECT_EQ(test, ret, -EOVERFLOW);
	KUNIT_EXPECT_NULL(test, other.state);
	KUNIT_EXPECT_EQ(test, other.counts.pin_drops, 1U);
	KUNIT_EXPECT_EQ(test, other.counts.array_drops, 1U);
	KUNIT_EXPECT_EQ(test, other.counts.transfers, 0U);
	if (ret != -EOVERFLOW)
		goto out;
	ret = bk_f_start(&other, bf_params(), BK_F_NONE);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret || !other.state)
		goto out;
	KUNIT_EXPECT_PTR_NE(test, other.state, high.state);
	KUNIT_EXPECT_PTR_NE(test, other.state->records, high.state->records);
	KUNIT_EXPECT_STREQ(test, other.state->summary, "value=200");
	bk_f_release(&other);
	KUNIT_EXPECT_EQ(test, other.counts.releases, 1U);
	KUNIT_EXPECT_EQ(test, other.counts.pin_drops, 2U);
	KUNIT_EXPECT_EQ(test, other.counts.array_drops, 2U);
	KUNIT_EXPECT_PTR_EQ(test, high.state->anchor, high.state);
	KUNIT_EXPECT_EQ(test, high.counts.pin_drops, 0U);
	KUNIT_EXPECT_STREQ(test, high.state->summary, "value=65535");
out:
	bk_f_release(&other);
	bk_f_release(&high);
	KUNIT_EXPECT_EQ(test, high.counts.releases, 1U);
	KUNIT_EXPECT_EQ(test, high.counts.pin_drops, 1U);
	KUNIT_EXPECT_EQ(test, high.counts.array_drops, 1U);
}

static struct kunit_case bf_cases[] = {
	KUNIT_CASE(bf_minimal_test),
	KUNIT_CASE(bf_parameters_test),
	KUNIT_CASE(bf_unwind_test),
	KUNIT_CASE(bf_overflow_test),
	KUNIT_CASE(bf_text_test),
	KUNIT_CASE(bf_numeric_test),
	KUNIT_CASE(bf_wire_test),
	KUNIT_CASE(bf_composition_test),
	{}
};

static struct kunit_suite bf_suite = {
	.name = "blood-foundations",
	.test_cases = bf_cases,
};
kunit_test_suite(bf_suite);
