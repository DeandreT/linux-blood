/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by kunit.c only. One routed owner per case, with a private
 * trial record in the bus allocation, never in the binding's devres.
 */
static struct platform_device *bk_route_add(struct kunit *test, bool reverse, bool ascending)
{
	struct bk_pc_test *bus = test->priv;
	const struct bk_pc_test_provider provider = {
		.expected = &bus->adapter, .trial = &bus->trial,
	};
	const u32 pair[] = { ascending ? 0x31 : 0x54, ascending ? 0x54 : 0x31 };
	const struct property_entry props[] = {
		PROPERTY_ENTRY_U32("bk,adapter-index", bus->adapter.nr),
		PROPERTY_ENTRY_STRING("bk,route", reverse ? "reverse" : "direct"),
		PROPERTY_ENTRY_U32_ARRAY("bk,addresses", pair),
		{}
	};

	return bk_pc_register_provider(test, props, &provider);
}

/* The platform lock covers lookup and both scalar steps. Never retain
 * drvdata across unlock or look up an adapter/client by number here.
 */
static int bk_route_observe(struct platform_device *pdev, s32 *out)
{
	const struct bk_pc_test_provider *provider;
	struct bk_pc *ctx;

	guard(device)(&pdev->dev);
	if (pdev->dev.type != &bk_pc_test_type || pdev->dev.driver != &bk_pc_driver.driver)
		return -ENODEV;
	provider = dev_get_platdata(&pdev->dev);
	ctx = platform_get_drvdata(pdev);
	if (!ctx || !provider || !provider->trial || ctx->trial != provider->trial ||
	    provider->switching || (!ctx->revoked && ctx->adapter != provider->expected))
		return -ENODEV;
	return bk_route_run(ctx, BK_PC_OBSERVE, BK_BUS_PLATFORM, 0, out);
}

static void bk_route_read(struct kunit *test, struct platform_device *pdev, int address)
{
	struct bk_pc_test *bus = test->priv;
	struct bk_pc_trial *t = &bus->trial;
	unsigned int before = t->observations;
	s32 out = -1;

	bk_pc_check_bound(test, pdev, address);
	KUNIT_EXPECT_EQ(test, t->status, 0);
	KUNIT_EXPECT_EQ(test, t->address, address);
	KUNIT_EXPECT_EQ(test, bk_route_observe(pdev, &out), 0);
	KUNIT_EXPECT_EQ(test, out, address);
	KUNIT_EXPECT_EQ(test, t->observations, before + 1);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);
}

static void bk_route_stale(struct kunit *test, struct platform_device *pdev)
{
	struct bk_pc_test *bus = test->priv;
	unsigned int before = bus->trial.observations;
	s32 out = 1234;

	KUNIT_EXPECT_EQ(test, bk_route_observe(pdev, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, 1234);
	KUNIT_EXPECT_EQ(test, bus->trial.observations, before);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);
}

static void bk_route_closed(struct kunit *test, unsigned int gets, unsigned int created,
			    unsigned int commits, unsigned int order)
{
	struct bk_pc_test *bus = test->priv;
	struct bk_pc_trial *t = &bus->trial;

	KUNIT_EXPECT_NULL(test, t->live);
	KUNIT_EXPECT_EQ(test, t->gets, gets);
	KUNIT_EXPECT_EQ(test, t->creates, created);
	KUNIT_EXPECT_EQ(test, t->commits, commits);
	KUNIT_EXPECT_EQ(test, t->unregisters, created);
	KUNIT_EXPECT_EQ(test, t->puts, gets);
	KUNIT_EXPECT_EQ(test, t->order, order);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);
}

static void bk_route_unbind_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	struct platform_device *other = bk_pc_default(test, bus->adapter.nr);
	struct platform_device *pdev = bk_route_add(test, false, false);

	bk_pc_check_bound(test, other, 0x54);
	bk_route_read(test, pdev, 0x31);
	bk_pc_check_bus(test, 2);
	device_release_driver(&pdev->dev);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(pdev));
	bk_route_stale(test, pdev);
	bk_route_closed(test, 1, 1, 1, 12);
	bk_pc_check_bound(test, other, 0x54);
	bk_pc_check_bus(test, 1);
	kunit_release_action(test, bk_pc_del_pdev, other);
	bk_pc_check_bus(test, 0);
}

static void bk_route_shutdown_test(struct kunit *test)
{
	struct platform_device *pdev = bk_route_add(test, true, false);

	bk_route_read(test, pdev, 0x54);
	device_lock(&pdev->dev);
	if (pdev->dev.driver == &bk_pc_driver.driver && platform_get_drvdata(pdev))
		bk_pc_driver.shutdown(pdev);
	device_unlock(&pdev->dev);
	bk_route_closed(test, 1, 1, 1, 12);
	bk_route_stale(test, pdev);
	device_release_driver(&pdev->dev);
	bk_route_closed(test, 1, 1, 1, 12);
	bk_pc_check_bus(test, 0);
}

static void bk_route_rollback_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	struct bk_pc_trial *t = &bus->trial;
	struct platform_device *pdev;

	t->reject = true;
	pdev = bk_route_add(test, false, true);
	KUNIT_EXPECT_EQ(test, t->status, -ECANCELED);
	KUNIT_EXPECT_EQ(test, t->injections, 1U);
	KUNIT_EXPECT_EQ(test, t->address, 0x31);
	KUNIT_EXPECT_NULL(test, pdev->dev.driver);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(pdev));
	bk_route_stale(test, pdev);
	bk_route_closed(test, 1, 1, 0, 12);
	bk_pc_check_bus(test, 0);

	device_lock(&pdev->dev);
	t->reject = false;
	device_unlock(&pdev->dev);
	KUNIT_ASSERT_EQ(test, device_attach(&pdev->dev), 1);
	bk_route_read(test, pdev, 0x31);
	bk_pc_check_bus(test, 1);
	kunit_release_action(test, bk_pc_del_pdev, pdev);
	KUNIT_EXPECT_EQ(test, t->injections, 1U);
	bk_route_closed(test, 2, 2, 1, 1212);
	bk_pc_check_bus(test, 0);
}

static void bk_route_collision_test(struct kunit *test)
{
	struct bk_pc_test *bus = test->priv;
	struct platform_device *other = bk_pc_default(test, bus->adapter.nr);
	struct platform_device *pdev;

	bk_pc_check_bound(test, other, 0x54);
	pdev = bk_route_add(test, true, false);
	KUNIT_EXPECT_EQ(test, bus->trial.status, -EBUSY);
	KUNIT_EXPECT_EQ(test, bus->trial.injections, 0U);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(pdev));
	bk_route_closed(test, 1, 0, 0, 2);
	bk_pc_check_bound(test, other, 0x54);
	bk_pc_check_bus(test, 1);
}
