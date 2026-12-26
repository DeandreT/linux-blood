# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_POWER_KUNIT_TEST) += blood_power_drive.o
blood_power_drive-y := policy.o

ifdef CONFIG_SAMPLE_BLOOD_POWER_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_power_drive.bk_drive_step_v1
blood-symbol := bk_drive_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
