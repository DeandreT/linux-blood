// SPDX-License-Identifier: GPL-2.0-only
/* Explicitly instantiated i2c-stub client; no address detection or polling. */
#include <linux/blood/abi.h>
#include <linux/blood/hwmon.h>
#include <linux/blood/i2c.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>

extern u64 bk_i2c_hwmon_step_v1(u64 event, u64 reply);

struct bk_sensor {
	struct i2c_client *client;
	struct mutex lock;	/* Serializes complete reads against close. */
	bool closing;
};

static int bk_sensor_read(struct device *dev, enum hwmon_sensor_types type,
			  u32 attr, int channel, long *val);

static const struct hwmon_chip_info bk_sensor_chip = BK_HWMON_TEMP_CHIP(bk_sensor_read);

static int bk_sensor_dispatch(struct bk_sensor *sensor, const struct bk_call *call,
			      const struct bk_request *req)
{
	struct i2c_client *client = sensor->client;

	if (call->bus != BK_BUS_I2C || call->channel || call->saved)
		return -EPROTO;

	/* Only a successful operation can reach its single terminal edge. */
	if (call->pc == 1 && req->op == BK_OP_FINISH) {
		if (call->entry == BK_ENTRY_PROBE && !req->arg)
			return 0;
		if (call->entry == BK_ENTRY_READ_TEMP &&
		    bk_value(req) >= -128000 && bk_value(req) <= 127000)
			return 0;
		return -EPROTO;
	}

	if (call->pc || call->reply)
		return -EPROTO;
	if (call->entry == BK_ENTRY_PROBE &&
	    bk_match(req, BK_OP_PUBLISH_TEMP, BK_ROLE_TEMP, 1, 0))
		return bk_devm_hwmon_publish_temp(&client->dev, "bloodtemp",
						  sensor, &bk_sensor_chip);
	if (call->entry == BK_ENTRY_READ_TEMP &&
	    bk_match(req, BK_OP_SMBUS_READ_BYTE, BK_ROLE_I2C, 1, 0))
		return bk_smbus_read_byte(client, 0);

	return -EPROTO;
}

BK_DEFINE_RUNNER(bk_sensor_run, bk_i2c_hwmon_step_v1, bk_sensor_dispatch, struct bk_sensor)

static int bk_sensor_read(struct device *dev, enum hwmon_sensor_types type,
			  u32 attr, int channel, long *val)
{
	struct bk_sensor *sensor = dev_get_drvdata(dev);
	s32 sample;
	int ret;

	if (!bk_hwmon_temp_input(type, attr, channel))
		return -EOPNOTSUPP;

	guard(mutex)(&sensor->lock);
	if (sensor->closing)
		return -ENODEV;

	ret = bk_sensor_run(sensor, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &sample);
	if (!ret)
		*val = sample;
	return ret;
}

static void bk_sensor_close(struct bk_sensor *sensor)
{
	/* Leave sysfs draining to devres after releasing the read lock. */
	guard(mutex)(&sensor->lock);
	sensor->closing = true;
}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_I2C_HWMON_KUNIT_TEST)
static const struct i2c_algorithm bk_test_algo;
#endif

static bool bk_sensor_adapter_allowed(const struct i2c_adapter *adapter)
{
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_I2C_HWMON_KUNIT_TEST)
	if (adapter->algo == &bk_test_algo)
		return true;
#endif
	return !strcmp(adapter->name, "SMBus stub driver");
}

static int bk_sensor_probe(struct i2c_client *client)
{
	struct bk_sensor *sensor;
	s32 result;
	int ret;

	if (!bk_sensor_adapter_allowed(client->adapter))
		return -ENODEV;
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_READ_BYTE_DATA))
		return -EOPNOTSUPP;

	sensor = devm_kzalloc(&client->dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;
	ret = devm_mutex_init(&client->dev, &sensor->lock);
	if (ret)
		return ret;
	sensor->client = client;

	/* A sysfs read can enter during publication. Do not hold lock here. */
	ret = bk_sensor_run(sensor, BK_ENTRY_PROBE, BK_BUS_I2C, 0, &result);
	if (ret) {
		bk_sensor_close(sensor);
		return ret;
	}

	i2c_set_clientdata(client, sensor);
	return 0;
}

static void bk_sensor_shutdown(struct i2c_client *client)
{
	bk_sensor_close(i2c_get_clientdata(client));
}

static void bk_sensor_remove(struct i2c_client *client)
{
	bk_sensor_shutdown(client);
	i2c_set_clientdata(client, NULL);
}

static const struct i2c_device_id bk_sensor_ids[] = {
	{ .name = "blood_temp" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, bk_sensor_ids);

static struct i2c_driver bk_sensor_driver = {
	.driver.name = "blood_temp",
	.probe = bk_sensor_probe,
	.remove = bk_sensor_remove,
	.shutdown = bk_sensor_shutdown,
	.id_table = bk_sensor_ids,
};
module_i2c_driver(bk_sensor_driver);

MODULE_DESCRIPTION("Blood temperature sample for explicitly created i2c-stub clients");
MODULE_LICENSE("GPL");

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_I2C_HWMON_KUNIT_TEST)
#include "kunit.c"
#endif
