# SPDX-License-Identifier: GPL-2.0-only
clean-files += boundary.c
life-mode := $(CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST)
obj-$(life-mode) += blood_palette.o
blood_palette-y := boundary.o policy.o
blood-symbol := bk_palette_step_v1
blood-entry := blood_palette.bk_palette_step_v1
include $(srctree)/scripts/Makefile.blood-lifecycle
