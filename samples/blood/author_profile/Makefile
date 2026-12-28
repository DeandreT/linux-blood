# SPDX-License-Identifier: GPL-2.0-only
clean-files += alarm.calls.json alarm.pending budget.calls.json budget.pending
clean-files += alarm.pre-objtool budget.pre-objtool
clean-files += alarm.su budget.su scope.su tests.su

ifeq ($(CONFIG_SAMPLE_BLOOD_SCOPED_VALUE),y)
obj-y += blood_scoped_value.o
blood_scoped_value-y := scope.o tests.o alarm.o budget.o
blood-runtime := scope
blood-policies := alarm budget
blood-local := scope.h fixture.h
include $(srctree)/scripts/Makefile.blood-calls
endif
