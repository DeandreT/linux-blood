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

#if IS_BUILTIN(CONFIG_SAMPLE_BLOOD_SPI_GPIO_KUNIT_TEST) && !defined(MODULE)
#define BK_SPI_STATUS_TEST
#define BK_SPI_STATUS_ID	"blood-spi-status"
#define BK_SPI_STATUS_CMD	0x02
extern u64 bk_spi_status_step_v1(u64 event, u64 reply);
#endif

struct bk_temp_binding {
	const char *hwmon;
	u8 command;
};

struct bk_spi_temp {
	const struct bk_temp_binding *binding;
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
		return bk_devm_hwmon_publish_temp(&temp->spi->dev, temp->binding->hwmon,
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
			return bk_spi_read_be16(temp->spi, req, temp->binding->command, 2);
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

static int bk_temp_probe(struct spi_device *spi);
static void bk_temp_remove(struct spi_device *spi);
static void bk_temp_shutdown(struct spi_device *spi);

/* The bus table, command and named scalar leaf are a single declaration. */
#define BK_SPI_BIND(tag, ident, chip_name, cmd, leaf)				\
	static const struct bk_temp_binding tag##_binding = {			\
		.hwmon = (chip_name), .command = (cmd),				\
	};									\
	static const struct spi_device_id tag##_ids[] = { { ident }, { } };	\
	static struct spi_driver tag##_driver = {				\
		.driver.name = (ident), .id_table = tag##_ids,			\
		.probe = bk_temp_probe, .remove = bk_temp_remove,		\
		.shutdown = bk_temp_shutdown,					\
	};									\
	BK_DEFINE_RUNNER(tag##_run, leaf, bk_temp_dispatch, struct bk_spi_temp)

BK_SPI_BIND(bk_temp, BK_SPI_TEMP_ID, "bloodspitemp", BK_SPI_TEMP_CMD, bk_spi_gpio_step_v1)
#ifdef BK_SPI_STATUS_TEST
BK_SPI_BIND(bk_status, BK_SPI_STATUS_ID, "bloodspistatus", BK_SPI_STATUS_CMD, bk_spi_status_step_v1)
static bool bk_status_fixture(struct spi_device *spi);
#endif
#undef BK_SPI_BIND

static const struct bk_temp_binding *bk_temp_match(struct spi_device *spi)
{
	const struct spi_device_id *id = spi_get_device_id(spi);

	if (spi->dev.driver == &bk_temp_driver.driver && id == bk_temp_ids)
		return &bk_temp_binding;
#ifdef BK_SPI_STATUS_TEST
	if (spi->dev.driver == &bk_status_driver.driver && id == bk_status_ids &&
	    bk_status_fixture(spi))
		return &bk_status_binding;
#endif
	return NULL;
}

static int bk_temp_call(struct bk_spi_temp *temp, u8 entry, s32 *value)
{
	if (temp->binding == &bk_temp_binding)
		return bk_temp_run(temp, entry, BK_BUS_SPI, 0, value);
#ifdef BK_SPI_STATUS_TEST
	if (temp->binding == &bk_status_binding)
		return bk_status_run(temp, entry, BK_BUS_SPI, 0, value);
#endif
	return -ENODEV;
}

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
	ret = bk_temp_call(temp, BK_ENTRY_READ_TEMP, &sample);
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
	const struct bk_temp_binding *binding = bk_temp_match(spi);
	struct bk_spi_temp *temp;
	s32 value;
	int ret;

	/* A driver override can bypass the bus ID table. */
	if (!binding)
		return -ENODEV;
	if (spi->mode != SPI_MODE_0 || spi->bits_per_word != 8)
		return -EOPNOTSUPP;

	temp = devm_kzalloc(&spi->dev, sizeof(*temp), GFP_KERNEL);
	if (!temp)
		return -ENOMEM;
	temp->binding = binding;
	temp->spi = spi;
	temp->gpio.dev = &spi->dev;
	mutex_init(&temp->lock);
	spi_set_drvdata(spi, temp);

	ret = bk_temp_call(temp, BK_ENTRY_PROBE, &value);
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

MODULE_DEVICE_TABLE(spi, bk_temp_ids);
module_spi_driver(bk_temp_driver);

MODULE_DESCRIPTION("Blood synthetic SPI temperature sensor with GPIO handshaking");
MODULE_LICENSE("GPL");

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_SPI_GPIO_KUNIT_TEST)
#include "kunit.c"
#endif

#ifdef BK_SPI_STATUS_TEST
/* No binding to a board device, even with a matching modalias. */
static bool bk_status_fixture(struct spi_device *spi)
{
	struct spi_controller *host = spi->controller;

	return host->setup == bk_host_setup && host->transfer_one_message == bk_host_message &&
	       spi->controller_data && spi->controller_data == spi_controller_get_devdata(host);
}

builtin_driver(bk_status_driver, spi_register_driver);
#endif
