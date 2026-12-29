# SPDX-License-Identifier: GPL-2.0-only
clean-files += therm.stamp therm-gen/selected.h

ifeq ($(CONFIG_SAMPLE_BLOOD_THERM_READ_KUNIT_TEST),y)
ifneq ($(filter y m,$(CONFIG_SAMPLE_BLOOD_SPI_GPIO) $(CONFIG_SAMPLE_BLOOD_SPI_GPIO_KUNIT_TEST)),)
$(error The scalar thermometer and original SPI owners share export names)
endif

obj-y += tests.o policy.o
targets += therm.stamp
CFLAGS_tests.o += -DTHERM_HEADER='"$(abspath $(obj)/therm-gen/selected.h)"'

therm-api := $(abspath $(srctree)/blood/kernel)
therm-leaves := $(addprefix $(srctree)/samples/blood/,spi_gpio spi_status)
therm-inputs := $(src)/profile.json $(src)/select_profile.py $(kbuild-file) \
	$(srctree)/scripts/blood/register.py $(wildcard $(addsuffix /*.blood,$(therm-leaves)))
therm-tool = $(PYTHON3) -I -B $(src)/select_profile.py $(obj)/therm-gen

# One writer. Both object paths verify even on an incremental visit.
quiet_cmd_therm_gen = THERM   $@
      cmd_therm_gen = $(therm-tool) generate && touch $@
quiet_cmd_therm_verify = VERIFY  $@
      cmd_therm_verify = $(therm-tool) verify

define therm_generate_or_verify
	$(if $(if-changed-cond),$(cmd_and_savecmd),$(call cmd,therm_verify))
endef

$(obj)/therm.stamp: $(therm-inputs) FORCE
	$(call therm_generate_or_verify,therm_gen)

$(obj)/tests.o: $(obj)/therm.stamp

# The original packages live outside $(src). Use the same scalar compiler,
# API membership tracking and objtool rule as scripts/Makefile.blood.
therm-sources := $(sort $(wildcard $(therm-api)/*.blood))
quiet_cmd_therm_policy = BLOOD   $@
      cmd_therm_policy = BLOOD_SOURCES='$(call escsq,$(therm-sources))' \
	$(therm-tool) compile \
	--blood "$(or $(filter /%,$(BLOODC)),$(error Set BLOODC to an absolute path))" \
	--clang "$(CC)" --config "$(abspath include/config/auto.conf)" \
	--kernel-api "$(therm-api)" --output "$@" $(cmd_objtool)

define rule_therm_policy
	$(call cmd_and_savecmd,therm_policy)
	$(call cmd,gen_objtooldep)
endef

$(obj)/policy.o: $(obj)/therm.stamp $(srctree)/scripts/blood/compile.py \
		$(therm-sources) $(filter /%,$(BLOODC)) $(shell command -v "$(CC)") \
		include/config/auto.conf FORCE
	$(call if_changed_rule,therm_policy)
endif
