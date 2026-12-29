// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>

struct bk_pc_test {
	struct i2c_adapter adapter;
	struct i2c_adapter late;
	struct i2c_adapter *active;
	unsigned int transfers;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	struct bk_pc_trial trial;
#endif
};

static u32 bk_pc_test_functions(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C;
}

static int bk_pc_test_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	struct bk_pc_test *bus = adap->algo_data;

	bus->transfers++;
	return -EOPNOTSUPP;
}

static const struct i2c_algorithm bk_pc_test_algo = {
	.functionality = bk_pc_test_functions,
	.xfer = bk_pc_test_xfer,
};

KUNIT_DEFINE_ACTION_WRAPPER(bk_pc_del_pdev, platform_device_unregister, struct platform_device *)
KUNIT_DEFINE_ACTION_WRAPPER(bk_pc_del_dummy, i2c_unregister_device, struct i2c_client *)

/* Register one cleanup before any consumer, including the late-provider case. */
static void bk_pc_del_bus(void *data)
{
	struct bk_pc_test *bus = data;

	if (bus->active) {
		i2c_del_adapter(bus->active);
		bus->active = NULL;
	}
}

static void bk_pc_init_adapter(struct bk_pc_test *bus, struct i2c_adapter *adap)
{
	adap->owner = THIS_MODULE;
	adap->algo = &bk_pc_test_algo;
	adap->algo_data = bus;
	strscpy(adap->name, "Blood platform-client KUnit");
}

static int bk_pc_test_init(struct kunit *test)
{
	struct bk_pc_test *bus;
	int ret;

#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	if (!bk_tcg_guest())
		return -EOPNOTSUPP;
#endif
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return -ENOMEM;
	test->priv = bus;
	bk_pc_init_adapter(bus, &bus->adapter);
	ret = i2c_add_adapter(&bus->adapter);
	if (ret)
		return ret;
	bus->active = &bus->adapter;
	ret = kunit_add_action_or_reset(test, bk_pc_del_bus, bus);
	if (ret)
		return ret;
	if (bus->adapter.nr < 0 || bus->adapter.nr > U16_MAX)
		return -ERANGE;
	return 0;
}

static struct platform_device *bk_pc_register_provider(struct kunit *test,
				const struct property_entry *props,
				const struct bk_pc_test_provider *provider)
{
	struct platform_device *pdev;
	int ret;

	pdev = platform_device_alloc(BK_PC_FIXTURE, PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	if (provider) {
		pdev->dev.type = &bk_pc_test_type;
		ret = platform_device_add_data(pdev, provider, sizeof(*provider));
		if (ret)
			goto err_put;
	}
	ret = device_create_managed_software_node(&pdev->dev, props, NULL);
	if (ret)
		goto err_put;
	ret = platform_device_add(pdev);
	if (ret)
		goto err_put;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_pc_del_pdev, pdev), 0);
	return pdev;

err_put:
	platform_device_put(pdev);
	KUNIT_ASSERT_EQ_MSG(test, ret, 0, "platform registration failed");
	return NULL;
}

static struct platform_device *bk_pc_test_register(struct kunit *test,
						   const struct property_entry *props,
						   const struct i2c_adapter *expected)
{
	const struct bk_pc_test_provider provider = { .expected = expected };

	return bk_pc_register_provider(test, props, expected ? &provider : NULL);
}

static struct platform_device *bk_pc_test_add(struct kunit *test,
					      const struct property_entry *props)
{
	struct bk_pc_test *bus = test->priv;

	return bk_pc_test_register(test, props, &bus->adapter);
}

static struct platform_device *bk_pc_for_provider(struct kunit *test, u32 index,
						 const struct i2c_adapter *expected)
{
	const u32 pair[] = { 0x54, 0x31 };
	const struct property_entry props[] = {
		PROPERTY_ENTRY_U32("bk,adapter-index", index),
		PROPERTY_ENTRY_STRING("bk,route", "direct"),
		PROPERTY_ENTRY_U32_ARRAY("bk,addresses", pair),
		{}
	};

	return bk_pc_test_register(test, props, expected);
}

static struct platform_device *bk_pc_default(struct kunit *test, u32 index)
{
	struct bk_pc_test *bus = test->priv;

	return bk_pc_for_provider(test, index, &bus->adapter);
}

static int bk_pc_count_client(struct device *dev, void *data)
{
	unsigned int *count = data;

	if (i2c_verify_client(dev))
		(*count)++;
	return 0;
}

static void bk_pc_check_bus(struct kunit *test, unsigned int expected)
{
	struct bk_pc_test *bus = test->priv;
	unsigned int count = 0;

	KUNIT_ASSERT_NOT_NULL(test, bus->active);
	device_for_each_child(&bus->active->dev, &count, bk_pc_count_client);
	KUNIT_EXPECT_EQ(test, count, expected);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);
}

static struct bk_pc *bk_pc_check_bound(struct kunit *test, struct platform_device *pdev,
				       u16 address)
{
	struct bk_pc_test *bus = test->priv;
	struct bk_pc *ctx = platform_get_drvdata(pdev);

	KUNIT_ASSERT_PTR_EQ(test, pdev->dev.driver, &bk_pc_driver.driver);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, ctx->client);
	KUNIT_EXPECT_PTR_EQ(test, ctx->client->adapter, bus->active);
	KUNIT_EXPECT_TRUE(test, device_is_registered(&ctx->client->dev));
	KUNIT_EXPECT_STREQ(test, ctx->client->name, "bk_pc_sensor");
	KUNIT_EXPECT_EQ(test, ctx->client->addr, address);
	return ctx;
}

static void bk_pc_selection_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	const u32 pair[] = { 0x54, 0x31 };
	struct property_entry props[] = {
		PROPERTY_ENTRY_U32("bk,adapter-index", bus->adapter.nr),
		PROPERTY_ENTRY_STRING("bk,route", "reverse"),
		PROPERTY_ENTRY_U32_ARRAY("bk,addresses", pair),
		PROPERTY_ENTRY_U32("bk,lane", 1),
		PROPERTY_ENTRY_BOOL("bk,swap"),
		{}
	};
	struct platform_device *a, *b;

	a = bk_pc_default(test, bus->adapter.nr);
	bk_pc_check_bound(test, a, 0x54);
	b = bk_pc_test_add(test, props);
	bk_pc_check_bound(test, b, 0x31);
	bk_pc_check_bus(test, 2);
	kunit_release_action(test, bk_pc_del_pdev, a);
	bk_pc_check_bound(test, b, 0x31);
	bk_pc_check_bus(test, 1);
	kunit_release_action(test, bk_pc_del_pdev, b);

	/* Change one property at a time, retaining the unsorted pair. */
	props[4] = (struct property_entry){};
	a = bk_pc_test_add(test, props);
	bk_pc_check_bound(test, a, 0x54);
	kunit_release_action(test, bk_pc_del_pdev, a);
	props[3] = (struct property_entry){};
	b = bk_pc_test_add(test, props);
	bk_pc_check_bound(test, b, 0x31);
}

static void bk_pc_bad_property_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	const u32 pair[] = { 0x54, 0x31 };
	struct property_entry props[] = {
		PROPERTY_ENTRY_U32("bk,adapter-index", bus->adapter.nr),
		PROPERTY_ENTRY_STRING("bk,route", "direct"),
		PROPERTY_ENTRY_U32_ARRAY("bk,addresses", pair),
		PROPERTY_ENTRY_U32("bk,lane", 0),
		PROPERTY_ENTRY_BOOL("bk,swap"),
		{}
	};
	const struct property_entry bad[] = {
		PROPERTY_ENTRY_U32("bk,other", 0),
		PROPERTY_ENTRY_U64("bk,route", 0),
		PROPERTY_ENTRY_U32("bk,addresses", 0x54),
		PROPERTY_ENTRY_U16("bk,lane", 0),
		PROPERTY_ENTRY_U32("bk,swap", 1),
	};
	struct platform_device *pdev;
	int i;

	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		struct property_entry saved = props[i];

		props[i] = bad[i];
		pdev = bk_pc_test_add(test, props);
		KUNIT_EXPECT_NULL(test, platform_get_drvdata(pdev));
		KUNIT_EXPECT_EQ(test, device_driver_attach(&bk_pc_driver.driver, &pdev->dev),
				i ? -EINVAL : -ENOENT);
		bk_pc_check_bus(test, 0);
		kunit_release_action(test, bk_pc_del_pdev, pdev);
		props[i] = saved;
	}
	props[1] = PROPERTY_ENTRY_STRING("bk,route", "unlisted");
	pdev = bk_pc_test_add(test, props);
	KUNIT_EXPECT_EQ(test, device_driver_attach(&bk_pc_driver.driver, &pdev->dev), -EINVAL);
	bk_pc_check_bus(test, 0);
}

static void bk_pc_defer_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	struct bk_pc_test_provider *provider;
	struct platform_device *pdev;
	int index = bus->adapter.nr;
	int ret;

	/* The correct number and algorithm still identify the wrong instance. */
	bk_pc_init_adapter(bus, &bus->late);
	pdev = bk_pc_for_provider(test, index, &bus->late);
	KUNIT_ASSERT_NULL(test, platform_get_drvdata(pdev));
	/* device_driver_attach maps -EPROBE_DEFER to -EAGAIN. */
	KUNIT_ASSERT_EQ(test, device_driver_attach(&bk_pc_driver.driver, &pdev->dev), -EAGAIN);
	bk_pc_check_bus(test, 0);

	/* Serialize with retries without holding the device lock over I2C core calls. */
	provider = dev_get_platdata(&pdev->dev);
	device_lock(&pdev->dev);
	provider->switching = true;
	device_unlock(&pdev->dev);
	bk_pc_del_bus(bus);
	bus->late.nr = index;
	ret = i2c_add_numbered_adapter(&bus->late);
	if (!ret)
		bus->active = &bus->late;
	/* Never remove or borrow a competing occupant of the released number. */
	KUNIT_ASSERT_EQ(test, ret, 0);
	device_lock(&pdev->dev);
	provider->switching = false;
	device_unlock(&pdev->dev);
	KUNIT_ASSERT_EQ(test, device_attach(&pdev->dev), 1);
	bk_pc_check_bound(test, pdev, 0x54);
	bk_pc_check_bus(test, 1);
	kunit_release_action(test, bk_pc_del_pdev, pdev);
	bk_pc_check_bus(test, 0);
}

static void bk_pc_isolation_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	struct platform_device *pdev;

	/* No marker: the exact same software node must take the stub-only path. */
	pdev = bk_pc_for_provider(test, bus->adapter.nr, NULL);
	KUNIT_ASSERT_NULL(test, platform_get_drvdata(pdev));
	KUNIT_EXPECT_EQ(test, device_driver_attach(&bk_pc_driver.driver, &pdev->dev), -ENODEV);
	bk_pc_check_bus(test, 0);
	kunit_release_action(test, bk_pc_del_pdev, pdev);

	pdev = bk_pc_default(test, bus->adapter.nr);
	bk_pc_check_bound(test, pdev, 0x54);
	bk_pc_check_bus(test, 1);
}

static void bk_pc_collision_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	struct platform_device *pdev;
	struct i2c_client *other;

	other = i2c_new_dummy_device(&bus->adapter, 0x54);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_pc_del_dummy, other), 0);
	pdev = bk_pc_default(test, bus->adapter.nr);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(pdev));
	KUNIT_EXPECT_EQ(test, device_driver_attach(&bk_pc_driver.driver, &pdev->dev), -EBUSY);
	KUNIT_EXPECT_TRUE(test, device_is_registered(&other->dev));
	bk_pc_check_bus(test, 1);
	kunit_release_action(test, bk_pc_del_dummy, other);
	KUNIT_ASSERT_EQ(test, device_attach(&pdev->dev), 1);
	bk_pc_check_bound(test, pdev, 0x54);
}

static void bk_pc_revoke_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	struct platform_device *pdev = bk_pc_default(test, bus->adapter.nr);
	struct bk_pc *ctx = bk_pc_check_bound(test, pdev, 0x54);
	s32 result = 42;

	bk_pc_driver.shutdown(pdev);
	KUNIT_EXPECT_TRUE(test, ctx->revoked);
	KUNIT_EXPECT_NULL(test, ctx->client);
	KUNIT_EXPECT_NULL(test, ctx->adapter);
	KUNIT_EXPECT_EQ(test, bk_pc_run(ctx, BK_ENTRY_PROBE, BK_BUS_PLATFORM, 0, &result),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, result, 42);
	device_release_driver(&pdev->dev);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(pdev));
	bk_pc_check_bus(test, 0);
}

static void bk_pc_unbind_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	struct platform_device *pdev = bk_pc_default(test, bus->adapter.nr);

	bk_pc_check_bound(test, pdev, 0x54);
	device_release_driver(&pdev->dev);
	bk_pc_check_bus(test, 0);
	KUNIT_ASSERT_EQ(test, device_attach(&pdev->dev), 1);
	bk_pc_check_bound(test, pdev, 0x54);
	kunit_release_action(test, bk_pc_del_pdev, pdev);
	bk_pc_check_bus(test, 0);
}

#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
#include "route.h"
#endif

static struct kunit_case bk_pc_cases[] = {
	KUNIT_CASE(bk_pc_selection_test),
	KUNIT_CASE(bk_pc_bad_property_test),
	KUNIT_CASE(bk_pc_defer_test),
	KUNIT_CASE(bk_pc_collision_test),
	KUNIT_CASE(bk_pc_revoke_test),
	KUNIT_CASE(bk_pc_unbind_test),
	KUNIT_CASE(bk_pc_isolation_test),
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	KUNIT_CASE(bk_route_unbind_test),
	KUNIT_CASE(bk_route_shutdown_test),
	KUNIT_CASE(bk_route_rollback_test),
	KUNIT_CASE(bk_route_collision_test),
#endif
	{}
};

static struct kunit_suite bk_pc_suite = {
	.name = "blood-platform-client",
	.init = bk_pc_test_init,
	.test_cases = bk_pc_cases,
};
kunit_test_suite(bk_pc_suite);
