// SPDX-License-Identifier: GPL-2.0-only
/* Use the sample's linked policy and the registered auxiliary drivers. */
#include <kunit/test.h>
#include <linux/auxiliary_bus.h>
#include <linux/property.h>

static void bk_cleanup_set(void *data)
{
	bk_devices_put(data);
}

static struct bk_devices *bk_test_set(struct kunit *test, u8 channel)
{
	struct bk_devices *set = bk_devices_alloc(channel);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, set);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_cleanup_set, set), 0);
	return set;
}

KUNIT_DEFINE_ACTION_WRAPPER(bk_put_device, put_device, struct device *)

static struct device *bk_hold(struct kunit *test, struct bk_devices *set,
			      enum bk_device_slot slot)
{
	struct device *dev = bk_devices_get(set, slot);

	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_put_device, dev), 0);
	return dev;
}

static void bk_devices_match_test(struct kunit *test)
{
	struct bk_devices *set = bk_test_set(test, 1);
	struct device *parent, *source, *monitor;
	u32 instance, value;
	s32 result;

	KUNIT_ASSERT_EQ(test, bk_run_devices(set, BK_ENTRY_PROBE, &result), 0);
	parent = bk_hold(test, set, BK_DEVICE_PARENT);
	source = bk_hold(test, set, BK_DEVICE_SOURCE);
	monitor = bk_hold(test, set, BK_DEVICE_MONITOR);
	KUNIT_EXPECT_STREQ(test, parent->bus->name, "faux");
	KUNIT_EXPECT_PTR_EQ(test, source->parent, parent);
	KUNIT_EXPECT_PTR_EQ(test, monitor->parent, parent);
	KUNIT_ASSERT_TRUE(test, dev_is_auxiliary(source));
	KUNIT_ASSERT_TRUE(test, dev_is_auxiliary(monitor));
	KUNIT_ASSERT_NOT_NULL(test, source->driver);
	KUNIT_ASSERT_NOT_NULL(test, monitor->driver);
	KUNIT_EXPECT_STREQ(test, source->driver->name, "blood_devices.source");
	KUNIT_EXPECT_STREQ(test, monitor->driver->name, "blood_devices.monitor");
	KUNIT_EXPECT_PTR_NE(test, source->driver, monitor->driver);
	KUNIT_ASSERT_EQ(test, device_property_read_u32(source, "blood,instance", &instance), 0);
	KUNIT_EXPECT_EQ(test, instance, to_auxiliary_dev(monitor)->id);
	KUNIT_ASSERT_EQ(test, device_property_read_u32(monitor, "blood,value", &value), 0);
	KUNIT_EXPECT_EQ(test, value, 33U);
	KUNIT_ASSERT_EQ(test, bk_run_devices(set, BK_ENTRY_DEVICES_READ, &result), 0);
	KUNIT_EXPECT_EQ(test, result, 50);
}

static void bk_devices_isolation_test(struct kunit *test)
{
	struct bk_devices *single = bk_test_set(test, 0);
	struct bk_devices *pair = bk_test_set(test, 1);
	struct device *a, *b;
	s32 result;

	KUNIT_ASSERT_EQ(test, bk_run_devices(single, BK_ENTRY_PROBE, &result), 0);
	KUNIT_ASSERT_EQ(test, bk_run_devices(pair, BK_ENTRY_PROBE, &result), 0);
	a = bk_hold(test, single, BK_DEVICE_SOURCE);
	b = bk_hold(test, pair, BK_DEVICE_SOURCE);
	KUNIT_EXPECT_PTR_NE(test, a->parent, b->parent);
	KUNIT_EXPECT_NE(test, to_auxiliary_dev(a)->id, to_auxiliary_dev(b)->id);
	KUNIT_EXPECT_EQ(test, bk_run_devices(single, BK_ENTRY_PROBE, &result), -EALREADY);
	KUNIT_EXPECT_EQ(test, bk_run_devices(single, BK_ENTRY_DEVICES_DETACH, &result), -ENODEV);
	bk_devices_close(pair);
	KUNIT_ASSERT_EQ(test, bk_run_devices(single, BK_ENTRY_DEVICES_READ, &result), 0);
	KUNIT_EXPECT_EQ(test, result, 17);
}

static void bk_devices_rollback_test(struct kunit *test)
{
	struct bk_devices *set = bk_test_set(test, 1);
	struct bk_devices_stats stats;
	s32 result = -1;

	/* Second device_add succeeds; its real monitor probe rejects the value. */
	bk_devices_test_bad_property(set);
	KUNIT_EXPECT_EQ(test, bk_run_devices(set, BK_ENTRY_PROBE, &result), -EINVAL);
	KUNIT_EXPECT_EQ(test, result, -1);
	bk_devices_test_stats(set, &stats);
	KUNIT_EXPECT_EQ(test, stats.probes[BK_DEVICE_SOURCE], 1U);
	KUNIT_EXPECT_EQ(test, stats.probes[BK_DEVICE_MONITOR], 1U);
	KUNIT_EXPECT_EQ(test, stats.removed, 21U);
	KUNIT_EXPECT_EQ(test, stats.released[BK_DEVICE_MONITOR], 1U);
	KUNIT_EXPECT_EQ(test, stats.released[BK_DEVICE_SOURCE], 1U);
	KUNIT_EXPECT_EQ(test, bk_run_devices(set, BK_ENTRY_DEVICES_READ, &result), -ENODEV);
}

static void bk_devices_detach_test(struct kunit *test)
{
	struct bk_devices *set = bk_test_set(test, 1);
	struct bk_devices_stats stats;
	struct device *monitor;
	s32 result;

	KUNIT_ASSERT_EQ(test, bk_run_devices(set, BK_ENTRY_PROBE, &result), 0);
	monitor = bk_hold(test, set, BK_DEVICE_MONITOR);
	KUNIT_ASSERT_EQ(test, bk_run_devices(set, BK_ENTRY_DEVICES_DETACH, &result), 0);
	KUNIT_EXPECT_TRUE(test, device_is_registered(monitor));
	KUNIT_EXPECT_NULL(test, monitor->driver);
	KUNIT_EXPECT_NULL(test, dev_get_drvdata(monitor));
	KUNIT_EXPECT_EQ(test, bk_run_devices(set, BK_ENTRY_DEVICES_DETACH, &result), -ENODEV);
	KUNIT_ASSERT_EQ(test, bk_run_devices(set, BK_ENTRY_DEVICES_READ, &result), 0);
	KUNIT_EXPECT_EQ(test, result, 17);
	bk_devices_test_stats(set, &stats);
	KUNIT_EXPECT_EQ(test, stats.removed, 3U);
	bk_devices_close(set);
	bk_devices_test_stats(set, &stats);
	KUNIT_EXPECT_EQ(test, stats.removed, 321U);
}

static void bk_devices_retained_test(struct kunit *test)
{
	struct bk_devices *set = bk_test_set(test, 1);
	struct bk_devices_stats stats;
	struct device *monitor, *source;
	s32 result;

	KUNIT_ASSERT_EQ(test, bk_run_devices(set, BK_ENTRY_PROBE, &result), 0);
	monitor = bk_hold(test, set, BK_DEVICE_MONITOR);
	bk_devices_close(set);
	bk_devices_close(set);
	KUNIT_EXPECT_FALSE(test, device_is_registered(monitor));
	KUNIT_EXPECT_FALSE(test, device_is_registered(monitor->parent));
	KUNIT_EXPECT_NULL(test, monitor->driver);
	KUNIT_EXPECT_NULL(test, dev_get_drvdata(monitor));
	bk_devices_test_stats(set, &stats);
	KUNIT_EXPECT_EQ(test, stats.removed, 321U);
	KUNIT_EXPECT_EQ(test, stats.released[BK_DEVICE_SOURCE], 1U);
	KUNIT_EXPECT_EQ(test, stats.released[BK_DEVICE_MONITOR], 0U);
	kunit_release_action(test, bk_put_device, monitor);
	bk_devices_test_stats(set, &stats);
	KUNIT_EXPECT_EQ(test, stats.released[BK_DEVICE_MONITOR], 1U);
	KUNIT_EXPECT_EQ(test, bk_run_devices(set, BK_ENTRY_PROBE, &result), -ENODEV);

	/* Drop the creator first. Only the retained child now pins its storage. */
	set = bk_test_set(test, 0);
	KUNIT_ASSERT_EQ(test, bk_run_devices(set, BK_ENTRY_PROBE, &result), 0);
	source = bk_hold(test, set, BK_DEVICE_SOURCE);
	kunit_release_action(test, bk_cleanup_set, set);
	KUNIT_EXPECT_FALSE(test, device_is_registered(source));
	KUNIT_EXPECT_FALSE(test, device_is_registered(source->parent));
	KUNIT_EXPECT_NULL(test, dev_get_drvdata(source));
	kunit_release_action(test, bk_put_device, source);
}

static void bk_devices_invalid_test(struct kunit *test)
{
	struct bk_devices *set = bk_test_set(test, 1);
	struct bk_call call = { .bus = BK_BUS_DEVICES, .entry = BK_ENTRY_PROBE };
	struct bk_request req = {
		.op = BK_OP_DEVICES_CREATE, .role = BK_ROLE_DEVICES, .resume = 1, .arg = 3,
	};
	int count, role, create, duplicate, reordered;

	KUNIT_ASSERT_EQ(test, bk_devices_begin(set, BK_ENTRY_PROBE, &call.channel), 0);
	/* No assertions while the transaction owns the mutex. */
	count = bk_devices_dispatch(set, &call, &req);
	req.arg = 2;
	req.role = BK_ROLE_READY;
	role = bk_devices_dispatch(set, &call, &req);
	req.role = BK_ROLE_DEVICES;
	create = bk_devices_dispatch(set, &call, &req);
	bk_resume(&call, &req, create);
	duplicate = bk_devices_dispatch(set, &call, &req);
	req = (struct bk_request) {
		.op = BK_OP_DEVICES_MONITOR, .role = BK_ROLE_DEVICES, .resume = 3,
	};
	reordered = bk_devices_dispatch(set, &call, &req);
	bk_devices_end(set, BK_ENTRY_PROBE, -EPROTO);
	KUNIT_EXPECT_EQ(test, count, -EPROTO);
	KUNIT_EXPECT_EQ(test, role, -EPROTO);
	KUNIT_EXPECT_EQ(test, create, 0);
	KUNIT_EXPECT_EQ(test, duplicate, -EPROTO);
	KUNIT_EXPECT_EQ(test, reordered, -EPROTO);
}

static struct kunit_case bk_device_cases[] = {
	KUNIT_CASE(bk_devices_match_test),
	KUNIT_CASE(bk_devices_isolation_test),
	KUNIT_CASE(bk_devices_rollback_test),
	KUNIT_CASE(bk_devices_detach_test),
	KUNIT_CASE(bk_devices_retained_test),
	KUNIT_CASE(bk_devices_invalid_test),
	{}
};

static struct kunit_suite bk_device_suite = {
	.name = "blood-devices",
	.test_cases = bk_device_cases,
};
kunit_test_suite(bk_device_suite);
