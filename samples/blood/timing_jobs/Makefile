# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_BLOOD_TIMING_KUNIT_TEST) += blood_timing_jobs.o
blood_timing_jobs-y := tests.o policy.o

ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_timing_jobs.bk_timing_jobs_step_v1
blood-symbol := bk_timing_jobs_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
