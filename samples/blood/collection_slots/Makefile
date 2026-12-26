# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST) += blood_slots.o
blood_slots-y := policy.o

ifdef CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_slots.bk_slots_step_v1
blood-symbol := bk_slots_step_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
