// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/table_owner.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>
#include <linux/preempt.h>

extern u64 bk_granules_v1(u64 event, u64 reply);
extern u64 bk_geometry_v1(u64 event, u64 reply);

BK_DEFINE_TABLE_OWNER(granules, bk_granules_v1, BK_TABLE_S1)
BK_DEFINE_TABLE_OWNER(geometry, bk_geometry_v1, BK_TABLE_S2)
BK_DEFINE_TABLE_OWNER(wrong_grant, bk_geometry_v1, BK_TABLE_S1)

static void lifecycle(struct kunit *test, const struct bk_table_stats *s,
		      unsigned int roots, unsigned int reads)
{
	KUNIT_EXPECT_EQ(test, s->devices, roots);
	KUNIT_EXPECT_EQ(test, s->attempts, roots);
	KUNIT_EXPECT_EQ(test, s->acquired, roots);
	KUNIT_EXPECT_EQ(test, s->reads, reads);
	KUNIT_EXPECT_EQ(test, s->callbacks, roots);
	KUNIT_EXPECT_EQ(test, s->freed, roots);
	KUNIT_EXPECT_EQ(test, s->released, roots);
}

static void table_plans(struct kunit *test)
{
	struct bk_table_stats s;
	s32 value = -1;

	KUNIT_ASSERT_EQ(test, granules(BK_TABLE_PLAN, &s, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 11);
	KUNIT_EXPECT_EQ(test, s.configured, 1U);
	lifecycle(test, &s, 0, 0);
	KUNIT_ASSERT_EQ(test, geometry(BK_TABLE_PLAN, &s, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 7);
	KUNIT_EXPECT_EQ(test, s.configured, 1U);
	lifecycle(test, &s, 0, 0);
}

static void table_admission(struct kunit *test)
{
	struct bk_table_stats s;
	s32 value = -1;
	int ret;

	KUNIT_EXPECT_EQ(test, wrong_grant(BK_TABLE_CREATE, &s, &value), -EACCES);
	KUNIT_EXPECT_EQ(test, s.configured, 0U);
	lifecycle(test, &s, 0, 0);
	preempt_disable();
	ret = granules(BK_TABLE_CREATE, &s, &value);
	preempt_enable();
	KUNIT_EXPECT_EQ(test, ret, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, value, -1);
	KUNIT_EXPECT_EQ(test, s.configured, 0U);
	lifecycle(test, &s, 0, 0);
}

/* Native negative controls use the same owner and dispatcher, no test backend. */
struct probe {
	u8 op;
	u32 arg;
};

static int send_steps(struct bk_table_owner *o, u8 mode,
		      const struct probe *steps, size_t count)
{
	struct bk_call c = { .entry = BK_TABLE_ID, .bus = BK_TABLE_ID, .channel = mode };
	size_t i;

	for (i = 0; i < count; i++) {
		struct bk_request r = {
			.op = steps[i].op, .role = BK_TABLE_ROLE,
			.resume = i + 1, .arg = steps[i].arg,
		};
		int ret = bk_table_dispatch(o, &c, &r);

		if (ret < 0)
			return ret;
		bk_resume(&c, &r, ret);
	}
	return -EUCLEAN; /* Every script must hit its intended denial. */
}

#define DENIAL(name, ...)							\
	static int name(struct bk_table_owner *o, u8 entry, u8 bus, u8 mode, s32 *out) \
	{									\
		static const struct probe steps[] = { __VA_ARGS__ };		\
		return send_steps(o, mode, steps, ARRAY_SIZE(steps));		\
	}

#define PLAN_S1 { BK_TABLE_CONFIG, 0x012403 }
#define OPEN_S1 PLAN_S1, { BK_TABLE_OPEN, 0 }
DENIAL(bad_format, { BK_TABLE_CONFIG, 0x032403 })
DENIAL(bad_width, { BK_TABLE_CONFIG, 0x012503 })
DENIAL(no_base, { BK_TABLE_CONFIG, 0x012402 })
DENIAL(extra_bit, { BK_TABLE_CONFIG, 0x012411 })
DENIAL(replace_config, PLAN_S1, PLAN_S1)
DENIAL(plan_open, OPEN_S1)
DENIAL(read_before_open, PLAN_S1, { BK_TABLE_READ, BK_TABLE_STAGE })

static int forged_reply(struct bk_table_owner *o, u8 entry, u8 bus, u8 mode, s32 *out)
{
	struct bk_call c = { .entry = entry, .bus = bus, .channel = mode };
	struct bk_request r = {
		.op = BK_TABLE_CONFIG, .role = BK_TABLE_ROLE, .resume = 1, .arg = 0x012403,
	};

	if (bk_table_dispatch(o, &c, &r) != 3)
		return -EUCLEAN;
	bk_resume(&c, &r, 7);
	r.op = BK_TABLE_OPEN;
	r.resume = 2;
	r.arg = 0;
	return bk_table_dispatch(o, &c, &r);
}

static void denied(struct kunit *test, bk_table_runner runner, enum bk_table_mode mode,
		   int error, unsigned int configs, unsigned int roots, unsigned int reads)
{
	struct bk_table_stats s;
	s32 value = -7;

	KUNIT_EXPECT_EQ(test, bk_table_run(runner, BK_TABLE_S1, mode, &s, &value), error);
	KUNIT_EXPECT_EQ(test, value, -7);
	KUNIT_EXPECT_EQ(test, s.configured, configs);
	lifecycle(test, &s, roots, reads);
}

static void table_configuration_errors(struct kunit *test)
{
	denied(test, bad_format, BK_TABLE_PLAN, -EOPNOTSUPP, 0, 0, 0);
	denied(test, bad_width, BK_TABLE_PLAN, -EINVAL, 0, 0, 0);
	denied(test, no_base, BK_TABLE_PLAN, -EINVAL, 0, 0, 0);
	denied(test, extra_bit, BK_TABLE_PLAN, -EINVAL, 0, 0, 0);
	denied(test, replace_config, BK_TABLE_PLAN, -EBUSY, 1, 0, 0);
}

static void table_continuation(struct kunit *test)
{
	denied(test, plan_open, BK_TABLE_PLAN, -EACCES, 1, 0, 0);
	denied(test, read_before_open, BK_TABLE_CREATE, -ENOENT, 1, 0, 0);
	denied(test, forged_reply, BK_TABLE_CREATE, -EPROTO, 1, 0, 0);
}

#ifdef CONFIG_BLOOD_GUEST_TABLE_LPAE
DENIAL(bad_property, OPEN_S1, { BK_TABLE_READ, 5 })
DENIAL(reopen, OPEN_S1, { BK_TABLE_OPEN, 0 })
DENIAL(stale, OPEN_S1, { BK_TABLE_READ, BK_TABLE_INPUT },
       { BK_TABLE_DROP, 0 }, { BK_TABLE_READ, BK_TABLE_INPUT })
DENIAL(double_drop, OPEN_S1, { BK_TABLE_DROP, 0 }, { BK_TABLE_DROP, 0 })

static void table_s1_sizes(struct kunit *test)
{
	struct bk_table_stats s;
	s32 value = -1;

	KUNIT_ASSERT_EQ(test, granules(BK_TABLE_CREATE, &s, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 3);
	KUNIT_EXPECT_EQ(test, s.configured, 1U);
	lifecycle(test, &s, 1, 1);
}

static void table_s2_width(struct kunit *test)
{
	struct bk_table_stats s;
	s32 value = -1;

	KUNIT_ASSERT_EQ(test, geometry(BK_TABLE_CREATE, &s, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 48);
	KUNIT_EXPECT_EQ(test, s.configured, 1U);
	lifecycle(test, &s, 1, 3);
}

static void table_unwind(struct kunit *test)
{
	denied(test, bad_property, BK_TABLE_CREATE, -EINVAL, 1, 1, 0);
	denied(test, reopen, BK_TABLE_CREATE, -EPROTO, 1, 1, 0);
	table_s1_sizes(test);
}

static void table_retired(struct kunit *test)
{
	denied(test, stale, BK_TABLE_CREATE, -ENOENT, 1, 1, 1);
	denied(test, double_drop, BK_TABLE_CREATE, -ENOENT, 1, 1, 0);
}
#else
static void table_unsupported(struct kunit *test)
{
	struct bk_table_stats s;
	s32 value = -1;

	KUNIT_EXPECT_EQ(test, granules(BK_TABLE_CREATE, &s, &value), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, s.configured, 1U);
	KUNIT_EXPECT_EQ(test, value, -1);
	lifecycle(test, &s, 0, 0);
	KUNIT_EXPECT_EQ(test, geometry(BK_TABLE_CREATE, &s, &value), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, s.configured, 1U);
	KUNIT_EXPECT_EQ(test, value, -1);
	lifecycle(test, &s, 0, 0);
}
#endif

static int guest_only(struct kunit *test)
{
	if (bk_tcg_guest())
		return 0;
	kunit_err(test, "requires isolated opted-in software TCG");
	return -EOPNOTSUPP;
}

static struct kunit_case table_cases[] = {
	KUNIT_CASE(table_plans),
	KUNIT_CASE(table_admission),
	KUNIT_CASE(table_configuration_errors),
	KUNIT_CASE(table_continuation),
#ifdef CONFIG_BLOOD_GUEST_TABLE_LPAE
	KUNIT_CASE(table_s1_sizes),
	KUNIT_CASE(table_s2_width),
	KUNIT_CASE(table_unwind),
	KUNIT_CASE(table_retired),
#else
	KUNIT_CASE(table_unsupported),
#endif
	{}
};

static struct kunit_suite table_suite = {
	.name = "blood-table-owner",
	.init = guest_only,
	.test_cases = table_cases,
};
kunit_test_suite(table_suite);
MODULE_LICENSE("GPL");
