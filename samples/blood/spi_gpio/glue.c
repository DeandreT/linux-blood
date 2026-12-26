// SPDX-License-Identifier: GPL-2.0-only
/*
 * Synthetic mode-0 peripheral: logical enable powers conversions. While
 * ready is asserted, command 0x01 reads one big-endian temperature word.
 */
#include <linux/blood/abi.h>
#include <linux/blood/gpio.h>
#include <linux/blood/hwmon.h>
#include <linux/blood/spi.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>

#define BK_SPI_TEMP_ID	"blood-spi-temp"
#define BK_SPI_TEMP_CMD	0x01

extern u64 bk_spi_gpio_step_v1(u64 event, u64 reply);

struct bk_spi_temp {
	struct spi_device *spi;
	struct bk_gpio gpio;
	struct mutex lock;
	bool online;
};

static int bk_temp_read(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long *val);

static const struct hwmon_chip_info bk_temp_chip = BK_HWMON_TEMP_CHIP(bk_temp_read);

static bool bk_replied(const struct bk_call *call, u8 op, u8 role, u16 value)
{
	return call->reply == ((u64)op << 56 | (u64)role << 48 | value);
}

/* Only probe can change the GPIO bindings. Publish after both are live. */
static int bk_probe_step(struct bk_spi_temp *temp, const struct bk_call *call,
			 const struct bk_request *req)
{
	struct bk_gpio *gpio = &temp->gpio;

	switch (call->pc) {
	case 0:
		if (!call->reply && bk_match(req, BK_OP_ACQUIRE, BK_ROLE_READY, 1, 0))
			return bk_gpio_acquire_ready(gpio);
		break;
	case 1:
		if (bk_replied(call, BK_OP_ACQUIRE, BK_ROLE_READY, 0) &&
		    bk_match(req, BK_OP_ACQUIRE, BK_ROLE_ENABLE, 2, 0))
			return bk_gpio_acquire_enable(gpio);
		break;
	case 2:
		if (bk_replied(call, BK_OP_ACQUIRE, BK_ROLE_ENABLE, 0) &&
		    bk_match(req, BK_OP_GPIO_SET, BK_ROLE_ENABLE, 3, 1))
			return bk_gpio_set_enable(gpio, true);
		break;
	case 3:
		if (!bk_replied(call, BK_OP_GPIO_SET, BK_ROLE_ENABLE, 0) ||
		    !bk_match(req, BK_OP_PUBLISH_TEMP, BK_ROLE_TEMP, 4, 0))
			break;

		/* Registration can call read before returning. */
		mutex_lock(&temp->lock);
		temp->online = true;
		mutex_unlock(&temp->lock);
		return bk_devm_hwmon_publish_temp(&temp->spi->dev, "bloodspitemp",
						  temp, &bk_temp_chip);
	case 4:
		if (bk_replied(call, BK_OP_PUBLISH_TEMP, BK_ROLE_TEMP, 0) &&
		    bk_match(req, BK_OP_FINISH, 0, 0, 0))
			return 0;
		break;
	}
	return -EPROTO;
}

static int bk_temp_dispatch(struct bk_spi_temp *temp, const struct bk_call *call,
			    const struct bk_request *req)
{
	if (call->bus != BK_BUS_SPI || call->channel || call->saved)
		return -EPROTO;
	if (call->entry == BK_ENTRY_PROBE)
		return bk_probe_step(temp, call, req);
	if (call->entry != BK_ENTRY_READ_TEMP)
		return -EPROTO;

	lockdep_assert_held(&temp->lock);
	switch (call->pc) {
	case 0:
		if (!call->reply && bk_match(req, BK_OP_GPIO_GET, BK_ROLE_READY, 1, 0))
			return bk_gpio_get_ready(&temp->gpio);
		break;
	case 1:
		if (bk_replied(call, BK_OP_GPIO_GET, BK_ROLE_READY, 1))
			return bk_spi_read_be16(temp->spi, req, BK_SPI_TEMP_CMD, 2);
		break;
	case 2:
		if (bk_replied(call, BK_OP_SPI_READ_BE16, BK_ROLE_SPI, (u16)call->reply) &&
		    req->op == BK_OP_FINISH &&
		    bk_value(req) >= -40000 && bk_value(req) <= 125000)
			return 0;
		break;
	}
	return -EPROTO;
}

BK_DEFINE_RUNNER(bk_temp_run, bk_spi_gpio_step_v1, bk_temp_dispatch, struct bk_spi_temp)

static int bk_temp_read(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long *val)
{
	struct bk_spi_temp *temp = dev_get_drvdata(dev);
	s32 sample;
	int ret;

	if (!bk_hwmon_temp_input(type, attr, channel))
		return -EOPNOTSUPP;

	guard(mutex)(&temp->lock);
	if (!temp->online)
		return -ENODEV;
	ret = bk_temp_run(temp, BK_ENTRY_READ_TEMP, BK_BUS_SPI, 0, &sample);
	if (!ret)
		*val = sample;
	return ret;
}

static void bk_temp_close(struct bk_spi_temp *temp)
{
	guard(mutex)(&temp->lock);
	temp->online = false;
}

static int bk_temp_probe(struct spi_device *spi)
{
	struct bk_spi_temp *temp;
	s32 value;
	int ret;

	/* A driver override can bypass the bus ID table. */
	if (!spi_get_device_id(spi))
		return -ENODEV;
	if (spi->mode != SPI_MODE_0 || spi->bits_per_word != 8)
		return -EOPNOTSUPP;

	temp = devm_kzalloc(&spi->dev, sizeof(*temp), GFP_KERNEL);
	if (!temp)
		return -ENOMEM;
	temp->spi = spi;
	temp->gpio.dev = &spi->dev;
	mutex_init(&temp->lock);
	spi_set_drvdata(spi, temp);

	ret = bk_temp_run(temp, BK_ENTRY_PROBE, BK_BUS_SPI, 0, &value);
	if (ret) {
		bk_temp_close(temp);
		return dev_err_probe(&spi->dev, ret, "temperature probe failed\n");
	}
	return 0;
}

static void bk_temp_remove(struct spi_device *spi)
{
	/* Devres unregisters hwmon before restoring and releasing the lines. */
	bk_temp_close(spi_get_drvdata(spi));
}

static void bk_temp_shutdown(struct spi_device *spi)
{
	struct bk_spi_temp *temp = spi_get_drvdata(spi);

	bk_temp_close(temp);
	bk_gpio_restore(&temp->gpio);
}

static const struct spi_device_id bk_temp_ids[] = {
	{ BK_SPI_TEMP_ID },
	{ }
};
MODULE_DEVICE_TABLE(spi, bk_temp_ids);

static struct spi_driver bk_temp_driver = {
	.driver.name = BK_SPI_TEMP_ID,
	.id_table = bk_temp_ids,
	.probe = bk_temp_probe,
	.remove = bk_temp_remove,
	.shutdown = bk_temp_shutdown,
};
module_spi_driver(bk_temp_driver);

MODULE_DESCRIPTION("Blood synthetic SPI temperature sensor with GPIO handshaking");
MODULE_LICENSE("GPL");

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_SPI_GPIO_KUNIT_TEST)
#include "kunit.c"
#endif
