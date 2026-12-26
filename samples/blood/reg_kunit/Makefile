# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_BLOOD_REG_KUNIT_TEST) += blood_reg_test.o
blood_reg_test-y := tests.o policy.o

ifdef CONFIG_BLOOD_REG_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_reg_test.bk_reg_test_step_v1
blood-symbol := bk_reg_test_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
