// SPDX-License-Identifier: GPL-2.0-only
/* Included by glue.c so the suite can attach the real, private driver. */
#include <kunit/test.h>
#include <linux/clk-provider.h>
#include <linux/clkdev.h>
#include <linux/completion.h>
#include <linux/reset-controller.h>

#define SAMPLE_TIMEOUT	msecs_to_jiffies(5000)

/* Only this private device type carries the test's platform data. */
static const struct device_type fixture_test_type = {
	.name = "blood-platform-work-test",
};

struct fixture_test {
	struct platform_device *pdev;
	bool added;
	struct clk_hw hw;
	bool registered_clk;
	struct clk_lookup *lookup;
	unsigned long hz;
	int enables;
	int disables;
	struct reset_controller_dev rc;
	bool registered_reset;
	int deassert_error;
	int releases;
	int restores;
	bool bad_order;

	struct completion entered;
	struct completion closing;
	struct completion sampled;
	bool hold_worker;
	bool hold_timer;
	bool timed_out;
	bool pending;
	bool ran_on_worker;
	unsigned int busy;
	int stops;
	int probe_ret;
	int delay;
	int sample_ret;
	s32 khz;
};

static struct fixture_test *fixture_trace(struct fixture *f)
{
	if (f->dev->type != &fixture_test_type)
		return NULL;
	return dev_get_platdata(f->dev);
}

static u16 fixture_test_delay(struct fixture *f, u16 delay)
{
	struct fixture_test *t = fixture_trace(f);

	if (t) {
		t->delay = delay;
		/*
		 * Stretch only an authorized nonzero timer in pending-cancel
		 * tests. The ordinary sample test runs with the actual delay.
		 */
		if (delay && t->hold_timer)
			return 60000;
	}
	return delay;
}

static void fixture_test_probe_result(struct fixture *f, int ret)
{
	struct fixture_test *t = fixture_trace(f);

	if (t)
		t->probe_ret = ret;
}

static void fixture_test_enter(struct fixture *f)
{
	struct fixture_test *t = fixture_trace(f);

	if (!t)
		return;
	complete(&t->entered);
	/* Never wait with the callback mutex held. */
	if (t->hold_worker && !wait_for_completion_timeout(&t->closing, SAMPLE_TIMEOUT))
		t->timed_out = true;
}

static void fixture_test_result(struct fixture *f, int ret, s32 khz)
{
	struct fixture_test *t = fixture_trace(f);

	if (t) {
		t->ran_on_worker = current_work() == &f->sample.work;
		t->sample_ret = ret;
		t->khz = khz;
		complete(&t->sampled);
	}
}

static void fixture_test_closing(struct fixture *f)
{
	struct fixture_test *t = fixture_trace(f);

	if (t) {
		t->pending = delayed_work_pending(&f->sample);
		complete(&t->closing);
	}
}

static void fixture_test_drained(struct fixture *f)
{
	struct fixture_test *t = fixture_trace(f);

	if (t) {
		t->busy |= work_busy(&f->sample.work);
		t->stops++;
	}
}

/* The clock and reset frameworks call these virtual providers. */
static unsigned long test_rate(struct clk_hw *hw, unsigned long parent)
{
	return container_of(hw, struct fixture_test, hw)->hz;
}

static int test_enable(struct clk_hw *hw)
{
	struct fixture_test *t = container_of(hw, struct fixture_test, hw);

	t->enables++;
	return 0;
}

static void test_disable(struct clk_hw *hw)
{
	struct fixture_test *t = container_of(hw, struct fixture_test, hw);

	if (!t->deassert_error && t->releases != t->restores)
		t->bad_order = true;
	t->disables++;
}

static const struct clk_ops test_clk_ops = {
	.recalc_rate = test_rate,
	.enable = test_enable,
	.disable = test_disable,
};

static int test_deassert(struct reset_controller_dev *rc, unsigned long id)
{
	struct fixture_test *t = container_of(rc, struct fixture_test, rc);

	if (t->enables != t->disables + 1)
		t->bad_order = true;
	t->releases++;
	return t->deassert_error;
}

static int test_assert(struct reset_controller_dev *rc, unsigned long id)
{
	struct fixture_test *t = container_of(rc, struct fixture_test, rc);

	if (t->enables != t->disables + 1 || !t->stops || t->busy)
		t->bad_order = true;
	t->restores++;
	return 0;
}

static const struct reset_control_ops test_reset_ops = {
	.deassert = test_deassert,
	.assert = test_assert,
};

/*
 * The virtual controller and consumer share a node. No supplier device
 * can defer the core before the driver's own reset lookup runs.
 */
static const struct software_node test_node;
static const struct property_entry test_properties[] = {
	PROPERTY_ENTRY_U32("#reset-cells", 1),
	PROPERTY_ENTRY_STRING("reset-names", "bk-work-rst"),
	PROPERTY_ENTRY_REF("resets", &test_node, 0),
	{ }
};

static const struct software_node test_node = {
	.properties = test_properties,
};

static void fixture_test_cleanup(void *data)
{
	struct fixture_test *t = data;

	/* Keep platform data alive across unbind, drain and provider removal. */
	if (t->added) {
		get_device(&t->pdev->dev);
		platform_device_unregister(t->pdev);
	}
	if (t->registered_reset)
		reset_controller_unregister(&t->rc);
	if (t->lookup)
		clkdev_drop(t->lookup);
	if (t->registered_clk)
		clk_hw_unregister(&t->hw);
	device_remove_software_node(&t->pdev->dev);
	platform_device_put(t->pdev);
}

static int fixture_test_init(struct kunit *test)
{
	static const struct fixture_test empty;
	struct platform_device *pdev;
	struct fixture_test *t;
	int ret;

	/* Keep the full clkdev device ID below its 24-byte limit. */
	pdev = platform_device_alloc(FIXTURE_NAME, 7311);
	if (!pdev)
		return -ENOMEM;
	ret = platform_device_add_data(pdev, &empty, sizeof(empty));
	if (ret) {
		platform_device_put(pdev);
		return ret;
	}
	pdev->dev.type = &fixture_test_type;
	t = dev_get_platdata(&pdev->dev);
	t->pdev = pdev;
	t->delay = -1;
	t->probe_ret = -EINPROGRESS;
	init_completion(&t->entered);
	init_completion(&t->closing);
	init_completion(&t->sampled);
	test->priv = t;
	return kunit_add_action_or_reset(test, fixture_test_cleanup, t);
}

enum reset_fixture {
	NO_RESET,
	MISSING_CONTROLLER,
	LEVEL_RESET,
};

static int fixture_attach(struct fixture_test *t, bool clock, enum reset_fixture reset)
{
	const struct clk_init_data init = {
		.name = "blood-work-test-clock",
		.ops = &test_clk_ops,
		.flags = CLK_IGNORE_UNUSED,
	};
	struct device *dev = &t->pdev->dev;
	struct clk *clk;
	bool expected;
	int ret;

	/* Suppress autobind so the test controls setup and sees probe errors. */
	ret = device_set_driver_override(dev, "bk-work-test-unbound");
	if (ret)
		return ret;
	if (reset != NO_RESET) {
		ret = device_add_software_node(dev, &test_node);
		if (ret)
			return ret;
	}
	ret = platform_device_add(t->pdev);
	if (ret)
		return ret;
	t->added = true;
	if (clock) {
		t->hw.init = &init;
		ret = clk_hw_register(NULL, &t->hw);
		if (ret)
			return ret;
		t->registered_clk = true;
		t->lookup = clkdev_hw_create(&t->hw, "bk-work-clk", "%s", dev_name(dev));
		if (!t->lookup)
			return -ENOMEM;
	}
	/* Reject stray mappings, including a wildcard on the clockless case. */
	clk = clk_get_optional(dev, "bk-work-clk");
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	expected = clock ? clk_is_match(clk, t->hw.clk) : !clk;
	clk_put(clk);
	if (!expected)
		return -EBUSY;
	if (reset == LEVEL_RESET) {
		t->rc.ops = &test_reset_ops;
		t->rc.nr_resets = 1;
		t->rc.fwnode = dev_fwnode(dev);
		ret = reset_controller_register(&t->rc);
		if (ret)
			return ret;
		t->registered_reset = true;
	}
	return device_driver_attach(&fixture_driver.driver, dev);
}

static void fixture_absent(struct kunit *test)
{
	struct fixture_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, fixture_attach(t, false, NO_RESET), 0);
	KUNIT_EXPECT_EQ(test, t->delay, 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->sampled, SAMPLE_TIMEOUT), 0UL);
	KUNIT_EXPECT_TRUE(test, t->ran_on_worker);
	KUNIT_EXPECT_EQ(test, t->sample_ret, 0);
	KUNIT_EXPECT_EQ(test, t->khz, 0);
	device_release_driver(&t->pdev->dev);
	KUNIT_EXPECT_EQ(test, t->stops, 1);
	KUNIT_EXPECT_EQ(test, t->busy, 0U);
}

static void fixture_present(struct kunit *test)
{
	struct fixture_test *t = test->priv;

	t->hz = 24001999;
	KUNIT_ASSERT_EQ(test, fixture_attach(t, true, LEVEL_RESET), 0);
	KUNIT_EXPECT_EQ(test, t->delay, 20);
	KUNIT_EXPECT_EQ(test, t->enables, 1);
	KUNIT_EXPECT_EQ(test, t->releases, 1);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->sampled, SAMPLE_TIMEOUT), 0UL);
	KUNIT_EXPECT_TRUE(test, t->ran_on_worker);
	KUNIT_EXPECT_EQ(test, t->sample_ret, 0);
	KUNIT_EXPECT_EQ(test, t->khz, 24001);
	device_release_driver(&t->pdev->dev);
	KUNIT_EXPECT_EQ(test, t->restores, 1);
	KUNIT_EXPECT_EQ(test, t->disables, 1);
	KUNIT_EXPECT_FALSE(test, t->bad_order);
}

static void fixture_rollback(struct kunit *test, enum reset_fixture reset)
{
	struct fixture_test *t = test->priv;
	bool defer = reset == MISSING_CONTROLLER;

	t->hz = 24000000;
	t->deassert_error = defer ? 0 : -EIO;
	/* device_driver_attach translates the probe's -EPROBE_DEFER. */
	KUNIT_EXPECT_EQ(test, fixture_attach(t, true, reset), defer ? -EAGAIN : -EIO);
	KUNIT_EXPECT_EQ(test, t->probe_ret, defer ? -EPROBE_DEFER : -EIO);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(t->pdev));
	KUNIT_EXPECT_EQ(test, t->enables, 1);
	KUNIT_EXPECT_EQ(test, t->disables, 1);
	KUNIT_EXPECT_EQ(test, t->releases, defer ? 0 : 1);
	KUNIT_EXPECT_EQ(test, t->restores, 0);
	KUNIT_EXPECT_FALSE(test, t->bad_order);
	KUNIT_EXPECT_EQ(test, t->delay, -1);
	KUNIT_EXPECT_EQ(test, t->stops, 1);
	KUNIT_EXPECT_EQ(test, t->busy, 0U);
	KUNIT_EXPECT_FALSE(test, completion_done(&t->entered));
}

static void fixture_deferred(struct kunit *test)
{
	fixture_rollback(test, MISSING_CONTROLLER);
}

static void fixture_deassert_failure(struct kunit *test)
{
	fixture_rollback(test, LEVEL_RESET);
}

static void fixture_bad_rate(struct kunit *test, unsigned long hz)
{
	struct fixture_test *t = test->priv;

	t->hz = hz;
	KUNIT_ASSERT_EQ(test, fixture_attach(t, true, NO_RESET), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->sampled, SAMPLE_TIMEOUT), 0UL);
	KUNIT_EXPECT_TRUE(test, t->ran_on_worker);
	KUNIT_EXPECT_EQ(test, t->sample_ret, -ERANGE);
	device_release_driver(&t->pdev->dev);
	KUNIT_EXPECT_EQ(test, t->disables, 1);
}

static void fixture_stopped_clock(struct kunit *test)
{
	fixture_bad_rate(test, 0);
}

static void fixture_sub_khz(struct kunit *test)
{
	fixture_bad_rate(test, 999);
}

static void fixture_rate_overflow(struct kunit *test)
{
	fixture_bad_rate(test, (unsigned long)INT_MAX + 1);
}

static void fixture_cancel(struct kunit *test, bool delayed, bool shutdown)
{
	struct fixture_test *t = test->priv;
	struct device *dev = &t->pdev->dev;

	t->hz = 24000000;
	t->hold_worker = !delayed;
	t->hold_timer = delayed;
	KUNIT_ASSERT_EQ(test, fixture_attach(t, true, delayed ? LEVEL_RESET : NO_RESET), 0);
	KUNIT_EXPECT_EQ(test, t->delay, delayed ? 20 : 0);
	if (!delayed)
		KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->entered, SAMPLE_TIMEOUT), 0UL);
	if (shutdown) {
		device_lock(dev);
		fixture_driver.shutdown(t->pdev);
		device_unlock(dev);
	} else {
		device_release_driver(dev);
	}
	KUNIT_EXPECT_EQ(test, t->stops, 1);
	KUNIT_EXPECT_EQ(test, t->pending, delayed);
	KUNIT_EXPECT_FALSE(test, t->timed_out);
	KUNIT_EXPECT_FALSE(test, completion_done(&t->sampled));
	if (delayed)
		KUNIT_EXPECT_FALSE(test, completion_done(&t->entered));
	KUNIT_EXPECT_EQ(test, t->busy, 0U);
	KUNIT_EXPECT_EQ(test, t->disables, 1);
	KUNIT_EXPECT_EQ(test, t->restores, delayed ? 1 : 0);
	KUNIT_EXPECT_FALSE(test, t->bad_order);
	if (shutdown) {
		device_release_driver(dev);
		KUNIT_EXPECT_EQ(test, t->stops, 2);
		KUNIT_EXPECT_EQ(test, t->disables, 1);
		KUNIT_EXPECT_EQ(test, t->restores, delayed ? 1 : 0);
	}
}

static void fixture_remove_immediate(struct kunit *test)
{
	fixture_cancel(test, false, false);
}

static void fixture_remove_delayed(struct kunit *test)
{
	fixture_cancel(test, true, false);
}

static void fixture_shutdown_immediate(struct kunit *test)
{
	fixture_cancel(test, false, true);
}

static void fixture_shutdown_delayed(struct kunit *test)
{
	fixture_cancel(test, true, true);
}

static struct kunit_case fixture_cases[] = {
	KUNIT_CASE(fixture_absent),
	KUNIT_CASE(fixture_present),
	KUNIT_CASE(fixture_deferred),
	KUNIT_CASE(fixture_deassert_failure),
	KUNIT_CASE(fixture_stopped_clock),
	KUNIT_CASE(fixture_sub_khz),
	KUNIT_CASE(fixture_rate_overflow),
	KUNIT_CASE(fixture_remove_immediate),
	KUNIT_CASE(fixture_remove_delayed),
	KUNIT_CASE(fixture_shutdown_immediate),
	KUNIT_CASE(fixture_shutdown_delayed),
	{ }
};

static struct kunit_suite fixture_suite = {
	.name = "blood-platform-work",
	.init = fixture_test_init,
	.test_cases = fixture_cases,
};
kunit_test_suite(fixture_suite);
