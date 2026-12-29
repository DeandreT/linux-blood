// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/platform_client.h>
#include <linux/module.h>

#define BK_PC_FIXTURE "bk-client-fixture"

extern u64 bk_platform_client_step_v1(u64 event, u64 reply);

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_CLIENT_KUNIT_TEST)
static const struct i2c_algorithm bk_pc_test_algo;
static const struct device_type bk_pc_test_type = {
	.name = "bk-platform-client-test",
};

/* Copied into the marked device before registration. Protected by device_lock. */
struct bk_pc_test_provider {
	const struct i2c_adapter *expected;
	bool switching;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	struct bk_pc_trial *trial;
#endif
};
#endif

static int bk_pc_check_adapter(struct device *dev, const struct i2c_adapter *adap)
{
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_CLIENT_KUNIT_TEST)
	if (dev->type == &bk_pc_test_type) {
		const struct bk_pc_test_provider *provider = dev_get_platdata(dev);

		if (!provider || !provider->expected)
			return -ENODEV;
		if (provider->expected != adap)
			return -EPROBE_DEFER;
		return adap->algo == &bk_pc_test_algo ? 0 : -ENODEV;
	}
#endif
	if (adap->dev.parent || adap->class != I2C_CLASS_HWMON ||
	    strcmp(adap->name, "SMBus stub driver") ||
	    !adap->algo->smbus_xfer || adap->algo->xfer)
		return -ENODEV;
	return 0;
}

static const struct bk_pc_spec bk_pc_fixture = {
	.platform = BK_PC_FIXTURE,
	.client = "bk_pc_sensor",
	.index = "bk,adapter-index",
	.lane = "bk,lane",
	.route = "bk,route",
	.choices = { "direct", "reverse" },
	.swap = "bk,swap",
	.addresses = "bk,addresses",
	.check_adapter = bk_pc_check_adapter,
};

BK_DEFINE_RUNNER(bk_pc_run, bk_platform_client_step_v1, bk_pc_dispatch, struct bk_pc)

#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
#include <linux/blood/tcg_guest.h>
extern u64 bk_client_route_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(bk_route_run, bk_client_route_v1, bk_pc_dispatch, struct bk_pc)
#endif

static int bk_pc_probe(struct platform_device *pdev)
{
	struct bk_pc *ctx;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	struct bk_pc_trial *trial = NULL;
#endif
	s32 result;
	int ret;

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_CLIENT_KUNIT_TEST)
	if (pdev->dev.type == &bk_pc_test_type) {
		const struct bk_pc_test_provider *provider = dev_get_platdata(&pdev->dev);

		/* No indexed lookup while the fixture exchanges providers. */
		if (provider && provider->switching)
			return -EPROBE_DEFER;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
		if (provider && provider->trial) {
			if (!bk_tcg_guest() || !provider->expected)
				return -ENODEV;
			trial = provider->trial;
		}
#endif
	}
#endif
	ctx = bk_pc_begin(pdev, &bk_pc_fixture);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	if (trial) {
		ctx->trial = trial;
		ret = bk_route_run(ctx, BK_ENTRY_PROBE, BK_BUS_PLATFORM, 0, &result);
		trial->status = ret;
	} else
#endif
		ret = bk_pc_run(ctx, BK_ENTRY_PROBE, BK_BUS_PLATFORM, 0, &result);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, ctx);
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	if (trial)
		trial->commits++;
#endif
	return 0;
}

static void bk_pc_shutdown(struct platform_device *pdev)
{
	bk_pc_revoke(platform_get_drvdata(pdev));
}

static void bk_pc_remove(struct platform_device *pdev)
{
	bk_pc_shutdown(pdev);
	platform_set_drvdata(pdev, NULL);
}

static struct platform_driver bk_pc_driver = {
	.driver.name = BK_PC_FIXTURE,
	.driver.probe_type = PROBE_FORCE_SYNCHRONOUS,
	.probe = bk_pc_probe,
	.shutdown = bk_pc_shutdown,
	.remove = bk_pc_remove,
};
module_platform_driver(bk_pc_driver);

MODULE_ALIAS("platform:" BK_PC_FIXTURE);
MODULE_DESCRIPTION("Blood software-node platform to simulated I2C client sample");
MODULE_LICENSE("GPL");

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_CLIENT_KUNIT_TEST)
#include "kunit.c"
#endif
