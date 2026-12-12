# SPDX-License-Identifier: GPL-2.0-only
# Top-level OPLUS external-module build for the verified SM8250 5.15 core.
# KDIR is the shared core O= output; CORE_SRC is the matching source tree.

include $(CURDIR)/../OplusKernelEnvConfig.mk

ifeq ($(strip $(KDIR)),)
$(error KDIR must name the verified core O= output)
endif
ifeq ($(strip $(CORE_SRC)),)
$(error CORE_SRC must name the matching kernel source tree)
endif
ifeq ($(strip $(OUT_MODS)),)
$(error OUT_MODS must name the target-specific module artifact directory)
endif

LLVM ?= 1
ARCH ?= arm64
CROSS_COMPILE ?= aarch64-linux-gnu-

OPLUS_SUBDIRS :=
ifeq ($(OPLUS_FEATURE_KMSG_WB),yes)
OPLUS_SUBDIRS += kmsg_wb
endif
ifneq ($(OPLUS_SUBDIRS),kmsg_wb)
$(error this unified build currently supports only the kmsg_wb module)
endif

.PHONY: all clean $(OPLUS_SUBDIRS)

all: $(OPLUS_SUBDIRS)

$(OPLUS_SUBDIRS):
	@mkdir -p "$(OUT_MODS)"
	$(MAKE) -C "$(CORE_SRC)" O="$(KDIR)" M="$(CURDIR)/$@" \
		ARCH=$(ARCH) LLVM=$(LLVM) LLVM_IAS=1 CROSS_COMPILE=$(CROSS_COMPILE) \
		OPLUS_TARGET="$(OPLUS_TARGET)" \
		OPLUS_PROJECT_ID="$(OPLUS_PROJECT_ID)" \
		modules
	@test -s "$(CURDIR)/$@/oplus_kmsg_wb.ko"
	@test -f "$(CURDIR)/$@/Module.symvers"
	@cp -f "$(CURDIR)/$@/oplus_kmsg_wb.ko" "$(OUT_MODS)/"
	@cp -f "$(CURDIR)/$@/Module.symvers" "$(OUT_MODS)/"

clean:
	@for d in $(OPLUS_SUBDIRS); do \
		$(MAKE) -C "$(CORE_SRC)" O="$(KDIR)" M="$(CURDIR)/$$d" \
			ARCH=$(ARCH) LLVM=$(LLVM) LLVM_IAS=1 CROSS_COMPILE=$(CROSS_COMPILE) clean; \
	done
