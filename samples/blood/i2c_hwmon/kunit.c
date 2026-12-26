// SPDX-License-Identifier: GPL-2.0-only
/* Included by glue.c to exercise the registered callbacks without exporting them. */
#include <kunit/test.h>
#include <linux/device/class.h>
#include <linux/limits.h>

#define BK_TEST_ADDR	0x49

struct bk_test_bus {
	struct i2c_adapter adapter;
	struct i2c_client *client;
	u32 functions;
	unsigned int transfers;
	u8 temperature;
	int error;
	int completed;
};

static u32 bk_test_functions(struct i2c_adapter *adapter)
{
	struct bk_test_bus *bus = adapter->algo_data;

	return bus->functions;
}

static int bk_test_smbus(struct i2c_adapter *adapter, u16 addr, unsigned short flags,
			 char direction, u8 command, int size, union i2c_smbus_data *data)
{
	struct bk_test_bus *bus = adapter->algo_data;

	bus->transfers++;
	if (addr != BK_TEST_ADDR || flags || direction != I2C_SMBUS_READ)
		return -EINVAL;
	if (bus->error)
		return bus->error;
	if (size == I2C_SMBUS_BYTE_DATA && command == 0) {
		data->byte = bus->temperature;
		return 0;
	}
	if (size == I2C_SMBUS_WORD_DATA && command == 1) {
		data->word = 0xfedc;
		return 0;
	}
	return -EINVAL;
}

static int bk_test_xfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int num)
{
	struct bk_test_bus *bus = adapter->algo_data;

	bus->transfers++;
	if (num != 2 || msgs[0].addr != BK_TEST_ADDR || msgs[1].addr != BK_TEST_ADDR ||
	    msgs[0].flags || msgs[0].len != 1 || msgs[0].buf[0] != 2 ||
	    msgs[1].flags != I2C_M_RD || msgs[1].len != 2)
		return -EINVAL;
	if (bus->error)
		return bus->error;
	if (bus->completed == 2) {
		msgs[1].buf[0] = 0xab;
		msgs[1].buf[1] = 0x12;
	}
	return bus->completed;
}

static const struct i2c_algorithm bk_test_algo = {
	.functionality = bk_test_functions,
	.smbus_xfer = bk_test_smbus,
	.xfer = bk_test_xfer,
};

KUNIT_DEFINE_ACTION_WRAPPER(bk_del_adapter, i2c_del_adapter, struct i2c_adapter *)
KUNIT_DEFINE_ACTION_WRAPPER(bk_del_client, i2c_unregister_device, struct i2c_client *)
KUNIT_DEFINE_ACTION_WRAPPER(bk_put_child, put_device, struct device *)

static int bk_test_init(struct kunit *test)
{
	struct bk_test_bus *bus;
	int ret;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return -ENOMEM;
	test->priv = bus;
	bus->functions = I2C_FUNC_SMBUS_READ_BYTE_DATA | I2C_FUNC_SMBUS_READ_WORD_DATA |
			 I2C_FUNC_I2C;
	bus->completed = 2;
	/* Dynamic bus number, no firmware node, no legacy detection class. */
	strscpy(bus->adapter.name, "blood-i2c-hwmon KUnit");
	bus->adapter.owner = THIS_MODULE;
	bus->adapter.algo = &bk_test_algo;
	bus->adapter.algo_data = bus;
	ret = i2c_add_adapter(&bus->adapter);
	if (ret)
		return ret;
	return kunit_add_action_or_reset(test, bk_del_adapter, &bus->adapter);
}

static void bk_test_client(struct kunit *test)
{
	const struct i2c_board_info info = { I2C_BOARD_INFO("blood_temp", BK_TEST_ADDR) };
	struct bk_test_bus *bus = test->priv;

	bus->client = i2c_new_client_device(&bus->adapter, &info);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, bus->client);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_del_client, bus->client), 0);
}

static struct device *bk_test_hwmon(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct i2c_client *client = bus->client;
	struct device *child;

	KUNIT_ASSERT_PTR_EQ(test, client->dev.driver, &bk_sensor_driver.driver);
	KUNIT_ASSERT_NOT_NULL(test, i2c_get_clientdata(client));
	child = device_find_any_child(&client->dev);
	KUNIT_ASSERT_NOT_NULL(test, child);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_put_child, child), 0);
	KUNIT_ASSERT_NOT_NULL(test, child->class);
	KUNIT_ASSERT_STREQ(test, child->class->name, "hwmon");
	KUNIT_ASSERT_PTR_EQ(test, dev_get_drvdata(child), i2c_get_clientdata(client));
	return child;
}

static int bk_test_read(struct device *hwdev, long *value)
{
	return bk_sensor_chip.ops->read(hwdev, hwmon_temp, hwmon_temp_input, 0, value);
}

static void bk_temperature_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct device *hwdev;
	long value;
	int i;

	bk_test_client(test);
	hwdev = bk_test_hwmon(test);
	KUNIT_ASSERT_EQ(test, bus->transfers, 0U);
	for (i = 0; i < 256; i++) {
		bus->temperature = i;
		value = LONG_MAX;
		KUNIT_ASSERT_EQ(test, bk_test_read(hwdev, &value), 0);
		KUNIT_EXPECT_EQ_MSG(test, value, (long)(s8)i * 1000, "byte %#x", i);
	}
	KUNIT_EXPECT_EQ(test, bus->transfers, 256U);
}

static void bk_transport_error_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct device *hwdev;
	long value = LONG_MAX;

	bk_test_client(test);
	hwdev = bk_test_hwmon(test);
	bus->error = -EREMOTEIO;
	KUNIT_EXPECT_EQ(test, bk_test_read(hwdev, &value), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, bus->transfers, 1U);

	/* The runner preserves errno independently; check the policy reply too. */
	KUNIT_EXPECT_EQ(test, bk_i2c_hwmon_step_v1(0x0102020001000000ULL,
						  0x3104000000000000ULL | (u32)-EREMOTEIO),
			0x0200000000000000ULL | EREMOTEIO);

	/* Exercise the native helpers separately from the byte-only policy. */
	KUNIT_EXPECT_EQ(test, bk_smbus_read_word(bus->client, 1), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, bk_i2c_read_be16(bus->client, 2), -EREMOTEIO);
	bus->error = 0;
	KUNIT_EXPECT_EQ(test, bk_smbus_read_word(bus->client, 1), 0xfedc);
	KUNIT_EXPECT_EQ(test, bk_i2c_read_be16(bus->client, 2), 0xab12);
	bus->completed = 1;
	KUNIT_EXPECT_EQ(test, bk_i2c_read_be16(bus->client, 2), -EIO);
	bus->completed = 0;
	KUNIT_EXPECT_EQ(test, bk_i2c_read_be16(bus->client, 2), -EIO);
	KUNIT_EXPECT_EQ(test, bus->transfers, 7U);
}

static void bk_test_unbound(struct kunit *test, struct i2c_client *client)
{
	struct device *child = device_find_any_child(&client->dev);

	KUNIT_EXPECT_NULL(test, child);
	put_device(child);
	KUNIT_EXPECT_NULL(test, client->dev.driver);
	KUNIT_EXPECT_NULL(test, i2c_get_clientdata(client));
}

static void bk_capability_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	long value = LONG_MAX;

	bus->functions = 0;
	bk_test_client(test);
	bk_test_unbound(test, bus->client);
	KUNIT_EXPECT_EQ(test, bk_smbus_read_byte(bus->client, 0), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, bk_smbus_read_word(bus->client, 1), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, bk_i2c_read_be16(bus->client, 2), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);

	bus->functions = I2C_FUNC_SMBUS_READ_BYTE_DATA;
	KUNIT_ASSERT_EQ(test, device_attach(&bus->client->dev), 1);
	KUNIT_ASSERT_EQ(test, bk_test_read(bk_test_hwmon(test), &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0L);
}

static void bk_shutdown_rebind_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct device *hwdev;
	long value = LONG_MAX;

	bk_test_client(test);
	hwdev = bk_test_hwmon(test);
	bk_sensor_driver.shutdown(bus->client);
	KUNIT_EXPECT_EQ(test, bk_test_read(hwdev, &value), -ENODEV);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	kunit_release_action(test, bk_put_child, hwdev);
	device_release_driver(&bus->client->dev);
	bk_test_unbound(test, bus->client);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);

	KUNIT_ASSERT_EQ(test, device_attach(&bus->client->dev), 1);
	hwdev = bk_test_hwmon(test);
	bus->temperature = 0xff;
	KUNIT_ASSERT_EQ(test, bk_test_read(hwdev, &value), 0);
	KUNIT_EXPECT_EQ(test, value, -1000L);
	kunit_release_action(test, bk_put_child, hwdev);
	kunit_release_action(test, bk_del_client, bus->client);
	bus->client = NULL;
	KUNIT_EXPECT_EQ(test, bus->transfers, 1U);
}

static struct kunit_case bk_sensor_cases[] = {
	KUNIT_CASE(bk_temperature_test),
	KUNIT_CASE(bk_transport_error_test),
	KUNIT_CASE(bk_capability_test),
	KUNIT_CASE(bk_shutdown_rebind_test),
	{}
};

static struct kunit_suite bk_sensor_suite = {
	.name = "blood-i2c-hwmon",
	.init = bk_test_init,
	.test_cases = bk_sensor_cases,
};
kunit_test_suite(bk_sensor_suite);
