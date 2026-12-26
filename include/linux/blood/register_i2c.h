/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_REGISTER_I2C_H
#define _LINUX_BLOOD_REGISTER_I2C_H

/* Included once by the generated binding for one simulated temperature sensor. */
#include <linux/blood/hwmon.h>
#include <linux/blood/i2c.h>
#include <linux/blood/registration.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>

static_assert(BK_DRIVER_REGISTER >= 0 && BK_DRIVER_REGISTER <= 255);
static_assert(BK_DRIVER_READ_OP == BK_OP_SMBUS_READ_BYTE ||
	      BK_DRIVER_READ_OP == BK_OP_SMBUS_READ_WORD ||
	      BK_DRIVER_READ_OP == BK_OP_I2C_READ_BE16);

struct bk_registered_i2c {
	struct bk_binding binding;
	struct i2c_client *client;
};

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_REGISTERED_I2C_KUNIT_TEST) && !defined(MODULE)
extern const struct i2c_algorithm bk_registration_test_algo;
#elif defined(BK_I2C_TEST_PUBLISHED)
#error "The I2C publication hook requires the built-in registration test"
#endif

static bool bk_registered_i2c_fixture(struct i2c_client *client)
{
	const struct i2c_adapter *adap = client->adapter;

	if (strcmp(client->name, BK_DRIVER_NAME) || device_has_driver_override(&client->dev) ||
	    client->flags || client->addr < 0x08 || client->addr > 0x77)
		return false;

#ifdef BK_I2C_TEST_PUBLISHED
	/* The fault policy and its hook must never run on another adapter. */
	return adap->algo == &bk_registration_test_algo;
#else
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_REGISTERED_I2C_KUNIT_TEST) && !defined(MODULE)
	if (adap->algo == &bk_registration_test_algo)
		return true;
#endif
	/* Only explicitly created clients on the upstream i2c-stub adapter. */
	return !strcmp(adap->name, "SMBus stub driver") && !adap->dev.parent &&
	       adap->class == I2C_CLASS_HWMON && adap->algo->smbus_xfer && !adap->algo->xfer;
#endif
}

static bool bk_registered_i2c_supported(struct i2c_adapter *adap)
{
	switch (BK_DRIVER_READ_OP) {
	case BK_OP_SMBUS_READ_BYTE:
		return i2c_check_functionality(adap, I2C_FUNC_SMBUS_READ_BYTE_DATA);
	case BK_OP_SMBUS_READ_WORD:
		return i2c_check_functionality(adap, I2C_FUNC_SMBUS_READ_WORD_DATA);
	default:
		return adap->algo->xfer && i2c_check_functionality(adap, I2C_FUNC_I2C);
	}
}

static int bk_registered_i2c_read(struct device *dev, enum hwmon_sensor_types type,
				  u32 attr, int channel, long *val);

static const struct hwmon_chip_info bk_registered_i2c_chip =
	BK_HWMON_TEMP_CHIP(bk_registered_i2c_read);

static int bk_registered_i2c_publish(struct bk_registered_i2c *ctx)
{
	struct i2c_client *client = ctx->client;
	int ret;

	/* Registration may call back before the final probe decision. */
	ret = bk_devm_hwmon_publish_temp(&client->dev, BK_DRIVER_NAME, ctx,
					 &bk_registered_i2c_chip);
#ifdef BK_I2C_TEST_PUBLISHED
	if (!ret && client->adapter->algo == &bk_registration_test_algo)
		BK_I2C_TEST_PUBLISHED(client);
#endif
	return ret;
}

static int bk_registered_i2c_probe_step(struct bk_registered_i2c *ctx,
					const struct bk_call *call,
					const struct bk_request *req)
{
	struct bk_binding *b = &ctx->binding;

	/* The driver core serializes probe against shutdown and removal. */
	scoped_guard(mutex, &b->lock) {
		if (b->phase != BK_PROBING)
			return -ENODEV;
		if (!call->pc)
			return bk_binding_dispatch(b, call, req);
		if (!b->initialized)
			return -EPROTO;
	}

	if (call->pc == 1 && bk_match(req, BK_OP_PUBLISH_TEMP, BK_ROLE_TEMP, 2, 0))
		return bk_registered_i2c_publish(ctx);
	if (call->pc == 2 && bk_match(req, BK_OP_FINISH, 0, 0, 0))
		return 0;
	return -EPROTO;
}

static int bk_registered_i2c_dispatch(struct bk_registered_i2c *ctx,
				      const struct bk_call *call,
				      const struct bk_request *req)
{
	struct bk_binding *b = &ctx->binding;

	if (call->bus != BK_BUS_I2C || call->channel || call->saved)
		return -EPROTO;
	if (call->entry == BK_ENTRY_PROBE)
		return bk_registered_i2c_probe_step(ctx, call, req);
	if (call->entry != BK_ENTRY_READ_TEMP)
		return -EPROTO;

	lockdep_assert_held(&b->lock);
	if (b->phase != BK_LIVE || !b->initialized)
		return -ENODEV;
	if (!call->pc)
		return bk_binding_dispatch(b, call, req);
	if (call->pc == 2 && req->op == BK_OP_FINISH &&
	    bk_value(req) >= -273150 && bk_value(req) <= 1000000)
		return 0;
	if (call->pc != 1 || !bk_match(req, BK_DRIVER_READ_OP, BK_ROLE_I2C,
				       2, BK_DRIVER_REGISTER))
		return -EPROTO;

	switch (BK_DRIVER_READ_OP) {
	case BK_OP_SMBUS_READ_BYTE:
		return bk_smbus_read_byte(ctx->client, BK_DRIVER_REGISTER);
	case BK_OP_SMBUS_READ_WORD:
		return bk_smbus_read_word(ctx->client, BK_DRIVER_REGISTER);
	default:
		return bk_i2c_read_be16(ctx->client, BK_DRIVER_REGISTER);
	}
}

BK_DEFINE_RUNNER(bk_registered_i2c_run, BK_DRIVER_POLICY, bk_registered_i2c_dispatch,
		 struct bk_registered_i2c)

static int bk_registered_i2c_read(struct device *dev, enum hwmon_sensor_types type,
				  u32 attr, int channel, long *val)
{
	struct bk_registered_i2c *ctx = dev_get_drvdata(dev);
	s32 sample;
	int ret;

	if (!bk_hwmon_temp_input(type, attr, channel))
		return -EOPNOTSUPP;

	guard(mutex)(&ctx->binding.lock);
	if (ctx->binding.phase != BK_LIVE)
		return -ENODEV;

	ret = bk_registered_i2c_run(ctx, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &sample);
	if (!ret)
		*val = sample;
	return ret;
}

static int bk_registered_i2c_probe(struct i2c_client *client)
{
	struct bk_registered_i2c *ctx;
	s32 result;
	int ret;

	if (!bk_registered_i2c_fixture(client))
		return -ENODEV;
	if (!bk_registered_i2c_supported(client->adapter))
		return -EOPNOTSUPP;

	ctx = devm_kzalloc(&client->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->client = client;
	bk_binding_init(&ctx->binding);

	ret = bk_registered_i2c_run(ctx, BK_ENTRY_PROBE, BK_BUS_I2C, 0, &result);
	if (!ret)
		ret = bk_binding_commit(&ctx->binding);
	if (ret) {
		bk_binding_revoke(&ctx->binding);
		return ret;
	}

	i2c_set_clientdata(client, ctx);
	return 0;
}

static void bk_registered_i2c_shutdown(struct i2c_client *client)
{
	struct bk_registered_i2c *ctx = i2c_get_clientdata(client);

	bk_binding_revoke(&ctx->binding);
}

static void bk_registered_i2c_remove(struct i2c_client *client)
{
	bk_registered_i2c_shutdown(client);
	i2c_set_clientdata(client, NULL);
	/* Devres drains hwmon outside the lock before freeing the binding. */
}

static const struct i2c_device_id bk_registered_i2c_ids[] = {
	{ .name = BK_DRIVER_NAME },
	{ }
};
MODULE_DEVICE_TABLE(i2c, bk_registered_i2c_ids);

static struct i2c_driver bk_registered_i2c_driver = {
	.driver.name = BK_DRIVER_NAME,
	.id_table = bk_registered_i2c_ids,
	.probe = bk_registered_i2c_probe,
	.remove = bk_registered_i2c_remove,
	.shutdown = bk_registered_i2c_shutdown,
};
module_i2c_driver(bk_registered_i2c_driver);

#endif /* _LINUX_BLOOD_REGISTER_I2C_H */
