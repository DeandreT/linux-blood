# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_CONTROL_CONFIG_KUNIT_TEST) += bk_config.o
bk_config-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_CONTROL_CONFIG_KUNIT_TEST
blood-object := policy.o
blood-entry := bk_config.bk_config_step_v1
blood-symbol := bk_config_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
