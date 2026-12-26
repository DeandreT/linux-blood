/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_GPIO_H
#define _LINUX_BLOOD_GPIO_H

#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>

/* Embed in zeroed, device-managed state. Serialize all users before release. */
struct bk_gpio {
	struct device *dev;
	struct gpio_desc *ready;
	struct gpio_desc *enable;
};

static inline int bk_gpio_acquire_ready(struct bk_gpio *gpio)
{
	struct gpio_desc *desc;

	if (gpio->ready)
		return -EPROTO;
	desc = devm_gpiod_get(gpio->dev, "ready", GPIOD_IN);
	if (IS_ERR(desc))
		return PTR_ERR(desc);
	gpio->ready = desc;
	return 0;
}

static inline int bk_gpio_get_ready(struct bk_gpio *gpio)
{
	int ret;

	if (!gpio->ready)
		return -EPROTO;
	ret = gpiod_get_value_cansleep(gpio->ready);
	return ret > 1 ? -EPROTO : ret;
}

static inline int bk_gpio_set_enable(struct bk_gpio *gpio, bool active)
{
	if (!gpio->enable)
		return -EPROTO;
	return gpiod_set_value_cansleep(gpio->enable, active);
}

static inline void bk_gpio_restore(void *data)
{
	struct bk_gpio *gpio = data;
	int ret;

	/* Shutdown may already have restored the line before devres runs. */
	if (!gpio->enable)
		return;
	ret = bk_gpio_set_enable(gpio, false);
	if (ret)
		dev_warn(gpio->dev, "failed to deassert enable: %d\n", ret);
	gpio->enable = NULL;
}

static inline int bk_gpio_acquire_enable(struct bk_gpio *gpio)
{
	struct gpio_desc *desc;

	if (gpio->enable)
		return -EPROTO;
	desc = devm_gpiod_get(gpio->dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(desc))
		return PTR_ERR(desc);
	gpio->enable = desc;
	return devm_add_action_or_reset(gpio->dev, bk_gpio_restore, gpio);
}

#endif /* _LINUX_BLOOD_GPIO_H */
