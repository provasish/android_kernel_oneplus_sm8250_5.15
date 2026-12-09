# SPDX-License-Identifier: GPL-2.0-only
# Top-level OPLUS out-of-tree / modular driver build for SM8250 5.15.
# Driven by OplusKernelEnvConfig.mk; builds against a single shared KDIR/vmlinux.symvers.

include $(CURDIR)/../OplusKernelEnvConfig.mk

KDIR ?= $(CURDIR)/..
OUT_MODS ?= $(CURDIR)/../out/shared-ko
LLVM ?= 1
ARCH ?= arm64

OPLUS_SUBDIRS :=
ifeq ($(OPLUS_FEATURE_KMSG_WB),yes)
OPLUS_SUBDIRS += kmsg_wb
endif

.PHONY: all clean $(OPLUS_SUBDIRS)

all: $(OPLUS_SUBDIRS)

$(OPLUS_SUBDIRS):
	@mkdir -p "$(OUT_MODS)"
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)/$@" ARCH=$(ARCH) LLVM=$(LLVM) \
		OPLUS_TARGET="$(OPLUS_TARGET)" \
		OPLUS_PROJECT_ID="$(OPLUS_PROJECT_ID)" \
		modules
	@cp -f "$(CURDIR)/$@"/*.ko "$(OUT_MODS)/"

clean:
	@for d in $(OPLUS_SUBDIRS); do \
		$(MAKE) -C "$(KDIR)" M="$(CURDIR)/$$d" ARCH=$(ARCH) LLVM=$(LLVM) clean; \
	done
