# SPDX-License-Identifier: GPL-2.0-only
# Standalone SM8250 (Kona) Device Tree build (OnePlus 11 style out-of-tree layout)

SRCTREE        ?= $(abspath $(DT_ROOT)/..)
DT_ROOT        := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
OUT_DIR        ?= $(SRCTREE)/out/dtb
CPP            ?= cpp
DTC            ?= $(firstword $(wildcard $(KDIR)/scripts/dtc/dtc) $(wildcard $(SRCTREE)/out/core/scripts/dtc/dtc) dtc)
DTC_FLAGS      ?= -@ -q
EXTRA_CPPFLAGS ?=

DT_INCLUDES := \
	-I$(DT_ROOT)/include \
	-I$(SRCTREE)/qcom/include \
	-I$(SRCTREE)/include \
	-I$(DT_ROOT)/qcom

TARGETS := \
	kona-v2.1-20061.dtb \
	kona-v2.1-19805.dtb \
	kona-v2.1-19811.dtb \
	kona-v2.1-19821.dtb \
	kona-v2.1-19855.dtb \
	kona-v2.1-20809.dtb \
	kona-v2.1-20828.dtb \
	kona-v2.1-21615.dtb \
	kona-v2.1-21619.dtb \
	kona-v2.1-21623.dtb \
	kona-v2.1-21733.dtb

.PHONY: all clean $(TARGETS)
.DEFAULT_GOAL := all

.PHONY: FORCE
FORCE:

all: $(TARGETS)

# The preprocessor emits dependency files alongside each DTB.  DTS files use
# a large include graph, so depending only on the top-level .dts leaves stale
# DTBs after a shared .dtsi changes.  Missing dependency files are expected on
# the first build and are generated as a side effect of the CPP invocation.
DEPFILES := $(patsubst %.dtb,$(OUT_DIR)/%.d,$(TARGETS))
-include $(DEPFILES)

# A checked-in or copied DTB may predate this dependency-file scheme.  Create
# a missing .d before considering the DTB target so that the newly created file
# is newer and the first incremental build regenerates the DTB.
$(DEPFILES):
	@mkdir -p $(OUT_DIR)
	@touch $@

define BUILD_DTB_RULE
$(1): $(OUT_DIR)/$(1)
$(OUT_DIR)/$(1): $(DT_ROOT)/oplus/$(2)/$(1:.dtb=.dts) \
	$(OUT_DIR)/$(1:.dtb=.d) $(OUT_DIR)/$(1:.dtb=.flags)
	@mkdir -p $(OUT_DIR)
	$(CPP) -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
		-MMD -MP -MF $(OUT_DIR)/$(1:.dtb=.d) -MT $(OUT_DIR)/$(1) \
		$(DT_INCLUDES) $(EXTRA_CPPFLAGS) \
		$$< -o $(OUT_DIR)/$(1:.dtb=.pp.dts)
	$(DTC) $(DTC_FLAGS) -I dts -O dtb -o $$@ $(OUT_DIR)/$(1:.dtb=.pp.dts)
endef

# Keep command-line configuration changes incremental.  FORCE runs this
# comparison each invocation, while cmp preserves the stamp mtime when the
# effective CPP/DTC flags are unchanged.
$(OUT_DIR)/%.flags: FORCE
	@mkdir -p $(OUT_DIR)
	@tmp="$@.tmp"; \
	printf '%s\n' "$(CPP)" "$(DTC)" "$(DTC_FLAGS)" "$(EXTRA_CPPFLAGS)" > "$$tmp"; \
	if test -r "$@" && cmp -s "$$tmp" "$@"; then rm -f "$$tmp"; else mv -f "$$tmp" "$@"; fi

$(eval $(call BUILD_DTB_RULE,kona-v2.1-20061.dtb,20061))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-19805.dtb,19805))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-19811.dtb,19811))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-19821.dtb,19821))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-19855.dtb,19855))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-20809.dtb,20809))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-20828.dtb,20828))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-21615.dtb,21615))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-21619.dtb,21619))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-21623.dtb,21623))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-21733.dtb,21733))

clean:
	rm -f $(addprefix $(OUT_DIR)/,$(TARGETS) $(TARGETS:.dtb=.pp.dts) $(TARGETS:.dtb=.d) $(TARGETS:.dtb=.flags))
