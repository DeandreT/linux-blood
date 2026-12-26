# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK) += blood_platform_work.o
blood_platform_work-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_PLATFORM_WORK
blood-object := policy.o
blood-kernel-api := y
blood-entry := blood_platform_work.bk_platform_work_step_v1
blood-symbol := bk_platform_work_step_v1
include $(srctree)/scripts/Makefile.blood
endif
