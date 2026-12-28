# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_BLOCK_KUNIT_TEST) += policy.o
ifdef CONFIG_SAMPLE_BLOOD_BLOCK_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_block_scratch.bk_scratch_v1
blood-symbol := bk_scratch_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
