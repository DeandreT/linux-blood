// SPDX-License-Identifier: GPL-2.0-only
/* Included by glue.c. Only the GPIO provider and SPI controller are simulated. */
#include <kunit/device.h>
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/device/class.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/gpio/property.h>
#include <linux/limits.h>
#include <linux/string.h>
#include <linux/unaligned.h>

enum bk_test_line {
	BK_READY,
	BK_ENABLE,
	BK_LINES,
};

/* Bind both lines by node identity, independent of bus and GPIO numbering. */
static const struct software_node bk_lines = {
	.name = "blood-spi-gpio-lines",
};

static const struct property_entry bk_sensor_props[] = {
	PROPERTY_ENTRY_GPIO("ready-gpios", &bk_lines, BK_READY, GPIO_ACTIVE_HIGH),
	PROPERTY_ENTRY_GPIO("enable-gpios", &bk_lines, BK_ENABLE, GPIO_ACTIVE_LOW),
	{}
};

static const struct software_node bk_sensor = {
	.name = "blood-spi-gpio-sensor",
	.properties = bk_sensor_props,
};

struct bk_fixture {
	struct gpio_chip chip;
	struct spi_controller *host;
	struct spi_device *spi;
	unsigned int requests[BK_LINES];
	unsigned int frees[BK_LINES];
	bool status_client;
	bool reject_enable;
	bool fail_assert;
	bool enabled;
	bool unsafe_free;
	unsigned int assertions;
	unsigned int restores;
	int ready;
	unsigned int messages;
	int spi_error;
	u16 word;
};

static int bk_line_request(struct gpio_chip *chip, unsigned int offset)
{
	struct bk_fixture *f = gpiochip_get_data(chip);

	f->requests[offset]++;
	if (offset == BK_ENABLE && f->reject_enable)
		return -EBUSY;
	return 0;
}

static void bk_line_free(struct gpio_chip *chip, unsigned int offset)
{
	struct bk_fixture *f = gpiochip_get_data(chip);

	if (f->enabled || f->restores != f->assertions)
		f->unsafe_free = true;
	f->frees[offset]++;
}

static int bk_line_input(struct gpio_chip *chip, unsigned int offset)
{
	return offset == BK_READY ? 0 : -EINVAL;
}

static int bk_line_output(struct gpio_chip *chip, unsigned int offset, int value)
{
	/* An active-low enable must start physically high. */
	return offset == BK_ENABLE && value == 1 ? 0 : -EINVAL;
}

static int bk_line_get(struct gpio_chip *chip, unsigned int offset)
{
	struct bk_fixture *f = gpiochip_get_data(chip);

	return offset == BK_READY ? f->ready : !f->enabled;
}

static int bk_line_set(struct gpio_chip *chip, unsigned int offset, int value)
{
	struct bk_fixture *f = gpiochip_get_data(chip);

	if (offset != BK_ENABLE)
		return -EINVAL;
	f->enabled = !value;
	if (f->enabled) {
		f->assertions++;
		/* The write took effect, but the provider reported an error. */
		if (f->fail_assert)
			return -EIO;
	} else {
		f->restores++;
	}
	return 0;
}

static int bk_host_setup(struct spi_device *spi)
{
	/* Reject unrelated board entries even if the dynamic bus number matches. */
	return spi->controller_data == spi_controller_get_devdata(spi->controller) ?
	       0 : -ENODEV;
}

static int bk_host_message(struct spi_controller *host, struct spi_message *msg)
{
	struct bk_fixture *f = spi_controller_get_devdata(host);
	struct spi_transfer *tx, *rx;

	f->messages++;
	msg->status = -EPROTO;
	if (msg->spi != f->spi || !f->enabled || f->ready != 1 ||
	    list_count_nodes(&msg->transfers) != 2)
		goto done;
	tx = list_first_entry(&msg->transfers, struct spi_transfer, transfer_list);
	rx = list_last_entry(&msg->transfers, struct spi_transfer, transfer_list);
	if (!tx->tx_buf || tx->rx_buf || tx->len != 1 || tx->cs_change ||
	    *(const u8 *)tx->tx_buf != (f->status_client ? 0x02 : 0x01) ||
	    !rx->rx_buf || rx->tx_buf || rx->len != 2)
		goto done;

	msg->status = f->spi_error;
	if (!msg->status) {
		put_unaligned_be16(f->word, rx->rx_buf);
		msg->actual_length = 3;
	}
done:
	spi_finalize_current_message(host);
	return 0;
}

KUNIT_DEFINE_ACTION_WRAPPER(bk_unregister_spi, spi_unregister_device, struct spi_device *)

static void bk_unregister_lines(void *unused)
{
	software_node_unregister(&bk_lines);
}

static int bk_fixture_init(struct kunit *test)
{
	struct device *parent;
	struct bk_fixture *f;
	int ret;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	test->priv = f;
	parent = kunit_device_register(test, "blood-spi-gpio");
	if (IS_ERR(parent))
		return PTR_ERR(parent);

	/* Unwind in reverse: client, controller, GPIO chip, then provider node. */
	ret = software_node_register(&bk_lines);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(parent, bk_unregister_lines, NULL);
	if (ret)
		return ret;

	f->chip = (struct gpio_chip) {
		.parent = parent,
		.fwnode = software_node_fwnode(&bk_lines),
		.label = dev_name(parent),
		.base = -1,
		.ngpio = BK_LINES,
		.can_sleep = true,
		.request = bk_line_request,
		.free = bk_line_free,
		.direction_input = bk_line_input,
		.direction_output = bk_line_output,
		.get = bk_line_get,
		.set = bk_line_set,
	};
	ret = devm_gpiochip_add_data(parent, &f->chip, f);
	if (ret)
		return ret;

	f->host = devm_spi_alloc_host(parent, 0);
	if (!f->host)
		return -ENOMEM;
	spi_controller_set_devdata(f->host, f);
	f->host->setup = bk_host_setup;
	f->host->transfer_one_message = bk_host_message;
	return devm_spi_register_controller(parent, f->host);
}

static void bk_add_client(struct kunit *test)
{
	struct bk_fixture *f = test->priv;
	struct spi_board_info info = {
		.modalias = BK_SPI_TEMP_ID,
		.swnode = &bk_sensor,
		.max_speed_hz = 1000000,
		.controller_data = f,
	};

	if (f->status_client)
		strscpy(info.modalias, "blood-spi-status", sizeof(info.modalias));
	f->spi = spi_new_device(f->host, &info);
	KUNIT_ASSERT_NOT_NULL(test, f->spi);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_unregister_spi, f->spi), 0);
}

static void bk_expect_unbound(struct kunit *test)
{
	struct bk_fixture *f = test->priv;
	struct device *child = device_find_any_child(&f->spi->dev);

	KUNIT_EXPECT_NULL(test, child);
	put_device(child);
	KUNIT_EXPECT_NULL(test, f->spi->dev.driver);
	KUNIT_EXPECT_NULL(test, spi_get_drvdata(f->spi));
	KUNIT_EXPECT_FALSE(test, f->enabled);
	KUNIT_EXPECT_FALSE(test, f->unsafe_free);
	KUNIT_EXPECT_EQ(test, f->frees[BK_READY], 1U);
	KUNIT_EXPECT_EQ(test, f->frees[BK_ENABLE], f->reject_enable ? 0U : 1U);
	KUNIT_EXPECT_EQ(test, f->restores, f->assertions);
}

/* Hold the device binding across the callback, never across unbind. */
static int bk_read_input(struct bk_fixture *f, long *value)
{
	struct device *dev = &f->spi->dev;
	struct device *child;
	int ret = -ENOENT; /* Only the callback may report -ENODEV. */

	guard(device)(dev);
	if (dev->driver != (f->status_client ? &bk_status_driver.driver : &bk_temp_driver.driver) ||
	    !spi_get_drvdata(f->spi))
		return ret;
	child = device_find_any_child(dev);
	if (!child)
		return ret;
	if (child->class && !strcmp(child->class->name, "hwmon") &&
	    dev_get_drvdata(child) == spi_get_drvdata(f->spi)) {
		guard(hwmon_lock)(child);
		ret = bk_temp_chip.ops->read(child, hwmon_temp, hwmon_temp_input, 0, value);
	}
	put_device(child);
	return ret;
}

static void bk_acquire_rollback_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;

	f->reject_enable = true;
	bk_add_client(test);
	KUNIT_EXPECT_EQ(test, f->requests[BK_READY], 1U);
	KUNIT_EXPECT_EQ(test, f->requests[BK_ENABLE], 1U);
	KUNIT_EXPECT_EQ(test, f->assertions, 0U);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
	bk_expect_unbound(test);
}

static void bk_assert_rollback_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;

	f->fail_assert = true;
	bk_add_client(test);
	KUNIT_EXPECT_EQ(test, f->assertions, 1U);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
	bk_expect_unbound(test);
}

static void bk_ready_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;
	long value = LONG_MAX;

	bk_add_client(test);
	KUNIT_ASSERT_TRUE(test, f->enabled);
	KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), -EAGAIN);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
	f->ready = -EIO;
	KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), -EIO);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
}

static void bk_be16_test(struct kunit *test)
{
	static const struct {
		u16 word;
		int error;
		long value;
	} samples[] = {
		{ 0x09c4, 0, 25000 },
		{ 0xff85, 0, -1230 },
		{ 0xffff, 0, -10 },
		{ 0xf060, 0, -40000 },
		{ 0x30d4, 0, 125000 },
		{ 0xf05f, -ERANGE, LONG_MAX },
		{ 0x30d5, -ERANGE, LONG_MAX },
	};
	struct bk_fixture *f = test->priv;
	unsigned int i;
	long value;

	bk_add_client(test);
	f->ready = 1;
	for (i = 0; i < ARRAY_SIZE(samples); i++) {
		value = LONG_MAX;
		f->word = samples[i].word;
		KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), samples[i].error);
		KUNIT_EXPECT_EQ_MSG(test, value, samples[i].value, "word %#x", f->word);
		KUNIT_EXPECT_EQ(test, f->messages, i + 1);
	}
	value = LONG_MAX;
	f->spi_error = -EREMOTEIO;
	KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, f->messages, i + 1);
}

static void bk_unbind_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;
	long value = LONG_MAX;

	bk_add_client(test);
	f->ready = 1;
	KUNIT_ASSERT_EQ(test, bk_read_input(f, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0L);
	KUNIT_EXPECT_EQ(test, f->assertions, 1U);
	KUNIT_EXPECT_EQ(test, f->restores, 0U);
	device_release_driver(&f->spi->dev);
	bk_expect_unbound(test);
	KUNIT_EXPECT_EQ(test, f->messages, 1U);
}

static void bk_shutdown_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;
	long value = LONG_MAX;

	bk_add_client(test);
	KUNIT_ASSERT_PTR_EQ(test, f->spi->dev.driver, &bk_temp_driver.driver);
	KUNIT_ASSERT_TRUE(test, f->enabled);
	scoped_guard(device, &f->spi->dev)
		bk_temp_driver.shutdown(f->spi);
	KUNIT_EXPECT_FALSE(test, f->enabled);
	KUNIT_EXPECT_EQ(test, f->restores, 1U);
	KUNIT_EXPECT_EQ(test, f->frees[BK_ENABLE], 0U);
	f->ready = 1;
	KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), -ENODEV);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
	device_release_driver(&f->spi->dev);
	bk_expect_unbound(test);
}

/* Exercise the real ready edge, then change only the command at PC 1. */
static void bk_check_command(struct kunit *test, u8 opposite)
{
	struct bk_fixture *f = test->priv;
	struct bk_call call = { .entry = BK_ENTRY_READ_TEMP, .bus = BK_BUS_SPI };
	struct bk_request ready = {
		.op = BK_OP_GPIO_GET, .role = BK_ROLE_READY, .resume = 1,
	};
	struct bk_request read = {
		.op = BK_OP_SPI_READ_BE16, .role = BK_ROLE_SPI, .resume = 2, .arg = opposite,
	};
	struct device_driver *driver = f->status_client ? &bk_status_driver.driver :
							 &bk_temp_driver.driver;
	struct bk_spi_temp *temp;
	int ret;

	guard(device)(&f->spi->dev);
	KUNIT_EXPECT_PTR_EQ(test, f->spi->dev.driver, driver);
	if (f->spi->dev.driver != driver)
		return;
	temp = spi_get_drvdata(f->spi);
	KUNIT_EXPECT_NOT_NULL(test, temp);
	if (!temp)
		return;
	KUNIT_EXPECT_PTR_EQ(test, temp->binding,
			    f->status_client ? &bk_status_binding : &bk_temp_binding);
	guard(mutex)(&temp->lock);
	KUNIT_EXPECT_TRUE(test, temp->online);
	if (!temp->online)
		return;
	ret = bk_temp_dispatch(temp, &call, &ready);
	KUNIT_EXPECT_EQ(test, ret, 1);
	if (ret != 1)
		return;
	bk_resume(&call, &ready, ret);
	KUNIT_EXPECT_EQ(test, bk_temp_dispatch(temp, &call, &read), -EPROTO);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
}

static void bk_temp_command_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;

	bk_add_client(test);
	f->ready = 1;
	bk_check_command(test, 0x02);
}

static void bk_status_rollback_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;

	f->status_client = true;
	f->fail_assert = true;
	bk_add_client(test);
	KUNIT_EXPECT_EQ(test, f->assertions, 1U);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
	bk_expect_unbound(test);
}

static void bk_status_io_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;
	long value = LONG_MAX;

	f->status_client = true;
	bk_add_client(test);
	KUNIT_ASSERT_TRUE(test, f->enabled);
	KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), -EAGAIN);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
	f->ready = -EIO;
	KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), -EIO);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
	f->ready = 1;
	bk_check_command(test, 0x01);
	f->spi_error = -EREMOTEIO;
	KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, f->messages, 1U);
}

static void bk_status_words_test(struct kunit *test)
{
	static const struct {
		u16 word;
		int error;
		long value;
	} samples[] = {
		{ 0xebf0, -ERANGE, LONG_MAX },
		{ 0xec00, 0, -40000 },
		{ 0xfff0, 0, -125 },
		{ 0x0000, 0, 0 },
		{ 0x0010, 0, 125 },
		{ 0x0c80, 0, 25000 },
		{ 0x3e80, 0, 125000 },
		{ 0x3e90, -ERANGE, LONG_MAX },
		{ 0x0001, -EIO, LONG_MAX },
		{ 0x8001, -EIO, LONG_MAX },
		{ 0x0002, -EPROTO, LONG_MAX },
		{ 0x0003, -EPROTO, LONG_MAX },
		{ 0xffff, -EPROTO, LONG_MAX },
	};
	struct bk_fixture *f = test->priv;
	unsigned int i;

	f->status_client = true;
	bk_add_client(test);
	f->ready = 1;
	for (i = 0; i < ARRAY_SIZE(samples); i++) {
		long value = LONG_MAX;

		f->word = samples[i].word;
		KUNIT_EXPECT_EQ_MSG(test, bk_read_input(f, &value), samples[i].error,
				    "word %#x", f->word);
		KUNIT_EXPECT_EQ_MSG(test, value, samples[i].value, "word %#x", f->word);
		KUNIT_EXPECT_EQ(test, f->messages, i + 1);
	}
	device_release_driver(&f->spi->dev);
	bk_expect_unbound(test);
}

static void bk_status_shutdown_test(struct kunit *test)
{
	struct bk_fixture *f = test->priv;
	long value = LONG_MAX;

	f->status_client = true;
	bk_add_client(test);
	KUNIT_ASSERT_PTR_EQ(test, f->spi->dev.driver, &bk_status_driver.driver);
	KUNIT_ASSERT_TRUE(test, f->enabled);
	scoped_guard(device, &f->spi->dev)
		bk_status_driver.shutdown(f->spi);
	KUNIT_EXPECT_FALSE(test, f->enabled);
	KUNIT_EXPECT_EQ(test, f->restores, 1U);
	f->ready = 1;
	KUNIT_EXPECT_EQ(test, bk_read_input(f, &value), -ENODEV);
	KUNIT_EXPECT_EQ(test, value, LONG_MAX);
	KUNIT_EXPECT_EQ(test, f->messages, 0U);
	KUNIT_EXPECT_EQ(test, f->frees[BK_READY], 0U);
	KUNIT_EXPECT_EQ(test, f->frees[BK_ENABLE], 0U);
	device_release_driver(&f->spi->dev);
	bk_expect_unbound(test);
}

static struct kunit_case bk_spi_gpio_cases[] = {
	KUNIT_CASE(bk_acquire_rollback_test),
	KUNIT_CASE(bk_assert_rollback_test),
	KUNIT_CASE(bk_ready_test),
	KUNIT_CASE(bk_be16_test),
	KUNIT_CASE(bk_unbind_test),
	KUNIT_CASE(bk_shutdown_test),
	KUNIT_CASE(bk_temp_command_test),
	KUNIT_CASE(bk_status_rollback_test),
	KUNIT_CASE(bk_status_io_test),
	KUNIT_CASE(bk_status_words_test),
	KUNIT_CASE(bk_status_shutdown_test),
	{}
};

static struct kunit_suite bk_spi_gpio_suite = {
	.name = "blood-spi-gpio",
	.init = bk_fixture_init,
	.test_cases = bk_spi_gpio_cases,
};
kunit_test_suite(bk_spi_gpio_suite);
