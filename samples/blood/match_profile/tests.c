// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/blood/tcg_guest.h>
#include "owner.h"

/* Static C-owned strings include exactly one final NUL. No tree links. */
#define PROFILE_NODE(key, names, ...)						\
	static __be32 key##_values[] = { __VA_ARGS__ };				\
	static struct property key##_levels = {					\
		.name = "levels", .value = key##_values, .length = sizeof(key##_values), \
	};									\
	static struct property key##_compat = {					\
		.name = "compatible", .value = names, .length = sizeof(names),	\
		.next = &key##_levels,						\
	};									\
	static struct device_node key##_node = {				\
		.name = #key, .full_name = "/" #key, .properties = &key##_compat, \
	}

#define LEVELS(a, b) cpu_to_be32(a), cpu_to_be32(b)
PROFILE_NODE(small_first, "test,compact\0test,extended", LEVELS(12, 36));
PROFILE_NODE(large_first, "test,extended\0test,compact", LEVELS(12, 36));
PROFILE_NODE(boundary, "test,compact", LEVELS(8, 24));
PROFILE_NODE(unlisted, "test,absent", LEVELS(12, 36));
PROFILE_NODE(foreign, "test,unknown\0test,extended", LEVELS(12, 36));
PROFILE_NODE(no_data, "test,empty", LEVELS(12, 36));
PROFILE_NODE(short_pair, "test,compact", cpu_to_be32(12));
PROFILE_NODE(long_pair, "test,compact", LEVELS(12, 20), cpu_to_be32(24));
PROFILE_NODE(too_wide, "test,extended", LEVELS(0x1000c, 36));
PROFILE_NODE(reversed_pair, "test,extended", LEVELS(36, 12));
PROFILE_NODE(zero_pair, "test,compact", LEVELS(0, 12));
PROFILE_NODE(no_fit, "test,compact", LEVELS(25, 36));

static DEFINE_MUTEX(profile_node_lock);

static int match_profile_case_init(struct kunit *test)
{
	return bk_tcg_guest() ? 0 : -EPERM;
}

static void check_release(struct kunit *test, struct profile_owner *o, unsigned int drops)
{
	s32 out = -1;

	kunit_release_action(test, profile_close, o);
	profile_close(o);
	KUNIT_EXPECT_EQ(test, profile_run(o, false, &out), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, profile_rate_pump(o, PROFILE_SERVICE, PROFILE_SERVICE, 0, &out),
			-ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, profile_open(o, &small_first_node), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_PTR_EQ(test, o->state, NULL);
	KUNIT_EXPECT_PTR_EQ(test, o->pdev, NULL);
	KUNIT_EXPECT_PTR_EQ(test, o->node, NULL);
	KUNIT_EXPECT_TRUE(test, o->cleared);
	KUNIT_EXPECT_EQ(test, o->drops, drops);
	KUNIT_EXPECT_EQ(test, o->removals, 1U);
	KUNIT_EXPECT_EQ(test, o->puts, 1U);
}

static struct profile_owner *fixture_open(struct kunit *test, struct device_node *node,
					  int expected)
{
	struct profile_owner *o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	int ret;

	if (!o || kunit_add_action_or_reset(test, profile_close, o))
		return NULL;
	mutex_lock(&profile_node_lock);
	if (!node->fwnode.ops) {
		of_node_init(node);
		of_node_set_flag(node, OF_DETACHED);
	}
	mutex_unlock(&profile_node_lock);
	ret = profile_open(o, node);
	KUNIT_EXPECT_EQ(test, ret, expected);
	return ret == expected ? o : NULL;
}

static void choose(struct kunit *test, struct device_node *node, bool window,
		   unsigned int index, int expected)
{
	struct profile_owner *o = fixture_open(test, node, 0);
	s32 out = -1;

	KUNIT_ASSERT_NOT_NULL(test, o);
	KUNIT_ASSERT_PTR_EQ(test, o->state->id, &profile_ids[index]);
	KUNIT_EXPECT_FALSE(test, device_is_registered(&o->pdev->dev));
	KUNIT_EXPECT_PTR_EQ(test, o->pdev->dev.driver, NULL);
	KUNIT_EXPECT_EQ(test, profile_run(o, window, &out), expected < 0 ? expected : 0);
	if (expected < 0) {
		KUNIT_EXPECT_EQ(test, out, -1);
		KUNIT_EXPECT_PTR_EQ(test, o->state, NULL);
		KUNIT_EXPECT_EQ(test, o->drops, 1U);
	} else {
		KUNIT_ASSERT_NOT_NULL(test, o->state);
		KUNIT_EXPECT_EQ(test, out, expected);
		KUNIT_EXPECT_EQ(test, o->state->chosen, expected);
		KUNIT_EXPECT_PTR_EQ(test, o->state->id, &profile_ids[index]);
		KUNIT_EXPECT_EQ(test, o->drops, 0U);
		KUNIT_EXPECT_EQ(test, profile_run(o, !window, &out), -EALREADY);
		KUNIT_EXPECT_EQ(test, out, expected);
		KUNIT_EXPECT_EQ(test, o->state->chosen, expected);
	}
	check_release(test, o, 1);
}

static void compatible_order(struct kunit *test)
{
	choose(test, &small_first_node, false, 0, 12);
	choose(test, &large_first_node, false, 1, 36);
}

static void window_limits(struct kunit *test)
{
	choose(test, &small_first_node, true, 0, -ERANGE);
	choose(test, &large_first_node, true, 1, 12);
	choose(test, &boundary_node, true, 0, 8);
	choose(test, &boundary_node, false, 0, 24);
}

static void refuse_match(struct kunit *test, struct device_node *node, int error)
{
	struct profile_owner *o = fixture_open(test, node, error);

	KUNIT_ASSERT_NOT_NULL(test, o);
	KUNIT_EXPECT_PTR_EQ(test, o->state, NULL);
	KUNIT_EXPECT_EQ(test, o->puts, 1U);
	check_release(test, o, 0);
}

static void unmatched_node(struct kunit *test)
{
	refuse_match(test, &unlisted_node, -ENODEV);
}

static void unknown_profile(struct kunit *test)
{
	refuse_match(test, &foreign_node, -ENODATA);
	refuse_match(test, &no_data_node, -ENODATA);
}

static void malformed_levels(struct kunit *test)
{
	choose(test, &short_pair_node, false, 0, -EOVERFLOW);
	choose(test, &long_pair_node, true, 0, -EOVERFLOW);
	choose(test, &too_wide_node, false, 1, -ERANGE);
}

static void policy_refusals(struct kunit *test)
{
	choose(test, &reversed_pair_node, true, 1, -EINVAL);
	choose(test, &zero_pair_node, false, 0, -EINVAL);
	choose(test, &no_fit_node, false, 0, -ERANGE);
}

static void forged_selection(struct kunit *test)
{
	struct profile_owner *o = fixture_open(test, &small_first_node, 0);
	struct bk_request req = { .op = 0xf0, .role = PROFILE_ROLE, .resume = 1, .arg = 2 };
	struct bk_call call;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, o);
	call = o->expected;
	KUNIT_EXPECT_EQ(test, profile_dispatch(o, &call, &req), -EPROTO);
	req.arg = 0;
	call.channel = 1;
	KUNIT_EXPECT_EQ(test, profile_dispatch(o, &call, &req), -EPROTO);
	call.channel = 0;
	ret = profile_dispatch(o, &call, &req);
	KUNIT_ASSERT_EQ(test, ret, 1 | 12 << 8 | 36 << 16 | 24 << 24);
	bk_resume(&call, &req, ret);
	req = (struct bk_request) { .op = BK_OP_FINISH, .arg = 18 };
	KUNIT_EXPECT_EQ(test, profile_dispatch(o, &call, &req), -EPROTO);
	req.arg = 36;
	KUNIT_EXPECT_EQ(test, profile_dispatch(o, &call, &req), -EPROTO);
	req.arg = 12;
	call.reply ^= 3;
	KUNIT_EXPECT_EQ(test, profile_dispatch(o, &call, &req), -EPROTO);
	KUNIT_EXPECT_EQ(test, o->state->chosen, 0);
	check_release(test, o, 1);
}

static void stale_match(struct kunit *test)
{
	struct profile_owner *o = fixture_open(test, &large_first_node, 0);
	struct bk_request req = { .op = 0xf0, .role = PROFILE_ROLE, .resume = 1 };
	struct bk_call call;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, o);
	call = o->expected;
	ret = profile_dispatch(o, &call, &req);
	KUNIT_ASSERT_GT(test, ret, 0);
	bk_resume(&call, &req, ret);
	/* Corrupt only the private cached identity, never the node or table. */
	o->state->id = &profile_ids[0];
	req = (struct bk_request) { .op = BK_OP_FINISH, .arg = 12 };
	KUNIT_EXPECT_EQ(test, profile_dispatch(o, &call, &req), -ESTALE);
	KUNIT_EXPECT_EQ(test, o->state->chosen, 0);
	check_release(test, o, 1);
	KUNIT_EXPECT_EQ(test, profile_dispatch(o, &call, &req), -ESHUTDOWN);
}

static void profile_wire(struct kunit *test)
{
	struct bk_call call = { .entry = PROFILE_SERVICE, .bus = PROFILE_SERVICE };
	struct bk_request req = { .op = 0xf0, .role = PROFILE_ROLE, .resume = 1 };

	bk_resume(&call, &req, 1 | 12 << 8 | 36 << 16 | 24 << 24);
	KUNIT_EXPECT_EQ(test, bk_profile_rate_v1(bk_event(&call), call.reply ^ 3), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_profile_window_v1(bk_event(&call), call.reply | BIT_ULL(32)),
			0ULL);
	KUNIT_EXPECT_EQ(test, bk_profile_rate_v1(bk_event(&call) | BIT_ULL(32), call.reply),
			0ULL);
}

static struct kunit_case profile_cases[] = {
	KUNIT_CASE(compatible_order),
	KUNIT_CASE(window_limits),
	KUNIT_CASE(unmatched_node),
	KUNIT_CASE(unknown_profile),
	KUNIT_CASE(malformed_levels),
	KUNIT_CASE(policy_refusals),
	KUNIT_CASE(forged_selection),
	KUNIT_CASE(stale_match),
	KUNIT_CASE(profile_wire),
	{}
};

static struct kunit_suite profile_suite = {
	.name = "blood-match-profile",
	.init = match_profile_case_init,
	.test_cases = profile_cases,
};
kunit_test_suite(profile_suite);
