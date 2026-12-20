# SPDX-License-Identifier: GPL-2.0-only
# Realme RMX3371 (Project 21623, SM8250-AC)

OPLUS_BOARD_NAME           ?= rmx3371
OPLUS_PROJECT_ID           ?= 21623
OPLUS_AB_SLOTS             ?= 1
OPLUS_DTB_IDX              ?= 0
OPLUS_DTBO_IDX             ?= 9
OPLUS_KMSG_WB_PART         ?= kernel_log
OPLUS_PANEL_FAMILY         ?= ams662zs01

OPLUS_FEATURE_TOUCH_SYNA       ?= no
OPLUS_FEATURE_TOUCH_SEC        ?= no
OPLUS_FEATURE_TOUCH_FOCAL      ?= yes
OPLUS_FEATURE_CHG_2S_65W       ?= yes
OPLUS_FEATURE_CHG_1S_30W       ?= no
OPLUS_FEATURE_WIRELESS_CHG     ?= no
OPLUS_FEATURE_TRI_STATE_KEY    ?= no
OPLUS_FEATURE_PM8008           ?= yes
OPLUS_FEATURE_PXLW_IRIS5       ?= no

OPLUS_CAMERA_UAPI_PROFILE      ?= auto
OPLUS_VENDOR_INIT_RC           ?= init.sm8250-5.15.rc
OPLUS_VENDOR_WLAN_SCRIPT       ?= sm8250-wlan-ready.sh
