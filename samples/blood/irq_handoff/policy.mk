# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_IRQ_HANDOFF_KUNIT_TEST) += policy.o
ifdef CONFIG_SAMPLE_BLOOD_IRQ_HANDOFF_KUNIT_TEST
blood-object := policy.o
blood-symbol := bk_$(handoff-name)_v1
blood-entry := $(handoff-name).$(blood-symbol)
blood-kernel-api := y
include $(srctree)/scripts/Makefile.blood

handoff-check := $(srctree)/samples/blood/irq_handoff/check_handoff.py
PHONY += $(obj)/handoff-contract
$(obj)/handoff-contract:
	$(Q)$(PYTHON3) -ISB $(handoff-check) "$(src)" $(handoff-name)

$(obj)/policy.o: $(srctree)/samples/blood/irq_handoff/policy.mk | $(obj)/handoff-contract
endif
