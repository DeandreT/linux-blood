/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_HWMON_H
#define _LINUX_BLOOD_HWMON_H

#include <linux/err.h>
#include <linux/hwmon.h>

/* File-scope initializer: channel metadata and callbacks live with the driver. */
#define BK_HWMON_TEMP_CHIP(read_fn)					\
	{								\
		.ops = &(const struct hwmon_ops) {			\
			.visible = 0444, .read = (read_fn),		\
		},							\
		.info = (const struct hwmon_channel_info * const []) {	\
			HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT), NULL,	\
		},							\
	}

static inline bool bk_hwmon_temp_input(enum hwmon_sensor_types type, u32 attr,
				       int channel)
{
	return type == hwmon_temp && attr == hwmon_temp_input && channel == 0;
}

/* Register after state initialization, outside any lock taken by read(). */
static inline int bk_devm_hwmon_publish_temp(struct device *parent, const char *name,
					     void *state, const struct hwmon_chip_info *chip)
{
	struct device *hwdev;

	hwdev = devm_hwmon_device_register_with_info(parent, name, state, chip, NULL);
	return PTR_ERR_OR_ZERO(hwdev);
}

#endif /* _LINUX_BLOOD_HWMON_H */
