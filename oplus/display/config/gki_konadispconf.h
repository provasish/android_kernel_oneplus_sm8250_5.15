/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2019, The Linux Foundation. All rights reserved.
 */

#define CONFIG_DRM_MSM 1
#define CONFIG_DRM_MSM_SDE 1
#define CONFIG_SYNC_FILE 1
#define CONFIG_DRM_MSM_DSI 1
#define CONFIG_DSI_PARSER 1
#define CONFIG_DRM_SDE_WB 1
#define CONFIG_DRM_MSM_REGISTER_LOGGING 1
#define CONFIG_DRM_SDE_EVTLOG_DEBUG 1
#define CONFIG_QCOM_MDSS_PLL 1
#define CONFIG_DRM_SDE_RSC 1

#define CONFIG_GKI_DISPLAY 1

/* The vendor kernel defines this globally, including for external modules. */
#ifndef OPLUS_FEATURE_DISPLAY
#define OPLUS_FEATURE_DISPLAY 1
#endif

#ifdef OPLUS_FEATURE_DISPLAY
#define OPLUS_FEATURE_DISPLAY_ADFR 1
#define OPLUS_FEATURE_DISPLAY_HIGH_PRECISION 1
#define OPLUS_FEATURE_DISPLAY_TEMP_COMPENSATION 1
#define OPLUS_FEATURE_DISPLAY_ONSCREENFINGERPRINT 1
#endif /* OPLUS_FEATURE_DISPLAY */
/*
 * The closed OPlus exception telemetry service is not part of this external
 * module build.  Keep its display call sites compile-time inert; they are
 * diagnostics only and must not introduce a dependency on unavailable
 * kernel-internal exception infrastructure.
 */
#ifndef EXCEPTION_TRACKPOINT_REPORT
#define EXCEPTION_TRACKPOINT_REPORT(fmt, ...) do { } while (0)
#endif
#ifndef INFO_TRACKPOINT_REPORT
#define INFO_TRACKPOINT_REPORT(fmt, ...) do { } while (0)
#endif
/* Diagnostic IDs used only in payload strings for the inert telemetry hooks. */
#ifndef OPLUS_DISP_Q_ERROR_UNDERRUN
#define OPLUS_DISP_Q_ERROR_UNDERRUN 0
#endif
#ifndef OPLUS_DISP_Q_ERROR_PTR_TIMEOUT
#define OPLUS_DISP_Q_ERROR_PTR_TIMEOUT 0
#endif
#ifndef OPLUS_DISP_Q_ERROR_ESD_CHECK_FAIL
#define OPLUS_DISP_Q_ERROR_ESD_CHECK_FAIL 0
#endif
#ifndef OPLUS_DISP_Q_ERROR_CMD_TRANS_FAIL
#define OPLUS_DISP_Q_ERROR_CMD_TRANS_FAIL 0
#endif
#ifndef OPLUS_DISP_Q_ERROR_CTRL_HW
#define OPLUS_DISP_Q_ERROR_CTRL_HW 0
#endif
#ifndef OPLUS_DISP_Q_ERROR_DCDC_CHECK_FAIL
#define OPLUS_DISP_Q_ERROR_DCDC_CHECK_FAIL 0
#endif
#ifndef OPLUS_DISP_Q_ERROR_DMA_IRQ_TRIGGER_FAIL
#define OPLUS_DISP_Q_ERROR_DMA_IRQ_TRIGGER_FAIL 0
#endif
#ifndef OPLUS_DISP_Q_ERROR_PHY_HW
#define OPLUS_DISP_Q_ERROR_PHY_HW 0
#endif
#ifndef OPLUS_DISP_Q_ERROR_POWER_CHECK_FAIL
#define OPLUS_DISP_Q_ERROR_POWER_CHECK_FAIL 0
#endif
#ifndef OPLUS_DISP_Q_INFO_DYN_MIPI
#define OPLUS_DISP_Q_INFO_DYN_MIPI 0
#endif
#ifndef OPLUS_DISP_Q_INFO_DYN_MIPI_INVALID
#define OPLUS_DISP_Q_INFO_DYN_MIPI_INVALID 0
#endif
#ifndef OPLUS_DISP_Q_INFO_DYN_OSC
#define OPLUS_DISP_Q_INFO_DYN_OSC 0
#endif
#ifndef OPLUS_DISP_Q_INFO_DYN_OSC_INVALID
#define OPLUS_DISP_Q_INFO_DYN_OSC_INVALID 0
#endif
#ifndef OPLUS_DISP_Q_INFO_TEST
#define OPLUS_DISP_Q_INFO_TEST 0
#endif

