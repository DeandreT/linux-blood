# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_DEVICES) += blood_device_sample.o
blood_device_sample-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_DEVICES
blood-object := policy.o
blood-entry := blood_device_sample.bk_devices_step_v1
blood-symbol := bk_devices_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
