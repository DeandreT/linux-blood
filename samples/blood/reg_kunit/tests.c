// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/resources.h>
#include <linux/device.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/platform_device.h>

extern u64 bk_reg_test_step_v1(u64 event, u64 reply);
BK_DEFINE_REG_RUNNER(run_regs, bk_reg_test_step_v1)

static const struct bk_reg_spec windows[] = {
	{ .name = "status", .start = 8, .size = 4 },
	{ .name = "counter", .start = 248, .size = 8, .test_write = true },
};

static void put_fixture(void *data)
{
	platform_device_put(data);
}

/* Never add this device to a bus or insert its resources into a system tree. */
static struct platform_device *fixture(struct kunit *test, unsigned int start,
				       unsigned int size)
{
	const struct resource resources[] = {
		DEFINE_RES_REG_NAMED(8, 4, "status"),
		DEFINE_RES_REG_NAMED(start, size, "counter"),
	};
	struct platform_device *pdev;
	int ret;

	pdev = platform_device_alloc("bk-reg-test", PLATFORM_DEVID_NONE);
	if (!pdev)
		return ERR_PTR(-ENOMEM);
	ret = kunit_add_action_or_reset(test, put_fixture, pdev);
	if (ret)
		return ERR_PTR(ret);
	ret = platform_device_add_resources(pdev, resources, ARRAY_SIZE(resources));
	return ret ? ERR_PTR(ret) : pdev;
}

static void two_owners(struct kunit *test)
{
	struct platform_device *a = fixture(test, 248, 8);
	struct platform_device *b = fixture(test, 248, 8);
	struct bk_regs *ra, *rb;
	s32 out = -1;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	ra = bk_regs_create(a, windows, ARRAY_SIZE(windows));
	rb = bk_regs_create(b, windows, ARRAY_SIZE(windows));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ra);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, rb);
	KUNIT_EXPECT_PTR_EQ(test, bk_regs_create(a, windows, 2), ERR_PTR(-EEXIST));
	KUNIT_EXPECT_EQ(test, run_regs(ra, a, BK_ENTRY_WORK, 1, &out), -ENODEV);
	KUNIT_ASSERT_EQ(test, run_regs(ra, a, BK_ENTRY_PROBE, 0, &out), 0);
	KUNIT_ASSERT_EQ(test, run_regs(rb, b, BK_ENTRY_PROBE, 0, &out), 0);
	KUNIT_EXPECT_EQ(test, bk_regs_test_claims(ra), 2U);
	KUNIT_EXPECT_EQ(test, run_regs(ra, b, BK_ENTRY_WORK, 1, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_regs_revoke(ra, b), -ENODEV);
	KUNIT_ASSERT_EQ(test, run_regs(ra, a, BK_ENTRY_WORK, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, run_regs(ra, a, BK_ENTRY_WORK, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 2);
	KUNIT_ASSERT_EQ(test, run_regs(rb, b, BK_ENTRY_WORK, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, run_regs(ra, a, BK_REG_DROP, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, bk_regs_test_claims(ra), 1U);
	out = 99;
	KUNIT_EXPECT_EQ(test, run_regs(ra, a, BK_ENTRY_WORK, 1, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, run_regs(ra, a, BK_REG_DROP, 1, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, 99);
	KUNIT_ASSERT_EQ(test, run_regs(ra, a, BK_ENTRY_WORK, 0, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, bk_regs_revoke(ra, a), 0);
	KUNIT_EXPECT_EQ(test, bk_regs_revoke(ra, a), 0);
	KUNIT_EXPECT_EQ(test, bk_regs_test_claims(ra), 0U);
	KUNIT_EXPECT_EQ(test, run_regs(ra, a, BK_ENTRY_PROBE, 0, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, run_regs(ra, a, BK_ENTRY_WORK, 0, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_regs_test_claims(rb), 2U);
}

static void rollback(struct kunit *test)
{
	struct bk_reg_spec spec[] = { windows[0], windows[1] };
	struct platform_device *pdev;
	struct bk_regs *regs;
	s32 out = 1234;

	/* Linux rejects overlap with the first reservation. */
	spec[1].start = 10;
	pdev = fixture(test, 10, 8);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	regs = bk_regs_create(pdev, spec, 2);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, regs);
	KUNIT_EXPECT_EQ(test, run_regs(regs, pdev, BK_ENTRY_PROBE, 0, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, out, 1234);
	KUNIT_EXPECT_EQ(test, bk_regs_test_claims(regs), 0U);
	KUNIT_EXPECT_EQ(test, run_regs(regs, pdev, BK_ENTRY_WORK, 0, &out), -ENODEV);

	/* A policy error after both successful claims must undo both. */
	spec[1].start = 248;
	spec[1].size = 7;
	pdev = fixture(test, 248, 7);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	regs = bk_regs_create(pdev, spec, 2);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, regs);
	KUNIT_EXPECT_EQ(test, run_regs(regs, pdev, BK_ENTRY_PROBE, 0, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, out, 1234);
	KUNIT_EXPECT_EQ(test, bk_regs_test_claims(regs), 0U);
}

/* Adversarial C consumer of the same checked dispatcher. Always unlock before
 * returning to KUnit, including after intentionally aborting a staged drop.
 */
static int attempt(struct bk_regs *regs, struct platform_device *pdev,
		   u8 entry, u8 channel, u8 selection, u8 op, u16 payload,
		   u32 replay, u32 *issued)
{
	struct bk_reg_scope scope;
	struct bk_call call = {
		.entry = entry, .channel = channel, .bus = BK_BUS_PLATFORM,
	};
	struct bk_request req = {
		.op = BK_REG_INDEX, .role = BK_REG_ROLE, .resume = 1, .arg = selection,
	};
	u32 serial;
	int ret;

	ret = bk_regs_begin(&scope, regs, pdev, entry, channel);
	if (ret)
		return ret;
	ret = bk_regs_dispatch(&scope, &call, &req);
	if (ret < 0)
		return bk_regs_end(&scope, ret);
	bk_resume(&call, &req, ret);
	serial = (u32)ret >> 8;
	if (issued)
		*issued = serial;
	if (replay)
		serial = replay;
	req.op = op;
	req.resume = 2;
	req.saved = serial >> 8;
	req.arg = ((serial & 255) << 16) | payload;
	ret = bk_regs_dispatch(&scope, &call, &req);
	return bk_regs_end(&scope, ret < 0 ? ret : -ECANCELED);
}

static void grants_and_replay(struct kunit *test)
{
	struct platform_device *a = fixture(test, 248, 8);
	struct platform_device *b = fixture(test, 248, 8);
	struct bk_regs *ra, *rb;
	u32 old = 0;
	s32 out;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	ra = bk_regs_create(a, windows, 2);
	rb = bk_regs_create(b, windows, 2);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ra);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, rb);
	KUNIT_ASSERT_EQ(test, run_regs(ra, a, BK_ENTRY_PROBE, 0, &out), 0);
	KUNIT_ASSERT_EQ(test, run_regs(rb, b, BK_ENTRY_PROBE, 0, &out), 0);
	KUNIT_EXPECT_EQ(test, attempt(ra, a, BK_ENTRY_WORK, 1, 1,
				     BK_REG_TEST_READ, 8 << 8, 0, &old), -ERANGE);
	KUNIT_ASSERT_NE(test, old, 0U);
	KUNIT_EXPECT_EQ(test, attempt(ra, a, BK_ENTRY_WORK, 1, 1,
				     BK_REG_TEST_WRITE, 0x07ff, old, NULL), -ESTALE);
	KUNIT_EXPECT_EQ(test, attempt(rb, b, BK_ENTRY_WORK, 1, 1,
				     BK_REG_TEST_WRITE, 0x07ff, old, NULL), -ESTALE);
	KUNIT_EXPECT_EQ(test, attempt(ra, a, BK_ENTRY_WORK, 0, 1,
				     BK_REG_TEST_WRITE, 1, 0, NULL), -EACCES);
	KUNIT_EXPECT_EQ(test, attempt(ra, a, BK_ENTRY_WORK, 0, 0,
				     BK_REG_TEST_WRITE, 1, 0, NULL), -EACCES);
	KUNIT_EXPECT_EQ(test, attempt(ra, a, BK_ENTRY_WORK, 1, 1,
				     BK_REG_TEST_WRITE, 0x08ff, 0, NULL), -ERANGE);
	KUNIT_EXPECT_EQ(test, attempt(ra, a, BK_ENTRY_WORK, 1, 1,
				     BK_REG_RELEASE, 0, 0, NULL), -EPROTO);
	KUNIT_EXPECT_EQ(test, attempt(ra, a, BK_REG_DROP, 1, 1,
				     BK_REG_RELEASE, 0, 0, NULL), -ECANCELED);
	KUNIT_EXPECT_EQ(test, bk_regs_test_claims(ra), 2U);
	KUNIT_ASSERT_EQ(test, run_regs(ra, a, BK_ENTRY_WORK, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, run_regs(rb, b, BK_ENTRY_WORK, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
}

static void managed_rebind(struct kunit *test)
{
	struct platform_device *pdev = fixture(test, 248, 8);
	struct bk_regs_witness *witness;
	struct bk_regs *regs;
	void *group;
	u32 old = 0;
	s32 out;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	/* Older devres survives group release and outlives the table even if
	 * an assertion aborts this test and final device put runs later.
	 */
	witness = devm_kzalloc(&pdev->dev, sizeof(*witness), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, witness);
	witness->revoke_status = -EINPROGRESS;
	witness->remaining = BK_REG_MAX + 1;
	group = devres_open_group(&pdev->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	regs = bk_regs_create(pdev, windows, 2);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, regs);
	devres_close_group(&pdev->dev, group);
	KUNIT_ASSERT_EQ(test, bk_regs_test_watch(regs, witness), 0);
	KUNIT_ASSERT_EQ(test, run_regs(regs, pdev, BK_ENTRY_PROBE, 0, &out), 0);
	KUNIT_ASSERT_EQ(test, run_regs(regs, pdev, BK_ENTRY_WORK, 1, &out), 0);
	KUNIT_ASSERT_EQ(test, attempt(regs, pdev, BK_ENTRY_WORK, 1, 1,
				     BK_REG_SIZE, 0, 0, &old), -ECANCELED);
	KUNIT_ASSERT_NE(test, old, 0U);
	KUNIT_ASSERT_EQ(test, bk_regs_test_claims(regs), 2U);
	KUNIT_ASSERT_EQ(test, witness->calls, 0U);
	/* No explicit revoke: exercise the device-managed destructor. */
	KUNIT_ASSERT_EQ(test, devres_release_group(&pdev->dev, group), 1);
	KUNIT_ASSERT_EQ(test, witness->calls, 1U);
	KUNIT_ASSERT_EQ(test, witness->revoke_status, 0);
	KUNIT_ASSERT_EQ(test, witness->remaining, 0U);
	regs = bk_regs_create(pdev, windows, 2);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, run_regs(regs, pdev, BK_ENTRY_PROBE, 0, &out), 0);
	KUNIT_EXPECT_EQ(test, attempt(regs, pdev, BK_ENTRY_WORK, 1, 1,
				     BK_REG_TEST_READ, 0, old, NULL), -ESTALE);
	KUNIT_ASSERT_EQ(test, run_regs(regs, pdev, BK_ENTRY_WORK, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
}

static void bad_descriptions(struct kunit *test)
{
	struct platform_device *pdev = fixture(test, 248, 8);
	struct bk_reg_spec spec[] = { windows[0], windows[1] };

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	KUNIT_EXPECT_PTR_EQ(test, bk_regs_create(pdev, spec, 1), ERR_PTR(-EINVAL));
	spec[1].size = 9;
	KUNIT_EXPECT_PTR_EQ(test, bk_regs_create(pdev, spec, 2), ERR_PTR(-ERANGE));
	spec[1] = windows[0];
	KUNIT_EXPECT_PTR_EQ(test, bk_regs_create(pdev, spec, 2), ERR_PTR(-ENOENT));
	spec[1] = windows[1];
	pdev->resource[1].flags = IORESOURCE_REG | IORESOURCE_DISABLED;
	KUNIT_EXPECT_PTR_EQ(test, bk_regs_create(pdev, spec, 2), ERR_PTR(-EINVAL));
}

static struct kunit_case bk_reg_cases[] = {
	KUNIT_CASE(two_owners),
	KUNIT_CASE(rollback),
	KUNIT_CASE(grants_and_replay),
	KUNIT_CASE(managed_rebind),
	KUNIT_CASE(bad_descriptions),
	{}
};

static struct kunit_suite bk_reg_suite = {
	.name = "blood-register-windows",
	.test_cases = bk_reg_cases,
};
kunit_test_suite(bk_reg_suite);
MODULE_LICENSE("GPL");
