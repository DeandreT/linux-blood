# SPDX-License-Identifier: GPL-2.0-only
blood-module := blood_numbers
blood-link := $(CONFIG_SAMPLE_BLOOD_FOUNDATIONS)
ifeq ($(CONFIG_SAMPLE_BLOOD_FOUNDATIONS_KUNIT_TEST),y)
CFLAGS_binding.o += -DBK_F_SAMPLE_TESTS
endif
include $(srctree)/scripts/Makefile.blood-foundations
