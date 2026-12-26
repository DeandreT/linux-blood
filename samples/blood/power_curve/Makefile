# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_POWER_KUNIT_TEST) += blood_power_curve.o
blood_power_curve-y := policy.o

ifdef CONFIG_SAMPLE_BLOOD_POWER_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_power_curve.bk_curve_step_v1
blood-symbol := bk_curve_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
