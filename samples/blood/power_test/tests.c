// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/pm_opp.h>
#include "power_test.h"

extern u64 bk_drive_step_v1(u64 event, u64 reply);
extern u64 bk_curve_step_v1(u64 event, u64 reply);
BK_DEFINE_POWER_RUNNER(drive_run, bk_drive_step_v1)
BK_DEFINE_POWER_RUNNER(curve_run, bk_curve_step_v1)

static void balanced(struct kunit *test, struct power_fixture *f)
{
	struct bk_power *p = &f->owner;

	KUNIT_EXPECT_NULL(test, p->clk);
	KUNIT_EXPECT_NULL(test, p->rail);
	KUNIT_EXPECT_NULL(test, p->pwm);
	KUNIT_EXPECT_EQ(test, p->token, 0);
	KUNIT_EXPECT_EQ(test, p->added, 0U);
	KUNIT_EXPECT_EQ(test, p->cleanup_error, 0);
	KUNIT_EXPECT_EQ(test, f->rate, 1000000UL);
	KUNIT_EXPECT_EQ(test, f->prepares, f->unprepares);
	KUNIT_EXPECT_EQ(test, f->enables, f->disables);
	KUNIT_EXPECT_EQ(test, f->selector, 0U);
	KUNIT_EXPECT_FALSE(test, f->on);
	KUNIT_EXPECT_EQ(test, f->ons, f->offs);
	KUNIT_EXPECT_EQ(test, f->requests, f->frees);
	KUNIT_EXPECT_EQ(test, f->wave.period, 0U);
	KUNIT_EXPECT_EQ(test, f->wave.duty, 0U);
}

static void power_clock_steps(struct kunit *test)
{
	struct power_fixture *f = bk_power_fixture(test, false, false);
	s32 out = -1;
	int i;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	for (i = 0; i < 3; i++) {
		KUNIT_ASSERT_EQ(test, drive_run(&f->owner, i, BK_PWR_CLOCK, &out), 0);
		KUNIT_EXPECT_EQ(test, out, i ? 0 : 2000000);
		KUNIT_EXPECT_EQ(test, f->prepares, i + 1);
		KUNIT_EXPECT_EQ(test, f->enables, i + 1);
		balanced(test, f);
	}
}

static void power_lookup_errors(struct kunit *test)
{
	struct power_fixture *f = bk_power_fixture(test, false, false);
	struct bk_power *p;
	s32 out = -1;
	int i;
	static const int errors[] = { -EPROBE_DEFER, -EIO, -ENOMEM };

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	p = &f->owner;
	KUNIT_ASSERT_EQ(test, drive_run(p, 3, BK_PWR_CLOCK, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, drive_run(p, 6, BK_PWR_RAIL, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	p->clock_error = -ENOENT;
	p->rail_error = -ENODEV;
	KUNIT_ASSERT_EQ(test, drive_run(p, 3, BK_PWR_CLOCK, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_ASSERT_EQ(test, drive_run(p, 6, BK_PWR_RAIL, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	out = -17;
	KUNIT_EXPECT_EQ(test, drive_run(p, 0, BK_PWR_CLOCK, &out), -ENOENT);
	KUNIT_EXPECT_EQ(test, drive_run(p, 4, BK_PWR_RAIL, &out), -ENODEV);
	p->clock_error = -ENODEV;
	p->rail_error = -ENOENT;
	KUNIT_EXPECT_EQ(test, drive_run(p, 3, BK_PWR_CLOCK, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, drive_run(p, 6, BK_PWR_RAIL, &out), -ENOENT);
	for (i = 0; i < ARRAY_SIZE(errors); i++) {
		p->clock_error = p->rail_error = errors[i];
		KUNIT_EXPECT_EQ(test, drive_run(p, 3, BK_PWR_CLOCK, &out), errors[i]);
		KUNIT_EXPECT_EQ(test, drive_run(p, 6, BK_PWR_RAIL, &out), errors[i]);
		KUNIT_EXPECT_EQ(test, drive_run(p, 7, BK_PWR_RAIL, &out), errors[i]);
	}
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, f->prepares, 0);
	KUNIT_EXPECT_EQ(test, f->ons, 0);
	balanced(test, f);
}

static void power_rail_steps(struct kunit *test)
{
	struct power_fixture *f = bk_power_fixture(test, false, false);
	s32 out = -1;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_ASSERT_EQ(test, drive_run(&f->owner, 4, BK_PWR_RAIL, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 900000);
	balanced(test, f);
	KUNIT_ASSERT_EQ(test, drive_run(&f->owner, 5, BK_PWR_RAIL, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_ASSERT_EQ(test, drive_run(&f->owner, 7, BK_PWR_RAIL, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, f->ons, 3);
	balanced(test, f);
}

static void power_transition_failure(struct kunit *test)
{
	struct power_fixture *f = bk_power_fixture(test, false, false);
	s32 out = -17;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	f->fail_enable = true;
	KUNIT_EXPECT_EQ(test, drive_run(&f->owner, 0, BK_PWR_CLOCK, &out), -EIO);
	KUNIT_EXPECT_EQ(test, drive_run(&f->owner, 1, BK_PWR_CLOCK, &out), -EIO);
	KUNIT_EXPECT_EQ(test, drive_run(&f->owner, 8, BK_PWR_CLOCK | BK_PWR_RAIL, &out), -EIO);
	KUNIT_EXPECT_EQ(test, f->prepares, 3);
	KUNIT_EXPECT_EQ(test, f->enables, 0);
	KUNIT_EXPECT_EQ(test, f->ons, 1);
	balanced(test, f);
	f->fail_rail = true;
	KUNIT_EXPECT_EQ(test, drive_run(&f->owner, 4, BK_PWR_RAIL, &out), -EIO);
	f->fail_rail = false;
	f->fail_disable_once = true;
	/* Explicit disable fails. The unwind still owns the rail and retries. */
	KUNIT_EXPECT_EQ(test, drive_run(&f->owner, 5, BK_PWR_RAIL, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, f->ons, 2);
	balanced(test, f);
}

static void expect_no_table(struct kunit *test, struct power_fixture *f)
{
	struct opp_table *table = dev_pm_opp_get_opp_table(&f->load->dev);

	KUNIT_EXPECT_PTR_EQ(test, table, ERR_PTR(-ENODEV));
	if (!IS_ERR(table))
		dev_pm_opp_put_opp_table(table);
}

static void power_dynamic_opps(struct kunit *test)
{
	static const int expected[] = { 2000000, 3000000, 1000000, 0 };
	struct power_fixture *f = bk_power_fixture(test, false, false);
	s32 out = -1;
	int i;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	f->owner.rail_error = -EPROBE_DEFER;
	KUNIT_EXPECT_EQ(test, curve_run(&f->owner, 0, BK_PWR_OPP, &out), -EPROBE_DEFER);
	f->owner.rail_error = 0;
	expect_no_table(test, f);
	KUNIT_EXPECT_EQ(test, curve_run(&f->owner, 4, BK_PWR_OPP, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, out, -1);
	expect_no_table(test, f);
	for (i = 0; i < ARRAY_SIZE(expected); i++) {
		KUNIT_ASSERT_EQ(test, curve_run(&f->owner, i, BK_PWR_OPP, &out), 0);
		KUNIT_EXPECT_EQ(test, out, expected[i]);
		expect_no_table(test, f);
		balanced(test, f);
	}
}

static void power_pwm_sleep(struct kunit *test)
{
	struct power_fixture *f = bk_power_fixture(test, false, false);
	s32 out = -11;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_EXPECT_EQ(test, curve_run(&f->owner, 6, BK_PWR_PWM, &out), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, out, -11);
	KUNIT_EXPECT_EQ(test, f->writes, 0);
	f->fail_write = true;
	KUNIT_EXPECT_EQ(test, curve_run(&f->owner, 5, BK_PWR_PWM, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -11);
	balanced(test, f);
	f->fail_write = false;
	KUNIT_ASSERT_EQ(test, curve_run(&f->owner, 5, BK_PWR_PWM, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 800);
	KUNIT_EXPECT_EQ(test, f->last_on.period, 2000U);
	KUNIT_EXPECT_EQ(test, f->last_on.duty, 800U);
	KUNIT_EXPECT_FALSE(test, f->irq_off);
	KUNIT_ASSERT_EQ(test, curve_run(&f->owner, 7, BK_PWR_PWM, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, f->requests, 4);
	balanced(test, f);
}

static void power_pwm_atomic(struct kunit *test)
{
	struct power_fixture *f = bk_power_fixture(test, true, false);
	s32 out = -1;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_ASSERT_EQ(test, curve_run(&f->owner, 6, BK_PWR_PWM, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 800);
	KUNIT_EXPECT_EQ(test, f->last_on.period, 2000U);
	KUNIT_EXPECT_EQ(test, f->last_on.duty, 800U);
	KUNIT_EXPECT_TRUE(test, f->irq_off);
	KUNIT_EXPECT_FALSE(test, irqs_disabled());
	KUNIT_EXPECT_EQ(test, f->writes, 2);
	balanced(test, f);
}

static void power_denied(struct kunit *test)
{
	struct power_fixture *f = bk_power_fixture(test, false, false);
	struct bk_power_call ctx = {
		.expected = { .bus = 0x9b, .entry = 0x9b }, .rights = BK_PWR_RAIL,
	};
	struct bk_call call = ctx.expected;
	struct bk_request req = { .op = 0xf4, .role = 27, .resume = 1 };
	int role, sub, unused, get, voltage, cleanup;
	s32 out = -1;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_EXPECT_EQ(test, drive_run(&f->owner, 0, BK_PWR_CLOCK & ~BK_PWR_BIT(0xf1, 1),
					&out), -EACCES);
	KUNIT_EXPECT_EQ(test, f->prepares, 1);
	KUNIT_EXPECT_EQ(test, f->enables, 0);
	KUNIT_EXPECT_EQ(test, curve_run(&f->owner, 1, BK_PWR_OPP & ~BK_PWR_BIT(0xfa, 2),
					&out), -EACCES);
	expect_no_table(test, f);
	KUNIT_EXPECT_EQ(test, curve_run(&f->owner, 5, BK_PWR_PWM & ~BK_PWR_BIT(0xfe, 0),
					&out), -EACCES);
	KUNIT_EXPECT_EQ(test, f->writes, 0);
	KUNIT_EXPECT_EQ(test, out, -1);
	ctx.owner = &f->owner;
	mutex_lock(&f->owner.lock);
	req.role--;
	role = bk_power_dispatch(&ctx, &call, &req);
	req.role++;
	req.saved = 3;
	sub = bk_power_dispatch(&ctx, &call, &req);
	req.saved = 0;
	req.arg = 1;
	unused = bk_power_dispatch(&ctx, &call, &req);
	req.arg = 0;
	get = bk_power_dispatch(&ctx, &call, &req);
	bk_resume(&call, &req, get);
	req = (struct bk_request){ .op = 0xf5, .role = 27, .resume = 2,
				   .saved = 1, .arg = 850000 };
	voltage = bk_power_dispatch(&ctx, &call, &req);
	cleanup = bk_power_unwind(&f->owner);
	mutex_unlock(&f->owner.lock);
	KUNIT_EXPECT_EQ(test, role, -EPROTO);
	KUNIT_EXPECT_EQ(test, sub, -EPROTO);
	KUNIT_EXPECT_EQ(test, unused, -EPROTO);
	KUNIT_EXPECT_EQ(test, get, 1);
	KUNIT_EXPECT_EQ(test, voltage, -ERANGE);
	KUNIT_EXPECT_EQ(test, cleanup, 0);
	balanced(test, f);
}

static void power_partial_probe(struct kunit *test)
{
	struct power_fixture *f = bk_power_fixture(test, false, true);
	s32 out = -1;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_ASSERT_EQ(test, f->source_status, -EIO);
	KUNIT_ASSERT_EQ(test, f->injections, 1U);
	KUNIT_EXPECT_NULL(test, f->source->dev.driver);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(f->source));
	KUNIT_EXPECT_NULL(test, f->load);
	KUNIT_ASSERT_EQ(test, f->releases, 1U);
	bk_power_drop(f);

	/* Same names and mappings, new storage. Both lookups verify provider identity. */
	f = bk_power_fixture(test, false, false);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_EXPECT_EQ(test, f->injections, 0U);
	KUNIT_ASSERT_EQ(test, drive_run(&f->owner, 8, BK_PWR_CLOCK | BK_PWR_RAIL, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1000000);
	KUNIT_EXPECT_EQ(test, f->enables, 1);
	KUNIT_EXPECT_EQ(test, f->ons, 1);
	balanced(test, f);
}

static void exercise_remove(struct kunit *test, bool managed)
{
	struct power_fixture *f = bk_power_fixture(test, false, false);
	s32 out = -9;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	f->fail_disable_once = true;
	KUNIT_ASSERT_EQ(test, drive_run(&f->owner, managed ? 7 : 4, BK_PWR_RAIL, &out), -EIO);
	KUNIT_EXPECT_EQ(test, f->owner.cleanup_error, -EIO);
	KUNIT_EXPECT_EQ(test, f->owner.managed, managed);
	KUNIT_EXPECT_TRUE(test, f->on);
	KUNIT_EXPECT_EQ(test, drive_run(&f->owner, 0, BK_PWR_CLOCK, &out), -ENODEV);
	/* Exercise a failed first close separately from the failed transaction. */
	f->fail_disable_once = true;
	KUNIT_ASSERT_EQ(test, bk_power_quiesce(f), 0);
	KUNIT_EXPECT_EQ(test, f->close_attempts, 2U);
	KUNIT_EXPECT_EQ(test, f->closes, 0U);
	KUNIT_EXPECT_EQ(test, f->releases, 0U);
	KUNIT_ASSERT_PTR_EQ(test, f->load->dev.driver, &f->load_driver.driver);
	KUNIT_ASSERT_PTR_EQ(test, f->source->dev.driver, &f->source_driver.driver);
	KUNIT_EXPECT_EQ(test, f->offs, 1);
	KUNIT_EXPECT_FALSE(test, f->owner.managed);
	balanced(test, f);
	device_release_driver(&f->load->dev);
	KUNIT_EXPECT_EQ(test, f->closes, 1U);
	KUNIT_ASSERT_EQ(test, f->close_status, 0);
	KUNIT_EXPECT_EQ(test, f->offs, 1);
	KUNIT_EXPECT_TRUE(test, f->owner.closed);
	balanced(test, f);
	device_release_driver(&f->source->dev);
	KUNIT_EXPECT_EQ(test, f->releases, 1U);
	KUNIT_EXPECT_EQ(test, curve_run(&f->owner, 0, BK_PWR_OPP, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, -9);
	bk_power_drop(f);
}

static void power_remove(struct kunit *test)
{
	exercise_remove(test, false);
	exercise_remove(test, true);
}

static struct kunit_case power_cases[] = {
	KUNIT_CASE(power_clock_steps),
	KUNIT_CASE(power_lookup_errors),
	KUNIT_CASE(power_rail_steps),
	KUNIT_CASE(power_transition_failure),
	KUNIT_CASE(power_dynamic_opps),
	KUNIT_CASE(power_pwm_sleep),
	KUNIT_CASE(power_pwm_atomic),
	KUNIT_CASE(power_denied),
	KUNIT_CASE(power_partial_probe),
	KUNIT_CASE(power_remove),
	{}
};

static struct kunit_suite power_suite = {
	.name = "blood-power",
	.test_cases = power_cases,
};
kunit_test_suite(power_suite);
MODULE_LICENSE("GPL");
