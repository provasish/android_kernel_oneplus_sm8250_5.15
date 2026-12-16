# SPDX-License-Identifier: GPL-2.0-only
# Top-level OPLUS external-module build for the verified SM8250 5.15 core.
# KDIR is the shared core O= output; CORE_SRC is the matching source tree.

include $(CURDIR)/../OplusKernelEnvConfig.mk

LLVM ?= 1
ARCH ?= arm64
CROSS_COMPILE ?= aarch64-linux-gnu-
EXTRA_SYMVERS ?=

DEFAULT_OPLUS_SUBDIRS :=
ifeq ($(OPLUS_FEATURE_KMSG_WB),yes)
DEFAULT_OPLUS_SUBDIRS += kmsg_wb
endif

DEFAULT_OPLUS_SUBDIRS += smp2p_sleepstate

DEFAULT_OPLUS_SUBDIRS += sm8250_bt_wakeup_fix

DEFAULT_OPLUS_SUBDIRS += sm8250_pdc_wakeup

DEFAULT_OPLUS_SUBDIRS += rq_stats

DEFAULT_OPLUS_SUBDIRS += cdsp_boot

ifneq ($(strip $(OPLUS_MODULES)),)
OPLUS_SUBDIRS := $(strip $(OPLUS_MODULES))
else
OPLUS_SUBDIRS := $(strip $(DEFAULT_OPLUS_SUBDIRS))
endif

.PHONY: all clean print-subdirs $(OPLUS_SUBDIRS)

print-subdirs:
	@echo "$(OPLUS_SUBDIRS)"

all: $(OPLUS_SUBDIRS)
	@test -n "$(OPLUS_SUBDIRS)" || { echo "error: no OPLUS external modules selected" >&2; exit 2; }
	@mkdir -p "$(OUT_MODS)"
	@: > "$(OUT_MODS)/Module.symvers"
	@for d in $(OPLUS_SUBDIRS); do \
		if [ -s "$(CURDIR)/$$d/Module.symvers" ]; then \
			cat "$(CURDIR)/$$d/Module.symvers" >> "$(OUT_MODS)/Module.symvers"; \
		fi; \
	done

$(OPLUS_SUBDIRS):
	@test -n "$(strip $(KDIR))" || { echo "error: KDIR must name the verified core O= output" >&2; exit 2; }
	@test -n "$(strip $(CORE_SRC))" || { echo "error: CORE_SRC must name the matching kernel source tree" >&2; exit 2; }
	@test -n "$(strip $(OUT_MODS))" || { echo "error: OUT_MODS must name the target-specific module artifact directory" >&2; exit 2; }
	@test -d "$(CURDIR)/$@" || { echo "error: unknown OPLUS module subdir: $@" >&2; exit 2; }
	@mkdir -p "$(OUT_MODS)"
	$(MAKE) -C "$(CORE_SRC)" O="$(KDIR)" M="$(CURDIR)/$@" \
		ARCH=$(ARCH) LLVM=$(LLVM) LLVM_IAS=1 CROSS_COMPILE=$(CROSS_COMPILE) \
		OPLUS_TARGET="$(OPLUS_TARGET)" \
		OPLUS_PROJECT_ID="$(OPLUS_PROJECT_ID)" \
		OPLUS_CAMERA_UAPI_PROFILE="$(OPLUS_CAMERA_UAPI_PROFILE)" \
		OPLUS_FEATURE_PM8008_NOMINAL_MAX="$(OPLUS_FEATURE_PM8008_NOMINAL_MAX)" \
		$(if $(strip $(EXTRA_SYMVERS)),KBUILD_EXTRA_SYMBOLS="$(EXTRA_SYMVERS)") \
		modules
	@set -e; found=0; for ko in "$(CURDIR)/$@"/*.ko; do \
		[ -s "$$ko" ] || continue; \
		cp -f "$$ko" "$(OUT_MODS)/"; \
		found=1; \
	done; \
	[ "$$found" -eq 1 ] || { echo "error: no .ko produced in $@" >&2; exit 2; }
	@test -f "$(CURDIR)/$@/Module.symvers"

clean:
	@for d in $(OPLUS_SUBDIRS); do \
		$(MAKE) -C "$(CORE_SRC)" O="$(KDIR)" M="$(CURDIR)/$$d" \
			ARCH=$(ARCH) LLVM=$(LLVM) LLVM_IAS=1 CROSS_COMPILE=$(CROSS_COMPILE) clean; \
	done
