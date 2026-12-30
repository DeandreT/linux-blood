# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_FILE_OFFSET_KUNIT_TEST) += policy.o tests.o
ifdef CONFIG_SAMPLE_BLOOD_FILE_OFFSET_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_file_offset.bk_file_offset_v1
blood-symbol := bk_file_offset_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
