# SPDX-License-Identifier: GPL-2.0-only
obj-y += policy.o tests.o
obj-$(CONFIG_SAMPLE_BLOOD_DEFERRED_UPDATE_KUNIT_TEST) += updates.o
blood-object := policy.o
blood-entry := blood_stock.bk_stock_order
blood-symbol := bk_stock_order
include $(srctree)/scripts/Makefile.blood
