# SPDX-License-Identifier: GPL-2.0-only
# Standalone SM8250 (Kona) Device Tree build (OnePlus 11 style out-of-tree layout)

SRCTREE        ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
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
	kona-v2.1-21619.dtb

.PHONY: all clean $(TARGETS)

all: $(TARGETS)

define BUILD_DTB_RULE
$(1): $(OUT_DIR)/$(1)
$(OUT_DIR)/$(1): $(DT_ROOT)/oplus/$(2)/$(1:.dtb=.dts)
	@mkdir -p $(OUT_DIR)
	$(CPP) -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
		$(DT_INCLUDES) $(EXTRA_CPPFLAGS) \
		$$< -o $(OUT_DIR)/$(1:.dtb=.pp.dts)
	$(DTC) $(DTC_FLAGS) -I dts -O dtb -o $$@ $(OUT_DIR)/$(1:.dtb=.pp.dts)
endef

$(eval $(call BUILD_DTB_RULE,kona-v2.1-20061.dtb,20061))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-19805.dtb,19805))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-19811.dtb,19811))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-19821.dtb,19821))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-19855.dtb,19855))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-20809.dtb,20809))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-20828.dtb,20828))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-21615.dtb,21615))
$(eval $(call BUILD_DTB_RULE,kona-v2.1-21619.dtb,21619))

clean:
	rm -rf $(OUT_DIR)/*.dtb $(OUT_DIR)/*.pp.dts
