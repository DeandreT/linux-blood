// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/industrial.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>

static void ind_disabled(struct kunit *test)
{
	KUNIT_ASSERT_TRUE(test, bk_tcg_guest());
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_IIO));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_BLOOD_GUEST_INDUSTRIAL));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_SAMPLE_BLOOD_INDUSTRIAL_KUNIT_TEST));
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(bk_ind_create(test, BK_IND_NORMAL)),
			-EOPNOTSUPP);
}

static struct kunit_case disabled_cases[] = {
	KUNIT_CASE(ind_disabled),
	{}
};

static struct kunit_suite disabled_suite = {
	.name = "blood-industrial-disabled",
	.test_cases = disabled_cases,
};
kunit_test_suite(disabled_suite);
MODULE_LICENSE("GPL");
