# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_OWNED_KUNIT_TEST) += blood_owned_bytes.o
blood_owned_bytes-y := tests.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_OWNED_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_owned_bytes.bk_bytes_step_v1
blood-symbol := bk_bytes_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
