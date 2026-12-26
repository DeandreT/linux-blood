# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_I2C_HWMON) += blood_i2c_hwmon.o
blood_i2c_hwmon-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_I2C_HWMON
blood-object := policy.o
blood-entry := blood_i2c_hwmon.bk_i2c_hwmon_step_v1
blood-symbol := bk_i2c_hwmon_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
