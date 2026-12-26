# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_PLATFORM_CLIENT) += blood_platform_client.o
blood_platform_client-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_PLATFORM_CLIENT
blood-object := policy.o
blood-entry := blood_platform_client.bk_platform_client_step_v1
blood-symbol := bk_platform_client_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
