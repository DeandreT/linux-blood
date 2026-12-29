# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_LOGGING_KUNIT_TEST) += blood_logging.o
blood_logging-y := tests.o events.o offset.o status.o
CFLAGS_tests.o += -Werror=format
CFLAGS_events.o += -Werror=format

# Live owner . scalar view . existing sample policy. Each tuple owns one site.
clean-files += blood-life-sites.h
ifeq ($(CONFIG_SAMPLE_BLOOD_LIFE_LOG_KUNIT_TEST),y)
override blood-life-logs := series.default.status series.other.status \
			    palette.default.offset palette.other.offset
include $(srctree)/scripts/Makefile.blood-life-log
endif

# Keep both flat packages in one link unit, including for the module variant.
bkl-adapter := $(srctree)/scripts/blood/compile.py
bkl-api := $(abspath $(srctree)/blood/kernel)
bkl-key = $(basename $(notdir $@))
bkl-symbol = bk_$(bkl-key)_log_v1
bkl-src = $(abspath $(src)/$(bkl-key))
bkl-members = $(sort $(wildcard $(bkl-api)/*.blood $(bkl-src)/*.blood))
quiet_cmd_bkl = BLOOD   $(quiet_modtag) $@
      cmd_bkl = BLOOD_SOURCES='$(call escsq,$(bkl-members))' \
	$(PYTHON3) $(bkl-adapter) --config "$(abspath include/config/auto.conf)" \
	--blood "$(or $(filter /%,$(BLOODC)),$(error BLOODC must be absolute))" \
	--clang "$(CC)" --kernel-api "$(bkl-api)" --package "$(bkl-src)" \
	--entry blood_$(bkl-key).$(bkl-symbol) --symbol $(bkl-symbol) \
	--output "$@" $(cmd_objtool)

define rule_bkl
	$(call cmd_and_savecmd,bkl)
	$(call cmd,gen_objtooldep)
endef

$(obj)/offset.o: $(src)/offset/policy.blood $(src)/offset/package.blood $(wildcard $(src)/offset/*.blood)
$(obj)/status.o: $(src)/status/policy.blood $(src)/status/package.blood $(wildcard $(src)/status/*.blood)
$(obj)/offset.o $(obj)/status.o: $(bkl-adapter) $(kbuild-file) \
		$(bkl-api)/package.blood $(wildcard $(bkl-api)/*.blood) \
		$(filter /%,$(BLOODC)) $(shell command -v "$(CC)") include/config/auto.conf FORCE
	$(call if_changed_rule,bkl)
