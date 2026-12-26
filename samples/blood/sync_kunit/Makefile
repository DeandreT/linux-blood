# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_BLOOD_SYNC_KUNIT_TEST) += blood_sync_test.o
blood_sync_test-y := tests.o policy.o

ifdef CONFIG_BLOOD_SYNC_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_sync_test.bk_sync_test_step_v1
blood-symbol := bk_sync_test_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
