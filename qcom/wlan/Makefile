# SPDX-License-Identifier: GPL-2.0-only
# Standalone out-of-tree build for qca_cld3_wlan.ko (5.2.1.62O, QCA6390)
# targeting SM8250 5.15.197 (OnePlus 8T / kebab and OPPO Find X3 / findx3).
#
# Usage:
#   make -C qcom/wlan \
#     KDIR=/path/to/out/core \
#     CORE_SRC=/path/to/kernel_sm8250_5.15 \
#     OUT_MODS=/path/to/out/wlan \
#     EXTRA_SYMVERS=/path/to/platform-Module.symvers \
#     -j$(nproc)

KDIR ?= $(CURDIR)/../../out/core
CORE_SRC ?= $(CURDIR)/../..
OUT_MODS ?= $(CURDIR)/../../out/wlan
EXTRA_SYMVERS ?=

LLVM ?= 1
LLVM_IAS ?= 1
ARCH ?= arm64
CROSS_COMPILE ?= aarch64-linux-gnu-
STRIP ?= llvm-strip

WLAN_PROFILE ?= qca6390
MODNAME ?= wlan
DEVNAME ?= wlan
WLAN_CTRL_NAME ?= wlan

WLAN_ROOT := $(CURDIR)/qcacld-3.0
WLAN_COMMON_ROOT := cmn
WLAN_COMMON_INC := $(WLAN_ROOT)/cmn
WLAN_FW_API := $(CURDIR)/fw-api
WLAN_PLATFORM_INC := $(CURDIR)/platform/inc
WLAN_COMPAT_INC := $(CURDIR)/compat_inc

# IMPORTANT: Live cfg80211.ko is built with CONFIG_CFG80211=m and
# CONFIG_CFG80211_WEXT=y (while out/core/.config has CONFIG_CFG80211 unset).
# Passing -DCONFIG_CFG80211_MODULE=1 -DCONFIG_CFG80211_WEXT=1 ensures
# struct wiphy / struct wireless_dev layout matches cfg80211.ko; without it
# wiphy_register() fails with -EINVAL at net/wireless/core.c:686.
WLAN_KCFLAGS := -D__ANDROID_COMMON_KERNEL__ \
	-DCONFIG_CFG80211_MODULE=1 \
	-DCONFIG_CFG80211_WEXT=1 \
	-Os \
	-Wno-unused-variable \
	-Wno-missing-prototypes \
	-Wno-unused-function \
	-I$(WLAN_COMPAT_INC)

WLAN_KBUILD_VARS := \
	ARCH=$(ARCH) \
	LLVM=$(LLVM) \
	LLVM_IAS=$(LLVM_IAS) \
	CROSS_COMPILE=$(CROSS_COMPILE) \
	KCFLAGS="$(WLAN_KCFLAGS)" \
	WLAN_ROOT="$(WLAN_ROOT)" \
	WLAN_COMMON_ROOT="$(WLAN_COMMON_ROOT)" \
	WLAN_COMMON_INC="$(WLAN_COMMON_INC)" \
	WLAN_FW_API="$(WLAN_FW_API)" \
	WLAN_PLATFORM_INC="$(WLAN_PLATFORM_INC)" \
	WLAN_PROFILE=$(WLAN_PROFILE) \
	CONFIG_QCA_CLD_WLAN_PROFILE=$(WLAN_PROFILE) \
	MODNAME=$(MODNAME) \
	DEVNAME=$(DEVNAME) \
	WLAN_CTRL_NAME=$(WLAN_CTRL_NAME) \
	CONFIG_QCA_WIFI_ISOC=0 \
	CONFIG_QCA_WIFI_2_0=1 \
	CONFIG_QCA_CLD_WLAN=m \
	CONFIG_CNSS_QCA6390=y \
	CONFIG_CNSS2=m \
	CONFIG_CNSS_OUT_OF_TREE=y \
	KBUILD_EXTRA_SYMBOLS="$(strip $(EXTRA_SYMVERS))"

.PHONY: all clean

all:
	@test -d "$(KDIR)" || { echo "error: KDIR does not exist: $(KDIR)" >&2; exit 2; }
	@test -d "$(CORE_SRC)" || { echo "error: CORE_SRC does not exist: $(CORE_SRC)" >&2; exit 2; }
	@mkdir -p "$(OUT_MODS)"
	$(MAKE) -C "$(CORE_SRC)" O="$(KDIR)" M="$(WLAN_ROOT)" $(WLAN_KBUILD_VARS) modules
	@cp -f "$(WLAN_ROOT)/$(MODNAME).ko" "$(OUT_MODS)/$(MODNAME).unstripped.ko"
	@cp -f "$(WLAN_ROOT)/$(MODNAME).ko" "$(OUT_MODS)/$(MODNAME).ko"
	@$(STRIP) --strip-debug "$(OUT_MODS)/$(MODNAME).ko"
	@test -f "$(WLAN_ROOT)/Module.symvers" && cp -f "$(WLAN_ROOT)/Module.symvers" "$(OUT_MODS)/Module.symvers" || true
	@echo "Built: $(OUT_MODS)/$(MODNAME).ko"

clean:
	$(MAKE) -C "$(CORE_SRC)" O="$(KDIR)" M="$(WLAN_ROOT)" $(WLAN_KBUILD_VARS) clean
	@rm -f "$(WLAN_ROOT)/Module.symvers" "$(WLAN_ROOT)/modules.order"
