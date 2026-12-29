# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_BITMAP_IDS_KUNIT_TEST) += blood_id_offer.o
blood_id_offer-y := policy.o

ifdef CONFIG_SAMPLE_BLOOD_BITMAP_IDS_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_id_offer.bk_id_offer_v1
blood-symbol := bk_id_offer_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
