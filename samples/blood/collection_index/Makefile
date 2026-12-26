# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST) += blood_index.o
blood_index-y := policy.o

ifdef CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_index.bk_index_step_v1
blood-symbol := bk_index_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
