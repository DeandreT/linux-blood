// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/firmware.h>
#include <linux/module.h>
#include <linux/platform_device.h>

extern u64 bk_inventory_step_v1(u64 event, u64 reply);
extern u64 bk_identity_step_v1(u64 event, u64 reply);
BK_DEFINE_FW_RUNNER(inventory, bk_inventory_step_v1)
BK_DEFINE_FW_RUNNER(identity, bk_identity_step_v1)

static const struct bk_fw_plan properties = {
	1, 5, { { BK_FW_ENABLED }, { BK_FW_MODEL }, { BK_FW_RATE },
		{ BK_FW_COUNT }, { BK_FW_LEVEL, 2 } },
};
static const struct bk_fw_plan links = {
	2, 3, { { BK_FW_CHILD }, { BK_FW_LINK, 0 }, { BK_FW_LINK, 1 } },
};
static const struct bk_fw_plan normal = {
	3, 2, { { BK_FW_NORMAL }, { BK_FW_BYTE, 0 } },
};
static const struct bk_fw_plan quiet = {
	4, 2, { { BK_FW_QUIET }, { BK_FW_BYTE, 7 } },
};
static const struct bk_fw_plan exact = {
	5, 2, { { BK_FW_INTO, 8 }, { BK_FW_BYTE, 7 } },
};
static const struct bk_fw_plan short_buf = {
	6, 2, { { BK_FW_INTO, 7 }, { BK_FW_BYTE, 7 } },
};
static const struct bk_fw_plan publish = {
	7, 4, { { BK_FW_MODEL }, { BK_FW_INTO, 16 }, { BK_FW_BYTE, 3 }, { BK_FW_SOC } },
};

static const struct soc_device_attribute match[] = {
	{ .machine = "Blood KUnit guest", .family = "Blood synthetic",
	  .revision = "2", .soc_id = "bk-99-test" },
	{}
};

static const u32 levels[] = { 12, 48, 96 };
static const u16 wrong_width[] = { 250, 0 };
static const struct property_entry port_props[] = {
	PROPERTY_ENTRY_U32("id", 9),
	PROPERTY_ENTRY_U32("#link-cells", 2),
	{}
};

struct fixture {
	struct platform_driver driver;
	struct platform_device *pdev;
	struct software_node root;
	struct software_node port;
	struct software_node_ref_args ref;
	struct property_entry props[6];
	struct bk_fw service;
	u16 grants;
	int status;
	bool root_added;
	bool port_added;
	bool added;
	bool attached;
	bool registered;
	bool publish;
	bool abort_probe;
	bool saw_soc;
};

static void close_service(void *data)
{
	bk_fw_close(data);
}

static int fw_probe(struct platform_device *pdev)
{
	struct platform_driver *drv = to_platform_driver(pdev->dev.driver);
	struct fixture *f = container_of(drv, struct fixture, driver);
	struct device *dev = &pdev->dev;
	s32 value;
	int ret;

	if (pdev != f->pdev || pdev->num_resources || device_has_driver_override(dev) ||
	    dev_fwnode(dev) != software_node_fwnode(&f->root))
		return -ENODEV;
	ret = bk_fw_bind(&f->service, dev, &f->root, f->grants);
	if (!ret)
		ret = devm_add_action_or_reset(dev, close_service, &f->service);
	if (!ret && f->publish) {
		ret = identity(&f->service, dev, &publish, &value);
		f->saw_soc = !ret && f->service.soc &&
			     soc_device_match(match) == &match[0];
	}
	if (!ret && f->abort_probe)
		ret = -ENODEV;
	f->status = ret;
	return ret;
}

static void fw_cleanup(void *data)
{
	struct fixture *f = data;

	if (f->registered)
		platform_driver_unregister(&f->driver);
	if (f->attached)
		device_remove_software_node(&f->pdev->dev);
	if (f->added)
		platform_device_unregister(f->pdev);
	else if (f->pdev)
		platform_device_put(f->pdev);
	if (f->port_added)
		software_node_unregister(&f->port);
	if (f->root_added)
		software_node_unregister(&f->root);
}

static int fw_init(struct kunit *test)
{
	struct fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	if (!f)
		return -ENOMEM;
	test->priv = f;
	f->status = -EINPROGRESS;
	f->grants = GENMASK(10, 0);
	f->root.name = "bk-fw-kunit";
	f->root.properties = f->props;
	f->port.name = "port";
	f->port.parent = &f->root;
	f->port.properties = port_props;
	f->ref = SOFTWARE_NODE_REFERENCE(&f->port, 3, 57);
	f->props[0] = PROPERTY_ENTRY_BOOL("enabled");
	f->props[1] = PROPERTY_ENTRY_STRING("model", "lab-v2");
	f->props[2] = PROPERTY_ENTRY_U32("rate", 250);
	f->props[3] = PROPERTY_ENTRY_U32_ARRAY("levels", levels);
	f->props[4] = PROPERTY_ENTRY_REF("link", &f->ref);
	return kunit_add_action_or_reset(test, fw_cleanup, f);
}

/* Attach after device_add so the private reference cannot defer probe as a supplier. */
static int start(struct fixture *f)
{
	struct device *dev;
	int ret;

	ret = software_node_register(&f->root);
	if (ret)
		return ret;
	f->root_added = true;
	ret = software_node_register(&f->port);
	if (ret)
		return ret;
	f->port_added = true;
	f->pdev = platform_device_alloc("bk-fw-kunit", PLATFORM_DEVID_NONE);
	if (!f->pdev)
		return -ENOMEM;
	dev = &f->pdev->dev;
	ret = platform_device_add(f->pdev);
	if (ret)
		return ret;
	f->added = true;
	if (dev->driver || dev_fwnode(dev) || device_has_driver_override(dev))
		return -EBUSY;
	ret = device_add_software_node(dev, &f->root);
	if (ret)
		return ret;
	f->attached = true;
	f->driver.driver.name = "bk-fw-kunit";
	f->driver.driver.probe_type = PROBE_FORCE_SYNCHRONOUS;
	f->driver.driver.suppress_bind_attrs = true;
	f->driver.probe = fw_probe;
	ret = platform_driver_register(&f->driver);
	if (ret)
		return ret;
	f->registered = true;
	if (!f->status && dev->driver != &f->driver.driver)
		return -ENXIO;
	return f->status;
}

static void fw_properties(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct device *dev;
	s32 value = -1;

	KUNIT_ASSERT_EQ(test, start(f), 0);
	dev = &f->pdev->dev;
	KUNIT_EXPECT_PTR_EQ(test, f->service.root, dev_fwnode(dev));
	KUNIT_ASSERT_EQ(test, inventory(&f->service, dev, &properties, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 96);
	KUNIT_ASSERT_EQ(test, inventory(&f->service, dev, &links, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 57);
	platform_driver_unregister(&f->driver);
	f->registered = false;
	KUNIT_EXPECT_NULL(test, f->service.root);
	KUNIT_EXPECT_NULL(test, f->service.dev);
	KUNIT_EXPECT_EQ(test, inventory(&f->service, dev, &links, &value), -ENODEV);
	KUNIT_EXPECT_EQ(test, value, 57);
}

static void fw_bad_schema(struct kunit *test)
{
	struct fixture *f = test->priv;
	s32 value = -1;

	/* Two u16 cells have the same byte count as one u32. */
	f->props[2] = PROPERTY_ENTRY_U16_ARRAY("rate", wrong_width);
	f->ref.nargs = 1;
	KUNIT_ASSERT_EQ(test, start(f), 0);
	KUNIT_EXPECT_EQ(test, inventory(&f->service, &f->pdev->dev, &properties, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, inventory(&f->service, &f->pdev->dev, &links, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, value, -1);
}

static void fw_missing(struct kunit *test)
{
	struct fixture *f = test->priv;
	s32 value = -1;

	f->props[1] = PROPERTY_ENTRY_STRING("other", "lab-v2");
	f->ref.args[1] = 1ULL << 40;
	KUNIT_ASSERT_EQ(test, start(f), 0);
	KUNIT_EXPECT_EQ(test, inventory(&f->service, &f->pdev->dev, &properties, &value), -ENOENT);
	KUNIT_EXPECT_EQ(test, inventory(&f->service, &f->pdev->dev, &links, &value), -ERANGE);
	KUNIT_EXPECT_EQ(test, value, -1);
}

static void fw_count(struct kunit *test)
{
	struct fixture *f = test->priv;
	s32 value = -1;

	f->props[3] = PROPERTY_ENTRY_U32_ARRAY_LEN("levels", levels, 2);
	KUNIT_ASSERT_EQ(test, start(f), 0);
	KUNIT_EXPECT_EQ(test, inventory(&f->service, &f->pdev->dev, &properties, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, value, -1);
}

static void fw_images(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct device *dev;
	s32 value = -1;

	KUNIT_ASSERT_EQ(test, start(f), 0);
	dev = &f->pdev->dev;
	KUNIT_EXPECT_EQ(test, bk_fw_preflight("blood-kunit-absent.bin", 16), -ENOENT);
	KUNIT_EXPECT_EQ(test, identity(&f->service, dev, &short_buf, &value), -EFBIG);
	KUNIT_EXPECT_EQ(test, value, -1);
	KUNIT_ASSERT_EQ(test, inventory(&f->service, dev, &normal, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0x42);
	KUNIT_ASSERT_EQ(test, identity(&f->service, dev, &quiet, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0xa5);
	value = -1;
	KUNIT_ASSERT_EQ(test, identity(&f->service, dev, &exact, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0xa5);
}

static void fw_denied(struct kunit *test)
{
	struct fixture *f = test->priv;
	struct bk_fw_plan wrong = exact;
	struct device *dev;
	s32 value = -1;

	f->grants &= ~BK_FW_RIGHT(BK_FW_BYTE);
	KUNIT_ASSERT_EQ(test, start(f), 0);
	dev = &f->pdev->dev;
	wrong.edges[0].arg = 7;
	KUNIT_EXPECT_EQ(test, identity(&f->service, dev, &wrong, &value), -EPROTO);
	KUNIT_EXPECT_EQ(test, identity(&f->service, dev, &exact, &value), -EACCES);
	KUNIT_EXPECT_EQ(test, inventory(&f->service, dev, &normal, &value), -EACCES);
	KUNIT_EXPECT_EQ(test, inventory(&f->service, dev->parent, &properties, &value), -EACCES);
	KUNIT_EXPECT_EQ(test, value, -1);
}

static void fw_soc(struct kunit *test)
{
	struct fixture *f = test->priv;
	s32 value = -1;

	f->publish = true;
	f->grants |= BK_FW_RIGHT(BK_FW_SOC);
	KUNIT_ASSERT_EQ(test, start(f), 0);
	KUNIT_EXPECT_TRUE(test, f->saw_soc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f->service.soc);
	KUNIT_EXPECT_TRUE(test, device_is_registered(soc_device_to_device(f->service.soc)));
	KUNIT_EXPECT_PTR_EQ(test, soc_device_match(match), &match[0]);
	KUNIT_EXPECT_EQ(test, bk_fw_soc_ready(), -EBUSY);
	KUNIT_EXPECT_EQ(test, identity(&f->service, &f->pdev->dev, &publish, &value), -EALREADY);
	KUNIT_EXPECT_EQ(test, value, -1);
	platform_driver_unregister(&f->driver);
	f->registered = false;
	KUNIT_EXPECT_NULL(test, f->service.soc);
	KUNIT_EXPECT_NULL(test, soc_device_match(match));
	KUNIT_EXPECT_EQ(test, bk_fw_soc_ready(), 0);
}

static void fw_soc_denied(struct kunit *test)
{
	struct fixture *f = test->priv;

	f->publish = true;
	KUNIT_ASSERT_EQ(test, start(f), -EACCES);
	KUNIT_EXPECT_EQ(test, f->status, -EACCES);
	KUNIT_EXPECT_EQ(test, f->service.soc_denials, 1U);
	KUNIT_EXPECT_EQ(test, f->service.soc_injections, 0U);
	KUNIT_EXPECT_FALSE(test, f->service.live);
	KUNIT_EXPECT_NULL(test, f->service.dev);
	KUNIT_EXPECT_NULL(test, f->service.root);
	KUNIT_EXPECT_NULL(test, f->service.soc);
	KUNIT_EXPECT_EQ(test, bk_fw_soc_ready(), 0);
}

static void fw_soc_error(struct kunit *test)
{
	struct fixture *f = test->priv;

	f->publish = true;
	f->service.fail_soc = true;
	f->grants |= BK_FW_RIGHT(BK_FW_SOC);
	KUNIT_ASSERT_EQ(test, start(f), -ENOMEM);
	KUNIT_EXPECT_EQ(test, f->status, -ENOMEM);
	KUNIT_EXPECT_EQ(test, f->service.soc_injections, 1U);
	KUNIT_EXPECT_EQ(test, f->service.soc_denials, 0U);
	KUNIT_EXPECT_FALSE(test, f->service.live);
	KUNIT_EXPECT_NULL(test, f->service.dev);
	KUNIT_EXPECT_NULL(test, f->service.root);
	KUNIT_EXPECT_NULL(test, f->service.soc);
	KUNIT_EXPECT_EQ(test, bk_fw_soc_ready(), 0);
}

static void fw_soc_rollback(struct kunit *test)
{
	struct fixture *f = test->priv;

	f->publish = true;
	f->abort_probe = true;
	f->grants |= BK_FW_RIGHT(BK_FW_SOC);
	KUNIT_ASSERT_EQ(test, bk_fw_soc_ready(), 0);
	KUNIT_ASSERT_EQ(test, start(f), -ENODEV);
	KUNIT_EXPECT_EQ(test, f->status, -ENODEV);
	KUNIT_EXPECT_TRUE(test, f->saw_soc);
	KUNIT_EXPECT_FALSE(test, f->service.live);
	KUNIT_EXPECT_NULL(test, f->service.soc);
	KUNIT_EXPECT_NULL(test, soc_device_match(match));
	KUNIT_EXPECT_EQ(test, bk_fw_soc_ready(), 0);
}

static struct kunit_case fw_cases[] = {
	KUNIT_CASE(fw_properties),
	KUNIT_CASE(fw_bad_schema),
	KUNIT_CASE(fw_missing),
	KUNIT_CASE(fw_count),
	KUNIT_CASE(fw_images),
	KUNIT_CASE(fw_denied),
	KUNIT_CASE(fw_soc),
	KUNIT_CASE(fw_soc_denied),
	KUNIT_CASE(fw_soc_error),
	KUNIT_CASE(fw_soc_rollback),
	{}
};

static struct kunit_suite fw_suite = {
	.name = "blood-firmware",
	.init = fw_init,
	.test_cases = fw_cases,
};
kunit_test_suite(fw_suite);
MODULE_LICENSE("GPL");
