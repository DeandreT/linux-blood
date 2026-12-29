# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_BITMAP_IDS_KUNIT_TEST) += blood_id_capacity.o
blood_id_capacity-y := policy.o

ifdef CONFIG_SAMPLE_BLOOD_BITMAP_IDS_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_id_capacity.bk_id_capacity_v1
blood-symbol := bk_id_capacity_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
