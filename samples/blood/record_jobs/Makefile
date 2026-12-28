# SPDX-License-Identifier: GPL-2.0-only
ifeq ($(CONFIG_SAMPLE_BLOOD_RECORD_VECTOR_KUNIT_TEST),y)
obj-y += policy.o
blood-object := policy.o
blood-entry := blood_record_jobs.bk_record_jobs_v1
blood-symbol := bk_record_jobs_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
