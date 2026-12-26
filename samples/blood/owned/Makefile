# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_OWNED) += blood_owned.o
blood_owned-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_OWNED
blood-object := policy.o
blood-entry := blood_owned.bk_owned_step_v1
blood-symbol := bk_owned_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
