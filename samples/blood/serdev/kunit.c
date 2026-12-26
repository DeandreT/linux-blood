// SPDX-License-Identifier: GPL-2.0-only
/* Included in the fixture TU so no callback, test hook or driver is exported. */

static void sd_rx_work(struct work_struct *work)
{
	struct sd_port *port = container_of(work, struct sd_port, rx_work);
	const u8 byte = 0x32;

	port->received = sd_deliver(port, &byte, 1);
}

static void sd_detach_work(struct work_struct *work)
{
	struct sd_port *port = container_of(work, struct sd_port, detach_work);

	device_release_driver(&port->ctrl->serdev->dev);
}

static void sd_remove_controller(void *data)
{
	struct serdev_controller *ctrl = data;
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);

	complete_all(&port->resume);
	cancel_work_sync(&port->rx_work);
	cancel_work_sync(&port->detach_work);
	/* The core removes the enumerated child before deleting the controller. */
	serdev_controller_remove(ctrl);
}

KUNIT_DEFINE_ACTION_WRAPPER(sd_put_controller, serdev_controller_put, struct serdev_controller *)
KUNIT_DEFINE_ACTION_WRAPPER(sd_unregister_root, root_device_unregister, struct device *)
KUNIT_DEFINE_ACTION_WRAPPER(sd_del_node, kobject_del, struct kobject *)

static struct sd_port *sd_test_port(struct kunit *test, bool filter, enum sd_fault fault)
{
	/* Open, baud, parity, flow, requested write lengths, wait, discard, close. */
	static const char * const expected[] = {
		[SD_OK] = "OBPF321WD",
		[SD_OPEN_FAIL] = "O",
		[SD_RATE_MISMATCH] = "OBC",
		[SD_PARITY_FAIL] = "OBPC",
		[SD_WRITE_FAIL] = "OBPF32C",
		[SD_STALL] = "OBPF32C",
		[SD_PARTIAL] = "OBPF32C",
	};
	struct serdev_controller *ctrl;
	struct serdev_device *sdev;
	struct device *host;
	struct sd_port *port;
	bool bound;

	host = root_device_register("bk-private-serial-host");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, host);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, sd_unregister_root, host), 0);
	/* Supply local of_node symlink targets without joining the live OF tree. */
	KUNIT_ASSERT_EQ(test, kobject_add(&sd_parent.kobj, &host->kobj, "firmware"), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, sd_del_node, &sd_parent.kobj), 0);
	KUNIT_ASSERT_EQ(test, kobject_add(&sd_child.kobj, &sd_parent.kobj, "endpoint"), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, sd_del_node, &sd_child.kobj), 0);
	ctrl = serdev_controller_alloc(host, host, sizeof(*port));
	KUNIT_ASSERT_NOT_NULL(test, ctrl);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, sd_put_controller, ctrl), 0);

	/* Host has no ACPI companion. Only our private OF child is enumerated. */
	device_set_node(&ctrl->dev, of_fwnode_handle(&sd_parent));
	ctrl->ops = &sd_controller_ops;
	port = serdev_controller_get_drvdata(ctrl);
	port->ctrl = ctrl;
	port->filter = filter;
	port->fault = fault;
	port->chunk = 1;
	mutex_init(&port->gate);
	init_completion(&port->probed);
	init_completion(&port->admitted);
	init_completion(&port->resume);
	init_completion(&port->draining);
	init_completion(&port->closed);
	INIT_WORK(&port->rx_work, sd_rx_work);
	INIT_WORK(&port->detach_work, sd_detach_work);
	KUNIT_ASSERT_EQ(test, serdev_controller_add(ctrl), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, sd_remove_controller, ctrl), 0);
	sdev = ctrl->serdev;
	KUNIT_ASSERT_NOT_NULL(test, sdev);
	KUNIT_ASSERT_PTR_EQ(test, sdev->ctrl, ctrl);
	KUNIT_ASSERT_PTR_EQ(test, sdev->dev.parent, &ctrl->dev);
	KUNIT_ASSERT_PTR_EQ(test, sdev->dev.of_node, &sd_child);

	/* Registration forces async probe. Synchronize with core commit/unwind. */
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&port->probed, SD_DEADLINE), 0UL);
	device_lock(&sdev->dev);
	bound = device_is_bound(&sdev->dev) && sdev->dev.driver == &sd_driver.driver;
	device_unlock(&sdev->dev);
	KUNIT_EXPECT_STREQ(test, port->trace, expected[fault]);
	KUNIT_ASSERT_EQ(test, bound, fault == SD_OK);
	KUNIT_ASSERT_EQ(test, port->opens, 1U);
	if (fault == SD_OK) {
		KUNIT_ASSERT_EQ(test, port->probe_status, 0);
		KUNIT_ASSERT_TRUE(test, port->live);
		KUNIT_ASSERT_PTR_EQ(test, serdev_device_get_drvdata(sdev), port);
	} else {
		KUNIT_EXPECT_NULL(test, sdev->ops);
		KUNIT_EXPECT_NULL(test, serdev_device_get_drvdata(sdev));
		KUNIT_EXPECT_FALSE(test, port->opened);
		KUNIT_EXPECT_FALSE(test, port->live);
		KUNIT_EXPECT_EQ(test, port->closes, fault == SD_OPEN_FAIL ? 0U : 1U);
		KUNIT_EXPECT_EQ(test, port->waits, 0U);
		KUNIT_EXPECT_EQ(test, port->flushes, 0U);
		KUNIT_EXPECT_EQ(test, sd_deliver(port, (const u8 *)"x", 1), (size_t)0);
	}
	return port;
}

static void sd_echo_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, false, SD_OK);
	const u8 input[] = "0123456789";

	KUNIT_EXPECT_EQ(test, port->baud, 115200U);
	KUNIT_EXPECT_EQ(test, port->parity, SERDEV_PARITY_EVEN);
	KUNIT_EXPECT_FALSE(test, port->flow);
	KUNIT_EXPECT_EQ(test, port->writes, 3U);
	KUNIT_EXPECT_EQ(test, port->used, (size_t)3);
	KUNIT_EXPECT_MEMEQ(test, port->tx, "E01", 3);
	KUNIT_EXPECT_EQ(test, port->waits, 1U);
	KUNIT_EXPECT_EQ(test, port->wait_timeout, (long)BK_SD_TIMEOUT);
	KUNIT_EXPECT_EQ(test, port->flushes, 1U);

	KUNIT_EXPECT_EQ(test, sd_deliver(port, input, 0), (size_t)0);
	KUNIT_EXPECT_EQ(test, sd_deliver(port, input, 10), (size_t)1);
	port->chunk = 16;
	KUNIT_EXPECT_EQ(test, sd_deliver(port, input + 1, 9), (size_t)8);
	KUNIT_EXPECT_MEMEQ(test, port->tx + 3, input, 9);
	port->fault = SD_WRITE_FAIL;
	KUNIT_EXPECT_EQ(test, sd_deliver(port, input, 1), (size_t)0);
	KUNIT_EXPECT_EQ(test, port->rx_status, -EIO);
	KUNIT_EXPECT_EQ(test, port->used, (size_t)12);
}

static void sd_filter_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, true, SD_OK);
	const u8 input[] = { 0x33, 0xa5, 0x78, 0x9a };
	struct serdev_device *sdev = port->ctrl->serdev;

	KUNIT_EXPECT_EQ(test, port->baud, 57600U);
	KUNIT_EXPECT_EQ(test, port->parity, SERDEV_PARITY_ODD);
	KUNIT_EXPECT_TRUE(test, port->flow);
	KUNIT_EXPECT_MEMEQ(test, port->tx, "F02", 3);
	port->chunk = 8;
	KUNIT_EXPECT_EQ(test, sd_deliver(port, input, 4), (size_t)1);
	KUNIT_EXPECT_EQ(test, port->used, (size_t)3);
	KUNIT_EXPECT_EQ(test, sd_deliver(port, input + 1, 3), (size_t)2);
	KUNIT_EXPECT_MEMEQ(test, port->tx + 3, input + 1, 2);
	sd_driver.shutdown(sdev);
	KUNIT_EXPECT_EQ(test, sd_deliver(port, input, 4), (size_t)0);
	device_release_driver(&sdev->dev);
	KUNIT_EXPECT_EQ(test, port->closes, 1U);
	KUNIT_EXPECT_NULL(test, sdev->ops);
	KUNIT_EXPECT_NULL(test, serdev_device_get_drvdata(sdev));
}

static void sd_open_failure_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, false, SD_OPEN_FAIL);

	KUNIT_EXPECT_EQ(test, port->probe_status, -EACCES);
	KUNIT_EXPECT_EQ(test, port->baud, 0U);
}

static void sd_rate_failure_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, true, SD_RATE_MISMATCH);

	KUNIT_EXPECT_EQ(test, port->probe_status, -ERANGE);
	KUNIT_EXPECT_EQ(test, port->writes, 0U);
}

static void sd_parity_failure_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, false, SD_PARITY_FAIL);

	KUNIT_EXPECT_EQ(test, port->probe_status, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, port->writes, 0U);
}

static void sd_write_failure_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, false, SD_WRITE_FAIL);

	KUNIT_EXPECT_EQ(test, port->probe_status, -EIO);
	KUNIT_EXPECT_EQ(test, port->writes, 2U);
	KUNIT_EXPECT_EQ(test, port->used, (size_t)1);
}

static void sd_timeout_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, false, SD_STALL);

	KUNIT_EXPECT_EQ(test, port->probe_status, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, port->used, (size_t)1);
	KUNIT_EXPECT_EQ(test, port->waits, 0U);
}

static void sd_partial_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, true, SD_PARTIAL);

	/* The core returns the positive partial count when its wait expires. */
	KUNIT_EXPECT_EQ(test, port->probe_status, -EIO);
	KUNIT_EXPECT_EQ(test, port->used, (size_t)2);
	KUNIT_EXPECT_MEMEQ(test, port->tx, "F0", 2);
}

static void sd_denied_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, false, SD_OK);
	const u8 byte = 0x7a;
	struct bk_sd_call io = { .sdev = port->ctrl->serdev, .rx = &byte, .len = 1 };
	struct bk_call call = {
		.bus = BK_SD_BUS, .entry = BK_SD_ENTRY, .channel = BK_SD_RX, .pc = 1,
	};
	struct bk_request req = { .op = 0xf8, .role = BK_SD_ROLE, .resume = 2, .arg = 2 };

	guard(mutex)(&port->gate);
	KUNIT_EXPECT_EQ(test, bk_sd_dispatch(&io, &call, &req), -EPROTO);
	req.arg = 1;
	req.role = 0;
	KUNIT_EXPECT_EQ(test, bk_sd_dispatch(&io, &call, &req), -EPROTO);
	req.role = BK_SD_ROLE;
	call.bus = BK_BUS_I2C;
	KUNIT_EXPECT_EQ(test, bk_sd_dispatch(&io, &call, &req), -EPROTO);
	call.bus = BK_SD_BUS;
	call.channel = BK_SD_SETUP;
	KUNIT_EXPECT_EQ(test, bk_sd_dispatch(&io, &call, &req), -EPROTO);
	KUNIT_EXPECT_EQ(test, port->writes, 3U);
}

static void sd_drain_test(struct kunit *test)
{
	struct sd_port *port = sd_test_port(test, false, SD_OK);
	struct serdev_device *sdev = port->ctrl->serdev;
	const u8 input = 0x79;

	port->pause_delivery = true;
	KUNIT_ASSERT_TRUE(test, queue_work(system_dfl_wq, &port->rx_work));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&port->admitted, SD_DEADLINE), 0UL);
	KUNIT_ASSERT_TRUE(test, queue_work(system_long_wq, &port->detach_work));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&port->draining, SD_DEADLINE), 0UL);
	KUNIT_EXPECT_FALSE(test, completion_done(&port->closed));
	complete(&port->resume);
	flush_work(&port->rx_work);
	flush_work(&port->detach_work);
	KUNIT_EXPECT_EQ(test, port->received, (size_t)1);
	KUNIT_EXPECT_STREQ(test, port->trace, "OBPF321WD1C");
	KUNIT_EXPECT_EQ(test, port->closes, 1U);
	KUNIT_EXPECT_NULL(test, sdev->ops);
	KUNIT_EXPECT_NULL(test, serdev_device_get_drvdata(sdev));
	KUNIT_EXPECT_EQ(test, sd_deliver(port, &input, 1), (size_t)0);
	KUNIT_EXPECT_EQ(test, port->used, (size_t)4);
	port->pause_delivery = false;
	KUNIT_ASSERT_EQ(test, device_attach(&sdev->dev), 1);
	KUNIT_EXPECT_EQ(test, port->opens, 2U);
	KUNIT_EXPECT_EQ(test, sd_deliver(port, &input, 1), (size_t)1);
	kunit_release_action(test, sd_remove_controller, port->ctrl);
	KUNIT_EXPECT_NULL(test, port->ctrl->serdev);
	KUNIT_EXPECT_EQ(test, port->closes, 2U);
}

static int sd_suite_init(struct kunit_suite *suite)
{
	if (!sd_parent.fwnode.ops) {
		of_node_init(&sd_parent);
		of_node_init(&sd_child);
		of_node_set_flag(&sd_parent, OF_DETACHED);
		of_node_set_flag(&sd_child, OF_DETACHED);
	}
	return serdev_device_driver_register(&sd_driver);
}

static void sd_suite_exit(struct kunit_suite *suite)
{
	serdev_device_driver_unregister(&sd_driver);
}

static struct kunit_case sd_cases[] = {
	KUNIT_CASE(sd_echo_test),
	KUNIT_CASE(sd_filter_test),
	KUNIT_CASE(sd_open_failure_test),
	KUNIT_CASE(sd_rate_failure_test),
	KUNIT_CASE(sd_parity_failure_test),
	KUNIT_CASE(sd_write_failure_test),
	KUNIT_CASE(sd_timeout_test),
	KUNIT_CASE(sd_partial_test),
	KUNIT_CASE(sd_denied_test),
	KUNIT_CASE(sd_drain_test),
	{}
};

static struct kunit_suite sd_suite = {
	.name = "blood-serdev",
	.suite_init = sd_suite_init,
	.suite_exit = sd_suite_exit,
	.test_cases = sd_cases,
};
kunit_test_suite(sd_suite);
