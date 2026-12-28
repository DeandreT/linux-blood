# SPDX-License-Identifier: GPL-2.0-only
clean-files += policy.calls.json policy.pending policy.pre-objtool policy.su runtime.su tests.su

ifeq ($(CONFIG_SAMPLE_BLOOD_DIRECT_RESOURCE),y)
obj-y += blood_direct_resource.o
blood_direct_resource-y := runtime.o policy.o tests.o
blood-runtime := runtime
blood-policies := policy
blood-local := resource.h package.blood policy.blood
include $(srctree)/scripts/Makefile.blood-calls
endif
