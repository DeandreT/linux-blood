# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_BLOOD_TIMING_KUNIT_TEST) += blood_timing_clock.o
blood_timing_clock-y := tests.o policy.o

ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_timing_clock.bk_timing_clock_step_v1
blood-symbol := bk_timing_clock_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
