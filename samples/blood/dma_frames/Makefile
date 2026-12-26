# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_INTERRUPTS_KUNIT_TEST) += policy.o
ifdef CONFIG_SAMPLE_BLOOD_INTERRUPTS_KUNIT_TEST
blood-object := policy.o
blood-entry := blood_dma_frames.bk_dma_frames_v1
blood-symbol := bk_dma_frames_v1
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood
endif
