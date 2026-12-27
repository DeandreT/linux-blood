// SPDX-License-Identifier: GPL-2.0-only
/* Exercise generated drivers through I2C clients and their published attributes. */
#include <kunit/test.h>
#include <linux/blood/registration.h>
#include <linux/completion.h>
#include <linux/device/class.h>
#include <linux/i2c.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/workqueue.h>

extern u64 bk_therm_step_v1(u64 event, u64 reply);
extern u64 bk_word_step_v1(u64 event, u64 reply);

/* Only the fault client changes a policy result, after real publication. */
static u64 bk_fault_step(u64 event, u64 reply)
{
	u64 request = bk_therm_step_v1(event, reply);

	if ((u8)(event >> 48) == BK_ENTRY_PROBE && (u8)(event >> 24) == 2 &&
	    request == (u64)BK_OP_FINISH << 56)
		return (u64)BK_OP_FAIL << 56 | EIO;
	return request;
}

static void bk_observe_publication(struct i2c_client *client);

#define BK_DRIVER_NAME "bk_fault"
#define BK_DRIVER_POLICY bk_fault_step
#define BK_DRIVER_READ_OP BK_OP_SMBUS_READ_BYTE
#define BK_DRIVER_REGISTER 0
#define BK_I2C_TEST_PUBLISHED(client) bk_observe_publication(client)
#include <linux/blood/register_i2c.h>

#define BK_THERM_A	0x48
#define BK_THERM_B	0x49
#define BK_WORD		0x4a
#define BK_FAULT	0x4b

struct bk_test_bus {
	struct i2c_adapter adapter;
	u32 functions;
	u8 bytes[2];
	u16 word;
	int error;
	unsigned int transfers;
	char *page;

	struct device *observed;
	int early_status;
	long early_value;
	unsigned int releases;
	bool revoked;

	struct i2c_client *closing;
	struct work_struct shutdown;
	struct completion closing_started;
	bool contended;
};

static u32 bk_functions(struct i2c_adapter *adapter)
{
	struct bk_test_bus *bus = adapter->algo_data;

	return bus->functions;
}

static int bk_transfer(struct i2c_adapter *adapter, u16 addr, unsigned short flags,
		       char direction, u8 reg, int size, union i2c_smbus_data *data)
{
	struct bk_test_bus *bus = adapter->algo_data;

	bus->transfers++;
	if (direction != I2C_SMBUS_READ || flags)
		return -EPROTO;
	if ((addr == BK_THERM_A || addr == BK_THERM_B) &&
	    size == I2C_SMBUS_BYTE_DATA && reg == 0)
		data->byte = bus->bytes[addr - BK_THERM_A];
	else if (addr == BK_WORD && size == I2C_SMBUS_WORD_DATA && reg == 2)
		data->word = bus->word;
	else
		return -EPROTO;

	/* Hold the actual read in its transfer until the close worker enters. */
	if (bus->closing) {
		if (!schedule_work(&bus->shutdown))
			return -EBUSY;
		if (!wait_for_completion_timeout(&bus->closing_started, msecs_to_jiffies(2000)))
			return -ETIMEDOUT;
	}
	return bus->error;
}

const struct i2c_algorithm bk_registration_test_algo = {
	.functionality = bk_functions,
	.smbus_xfer = bk_transfer,
};

static void bk_release_observer(void *data)
{
	struct bk_test_bus *bus = data;
	struct bk_registered_i2c *sensor = dev_get_drvdata(bus->observed);

	bus->releases++;
	scoped_guard(mutex, &sensor->binding.lock)
		bus->revoked = sensor->binding.phase == BK_REVOKED && !sensor->binding.initialized;
	put_device(bus->observed);
	bus->observed = NULL;
}

/* Installed last, this runs before the managed hwmon unregister action. */
static int bk_watch_release(struct i2c_client *client, struct device *child)
{
	struct bk_test_bus *bus = client->adapter->algo_data;
	int ret;

	bus->observed = get_device(child);
	ret = devm_add_action(&client->dev, bk_release_observer, bus);
	if (ret) {
		put_device(bus->observed);
		bus->observed = NULL;
	}
	return ret;
}

static void bk_observe_publication(struct i2c_client *client)
{
	struct bk_test_bus *bus;
	struct device *child;

	if (client->adapter->algo != &bk_registration_test_algo)
		return;
	bus = client->adapter->algo_data;
	child = device_find_any_child(&client->dev);
	if (!child)
		return;
	bus->early_status = bk_registered_i2c_chip.ops->read(child, hwmon_temp,
							   hwmon_temp_input, 0, &bus->early_value);
	if (bk_watch_release(client, child))
		bus->early_status = -ENOMEM;
	put_device(child);
}

static void bk_close_work(struct work_struct *work)
{
	struct bk_test_bus *bus = container_of(work, struct bk_test_bus, shutdown);
	struct i2c_client *client = bus->closing;
	struct bk_registered_i2c *sensor;

	guard(device)(&client->dev);
	sensor = i2c_get_clientdata(client);
	bus->contended = !mutex_trylock(&sensor->binding.lock);
	if (!bus->contended)
		mutex_unlock(&sensor->binding.lock);
	complete(&bus->closing_started);
	to_i2c_driver(client->dev.driver)->shutdown(client);
}

KUNIT_DEFINE_ACTION_WRAPPER(bk_del_adapter, i2c_del_adapter, struct i2c_adapter *)
KUNIT_DEFINE_ACTION_WRAPPER(bk_del_client, i2c_unregister_device, struct i2c_client *)
KUNIT_DEFINE_ACTION_WRAPPER(bk_put_child, put_device, struct device *)

static void bk_free_buffers(void *data)
{
	struct bk_test_bus *bus = data;

	free_page((unsigned long)bus->page);
}

static int bk_bus_init(struct kunit *test)
{
	struct bk_test_bus *bus;
	int ret;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return -ENOMEM;
	test->priv = bus;
	bus->page = (char *)get_zeroed_page(GFP_KERNEL);
	if (!bus->page)
		return -ENOMEM;
	ret = kunit_add_action_or_reset(test, bk_free_buffers, bus);
	if (ret)
		return ret;

	bus->functions = I2C_FUNC_SMBUS_READ_BYTE_DATA | I2C_FUNC_SMBUS_READ_WORD_DATA;
	bus->adapter.owner = THIS_MODULE;
	bus->adapter.algo = &bk_registration_test_algo;
	bus->adapter.algo_data = bus;
	strscpy(bus->adapter.name, "Blood registration KUnit");
	ret = i2c_add_adapter(&bus->adapter);
	if (ret)
		return ret;
	return kunit_add_action_or_reset(test, bk_del_adapter, &bus->adapter);
}

static struct i2c_client *bk_client(struct kunit *test, const char *id, u16 addr)
{
	struct bk_test_bus *bus = test->priv;
	struct i2c_board_info info = { .addr = addr };
	struct i2c_client *client;

	strscpy(info.type, id);
	client = i2c_new_client_device(&bus->adapter, &info);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, client);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_del_client, client), 0);
	return client;
}

static struct device *bk_published(struct kunit *test, struct i2c_client *client, u16 state)
{
	struct bk_registered_i2c *sensor = i2c_get_clientdata(client);
	struct device *child;

	KUNIT_ASSERT_NOT_NULL(test, client->dev.driver);
	KUNIT_ASSERT_STREQ(test, client->dev.driver->name, client->name);
	KUNIT_ASSERT_NOT_NULL(test, sensor);
	KUNIT_ASSERT_PTR_EQ(test, sensor->client, client);
	KUNIT_EXPECT_EQ(test, sensor->binding.phase, BK_LIVE);
	KUNIT_EXPECT_TRUE(test, sensor->binding.initialized);
	KUNIT_EXPECT_EQ(test, sensor->binding.state, state);
	child = device_find_any_child(&client->dev);
	KUNIT_ASSERT_NOT_NULL(test, child);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_put_child, child), 0);
	KUNIT_ASSERT_NOT_NULL(test, child->class);
	KUNIT_ASSERT_STREQ(test, child->class->name, "hwmon");
	KUNIT_ASSERT_PTR_EQ(test, dev_get_drvdata(child), sensor);
	return child;
}

/* Invoke the hwmon core's own show function, including its callback lock. */
static ssize_t bk_show(struct bk_test_bus *bus, struct device *child)
{
	const struct device_attribute *input;
	const struct attribute * const *attrs;

	if (!child->groups || !child->groups[0])
		return -ENOENT;
	attrs = child->groups[0]->attrs_const;
	if (!attrs || !attrs[0] || attrs[1] || strcmp(attrs[0]->name, "temp1_input"))
		return -ENOENT;
	input = container_of_const(attrs[0], struct device_attribute, attr);
	if (input->attr.mode != 0444 || !input->show_const || input->store_const)
		return -EPROTO;
	return input->show_const(child, input, bus->page);
}

static void bk_expect_read(struct kunit *test, struct device *child, const char *expected)
{
	struct bk_test_bus *bus = test->priv;

	KUNIT_ASSERT_EQ(test, bk_show(bus, child), (ssize_t)strlen(expected));
	KUNIT_EXPECT_STREQ(test, bus->page, expected);
}

static void bk_expect_error(struct kunit *test, struct device *child, int error)
{
	struct bk_test_bus *bus = test->priv;

	strscpy(bus->page, "untouched", PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, bk_show(bus, child), error);
	KUNIT_EXPECT_STREQ(test, bus->page, "untouched");
}

static void bk_unbound(struct kunit *test, struct i2c_client *client)
{
	struct device *child __free(put_device) = device_find_any_child(&client->dev);

	KUNIT_EXPECT_NULL(test, child);
	KUNIT_EXPECT_NULL(test, client->dev.driver);
	KUNIT_EXPECT_NULL(test, i2c_get_clientdata(client));
}

static void bk_instances_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct i2c_client *a, *b, *word;
	struct bk_registered_i2c *sensor;
	struct device *first, *second, *third;

	a = bk_client(test, "bk_therm", BK_THERM_A);
	b = bk_client(test, "bk_therm", BK_THERM_B);
	word = bk_client(test, "bk_word", BK_WORD);
	first = bk_published(test, a, 1000);
	second = bk_published(test, b, 1000);
	third = bk_published(test, word, 250);
	KUNIT_EXPECT_PTR_EQ(test, a->dev.driver, b->dev.driver);
	KUNIT_EXPECT_PTR_NE(test, a->dev.driver, word->dev.driver);
	KUNIT_EXPECT_PTR_NE(test, i2c_get_clientdata(a), i2c_get_clientdata(b));
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);

	bus->bytes[0] = 0x80;
	bus->bytes[1] = 0x19;
	bus->word = 0x0123;
	bk_expect_read(test, first, "-128000\n");
	bk_expect_read(test, third, "22750\n");
	bk_expect_read(test, second, "25000\n");

	/* Only the first policy should see the deliberately wrong scale. */
	sensor = i2c_get_clientdata(a);
	scoped_guard(mutex, &sensor->binding.lock)
		sensor->binding.state = 250;
	bk_expect_error(test, first, -EPROTO);
	KUNIT_EXPECT_EQ(test, bus->transfers, 3U);
	bk_expect_read(test, second, "25000\n");
	bk_expect_read(test, third, "22750\n");
	kunit_release_action(test, bk_put_child, first);
	device_release_driver(&a->dev);
	bk_unbound(test, a);
	bus->bytes[1] = 0xff;
	bk_expect_read(test, second, "-1000\n");
	KUNIT_EXPECT_EQ(test, bus->transfers, 6U);
}

static void bk_word_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct i2c_client *client = bk_client(test, "bk_word", BK_WORD);
	struct device *child = bk_published(test, client, 250);
	struct bk_registered_i2c *sensor = i2c_get_clientdata(client);
	struct bk_call call = { .entry = BK_ENTRY_PROBE, .bus = BK_BUS_I2C };
	u64 store = (u64)BK_OP_STORE_STATE << 56 | (u64)BK_ROLE_STATE << 48;
	u64 publish = (u64)BK_OP_PUBLISH_TEMP << 56 | (u64)BK_ROLE_TEMP << 48;
	u64 fail = (u64)BK_OP_FAIL << 56 | EPROTO;

	/* A malformed success must never advance probe. */
	KUNIT_EXPECT_EQ(test, bk_word_step_v1(bk_event(&call), 1), fail);
	call.pc = 1;
	KUNIT_EXPECT_EQ(test, bk_word_step_v1(bk_event(&call), store | 1), fail);
	KUNIT_EXPECT_EQ(test, bk_word_step_v1(bk_event(&call), store | BIT_ULL(32)), fail);
	KUNIT_EXPECT_EQ(test, bk_word_step_v1(bk_event(&call), publish), fail);
	call.pc = 2;
	KUNIT_EXPECT_EQ(test, bk_word_step_v1(bk_event(&call), store), fail);
	KUNIT_EXPECT_EQ(test, bk_word_step_v1(bk_event(&call), publish ^ BIT_ULL(48)), fail);
	KUNIT_EXPECT_EQ(test, bk_word_step_v1(bk_event(&call), publish | 1), fail);

	bk_expect_read(test, child, "-50000\n");
	bus->word = 1;
	bk_expect_read(test, child, "-49750\n");
	bus->word = 200;
	bk_expect_read(test, child, "0\n");
	bus->word = 4095;
	bk_expect_read(test, child, "973750\n");
	bus->word = 4096;
	bk_expect_error(test, child, -ERANGE);
	bus->word = 0xffff;
	bk_expect_error(test, child, -ERANGE);
	scoped_guard(mutex, &sensor->binding.lock)
		sensor->binding.state = 1000;
	bk_expect_error(test, child, -EPROTO);
	KUNIT_EXPECT_EQ(test, bus->transfers, 6U);
}

static void bk_provider_error_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct device *a, *word;
	struct bk_call call = { .entry = BK_ENTRY_READ_TEMP, .bus = BK_BUS_I2C, .pc = 2 };
	u64 reply = (u64)BK_ROLE_I2C << 48 | (u32)-EREMOTEIO;
	u64 fail = (u64)BK_OP_FAIL << 56 | EREMOTEIO;

	a = bk_published(test, bk_client(test, "bk_therm", BK_THERM_A), 1000);
	word = bk_published(test, bk_client(test, "bk_word", BK_WORD), 250);
	bus->error = -EREMOTEIO;
	bk_expect_error(test, a, -EREMOTEIO);
	bk_expect_error(test, word, -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, bus->transfers, 2U);
	/* Check the generated error decisions independently of C's first errno. */
	KUNIT_EXPECT_EQ(test, bk_therm_step_v1(bk_event(&call),
					      (u64)BK_OP_SMBUS_READ_BYTE << 56 | reply), fail);
	KUNIT_EXPECT_EQ(test, bk_word_step_v1(bk_event(&call),
					     (u64)BK_OP_SMBUS_READ_WORD << 56 | reply), fail);
	bus->error = 0;
	bus->functions = I2C_FUNC_SMBUS_READ_BYTE_DATA;
	bk_expect_error(test, word, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, bus->transfers, 2U);
	bk_expect_read(test, a, "0\n");
}

static void bk_probe_retry_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct i2c_client *client;

	bus->functions = I2C_FUNC_SMBUS_READ_BYTE_DATA;
	client = bk_client(test, "bk_word", BK_WORD);
	bk_unbound(test, client);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);
	bus->functions |= I2C_FUNC_SMBUS_READ_WORD_DATA;
	KUNIT_ASSERT_EQ(test, device_attach(&client->dev), 1);
	bk_expect_read(test, bk_published(test, client, 250), "-50000\n");
	KUNIT_EXPECT_EQ(test, bus->transfers, 1U);
}

static void bk_publication_rollback_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct i2c_client *client;

	bus->early_value = LONG_MAX;
	client = bk_client(test, "bk_fault", BK_FAULT);
	bk_unbound(test, client);
	KUNIT_EXPECT_EQ(test, bus->early_status, -ENODEV);
	KUNIT_EXPECT_EQ(test, bus->early_value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, bus->releases, 1U);
	KUNIT_EXPECT_TRUE(test, bus->revoked);
	KUNIT_EXPECT_NULL(test, bus->observed);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);
}

/* Directly inject edges the normal generated policies cannot request. */
static void bk_invalid_edge_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct i2c_client *client = bk_client(test, "bk_therm", BK_THERM_A);
	struct bk_registered_i2c *sensor;
	struct bk_call call = { .entry = BK_ENTRY_READ_TEMP, .bus = BK_BUS_I2C };
	struct bk_request req = {
		.op = BK_OP_SMBUS_READ_BYTE, .role = BK_ROLE_I2C, .resume = 2,
	};

	bk_published(test, client, 1000);
	sensor = i2c_get_clientdata(client);
	guard(mutex)(&sensor->binding.lock);
	KUNIT_EXPECT_EQ(test, bk_registered_i2c_dispatch(sensor, &call, &req), -EPROTO);
	call.pc = 1;
	call.reply = (u64)BK_OP_LOAD_STATE << 56 | (u64)BK_ROLE_STATE << 48 | 1000;
	req.arg = 2;
	KUNIT_EXPECT_EQ(test, bk_registered_i2c_dispatch(sensor, &call, &req), -EPROTO);
	req.arg = 0;
	req.op = BK_OP_SMBUS_READ_WORD;
	KUNIT_EXPECT_EQ(test, bk_registered_i2c_dispatch(sensor, &call, &req), -EPROTO);
	req.op = BK_OP_SMBUS_READ_BYTE;
	req.resume = 1;
	KUNIT_EXPECT_EQ(test, bk_registered_i2c_dispatch(sensor, &call, &req), -EPROTO);
	req = (struct bk_request) { .op = BK_OP_FINISH };
	KUNIT_EXPECT_EQ(test, bk_registered_i2c_dispatch(sensor, &call, &req), -EPROTO);
	KUNIT_EXPECT_EQ(test, bus->transfers, 0U);
}

static void bk_close_reprobe_test(struct kunit *test)
{
	struct bk_test_bus *bus = test->priv;
	struct i2c_client *client = bk_client(test, "bk_therm", BK_THERM_A);
	struct device *child = bk_published(test, client, 1000);
	struct bk_registered_i2c *sensor = i2c_get_clientdata(client);
	ssize_t ret;

	KUNIT_ASSERT_TRUE(test, to_i2c_driver(client->dev.driver)->shutdown != NULL);
	KUNIT_ASSERT_EQ(test, bk_watch_release(client, child), 0);
	INIT_WORK(&bus->shutdown, bk_close_work);
	init_completion(&bus->closing_started);
	bus->closing = client;
	bus->bytes[0] = 0x7f;
	/* Never abort a test with a worker still using the client or binding. */
	ret = bk_show(bus, child);
	flush_work(&bus->shutdown);
	bus->closing = NULL;
	KUNIT_ASSERT_EQ(test, ret, 7);
	KUNIT_EXPECT_STREQ(test, bus->page, "127000\n");
	KUNIT_EXPECT_TRUE(test, bus->contended);
	KUNIT_EXPECT_EQ(test, sensor->binding.phase, BK_REVOKED);
	KUNIT_EXPECT_EQ(test, sensor->binding.state, 0);
	KUNIT_EXPECT_EQ(test, bus->releases, 0U);
	bk_expect_error(test, child, -ENODEV);
	KUNIT_EXPECT_EQ(test, bus->transfers, 1U);

	kunit_release_action(test, bk_put_child, child);
	device_release_driver(&client->dev);
	bk_unbound(test, client);
	KUNIT_EXPECT_TRUE(test, bus->revoked);
	KUNIT_EXPECT_EQ(test, bus->releases, 1U);
	KUNIT_EXPECT_NULL(test, bus->observed);
	KUNIT_ASSERT_EQ(test, device_attach(&client->dev), 1);
	bus->bytes[0] = 0xff;
	bk_expect_read(test, bk_published(test, client, 1000), "-1000\n");
	KUNIT_EXPECT_EQ(test, bus->transfers, 2U);
}

static struct kunit_case bk_registration_cases[] = {
	KUNIT_CASE(bk_instances_test),
	KUNIT_CASE(bk_word_test),
	KUNIT_CASE(bk_provider_error_test),
	KUNIT_CASE(bk_probe_retry_test),
	KUNIT_CASE(bk_publication_rollback_test),
	KUNIT_CASE(bk_invalid_edge_test),
	KUNIT_CASE(bk_close_reprobe_test),
	{}
};

static struct kunit_suite bk_registration_suite = {
	.name = "blood-registration-i2c",
	.init = bk_bus_init,
	.test_cases = bk_registration_cases,
};
kunit_test_suite(bk_registration_suite);

MODULE_DESCRIPTION("KUnit coverage for generated Blood I2C temperature drivers");
MODULE_LICENSE("GPL");
