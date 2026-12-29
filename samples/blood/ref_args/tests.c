// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/tcg_guest.h>
#include "owner.h"

enum link_shape {
	ORDINARY, NO_LINK, NO_COUNT, WRONG_TYPE, BAD_LINK, OTHER_TARGET, EMPTY_STORAGE,
};

struct link_spec {
	u32 declared, cells;
	u64 first, second;
	enum link_shape shape;
};

/* All creation, copying and removal are synchronous. No device or parent. */
static int capture(struct link_spec spec, struct ref_snapshot *s, struct ref_stats *stats)
{
	struct property_entry props[] = {
		PROPERTY_ENTRY_U32("#sample-cells", spec.cells), {}
	};
	struct software_node_ref_args ref = {
		.nargs = spec.declared, .args = { spec.first, spec.second },
	};
	struct property_entry link[] = { PROPERTY_ENTRY_REF("sample-link", &ref), {} };
	struct fwnode_handle *target, *other = NULL, *source;
	int ret;

	close_snapshot(s);
	if (!bk_tcg_guest())
		return -EOPNOTSUPP;
	if (spec.shape == NO_COUNT)
		props[0].name = NULL;
	if (spec.shape == WRONG_TYPE)
		props[0] = PROPERTY_ENTRY_U16("#sample-cells", 1);
	target = fwnode_create_software_node(props, NULL);
	if (IS_ERR(target))
		return PTR_ERR(target);
	stats->created++;
	ref.fwnode = target;
	if (spec.shape == OTHER_TARGET) {
		other = fwnode_create_software_node(props, NULL);
		if (IS_ERR(other)) {
			ret = PTR_ERR(other);
			goto remove_target;
		}
		stats->created++;
		ref.fwnode = other;
	}
	if (spec.shape == NO_LINK)
		link[0].name = NULL;
	if (spec.shape == BAD_LINK)
		link[0] = PROPERTY_ENTRY_U32("sample-link", 1);
	if (spec.shape == EMPTY_STORAGE)
		link[0].length = 0;
	source = fwnode_create_software_node(link, NULL);
	if (IS_ERR(source)) {
		ret = PTR_ERR(source);
		goto remove_other;
	}
	stats->created++;
	ret = snapshot_link(s, source, target, stats);
	fwnode_remove_software_node(source);
	stats->removed++;
remove_other:
	if (other) {
		fwnode_remove_software_node(other);
		stats->removed++;
	}
remove_target:
	fwnode_remove_software_node(target);
	stats->removed++;
	return ret;
}

static void expect_balance(struct kunit *test, const struct ref_stats *stats,
			   unsigned int nodes, unsigned int lookups)
{
	KUNIT_EXPECT_EQ(test, stats->created, nodes);
	KUNIT_EXPECT_EQ(test, stats->removed, nodes);
	KUNIT_EXPECT_EQ(test, stats->lookups, lookups);
	KUNIT_EXPECT_EQ(test, stats->gets, lookups);
	KUNIT_EXPECT_EQ(test, stats->puts, lookups);
}

static void expect_policy(struct kunit *test, struct link_spec spec, bool interval,
			  int expected, unsigned int reads)
{
	struct ref_snapshot s = {};
	struct ref_stats stats = {};
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, capture(spec, &s, &stats), 0);
	expect_balance(test, &stats, 2, spec.shape == NO_LINK ? 0 : 1);
	KUNIT_EXPECT_EQ(test, read_snapshot(&s, &stats, interval, &out),
			expected < 0 ? expected : 0);
	KUNIT_EXPECT_EQ(test, out, expected < 0 ? -1 : expected);
	KUNIT_EXPECT_EQ(test, stats.counts, 1U);
	KUNIT_EXPECT_EQ(test, stats.reads, reads);
	close_snapshot(&s);
}

static void channel_read(struct kunit *test)
{
	expect_policy(test, (struct link_spec) { 1, 1, 17 }, false, 17, 1);
	expect_policy(test, (struct link_spec) { 1, 1, 32 }, false, -ERANGE, 1);
}

static void interval_read(struct kunit *test)
{
	expect_policy(test, (struct link_spec) { 2, 2, 40000, 65535 }, true, 65535, 2);
	expect_policy(test, (struct link_spec) { 2, 2, 18, 9 }, true, -EINVAL, 2);
}

static void empty_and_missing(struct kunit *test)
{
	expect_policy(test, (struct link_spec) {}, false, -ENODATA, 0);
	expect_policy(test, (struct link_spec) { .shape = NO_LINK }, false, -ENOENT, 0);
}

static void policy_arity(struct kunit *test)
{
	expect_policy(test, (struct link_spec) { 2, 2, 1, 2 }, false, -EINVAL, 0);
	expect_policy(test, (struct link_spec) { 1, 1, 7 }, true, -EINVAL, 0);
}

static void expect_refusal(struct kunit *test, struct link_spec spec, int error,
			   unsigned int nodes, unsigned int lookups)
{
	struct ref_snapshot s = {};
	struct ref_stats stats = {};
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, capture(spec, &s, &stats), error);
	expect_balance(test, &stats, nodes, lookups);
	KUNIT_EXPECT_FALSE(test, s.live);
	KUNIT_EXPECT_EQ(test, s.count, 0);
	KUNIT_EXPECT_EQ(test, s.cell[0], 0);
	KUNIT_EXPECT_EQ(test, read_snapshot(&s, &stats, false, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, stats.counts, 0U);
}

static void invalid_counts(struct kunit *test)
{
	expect_refusal(test, (struct link_spec) { 1, 2 }, -EINVAL, 2, 0);
	expect_refusal(test, (struct link_spec) { 2, 1 }, -EINVAL, 2, 0);
	expect_refusal(test, (struct link_spec) { 3, 3 }, -EOVERFLOW, 2, 0);
	expect_refusal(test, (struct link_spec) { 17, 1 }, -EOVERFLOW, 2, 0);
	expect_refusal(test, (struct link_spec) { 1, U32_MAX }, -EOVERFLOW, 2, 0);
	expect_refusal(test, (struct link_spec) { .shape = NO_COUNT }, -ENOENT, 2, 0);
	expect_refusal(test, (struct link_spec) { .shape = WRONG_TYPE }, -EINVAL, 2, 0);
}

static void wrong_target(struct kunit *test)
{
	expect_refusal(test, (struct link_spec) { .shape = BAD_LINK }, -EINVAL, 2, 0);
	expect_refusal(test, (struct link_spec) { 1, 1, 9, 0, OTHER_TARGET }, -EINVAL, 3, 0);
}

static void oversized_value(struct kunit *test)
{
	expect_refusal(test, (struct link_spec) { 2, 2, 7, 1ULL << 40 }, -ERANGE, 2, 1);
}

static void partial_setup(struct kunit *test)
{
	/* Real property_entries_dup refusal after the first node was created. */
	expect_refusal(test, (struct link_spec) { .shape = EMPTY_STORAGE }, -ENODATA, 1, 0);
}

static void index_and_wire(struct kunit *test)
{
	struct ref_snapshot s = {};
	struct ref_stats stats = {};
	struct ref_call ctx = {
		.snapshot = &s, .stats = &stats,
		.expected = { .entry = REF_SERVICE, .bus = REF_SERVICE },
	};
	struct bk_call call = ctx.expected;
	struct bk_request req = { .op = REF_COUNT, .role = REF_ROLE, .resume = 1 };
	struct link_spec spec = { 1, 1, 12 };

	KUNIT_ASSERT_EQ(test, capture(spec, &s, &stats), 0);
	expect_balance(test, &stats, 2, 1);
	KUNIT_ASSERT_EQ(test, ref_dispatch(&ctx, &call, &req), 1);
	bk_resume(&call, &req, 1);
	req.op = REF_CELL;
	req.resume = 2;
	req.arg = 1;
	KUNIT_EXPECT_EQ(test, ref_dispatch(&ctx, &call, &req), -ERANGE);
	req.arg = 0xffffff;
	KUNIT_EXPECT_EQ(test, ref_dispatch(&ctx, &call, &req), -ERANGE);
	req.arg = 0;
	req.saved = 1;
	KUNIT_EXPECT_EQ(test, ref_dispatch(&ctx, &call, &req), -EPROTO);
	req.saved = 0;
	call.reply ^= 1;
	KUNIT_EXPECT_EQ(test, ref_dispatch(&ctx, &call, &req), -EPROTO);
	KUNIT_EXPECT_EQ(test, stats.reads, 0U);
	close_snapshot(&s);
}

static void stale_snapshot(struct kunit *test)
{
	struct ref_snapshot s = {};
	struct ref_stats stats = {};
	struct link_spec spec = { 1, 1, 6 };
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, capture(spec, &s, &stats), 0);
	KUNIT_ASSERT_EQ(test, read_snapshot(&s, &stats, false, &out), 0);
	KUNIT_ASSERT_EQ(test, out, 6);
	close_snapshot(&s);
	close_snapshot(&s);
	KUNIT_EXPECT_EQ(test, read_snapshot(&s, &stats, false, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, read_snapshot(&s, &stats, true, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, 6);
	KUNIT_EXPECT_EQ(test, stats.counts, 1U);
	KUNIT_EXPECT_EQ(test, stats.reads, 1U);
	expect_balance(test, &stats, 2, 1);
}

static struct kunit_case ref_args_cases[] = {
	KUNIT_CASE(channel_read),
	KUNIT_CASE(interval_read),
	KUNIT_CASE(empty_and_missing),
	KUNIT_CASE(policy_arity),
	KUNIT_CASE(invalid_counts),
	KUNIT_CASE(wrong_target),
	KUNIT_CASE(oversized_value),
	KUNIT_CASE(partial_setup),
	KUNIT_CASE(index_and_wire),
	KUNIT_CASE(stale_snapshot),
	{}
};

static struct kunit_suite ref_args_suite = {
	.name = "blood-reference-args",
	.test_cases = ref_args_cases,
};
kunit_test_suite(ref_args_suite);
