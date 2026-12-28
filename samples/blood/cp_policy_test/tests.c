// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/cpupolicy.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>

extern u64 bk_cp_capacity_v1(u64 event, u64 reply);
extern u64 bk_cp_budget_v1(u64 event, u64 reply);
BK_DEFINE_CP_RUNNER(capacity_run, bk_cp_capacity_v1)
BK_DEFINE_CP_RUNNER(budget_run, bk_cp_budget_v1)

#define FAST BK_CP_RIGHT(BK_CP_FAST)
#define CAPACITY (BK_CP_RIGHT(BK_CP_ON) | BK_CP_RIGHT(BK_CP_OFF) | \
		  BK_CP_RIGHT(BK_CP_TARGET) | BK_CP_RIGHT(BK_CP_INDEX))
#define BUDGET (BK_CP_RIGHT(BK_CP_READ) | BK_CP_RIGHT(BK_CP_LIMITS) | \
		BK_CP_RIGHT(BK_CP_SLEEP) | BK_CP_RIGHT(BK_CP_WAKE))

static const u32 rates[] = { 800000, CPUFREQ_ENTRY_INVALID, 1600000, 2400000 };

static int cp_setup(struct kunit *test)
{
	struct bk_cp_owner *o;

	if (!bk_tcg_guest())
		return -EPERM;
	o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	if (!o)
		return -ENOMEM;
	test->priv = o;
	return bk_cp_init(o, test, rates, ARRAY_SIZE(rates), true);
}

static void cp_teardown(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv;

	if (o && o->live)
		KUNIT_EXPECT_EQ(test, bk_cp_close(o, test), 0);
}

static void cp_table_reject(struct kunit *test)
{
	static const u32 bad[][2] = {
		{ 0, 800000 }, { 800000, 800000 }, { 1600000, 800000 },
		{ CPUFREQ_ENTRY_INVALID, CPUFREQ_ENTRY_INVALID },
		{ 800000, CPUFREQ_TABLE_END }, { 800000, 4095001 },
	};
	struct cpufreq_policy_data absent = {};
	struct bk_cp_owner *o;
	unsigned int i;

	KUNIT_EXPECT_EQ(test, cpufreq_generic_frequency_table_verify(&absent), -ENODEV);
	o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, o);
	KUNIT_EXPECT_EQ(test, bk_cp_init(o, test, rates, 0, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_cp_init(o, test, rates, BK_CP_SLOTS + 1, false), -EINVAL);
	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		KUNIT_EXPECT_EQ(test, bk_cp_init(o, test, bad[i], 2, false), -EINVAL);
		KUNIT_EXPECT_FALSE(test, o->live);
		KUNIT_EXPECT_EQ(test, o->epoch, 0ULL);
	}
	KUNIT_ASSERT_EQ(test, bk_cp_init(o, test, rates, ARRAY_SIZE(rates), false), 0);
	KUNIT_EXPECT_EQ(test, bk_cp_close(o, test), 0);
}

static void cp_table_verify(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv;
	struct cpufreq_policy_data data = {
		.cpuinfo = o->policy.cpuinfo, .freq_table = o->table,
		.min = 1, .max = 4000000,
	};

	KUNIT_EXPECT_PTR_EQ(test, o->policy.freq_table, &o->table[0]);
	KUNIT_EXPECT_EQ(test, o->table[4].frequency, CPUFREQ_TABLE_END);
	KUNIT_EXPECT_EQ(test, cpufreq_table_count_valid_entries(&o->policy), 3);
	KUNIT_EXPECT_EQ(test, cpufreq_frequency_table_get_index(&o->policy, 1600000), 2);
	KUNIT_EXPECT_EQ(test, cpufreq_frequency_table_get_index(&o->policy, 1200000), -EINVAL);
	KUNIT_ASSERT_EQ(test, cpufreq_generic_frequency_table_verify(&data), 0);
	KUNIT_EXPECT_EQ(test, data.min, 800000U);
	KUNIT_EXPECT_EQ(test, data.max, 2400000U);
	data.min = 1300000;
	data.max = 1400000;
	KUNIT_ASSERT_EQ(test, cpufreq_generic_frequency_table_verify(&data), 0);
	KUNIT_EXPECT_EQ(test, data.min, 800000U);
	KUNIT_EXPECT_EQ(test, data.max, 800000U);
}

static void cp_membership(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 1, 5, CAPACITY, false, &out), -ENODEV);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 1, 0, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 2, 0, CAPACITY, false, &out), -EALREADY);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 2, 1, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2400000);
	KUNIT_EXPECT_EQ(test, o->state.members, 3);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 3, 2, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2);
	KUNIT_EXPECT_EQ(test, o->policy.cur, 2400000U);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 4, 3, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, o->policy.cur, 0U);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 5, 4, FAST, true, &out), -ENODEV);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 5, 1, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2);
	KUNIT_EXPECT_EQ(test, o->policy.cur, 800000U);
}

static void cp_refresh(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 1, 0, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 2, 6, CAPACITY, false, &out), -ERANGE);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 2, 5, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2400000);
	KUNIT_ASSERT_EQ(test, budget_run(o, test, 3, 0, BUDGET, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1600000);
	KUNIT_EXPECT_EQ(test, o->policy.max, 1600000U);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 4, 5, CAPACITY, false, &out), -ERANGE);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 4, 4, FAST, true, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1600000);
	KUNIT_ASSERT_EQ(test, budget_run(o, test, 5, 1, BUDGET, false, &out), 0);
	KUNIT_EXPECT_EQ(test, o->policy.max, 2400000U);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 6, 7, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1600000);
}

static void cp_suspend_restore(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 1, 0, CAPACITY, false, &out), 0);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 2, 5, CAPACITY, false, &out), 0);
	KUNIT_ASSERT_EQ(test, budget_run(o, test, 3, 2, BUDGET, false, &out), 0);
	KUNIT_EXPECT_TRUE(test, o->policy.suspended);
	KUNIT_EXPECT_EQ(test, out, 800000);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 4, 2, CAPACITY, false, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 4, 4, FAST, true, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, budget_run(o, test, 4, 1, BUDGET, false, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, budget_run(o, test, 4, 2, BUDGET, false, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, o->state.restore, 2400000U);
	KUNIT_ASSERT_EQ(test, budget_run(o, test, 4, 3, BUDGET, false, &out), 0);
	KUNIT_EXPECT_FALSE(test, o->policy.suspended);
	KUNIT_EXPECT_EQ(test, out, 2400000);
	KUNIT_EXPECT_EQ(test, budget_run(o, test, 5, 3, BUDGET, false, &out), -EINVAL);
}

static void cp_fast_selection(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv, *other;
	unsigned long flags;
	bool disabled;
	s32 out = -1;
	int ret;

	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	KUNIT_ASSERT_EQ(test, bk_cp_init(other, test, rates, ARRAY_SIZE(rates), false), 0);
	KUNIT_EXPECT_EQ(test, capacity_run(other, test, 1, 4, FAST, true, &out), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, bk_cp_close(other, test), 0);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 1, 0, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 2, 4, FAST, false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 2, 5, FAST, true, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 2, 4, BK_CP_ALL, true, &out), -EACCES);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 2, 4, FAST, true, &out), 0);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
	KUNIT_EXPECT_EQ(test, out, 2400000);
	local_irq_save(flags);
	ret = budget_run(o, test, 3, 6, FAST, true, &out);
	disabled = irqs_disabled();
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, disabled);
	KUNIT_EXPECT_EQ(test, out, 800000);
}

static void cp_rollback(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 1, 0, CAPACITY, false, &out), 0);
	out = -17;
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 2, 1, BK_CP_RIGHT(BK_CP_ON),
					   false, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, o->state.members, 1);
	KUNIT_EXPECT_EQ(test, budget_run(o, test, 2, 4, BUDGET, false, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, budget_run(o, test, 2, 5, BUDGET | BK_CP_RIGHT(BK_CP_INDEX),
					 false, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, o->policy.min, 800000U);
	KUNIT_EXPECT_EQ(test, o->policy.max, 2400000U);
	KUNIT_EXPECT_EQ(test, o->policy.cur, 800000U);
	KUNIT_EXPECT_EQ(test, o->epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 2, 1, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2400000);
}

static void cp_raw_denials(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv;
	struct bk_cp_call ctx;
	struct bk_call call;
	struct bk_request r = { .op = BK_CP_ON, .role = BK_CP_ROLE, .resume = 1 };

	KUNIT_ASSERT_EQ(test, bk_cp_begin(&ctx, o, test, 1, 0, CAPACITY | BUDGET, false), 0);
	call = ctx.expected;
	call.bus--;
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), -EPROTO);
	call = ctx.expected;
	r.role--;
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), -EPROTO);
	r.role++;
	r.saved = 1;
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), -EPROTO);
	r.saved = 0;
	r.arg = 2;
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), -ERANGE);
	r.arg = 0;
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), 1);
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), -EPROTO);
	call = ctx.expected;
	r = (struct bk_request){ .op = BK_CP_LIMITS, .role = BK_CP_ROLE, .resume = 2,
				 .arg = (900U << 12) | 2100U };
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), 1600000);
	KUNIT_EXPECT_EQ(test, ctx.staged.low, 1600000U);
	KUNIT_EXPECT_EQ(test, ctx.staged.high, 1600000U);
	KUNIT_EXPECT_EQ(test, o->policy.cur, 0U);
	call = ctx.expected;
	r = (struct bk_request){ .op = BK_OP_FINISH, .arg = 2 };
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), -EPROTO);
	bk_cp_end(&ctx, false);
	KUNIT_EXPECT_EQ(test, bk_cp_dispatch(&ctx, &call, &r), -ESTALE);
	KUNIT_EXPECT_EQ(test, o->state.members, 0);
}

static void cp_revoke(struct kunit *test)
{
	struct bk_cp_owner *o = test->priv;
	struct bk_cp_call held;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, capacity_run(o, o, 1, 0, CAPACITY, false, &out), -EACCES);
	KUNIT_ASSERT_EQ(test, bk_cp_begin(&held, o, test, 1, 0, CAPACITY, false), 0);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 1, 4, FAST, true, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, bk_cp_close(o, test), -EBUSY);
	bk_cp_end(&held, false);
	KUNIT_ASSERT_EQ(test, capacity_run(o, test, 1, 0, CAPACITY, false, &out), 0);
	KUNIT_EXPECT_EQ(test, capacity_run(o, test, 1, 4, FAST, true, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_cp_close(o, o), -EACCES);
	KUNIT_ASSERT_EQ(test, bk_cp_close(o, test), 0);
	KUNIT_EXPECT_NULL(test, o->policy.freq_table);
	KUNIT_EXPECT_EQ(test, o->state.members, 0);
	KUNIT_EXPECT_EQ(test, budget_run(o, test, 2, 6, FAST, true, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_cp_close(o, test), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_cp_init(o, test, rates, ARRAY_SIZE(rates), true), -EALREADY);
	KUNIT_EXPECT_EQ(test, out, 1);
}

static struct kunit_case cp_cases[] = {
	KUNIT_CASE(cp_table_reject),
	KUNIT_CASE(cp_table_verify),
	KUNIT_CASE(cp_membership),
	KUNIT_CASE(cp_refresh),
	KUNIT_CASE(cp_suspend_restore),
	KUNIT_CASE(cp_fast_selection),
	KUNIT_CASE(cp_rollback),
	KUNIT_CASE(cp_raw_denials),
	KUNIT_CASE(cp_revoke),
	{}
};

static struct kunit_suite cp_suite = {
	.name = "blood-cpupolicy",
	.init = cp_setup,
	.exit = cp_teardown,
	.test_cases = cp_cases,
};
kunit_test_suite(cp_suite);
MODULE_LICENSE("GPL");
