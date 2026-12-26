# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_MINIMAL) += blood_minimal.o
blood_minimal-y := glue.o policy.o

ifdef CONFIG_SAMPLE_BLOOD_MINIMAL
blood-object := policy.o
blood-entry := blood_minimal.blood_hysteresis
blood-symbol := blood_hysteresis
include $(srctree)/scripts/Makefile.blood
endif
