# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_KUNIT_TEST) += blood_kunit.o
blood_kunit-y := tests.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_kunit.bk_kunit_step_v1
blood-symbol := bk_kunit_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
