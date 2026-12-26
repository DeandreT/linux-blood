# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_CONTROL_DEBUG_KUNIT_TEST) += bk_debug.o
bk_debug-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_CONTROL_DEBUG_KUNIT_TEST
blood-object := policy.o
blood-entry := bk_debug.bk_debug_step_v1
blood-symbol := bk_debug_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
