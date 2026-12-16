// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MHI PCI driver - MHI over PCI controller driver
 *
 * This module is a generic driver for registering MHI-over-PCI devices,
 * such as PCIe QCOM modems.
 *
 * Copyright (C) 2020 Linaro Ltd <loic.poulain@linaro.org>
 */

#include <linux/aer.h>
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/esoc_client.h>
#include <linux/mhi.h>
#include <linux/module.h>
#include <linux/msm_pcie.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

extern atomic_t fx3_esoc_crashed;

#define MHI_PCI_DEFAULT_BAR_NUM 0

/* FX3: build identity, printed by probe and exposed via MODULE_VERSION. */
#define FX3_MHI_BUILD_ID "fx3-sdx55m-r7-s2idle-link"

/*
 * r7: system-sleep link handling for the esoc-managed SDX55M.
 *   sys_link_mode: 0 = upstream (M3 + pci_disable_device, PCI core picks D-state)
 *                  1 = M3 only, keep EP in D0 / link in L1ss
 *                  2 = M3 + D3hot + msm_pcie_pm_control(SUSPEND), mirrors 4.19
 *                      mhi_arch_link_suspend (default)
 * A failed resume no longer leaves MHI silently DISABLEd: link_recover_work
 * retrains RC2 and powers MHI back up (bounded by max_link_recover per boot).
 */
static unsigned int sys_link_mode = 2;
module_param(sys_link_mode, uint, 0644);
MODULE_PARM_DESC(sys_link_mode, "System sleep link mode: 0 upstream, 1 M3+D0, 2 M3+RC suspend");
static unsigned int max_link_recover = 5;
module_param(max_link_recover, uint, 0644);
MODULE_PARM_DESC(max_link_recover, "Max automatic MHI/PCIe link recoveries per boot");

/*
 * FX3 bring-up safety gates:
 *   max_stage: 1 = PCI claim + MSI + config/bridge audit (ZERO BAR0 MMIO)
 *              2 = + mhi_register_controller (SOC_HW_VERSION BAR0 read)
 *              3 = + mhi_prepare_for_power_up (DMA rings + BHIOFF read)
 *              4 = + mhi_async_power_up (BHI sbl1.mbn -> SBL -> SAHARA)
 *   defer_ms:  delay before bringup_work runs so msm_pcie_enumerate() exits
 *              pci_host_probe() and sets dev->enumerated/PCIE20_COMMAND_STATUS
 *              before any BAR0 MMIO access.
 *   enable_rpm: keep generic PCI D3hot autosuspend off by default on pci-msm.
 */
static unsigned int fx3_max_stage = 4;
module_param_named(max_stage, fx3_max_stage, uint, 0644);
MODULE_PARM_DESC(max_stage, "FX3 bring-up stage cap (1..4, default 4)");

static unsigned int fx3_defer_ms = 200;
module_param_named(defer_ms, fx3_defer_ms, uint, 0644);
MODULE_PARM_DESC(defer_ms, "FX3 delay (ms) before deferred MHI bring-up (default 200)");

static bool fx3_enable_rpm;
module_param_named(enable_rpm, fx3_enable_rpm, bool, 0644);
MODULE_PARM_DESC(enable_rpm, "FX3 enable PCI runtime PM autosuspend (default N)");

#define MHI_POST_RESET_DELAY_MS 2000

#define HEALTH_CHECK_PERIOD (HZ * 2)

/**
 * struct mhi_pci_dev_info - MHI PCI device specific information
 * @config: MHI controller configuration
 * @name: name of the PCI module
 * @fw: firmware path (if any)
 * @edl: emergency download mode firmware path (if any)
 * @bar_num: PCI base address register to use for MHI MMIO register space
 * @dma_data_width: DMA transfer word size (32 or 64 bits)
 * @mru_default: default MRU size for MBIM network packets
 * @sideband_wake: Devices using dedicated sideband GPIO for wakeup instead
 *		   of inband wake support (such as sdx24)
 */
struct mhi_pci_dev_info {
	const struct mhi_controller_config *config;
	const char *name;
	const char *fw;
	const char *edl;
	unsigned int bar_num;
	unsigned int dma_data_width;
	unsigned int mru_default;
	bool sideband_wake;
};

#define MHI_CHANNEL_CONFIG_UL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_TO_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}						\

#define MHI_CHANNEL_CONFIG_DL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}

#define MHI_CHANNEL_CONFIG_DL_AUTOQUEUE(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
		.auto_queue = true,			\
	}

#define MHI_EVENT_CONFIG_CTRL(ev_ring, el_count) \
	{					\
		.num_elements = el_count,	\
		.irq_moderation_ms = 0,		\
		.irq = (ev_ring) + 1,		\
		.priority = 1,			\
		.mode = MHI_DB_BRST_DISABLE,	\
		.data_type = MHI_ER_CTRL,	\
		.hardware_event = false,	\
		.client_managed = false,	\
		.offload_channel = false,	\
	}

#define MHI_CHANNEL_CONFIG_HW_UL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_TO_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_ENABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = true,		\
	}						\

#define MHI_CHANNEL_CONFIG_HW_DL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_ENABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = true,		\
	}

#define MHI_CHANNEL_CONFIG_UL_SBL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_TO_DEVICE,			\
		.ee_mask = BIT(MHI_EE_SBL),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}						\

#define MHI_CHANNEL_CONFIG_DL_SBL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_SBL),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}

#define MHI_CHANNEL_CONFIG_UL_FP(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_TO_DEVICE,			\
		.ee_mask = BIT(MHI_EE_FP),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}						\

#define MHI_CHANNEL_CONFIG_DL_FP(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_FP),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}

#define MHI_EVENT_CONFIG_DATA(ev_ring, el_count) \
	{					\
		.num_elements = el_count,	\
		.irq_moderation_ms = 5,		\
		.irq = (ev_ring) + 1,		\
		.priority = 1,			\
		.mode = MHI_DB_BRST_DISABLE,	\
		.data_type = MHI_ER_DATA,	\
		.hardware_event = false,	\
		.client_managed = false,	\
		.offload_channel = false,	\
	}

#define MHI_EVENT_CONFIG_HW_DATA(ev_ring, el_count, ch_num) \
	{					\
		.num_elements = el_count,	\
		.irq_moderation_ms = 1,		\
		.irq = (ev_ring) + 1,		\
		.priority = 1,			\
		.mode = MHI_DB_BRST_DISABLE,	\
		.data_type = MHI_ER_DATA,	\
		.hardware_event = true,		\
		.client_managed = false,	\
		.offload_channel = false,	\
		.channel = ch_num,		\
	}

/*
 * SDX55M (17cb:0306) MHI channel/event tables.
 * Generated by tools/generate_sdx55m_mhi_tables.py from the boot-27 DTB
 * qcom,mhi@0/mhi_channels and .../mhi_events nodes.  The stock 4.19 MHI
 * core parsed those same nodes; see MODEM_FIX_REPORT.md section 6.
 */
static const struct mhi_channel_config fx3_sdx55m_mhi_channels[] = {
	{
		.num = 0, .name = "LOOPBACK",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 1, .name = "LOOPBACK",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 2, .name = "SAHARA",
		.num_elements = 128, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_SBL), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 3, .name = "SAHARA",
		.num_elements = 128, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_SBL), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 4, .name = "DIAG",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 5, .name = "DIAG",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 8, .name = "QDSS",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 9, .name = "QDSS",
		.num_elements = 128, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 10, .name = "EFS",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 11, .name = "EFS",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = true,
		.type = 0,
	},
	{
		.num = 14, .name = "QMI0",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 15, .name = "QMI0",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 16, .name = "QMI1",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 17, .name = "QMI1",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 18, .name = "IP_CTRL",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 19, .name = "IP_CTRL",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = true, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 20, .name = "IPCR",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 21, .name = "IPCR",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = true, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 22, .name = "TF",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 23, .name = "TF",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 25, .name = "BL",
		.num_elements = 32, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_SBL), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = true, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 26, .name = "DCI",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 27, .name = "DCI",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 32, .name = "DUN",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 33, .name = "DUN",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 50, .name = "ADSP_0",
		.num_elements = 64, .local_elements = 0, .event_ring = 4,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 51, .name = "ADSP_1",
		.num_elements = 64, .local_elements = 0, .event_ring = 4,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 52, .name = "SLPI_0",
		.num_elements = 64, .local_elements = 0, .event_ring = 5,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 53, .name = "SLPI_1",
		.num_elements = 64, .local_elements = 0, .event_ring = 5,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 70, .name = "ADSP_2",
		.num_elements = 64, .local_elements = 0, .event_ring = 4,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 71, .name = "ADSP_3",
		.num_elements = 64, .local_elements = 0, .event_ring = 4,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 72, .name = "SLPI_2",
		.num_elements = 64, .local_elements = 0, .event_ring = 5,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 73, .name = "SLPI_3",
		.num_elements = 64, .local_elements = 0, .event_ring = 5,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 80, .name = "AUDIO_VOICE_0",
		.num_elements = 32, .local_elements = 0, .event_ring = 0,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 100, .name = "IP_HW0",
		.num_elements = 512, .local_elements = 0, .event_ring = 7,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_ENABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = true, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 101, .name = "IP_HW0",
		.num_elements = 512, .local_elements = 0, .event_ring = 8,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_ENABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 102, .name = "IP_HW_ADPL",
		.num_elements = 1, .local_elements = 0, .event_ring = 9,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = true, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 103, .name = "IP_HW_QDSS",
		.num_elements = 128, .local_elements = 0, .event_ring = 10,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 104, .name = "IP_HW0_RSC",
		.num_elements = 512, .local_elements = 3078, .event_ring = 8,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_ENABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = MHI_CH_TYPE_INBOUND_COALESCED,
	},
	{
		.num = 105, .name = "IP_HW_MHIP_0",
		.num_elements = 1, .local_elements = 0, .event_ring = 11,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 106, .name = "IP_HW_MHIP_0",
		.num_elements = 1, .local_elements = 0, .event_ring = 12,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = true, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 107, .name = "IP_HW_MHIP_1",
		.num_elements = 1, .local_elements = 0, .event_ring = 13,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 108, .name = "IP_HW_MHIP_1",
		.num_elements = 1, .local_elements = 0, .event_ring = 14,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = true, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 109, .name = "RMNET_CTL",
		.num_elements = 128, .local_elements = 0, .event_ring = 15,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 110, .name = "RMNET_CTL",
		.num_elements = 128, .local_elements = 0, .event_ring = 16,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
};

static struct mhi_event_config fx3_sdx55m_mhi_events[] = {
	{
		.num_elements = 32, .irq_moderation_ms = 0, .irq = 1,
		.channel = U32_MAX, .priority = 0, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_CTRL, .hardware_event = false, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 256, .irq_moderation_ms = 0, .irq = 2,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 256, .irq_moderation_ms = 0, .irq = 3,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 256, .irq_moderation_ms = 0, .irq = 4,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 512, .irq_moderation_ms = 5, .irq = 0,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 512, .irq_moderation_ms = 5, .irq = 0,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 64, .irq_moderation_ms = 0, .irq = 0,
		.channel = U32_MAX, .priority = 2, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = false, .offload_channel = true,
	},
	{
		.num_elements = 1024, .irq_moderation_ms = 0, .irq = 5,
		.channel = 100, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 2048, .irq_moderation_ms = 0, .irq = 6,
		.channel = 101, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 102, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 1024, .irq_moderation_ms = 5, .irq = 7,
		.channel = 103, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 105, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 106, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 107, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 108, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 1024, .irq_moderation_ms = 1, .irq = 8,
		.channel = 109, .priority = 0, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 1024, .irq_moderation_ms = 0, .irq = 9,
		.channel = 110, .priority = 0, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
};

static const struct mhi_controller_config fx3_sdx55m_mhi_config = {
	.max_channels = 111,
	.timeout_ms = 2000,
	.buf_len = 0x8000,
	.num_channels = ARRAY_SIZE(fx3_sdx55m_mhi_channels),
	.ch_cfg = fx3_sdx55m_mhi_channels,
	.num_events = ARRAY_SIZE(fx3_sdx55m_mhi_events),
	.event_cfg = fx3_sdx55m_mhi_events,
};

static const struct mhi_channel_config modem_qcom_v1_mhi_channels[] = {
	MHI_CHANNEL_CONFIG_UL(4, "DIAG", 16, 1),
	MHI_CHANNEL_CONFIG_DL(5, "DIAG", 16, 1),
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 4, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 4, 0),
	MHI_CHANNEL_CONFIG_UL(14, "QMI", 4, 0),
	MHI_CHANNEL_CONFIG_DL(15, "QMI", 4, 0),
	MHI_CHANNEL_CONFIG_UL(20, "IPCR", 8, 0),
	MHI_CHANNEL_CONFIG_DL_AUTOQUEUE(21, "IPCR", 8, 0),
	MHI_CHANNEL_CONFIG_UL_FP(34, "FIREHOSE", 32, 0),
	MHI_CHANNEL_CONFIG_DL_FP(35, "FIREHOSE", 32, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0", 128, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0", 128, 3),
};

static struct mhi_event_config modem_qcom_v1_mhi_events[] = {
	/* first ring is control+data ring */
	MHI_EVENT_CONFIG_CTRL(0, 64),
	/* DIAG dedicated event ring */
	MHI_EVENT_CONFIG_DATA(1, 128),
	/* Hardware channels request dedicated hardware event rings */
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 2048, 101)
};

static const struct mhi_controller_config modem_qcom_v1_mhiv_config = {
	.max_channels = 128,
	.timeout_ms = 8000,
	.num_channels = ARRAY_SIZE(modem_qcom_v1_mhi_channels),
	.ch_cfg = modem_qcom_v1_mhi_channels,
	.num_events = ARRAY_SIZE(modem_qcom_v1_mhi_events),
	.event_cfg = modem_qcom_v1_mhi_events,
};

static const struct mhi_pci_dev_info mhi_qcom_sdx65_info = {
	.name = "qcom-sdx65m",
	.fw = "qcom/sdx65m/xbl.elf",
	.edl = "qcom/sdx65m/edl.mbn",
	.config = &modem_qcom_v1_mhiv_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.sideband_wake = false,
};

static const struct mhi_pci_dev_info mhi_qcom_sdx55_info = {
	.name = "fx3-sdx55m",
	/* FX3: /vendor/firmware_mnt/image is in firmware_class.path */
	.fw = "sdx55m/sbl1.mbn",
	.edl = "sdx55m/edl.mbn",
	.config = &fx3_sdx55m_mhi_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
	.sideband_wake = false,
};

static const struct mhi_pci_dev_info mhi_qcom_sdx24_info = {
	.name = "qcom-sdx24",
	.edl = "qcom/prog_firehose_sdx24.mbn",
	.config = &modem_qcom_v1_mhiv_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.sideband_wake = true,
};

static const struct mhi_channel_config mhi_quectel_em1xx_channels[] = {
	MHI_CHANNEL_CONFIG_UL(0, "NMEA", 32, 0),
	MHI_CHANNEL_CONFIG_DL(1, "NMEA", 32, 0),
	MHI_CHANNEL_CONFIG_UL_SBL(2, "SAHARA", 32, 0),
	MHI_CHANNEL_CONFIG_DL_SBL(3, "SAHARA", 32, 0),
	MHI_CHANNEL_CONFIG_UL(4, "DIAG", 32, 1),
	MHI_CHANNEL_CONFIG_DL(5, "DIAG", 32, 1),
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_UL(32, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_DL(33, "DUN", 32, 0),
	/* The EDL firmware is a flash-programmer exposing firehose protocol */
	MHI_CHANNEL_CONFIG_UL_FP(34, "FIREHOSE", 32, 0),
	MHI_CHANNEL_CONFIG_DL_FP(35, "FIREHOSE", 32, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0_MBIM", 128, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0_MBIM", 128, 3),
};

static struct mhi_event_config mhi_quectel_em1xx_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 128),
	MHI_EVENT_CONFIG_DATA(1, 128),
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 1024, 101)
};

static const struct mhi_controller_config modem_quectel_em1xx_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_quectel_em1xx_channels),
	.ch_cfg = mhi_quectel_em1xx_channels,
	.num_events = ARRAY_SIZE(mhi_quectel_em1xx_events),
	.event_cfg = mhi_quectel_em1xx_events,
};

static const struct mhi_pci_dev_info mhi_quectel_em1xx_info = {
	.name = "quectel-em1xx",
	.edl = "qcom/prog_firehose_sdx24.mbn",
	.config = &modem_quectel_em1xx_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
	.sideband_wake = true,
};

static const struct mhi_channel_config mhi_foxconn_sdx55_channels[] = {
	MHI_CHANNEL_CONFIG_UL(0, "LOOPBACK", 32, 0),
	MHI_CHANNEL_CONFIG_DL(1, "LOOPBACK", 32, 0),
	MHI_CHANNEL_CONFIG_UL(4, "DIAG", 32, 1),
	MHI_CHANNEL_CONFIG_DL(5, "DIAG", 32, 1),
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_UL(32, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_DL(33, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0_MBIM", 128, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0_MBIM", 128, 3),
};

static struct mhi_event_config mhi_foxconn_sdx55_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 128),
	MHI_EVENT_CONFIG_DATA(1, 128),
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 1024, 101)
};

static const struct mhi_controller_config modem_foxconn_sdx55_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_foxconn_sdx55_channels),
	.ch_cfg = mhi_foxconn_sdx55_channels,
	.num_events = ARRAY_SIZE(mhi_foxconn_sdx55_events),
	.event_cfg = mhi_foxconn_sdx55_events,
};

static const struct mhi_pci_dev_info mhi_foxconn_sdx55_info = {
	.name = "foxconn-sdx55",
	.fw = "qcom/sdx55m/sbl1.mbn",
	.edl = "qcom/sdx55m/edl.mbn",
	.config = &modem_foxconn_sdx55_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
	.sideband_wake = false,
};

static const struct mhi_channel_config mhi_mv31_channels[] = {
	MHI_CHANNEL_CONFIG_UL(0, "LOOPBACK", 64, 0),
	MHI_CHANNEL_CONFIG_DL(1, "LOOPBACK", 64, 0),
	/* MBIM Control Channel */
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 64, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 64, 0),
	/* MBIM Data Channel */
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0_MBIM", 512, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0_MBIM", 512, 3),
};

static struct mhi_event_config mhi_mv31_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 256),
	MHI_EVENT_CONFIG_DATA(1, 256),
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 1024, 101),
};

static const struct mhi_controller_config modem_mv31_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_mv31_channels),
	.ch_cfg = mhi_mv31_channels,
	.num_events = ARRAY_SIZE(mhi_mv31_events),
	.event_cfg = mhi_mv31_events,
};

static const struct mhi_pci_dev_info mhi_mv31_info = {
	.name = "cinterion-mv31",
	.config = &modem_mv31_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
};

static const struct mhi_channel_config mhi_telit_fn980_hw_v1_channels[] = {
	MHI_CHANNEL_CONFIG_UL(14, "QMI", 32, 0),
	MHI_CHANNEL_CONFIG_DL(15, "QMI", 32, 0),
	MHI_CHANNEL_CONFIG_UL(20, "IPCR", 16, 0),
	MHI_CHANNEL_CONFIG_DL_AUTOQUEUE(21, "IPCR", 16, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0", 128, 1),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0", 128, 2),
};

static struct mhi_event_config mhi_telit_fn980_hw_v1_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 128),
	MHI_EVENT_CONFIG_HW_DATA(1, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(2, 2048, 101)
};

static struct mhi_controller_config modem_telit_fn980_hw_v1_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_telit_fn980_hw_v1_channels),
	.ch_cfg = mhi_telit_fn980_hw_v1_channels,
	.num_events = ARRAY_SIZE(mhi_telit_fn980_hw_v1_events),
	.event_cfg = mhi_telit_fn980_hw_v1_events,
};

static const struct mhi_pci_dev_info mhi_telit_fn980_hw_v1_info = {
	.name = "telit-fn980-hwv1",
	.fw = "qcom/sdx55m/sbl1.mbn",
	.edl = "qcom/sdx55m/edl.mbn",
	.config = &modem_telit_fn980_hw_v1_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
	.sideband_wake = false,
};

static const struct mhi_channel_config mhi_telit_fn990_channels[] = {
	MHI_CHANNEL_CONFIG_UL_SBL(2, "SAHARA", 32, 0),
	MHI_CHANNEL_CONFIG_DL_SBL(3, "SAHARA", 32, 0),
	MHI_CHANNEL_CONFIG_UL(4, "DIAG", 64, 1),
	MHI_CHANNEL_CONFIG_DL(5, "DIAG", 64, 1),
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_UL(32, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_DL(33, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0_MBIM", 128, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0_MBIM", 128, 3),
};

static struct mhi_event_config mhi_telit_fn990_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 128),
	MHI_EVENT_CONFIG_DATA(1, 128),
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 2048, 101)
};

static const struct mhi_controller_config modem_telit_fn990_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_telit_fn990_channels),
	.ch_cfg = mhi_telit_fn990_channels,
	.num_events = ARRAY_SIZE(mhi_telit_fn990_events),
	.event_cfg = mhi_telit_fn990_events,
};

static const struct mhi_pci_dev_info mhi_telit_fn990_info = {
	.name = "telit-fn990",
	.config = &modem_telit_fn990_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.sideband_wake = false,
	.mru_default = 32768,
};

static const struct pci_device_id mhi_pci_id_table[] = {
	/* Telit FN980 hardware revision v1 */
	{ PCI_DEVICE_SUB(PCI_VENDOR_ID_QCOM, 0x0306, 0x1C5D, 0x2000),
		.driver_data = (kernel_ulong_t) &mhi_telit_fn980_hw_v1_info },
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x0306),
		.driver_data = (kernel_ulong_t) &mhi_qcom_sdx55_info },
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x0304),
		.driver_data = (kernel_ulong_t) &mhi_qcom_sdx24_info },
	/* Telit FN990 */
	{ PCI_DEVICE_SUB(PCI_VENDOR_ID_QCOM, 0x0308, 0x1c5d, 0x2010),
		.driver_data = (kernel_ulong_t) &mhi_telit_fn990_info },
	{ PCI_DEVICE(0x1eac, 0x1001), /* EM120R-GL (sdx24) */
		.driver_data = (kernel_ulong_t) &mhi_quectel_em1xx_info },
	{ PCI_DEVICE(0x1eac, 0x1002), /* EM160R-GL (sdx24) */
		.driver_data = (kernel_ulong_t) &mhi_quectel_em1xx_info },
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x0308),
		.driver_data = (kernel_ulong_t) &mhi_qcom_sdx65_info },
	/* T99W175 (sdx55), Both for eSIM and Non-eSIM */
	{ PCI_DEVICE(PCI_VENDOR_ID_FOXCONN, 0xe0ab),
		.driver_data = (kernel_ulong_t) &mhi_foxconn_sdx55_info },
	/* DW5930e (sdx55), With eSIM, It's also T99W175 */
	{ PCI_DEVICE(PCI_VENDOR_ID_FOXCONN, 0xe0b0),
		.driver_data = (kernel_ulong_t) &mhi_foxconn_sdx55_info },
	/* DW5930e (sdx55), Non-eSIM, It's also T99W175 */
	{ PCI_DEVICE(PCI_VENDOR_ID_FOXCONN, 0xe0b1),
		.driver_data = (kernel_ulong_t) &mhi_foxconn_sdx55_info },
	/* MV31-W (Cinterion) */
	{ PCI_DEVICE(0x1269, 0x00b3),
		.driver_data = (kernel_ulong_t) &mhi_mv31_info },
	{  }
};
MODULE_DEVICE_TABLE(pci, mhi_pci_id_table);
MODULE_VERSION("fx3-sdx55m-r7");

enum mhi_pci_device_status {
	MHI_PCI_DEV_STARTED,
	MHI_PCI_DEV_SUSPENDED,
	MHI_PCI_DEV_REGISTERED,
	MHI_PCI_DEV_PREPARED,
	MHI_PCI_DEV_RPM_ACTIVE,
	MHI_PCI_DEV_LINK_SUSPENDED,
	MHI_PCI_DEV_SYS_LINK_OFF,
};

struct mhi_pci_device {
	struct mhi_controller mhi_cntrl;
	const struct mhi_controller_config *cfg;
	struct pci_saved_state *pci_state;
	struct work_struct recovery_work;
	struct delayed_work bringup_work;
	struct timer_list health_check_timer;
	struct mutex pm_mutex;
	struct esoc_client_hook esoc_hook;
	bool esoc_hook_registered;
	unsigned long status;
	struct work_struct link_recover_work;
	atomic_t link_recover_cnt;
	struct pci_saved_state *sys_pci_state;
};

static int mhi_pci_read_reg(struct mhi_controller *mhi_cntrl,
			    void __iomem *addr, u32 *out)
{
	if (unlikely(atomic_read(&fx3_esoc_crashed))) {
		*out = U32_MAX;
		return -EIO;
	}
	*out = readl(addr);
	return 0;
}

static void mhi_pci_write_reg(struct mhi_controller *mhi_cntrl,
			      void __iomem *addr, u32 val)
{
	if (unlikely(atomic_read(&fx3_esoc_crashed)))
		return;
	writel(val, addr);
}

static void mhi_pci_status_cb(struct mhi_controller *mhi_cntrl,
			      enum mhi_callback cb)
{
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);

	/* Nothing to do for now */
	switch (cb) {
	case MHI_CB_FATAL_ERROR:
	case MHI_CB_SYS_ERROR:
		dev_warn(&pdev->dev, "firmware crashed (%u)\n", cb);
		pm_runtime_forbid(&pdev->dev);
		break;
	case MHI_CB_EE_MISSION_MODE:
		pm_runtime_allow(&pdev->dev);
		break;
	default:
		break;
	}
}

static void mhi_pci_wake_get_nop(struct mhi_controller *mhi_cntrl, bool force)
{
	/* no-op */
}

static void mhi_pci_wake_put_nop(struct mhi_controller *mhi_cntrl, bool override)
{
	/* no-op */
}

static void mhi_pci_wake_toggle_nop(struct mhi_controller *mhi_cntrl)
{
	/* no-op */
}

static bool mhi_pci_is_alive(struct mhi_controller *mhi_cntrl)
{
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	u16 vendor = 0;

	if (pci_read_config_word(pdev, PCI_VENDOR_ID, &vendor))
		return false;

	if (vendor == (u16) ~0 || vendor == 0)
		return false;

	return true;
}

static int mhi_pci_claim(struct mhi_controller *mhi_cntrl,
			 unsigned int bar_num, u64 dma_mask)
{
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int err;

	err = pci_assign_resource(pdev, bar_num);
	if (err)
		return err;

	err = pcim_enable_device(pdev);
	if (err) {
		dev_err(&pdev->dev, "failed to enable pci device: %d\n", err);
		return err;
	}

	err = pcim_iomap_regions(pdev, 1 << bar_num, pci_name(pdev));
	if (err) {
		dev_err(&pdev->dev, "failed to map pci region: %d\n", err);
		return err;
	}
	mhi_cntrl->regs = pcim_iomap_table(pdev)[bar_num];
	mhi_cntrl->reg_len = pci_resource_len(pdev, bar_num);

	err = pci_set_dma_mask(pdev, dma_mask);
	if (err) {
		dev_err(&pdev->dev, "Cannot set proper DMA mask\n");
		return err;
	}

	err = pci_set_consistent_dma_mask(pdev, dma_mask);
	if (err) {
		dev_err(&pdev->dev, "set consistent dma mask failed\n");
		return err;
	}

	pci_set_master(pdev);

	return 0;
}

static int mhi_pci_get_irqs(struct mhi_controller *mhi_cntrl,
			    const struct mhi_controller_config *mhi_cntrl_config)
{
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int nr_vectors, i;
	int *irq;

	/*
	 * Alloc one MSI vector for BHI + one vector per event ring, ideally...
	 * No explicit pci_free_irq_vectors required, done by pcim_release.
	 */
	mhi_cntrl->nr_irqs = 1 + mhi_cntrl_config->num_events;

	dev_info(&pdev->dev,
		 "FX3 %s: requesting up to %d MSI vectors (1 BHI + %d event rings)\n",
		 FX3_MHI_BUILD_ID, mhi_cntrl->nr_irqs,
		 mhi_cntrl_config->num_events);
	nr_vectors = pci_alloc_irq_vectors(pdev, 1, mhi_cntrl->nr_irqs,
					   PCI_IRQ_MSI);
	dev_info(&pdev->dev, "FX3 %s: pci_alloc_irq_vectors(1..%d) = %d\n",
		 FX3_MHI_BUILD_ID, mhi_cntrl->nr_irqs, nr_vectors);
	if (nr_vectors < 0) {
		/*
		 * pci-msm's MSI domain positions a multi-vector allocation with
		 * align_mask = nvec - 1 and ENOSPCs when the aligned window does
		 * not fit.  This driver supports a single shared vector, so retry
		 * with that before giving up.
		 */
		int err = nr_vectors;

		dev_err(&pdev->dev,
			"FX3 %s: MSI allocation of %d vectors failed: %d; retrying with 1 shared vector\n",
			FX3_MHI_BUILD_ID, mhi_cntrl->nr_irqs, err);
		nr_vectors = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
		dev_err(&pdev->dev,
			"FX3 %s: shared pci_alloc_irq_vectors(1..1) = %d\n",
			FX3_MHI_BUILD_ID, nr_vectors);
		if (nr_vectors < 0) {
			dev_err(&pdev->dev,
				"Error allocating MSI vectors %d (shared fallback %d)\n",
				err, nr_vectors);
			return nr_vectors;
		}
	}

	if (nr_vectors < mhi_cntrl->nr_irqs) {
		dev_warn(&pdev->dev, "using shared MSI\n");

		/* Patch msi vectors, use only one (shared) */
		for (i = 0; i < mhi_cntrl_config->num_events; i++)
			mhi_cntrl_config->event_cfg[i].irq = 0;
		mhi_cntrl->nr_irqs = 1;
	}

	irq = devm_kcalloc(&pdev->dev, mhi_cntrl->nr_irqs, sizeof(int), GFP_KERNEL);
	if (!irq)
		return -ENOMEM;

	for (i = 0; i < mhi_cntrl->nr_irqs; i++) {
		int vector = i >= nr_vectors ? (nr_vectors - 1) : i;

		irq[i] = pci_irq_vector(pdev, vector);
		if (irq[i] < 0) {
			dev_err(&pdev->dev,
				"FX3 %s: pci_irq_vector(%d) = %d\n",
				FX3_MHI_BUILD_ID, vector, irq[i]);
			return irq[i];
		}
	}

	mhi_cntrl->irq = irq;
	dev_info(&pdev->dev, "FX3 %s: %d MSI vector(s), irq[0]=%d\n",
		 FX3_MHI_BUILD_ID, mhi_cntrl->nr_irqs, irq[0]);

	return 0;
}

static int mhi_pci_runtime_get(struct mhi_controller *mhi_cntrl)
{
	/* The runtime_get() MHI callback means:
	 *    Do whatever is requested to leave M3.
	 */
	return pm_runtime_get(mhi_cntrl->cntrl_dev);
}

static void mhi_pci_runtime_put(struct mhi_controller *mhi_cntrl)
{
	/* The runtime_put() MHI callback means:
	 *    Device can be moved in M3 state.
	 */
	pm_runtime_mark_last_busy(mhi_cntrl->cntrl_dev);
	pm_runtime_put(mhi_cntrl->cntrl_dev);
}

static void mhi_pci_recovery_work(struct work_struct *work)
{
	struct mhi_pci_device *mhi_pdev = container_of(work, struct mhi_pci_device,
						       recovery_work);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int err;

	if (system_state != SYSTEM_RUNNING)
		return;

	dev_warn(&pdev->dev, "device recovery started\n");

	del_timer(&mhi_pdev->health_check_timer);
	pm_runtime_forbid(&pdev->dev);

	/* Clean up MHI state (always clear PREPARED to prevent double unprepare) */
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
		mhi_power_down(mhi_cntrl, false);
	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);

	pci_set_power_state(pdev, PCI_D0);
	pci_load_saved_state(pdev, mhi_pdev->pci_state);
	pci_restore_state(pdev);

	if (!mhi_pci_is_alive(mhi_cntrl))
		goto err_try_reset;

	err = mhi_prepare_for_power_up(mhi_cntrl);
	if (err)
		goto err_try_reset;
	set_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status);

	err = mhi_async_power_up(mhi_cntrl);
	if (err)
		goto err_unprepare;

	dev_dbg(&pdev->dev, "Recovery completed\n");

	set_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
	return;

err_unprepare:
	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);
err_try_reset:
	err = pci_reset_function(pdev);
	if (err)
		dev_err(&pdev->dev, "Recovery failed: %d\n", err);
}

static void health_check(struct timer_list *t)
{
	struct mhi_pci_device *mhi_pdev = from_timer(mhi_pdev, t, health_check_timer);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	if (unlikely(atomic_read(&fx3_esoc_crashed))) {
		dev_err_once(mhi_cntrl->cntrl_dev,
			     "fx3_mhi: modem crashed (fx3_esoc_crashed=1), stopping health_check\n");
		return;
	}

	if (system_state != SYSTEM_RUNNING ||
	    !test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status))
		return;

	if (!mhi_pci_is_alive(mhi_cntrl)) {
		if (mhi_pdev->esoc_hook_registered) {
			dev_err(mhi_cntrl->cntrl_dev,
				"FX3 %s: link dead, scheduling link recovery\n",
				FX3_MHI_BUILD_ID);
			queue_work(system_long_wq, &mhi_pdev->link_recover_work);
			return;
		}
		dev_err(mhi_cntrl->cntrl_dev, "Device died\n");
		queue_work(system_long_wq, &mhi_pdev->recovery_work);
		return;
	}

	/* reschedule in two seconds */
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
}

/*
 * FX3: mhi_register_controller() -> parse_config() returns -EINVAL from
 * parse_ch_cfg()/parse_ev_cfg() without printing anything for most rules.
 * Re-apply those rules here first, name the offending entry, and print a
 * digest of the table so the loaded build is unambiguous in dmesg.
 */
static int fx3_mhi_config_check(struct device *dev,
				const struct mhi_controller_config *cfg)
{
	char digest[1024];
	unsigned int i, zero = 0, len = 0;
	u32 max_chan;

	if (!cfg || !cfg->ch_cfg || !cfg->event_cfg) {
		dev_err(dev, "FX3 %s: controller config missing\n", FX3_MHI_BUILD_ID);
		return -EINVAL;
	}

	max_chan = cfg->max_channels;
	for (i = 0; i < cfg->num_channels; i++) {
		const struct mhi_channel_config *ch = &cfg->ch_cfg[i];

		if (len < sizeof(digest))
			len += scnprintf(digest + len, sizeof(digest) - len,
					 "%u:%u ", ch->num, ch->num_elements);

		if (ch->num >= max_chan) {
			dev_err(dev, "FX3 cfg: chan %u (%s) >= max_channels %u\n",
				ch->num, ch->name, max_chan);
			return -EINVAL;
		}
		if (!ch->num_elements) {
			dev_err(dev, "FX3 cfg: chan %u (%s) num_elements == 0 (mhi core would return -EINVAL silently)\n",
				ch->num, ch->name);
			zero++;
		}
		if (ch->auto_queue && ch->dir != DMA_FROM_DEVICE) {
			dev_err(dev, "FX3 cfg: chan %u (%s) auto_queue without DMA_FROM_DEVICE\n",
				ch->num, ch->name);
			return -EINVAL;
		}
		if ((ch->dir == DMA_BIDIRECTIONAL || ch->dir == DMA_NONE) &&
		    !ch->offload_channel) {
			dev_err(dev, "FX3 cfg: chan %u (%s) dir %d without offload_channel\n",
				ch->num, ch->name, ch->dir);
			return -EINVAL;
		}
		if (!ch->offload_channel &&
		    ch->doorbell != MHI_DB_BRST_DISABLE &&
		    ch->doorbell != MHI_DB_BRST_ENABLE) {
			dev_err(dev, "FX3 cfg: chan %u (%s) invalid doorbell %d\n",
				ch->num, ch->name, ch->doorbell);
			return -EINVAL;
		}
	}

	for (i = 0; i < cfg->num_events; i++) {
		const struct mhi_event_config *ev = &cfg->event_cfg[i];

		if (ev->channel != U32_MAX && ev->channel >= max_chan) {
			dev_err(dev, "FX3 cfg: event %u channel %u >= max_channels %u\n",
				i, ev->channel, max_chan);
			return -EINVAL;
		}
		if (ev->mode != MHI_DB_BRST_DISABLE &&
		    ev->mode != MHI_DB_BRST_ENABLE) {
			dev_err(dev, "FX3 cfg: event %u invalid brstmode %d\n",
				i, ev->mode);
			return -EINVAL;
		}
		if (ev->data_type != MHI_ER_DATA && ev->data_type != MHI_ER_CTRL) {
			dev_err(dev, "FX3 cfg: event %u unsupported data_type %d\n",
				i, ev->data_type);
			return -EINVAL;
		}
	}

	if (zero) {
		dev_err(dev, "FX3 cfg: %u channel(s) have a zero-length TRE ring\n",
			zero);
		return -EINVAL;
	}

	dev_info(dev, "FX3 %s: cfg %u channels, %u events, max_channels %u, validated\n",
		 FX3_MHI_BUILD_ID, cfg->num_channels, cfg->num_events, max_chan);
	dev_info(dev, "FX3 %s: chan:elems %s\n", FX3_MHI_BUILD_ID, digest);
	return 0;
}

/*
 * FX3: verify PCI config space of both endpoint and upstream root port
 * BEFORE touching BAR0 MMIO, to avoid an unrecoverable AXI bus hang if the
 * bridge memory window or command bits are not enabled.
 */
static int fx3_mhi_pci_audit(struct pci_dev *pdev)
{
	struct pci_dev *bridge = pdev->bus ? pdev->bus->self : NULL;
	u16 vid = 0, did = 0, ep_cmd = 0, ep_sta = 0;
	u16 br_cmd = 0, mem_base = 0, mem_limit = 0;
	resource_size_t bar0 = pci_resource_start(pdev, MHI_PCI_DEFAULT_BAR_NUM);
	resource_size_t bar0_len = pci_resource_len(pdev, MHI_PCI_DEFAULT_BAR_NUM);
	u32 win_base = 0, win_limit = 0;

	pci_read_config_word(pdev, PCI_VENDOR_ID, &vid);
	pci_read_config_word(pdev, PCI_DEVICE_ID, &did);
	pci_read_config_word(pdev, PCI_COMMAND, &ep_cmd);
	pci_read_config_word(pdev, PCI_STATUS, &ep_sta);
	if (bridge) {
		pci_read_config_word(bridge, PCI_COMMAND, &br_cmd);
		pci_read_config_word(bridge, PCI_MEMORY_BASE, &mem_base);
		pci_read_config_word(bridge, PCI_MEMORY_LIMIT, &mem_limit);
		win_base = ((u32)(mem_base & 0xfff0)) << 16;
		win_limit = (((u32)(mem_limit & 0xfff0)) << 16) | 0xfffff;
	}

	dev_info(&pdev->dev,
		 "FX3 %s: audit ep=%04x:%04x cmd=0x%04x sta=0x%04x bar0=%pa+%pa br_cmd=0x%04x win=0x%08x..0x%08x\n",
		 FX3_MHI_BUILD_ID, vid, did, ep_cmd, ep_sta, &bar0, &bar0_len,
		 br_cmd, win_base, win_limit);

	if (vid == 0xffff || vid == 0) {
		dev_err(&pdev->dev, "FX3 %s: EP config space unreachable (vid=0x%04x); refusing BAR0 MMIO\n",
			FX3_MHI_BUILD_ID, vid);
		return -EIO;
	}
	if ((ep_cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
	    (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) {
		dev_err(&pdev->dev, "FX3 %s: EP cmd=0x%04x missing MEM|MASTER; refusing BAR0 MMIO\n",
			FX3_MHI_BUILD_ID, ep_cmd);
		return -EIO;
	}
	if (bridge) {
		if ((br_cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
		    (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) {
			dev_err(&pdev->dev, "FX3 %s: bridge cmd=0x%04x missing MEM|MASTER; refusing BAR0 MMIO\n",
				FX3_MHI_BUILD_ID, br_cmd);
			return -EIO;
		}
		if (win_base > win_limit || bar0 < win_base ||
		    (bar0 + bar0_len - 1) > win_limit) {
			dev_err(&pdev->dev, "FX3 %s: BAR0 %pa+%pa outside bridge window 0x%08x..0x%08x; refusing BAR0 MMIO\n",
				FX3_MHI_BUILD_ID, &bar0, &bar0_len, win_base, win_limit);
			return -EIO;
		}
	}
	return 0;
}

static void mhi_pci_esoc_mdm_crash(void *priv)
{
	struct mhi_pci_device *mhi_pdev = priv;
	struct pci_dev *pdev = to_pci_dev(mhi_pdev->mhi_cntrl.cntrl_dev);

	atomic_set(&fx3_esoc_crashed, 1);
	smp_wmb();
	del_timer(&mhi_pdev->health_check_timer);
	dev_err(&pdev->dev,
		"FX3 %s: esoc mdm_crash hook -> blocked BAR0 MMIO & stopped health_check\n",
		FX3_MHI_BUILD_ID);
}

static void mhi_pci_esoc_power_off(void *priv, unsigned int flags)
{
	struct mhi_pci_device *mhi_pdev = priv;
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	bool crashed = !!(flags & ESOC_HOOK_MDM_CRASH);
	int err;

	dev_info(&pdev->dev, "FX3 %s: esoc power_off hook (flags=0x%x crashed=%d)\n",
		 FX3_MHI_BUILD_ID, flags, crashed);

	cancel_delayed_work_sync(&mhi_pdev->bringup_work);
	del_timer_sync(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);

	mutex_lock(&mhi_pdev->pm_mutex);

	if (crashed) {
		atomic_set(&fx3_esoc_crashed, 1);
		smp_wmb();
	}

	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
		mhi_power_down(mhi_cntrl, false);

	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);

	if (!test_and_set_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status)) {
		if (!crashed)
			pci_set_power_state(pdev, PCI_D3hot);
		err = msm_pcie_pm_control(MSM_PCIE_SUSPEND,
					  pci_domain_nr(pdev->bus),
					  pdev, NULL,
					  crashed ? MSM_PCIE_CONFIG_LINKDOWN : 0);
		if (err) {
			dev_err(&pdev->dev,
				"FX3 %s: msm_pcie_pm_control(SUSPEND) failed: %d\n",
				FX3_MHI_BUILD_ID, err);
			clear_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status);
		} else {
			dev_info(&pdev->dev,
				 "FX3 %s: PCIe RC%d suspended cleanly\n",
				 FX3_MHI_BUILD_ID, pci_domain_nr(pdev->bus));
		}
	}

	mutex_unlock(&mhi_pdev->pm_mutex);
}

static int mhi_pci_esoc_power_on(void *priv, unsigned int flags)
{
	struct mhi_pci_device *mhi_pdev = priv;
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int err;

	mutex_lock(&mhi_pdev->pm_mutex);

	if (test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    (!test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status) &&
	     delayed_work_pending(&mhi_pdev->bringup_work))) {
		dev_info(&pdev->dev,
			 "FX3 %s: esoc power_on: already active/bringing up, skipping\n",
			 FX3_MHI_BUILD_ID);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	dev_info(&pdev->dev, "FX3 %s: esoc power_on hook (flags=0x%x)\n",
		 FX3_MHI_BUILD_ID, flags);

	atomic_set(&fx3_esoc_crashed, 0);
	smp_wmb();

	if (test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status)) {
		err = msm_pcie_pm_control(MSM_PCIE_RESUME,
					  pci_domain_nr(pdev->bus),
					  pdev, NULL, 0);
		if (err) {
			dev_err(&pdev->dev,
				"FX3 %s: msm_pcie_pm_control(RESUME) failed: %d\n",
				FX3_MHI_BUILD_ID, err);
			mutex_unlock(&mhi_pdev->pm_mutex);
			return err;
		}
		clear_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status);
		dev_info(&pdev->dev,
			 "FX3 %s: PCIe RC%d resumed cleanly\n",
			 FX3_MHI_BUILD_ID, pci_domain_nr(pdev->bus));
	}

	pci_set_power_state(pdev, PCI_D0);
	pci_load_saved_state(pdev, mhi_pdev->pci_state);
	pci_restore_state(pdev);
	pci_set_master(pdev);

	err = fx3_mhi_pci_audit(pdev);
	if (err) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return err;
	}

	if (!test_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status)) {
		err = mhi_register_controller(mhi_cntrl, mhi_pdev->cfg);
		if (err) {
			dev_err(&pdev->dev,
				"FX3 %s: mhi_register_controller failed: %d\n",
				FX3_MHI_BUILD_ID, err);
			mutex_unlock(&mhi_pdev->pm_mutex);
			return err;
		}
		set_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status);
	}

	err = mhi_prepare_for_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"FX3 %s: mhi_prepare_for_power_up failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return err;
	}
	set_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status);

	err = mhi_async_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"FX3 %s: mhi_async_power_up failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
			mhi_unprepare_after_power_down(mhi_cntrl);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return err;
	}

	set_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
	dev_info(&pdev->dev, "FX3 %s: esoc power_on completed (async BHI -> SAHARA)\n",
		 FX3_MHI_BUILD_ID);

	mutex_unlock(&mhi_pdev->pm_mutex);
	return 0;
}

static void fx3_link_recover_work(struct work_struct *work)
{
	struct mhi_pci_device *mhi_pdev = container_of(work, struct mhi_pci_device,
						       link_recover_work);
	struct pci_dev *pdev = to_pci_dev(mhi_pdev->mhi_cntrl.cntrl_dev);
	int n, err;

	if (system_state != SYSTEM_RUNNING || !mhi_pdev->esoc_hook_registered)
		return;

	n = atomic_inc_return(&mhi_pdev->link_recover_cnt);
	if (n > max_link_recover) {
		dev_err_once(&pdev->dev, "FX3 %s: link recovery budget exhausted (%u)\n",
			     FX3_MHI_BUILD_ID, max_link_recover);
		return;
	}

	dev_warn(&pdev->dev, "FX3 %s: link recovery attempt %d/%u\n",
		 FX3_MHI_BUILD_ID, n, max_link_recover);

	/* Tear down MHI and force RC2 down as link-down, then retrain and power MHI up. */
	mhi_pci_esoc_power_off(mhi_pdev, ESOC_HOOK_MDM_CRASH);
	msleep(100);
	err = mhi_pci_esoc_power_on(mhi_pdev, 0);
	if (err)
		dev_err(&pdev->dev, "FX3 %s: link recovery attempt %d failed: %d\n",
			FX3_MHI_BUILD_ID, n, err);
	else
		dev_info(&pdev->dev, "FX3 %s: link recovery attempt %d: MHI power-up issued\n",
			 FX3_MHI_BUILD_ID, n);
}

static void mhi_pci_bringup_work(struct work_struct *work)
{
	struct mhi_pci_device *mhi_pdev = container_of(to_delayed_work(work),
						       struct mhi_pci_device,
						       bringup_work);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int err;

	if (!mhi_pdev->esoc_hook_registered) {
		err = fx3_esoc_register_client_hook(0, &mhi_pdev->esoc_hook);
		if (!err) {
			mhi_pdev->esoc_hook_registered = true;
			dev_info(&pdev->dev,
				 "FX3 %s: registered esoc0 client hook (deferred)\n",
				 FX3_MHI_BUILD_ID);
		} else {
			dev_warn(&pdev->dev,
				 "FX3 %s: deferred esoc0 hook registration failed: %d\n",
				 FX3_MHI_BUILD_ID, err);
		}
	}

	mutex_lock(&mhi_pdev->pm_mutex);

	if (test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status)) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return;
	}

	dev_info(&pdev->dev, "FX3 %s: deferred bringup start (max_stage=%u defer_ms=%u rpm=%d)\n",
		 FX3_MHI_BUILD_ID, fx3_max_stage, fx3_defer_ms, fx3_enable_rpm);

	err = fx3_mhi_pci_audit(pdev);
	if (err)
		goto out_unlock;

	if (fx3_max_stage <= 1) {
		dev_info(&pdev->dev, "FX3 %s: stopping after stage 1 (no BAR0 MMIO)\n",
			 FX3_MHI_BUILD_ID);
		goto out_unlock;
	}

	dev_info(&pdev->dev, "FX3 %s: stage 2: calling mhi_register_controller\n",
		 FX3_MHI_BUILD_ID);
	err = mhi_register_controller(mhi_cntrl, mhi_pdev->cfg);
	if (err) {
		dev_err(&pdev->dev,
			"FX3 %s: mhi_register_controller failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		goto out_unlock;
	}
	set_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status);
	dev_info(&pdev->dev, "FX3 %s: stage 2 ok: %s soc=%u:%u rev=%u.%u\n",
		 FX3_MHI_BUILD_ID, dev_name(&mhi_cntrl->mhi_dev->dev),
		 mhi_cntrl->family_number, mhi_cntrl->device_number,
		 mhi_cntrl->major_version, mhi_cntrl->minor_version);

	if (fx3_max_stage <= 2) {
		dev_info(&pdev->dev, "FX3 %s: stopping after stage 2\n",
			 FX3_MHI_BUILD_ID);
		goto out_unlock;
	}

	dev_info(&pdev->dev, "FX3 %s: stage 3: calling mhi_prepare_for_power_up\n",
		 FX3_MHI_BUILD_ID);
	err = mhi_prepare_for_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"FX3 %s: mhi_prepare_for_power_up failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		goto out_unlock;
	}
	set_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status);
	dev_info(&pdev->dev, "FX3 %s: stage 3 ok: bhi_off=0x%lx\n",
		 FX3_MHI_BUILD_ID,
		 (unsigned long)(mhi_cntrl->bhi - mhi_cntrl->regs));

	if (fx3_max_stage <= 3) {
		dev_info(&pdev->dev, "FX3 %s: stopping after stage 3\n",
			 FX3_MHI_BUILD_ID);
		goto out_unlock;
	}

	/*
	 * FX3: flashless SDX55M loads sbl1.mbn over BHI and pauses in MHI_EE_SBL
	 * waiting for mdm_helper over SAHARA.  Use mhi_async_power_up() instead
	 * of mhi_sync_power_up() (which times out waiting for MHI_EE_AMSS and
	 * tears down the controller).
	 */
	dev_info(&pdev->dev, "FX3 %s: stage 4: calling mhi_async_power_up\n",
		 FX3_MHI_BUILD_ID);
	err = mhi_async_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"FX3 %s: mhi_async_power_up failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		goto out_unlock;
	}

	set_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	dev_info(&pdev->dev, "FX3 %s: stage 4 ok: async power-up queued (BHI -> SBL -> SAHARA)\n",
		 FX3_MHI_BUILD_ID);

	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);

	if (fx3_enable_rpm && (pdev->pme_support & (1 << PCI_D3hot))) {
		pm_runtime_set_autosuspend_delay(&pdev->dev, 2000);
		pm_runtime_use_autosuspend(&pdev->dev);
		pm_runtime_mark_last_busy(&pdev->dev);
		pm_runtime_put_noidle(&pdev->dev);
		set_bit(MHI_PCI_DEV_RPM_ACTIVE, &mhi_pdev->status);
	}

out_unlock:
	mutex_unlock(&mhi_pdev->pm_mutex);
}

static int mhi_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	const struct mhi_pci_dev_info *info = (struct mhi_pci_dev_info *) id->driver_data;
	const struct mhi_controller_config *mhi_cntrl_config;
	struct mhi_pci_device *mhi_pdev;
	struct mhi_controller *mhi_cntrl;
	int err;

	dev_info(&pdev->dev, "FX3 %s: probe start (%s)\n",
		 FX3_MHI_BUILD_ID, info->name);

	/* mhi_pdev.mhi_cntrl must be zero-initialized */
	mhi_pdev = devm_kzalloc(&pdev->dev, sizeof(*mhi_pdev), GFP_KERNEL);
	if (!mhi_pdev)
		return -ENOMEM;

	INIT_WORK(&mhi_pdev->recovery_work, mhi_pci_recovery_work);
	INIT_WORK(&mhi_pdev->link_recover_work, fx3_link_recover_work);
	atomic_set(&mhi_pdev->link_recover_cnt, 0);
	INIT_DELAYED_WORK(&mhi_pdev->bringup_work, mhi_pci_bringup_work);
	timer_setup(&mhi_pdev->health_check_timer, health_check, 0);
	mutex_init(&mhi_pdev->pm_mutex);

	mhi_cntrl_config = info->config;
	mhi_pdev->cfg = mhi_cntrl_config;
	mhi_cntrl = &mhi_pdev->mhi_cntrl;

	mhi_cntrl->cntrl_dev = &pdev->dev;
	mhi_cntrl->iova_start = 0;
	mhi_cntrl->iova_stop = (dma_addr_t)DMA_BIT_MASK(info->dma_data_width);
	mhi_cntrl->fw_image = info->fw;
	mhi_cntrl->edl_image = info->edl;

	mhi_cntrl->read_reg = mhi_pci_read_reg;
	mhi_cntrl->write_reg = mhi_pci_write_reg;
	mhi_cntrl->status_cb = mhi_pci_status_cb;
	mhi_cntrl->runtime_get = mhi_pci_runtime_get;
	mhi_cntrl->runtime_put = mhi_pci_runtime_put;
	mhi_cntrl->mru = info->mru_default;

	if (info->sideband_wake) {
		mhi_cntrl->wake_get = mhi_pci_wake_get_nop;
		mhi_cntrl->wake_put = mhi_pci_wake_put_nop;
		mhi_cntrl->wake_toggle = mhi_pci_wake_toggle_nop;
	}

	err = mhi_pci_claim(mhi_cntrl, info->bar_num, DMA_BIT_MASK(info->dma_data_width));
	if (err) {
		dev_err(&pdev->dev, "FX3 %s: mhi_pci_claim failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		return err;
	}
	dev_info(&pdev->dev, "FX3 %s: BAR%d mapped, len=%zu\n",
		 FX3_MHI_BUILD_ID, info->bar_num, mhi_cntrl->reg_len);

	err = mhi_pci_get_irqs(mhi_cntrl, mhi_cntrl_config);
	if (err) {
		dev_err(&pdev->dev, "FX3 %s: mhi_pci_get_irqs failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		return err;
	}

	pci_set_drvdata(pdev, mhi_pdev);

	/* Have stored pci confspace at hand for restore in sudden PCI error.
	 * cache the state locally and discard the PCI core one.
	 */
	pci_save_state(pdev);
	mhi_pdev->pci_state = pci_store_saved_state(pdev);
	pci_load_saved_state(pdev, NULL);

	pci_enable_pcie_error_reporting(pdev);

	err = fx3_mhi_config_check(&pdev->dev, mhi_cntrl_config);
	if (err) {
		dev_err(&pdev->dev,
			"FX3 %s: controller config rejected by our own validation: %d\n",
			FX3_MHI_BUILD_ID, err);
		goto err_disable_reporting;
	}

	mhi_pdev->esoc_hook.name = "mhi_pci_generic";
	mhi_pdev->esoc_hook.priv = mhi_pdev;
	mhi_pdev->esoc_hook.prio = ESOC_MHI_HOOK;
	mhi_pdev->esoc_hook.esoc_link_power_on = mhi_pci_esoc_power_on;
	mhi_pdev->esoc_hook.esoc_link_power_off = mhi_pci_esoc_power_off;
	mhi_pdev->esoc_hook.esoc_link_mdm_crash = mhi_pci_esoc_mdm_crash;
	err = fx3_esoc_register_client_hook(0, &mhi_pdev->esoc_hook);
	if (!err) {
		mhi_pdev->esoc_hook_registered = true;
		dev_info(&pdev->dev, "FX3 %s: registered esoc0 client hook\n",
			 FX3_MHI_BUILD_ID);
	} else {
		dev_info(&pdev->dev,
			 "FX3 %s: esoc0 client hook deferred (%d), will retry in bringup_work\n",
			 FX3_MHI_BUILD_ID, err);
	}

	/*
	 * FX3: defer BAR0 MMIO + MHI registration/power-up until after
	 * msm_pcie_enumerate() finishes pci_host_probe(), sets dev->enumerated,
	 * and releases enumerate_lock.
	 */
	dev_info(&pdev->dev, "FX3 %s: probe handoff ok, scheduling bringup_work in %u ms (max_stage=%u)\n",
		 FX3_MHI_BUILD_ID, fx3_defer_ms, fx3_max_stage);
	schedule_delayed_work(&mhi_pdev->bringup_work,
			      msecs_to_jiffies(fx3_defer_ms));

	return 0;

err_disable_reporting:
	pci_disable_pcie_error_reporting(pdev);

	return err;
}

static void mhi_pci_remove(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	if (mhi_pdev->esoc_hook_registered) {
		fx3_esoc_unregister_client_hook(0, &mhi_pdev->esoc_hook);
		mhi_pdev->esoc_hook_registered = false;
	}

	cancel_delayed_work_sync(&mhi_pdev->bringup_work);
	del_timer_sync(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);
	cancel_work_sync(&mhi_pdev->link_recover_work);

	mutex_lock(&mhi_pdev->pm_mutex);

	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
		mhi_power_down(mhi_cntrl, true);

	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);

	/* balancing bringup put_noidle */
	if (test_and_clear_bit(MHI_PCI_DEV_RPM_ACTIVE, &mhi_pdev->status))
		pm_runtime_get_noresume(&pdev->dev);

	if (test_and_clear_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status))
		mhi_unregister_controller(mhi_cntrl);

	mutex_unlock(&mhi_pdev->pm_mutex);

	pci_disable_pcie_error_reporting(pdev);
}

static void mhi_pci_shutdown(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	cancel_delayed_work_sync(&mhi_pdev->bringup_work);
	del_timer_sync(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);
	cancel_work_sync(&mhi_pdev->link_recover_work);

	mutex_lock(&mhi_pdev->pm_mutex);

	/*
	 * Match 4.19 mhi_qcom: esoc reboot notifier may have already reset or
	 * powered down SDX55M; avoid graceful BAR MMIO, unregister, and D3hot.
	 */
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
		mhi_power_down(mhi_cntrl, false);
	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);

	mutex_unlock(&mhi_pdev->pm_mutex);
}

static void mhi_pci_reset_prepare(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	dev_info(&pdev->dev, "reset\n");

	del_timer(&mhi_pdev->health_check_timer);

	/* Clean up MHI state */
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status)) {
		mhi_power_down(mhi_cntrl, false);
		mhi_unprepare_after_power_down(mhi_cntrl);
	}

	/* cause internal device reset */
	mhi_soc_reset(mhi_cntrl);

	/* Be sure device reset has been executed */
	msleep(MHI_POST_RESET_DELAY_MS);
}

static void mhi_pci_reset_done(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int err;

	/* Restore initial known working PCI state */
	pci_load_saved_state(pdev, mhi_pdev->pci_state);
	pci_restore_state(pdev);

	/* Is device status available ? */
	if (!mhi_pci_is_alive(mhi_cntrl)) {
		dev_err(&pdev->dev, "reset failed\n");
		return;
	}

	err = mhi_prepare_for_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"FX3 %s: mhi_prepare_for_power_up failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		return;
	}

	err = mhi_async_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"FX3 %s: mhi_async_power_up failed: %d\n",
			FX3_MHI_BUILD_ID, err);
		mhi_unprepare_after_power_down(mhi_cntrl);
		return;
	}

	set_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
}

static pci_ers_result_t mhi_pci_error_detected(struct pci_dev *pdev,
					       pci_channel_state_t state)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	dev_err(&pdev->dev, "PCI error detected, state = %u\n", state);

	if (state == pci_channel_io_perm_failure)
		return PCI_ERS_RESULT_DISCONNECT;

	/* Clean up MHI state */
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status)) {
		mhi_power_down(mhi_cntrl, false);
		mhi_unprepare_after_power_down(mhi_cntrl);
	} else {
		/* Nothing to do */
		return PCI_ERS_RESULT_RECOVERED;
	}

	pci_disable_device(pdev);

	return PCI_ERS_RESULT_NEED_RESET;
}

static pci_ers_result_t mhi_pci_slot_reset(struct pci_dev *pdev)
{
	if (pci_enable_device(pdev)) {
		dev_err(&pdev->dev, "Cannot re-enable PCI device after reset.\n");
		return PCI_ERS_RESULT_DISCONNECT;
	}

	return PCI_ERS_RESULT_RECOVERED;
}

static void mhi_pci_io_resume(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);

	dev_err(&pdev->dev, "PCI slot reset done\n");

	queue_work(system_long_wq, &mhi_pdev->recovery_work);
}

static const struct pci_error_handlers mhi_pci_err_handler = {
	.error_detected = mhi_pci_error_detected,
	.slot_reset = mhi_pci_slot_reset,
	.resume = mhi_pci_io_resume,
	.reset_prepare = mhi_pci_reset_prepare,
	.reset_done = mhi_pci_reset_done,
};

static int  __maybe_unused mhi_pci_runtime_suspend(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int err;

	if (test_and_set_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status))
		return 0;

	del_timer(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);

	if (!test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
			mhi_cntrl->ee != MHI_EE_AMSS)
		goto pci_suspend; /* Nothing to do at MHI level */

	/* Transition to M3 state */
	err = mhi_pm_suspend(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev, "failed to suspend device: %d\n", err);
		clear_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status);
		return -EBUSY;
	}

pci_suspend:
	pci_disable_device(pdev);
	pci_wake_from_d3(pdev, true);

	return 0;
}

static int __maybe_unused mhi_pci_runtime_resume(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int err;

	if (!test_and_clear_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status))
		return 0;

	err = pci_enable_device(pdev);
	if (err)
		goto err_recovery;

	pci_set_master(pdev);
	pci_wake_from_d3(pdev, false);

	if (!test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
			mhi_cntrl->ee != MHI_EE_AMSS)
		return 0; /* Nothing to do at MHI level */

	/* Exit M3, transition to M0 state */
	err = mhi_pm_resume(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev, "failed to resume device: %d\n", err);
		goto err_recovery;
	}

	/* Resume health check */
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);

	/* It can be a remote wakeup (no mhi runtime_get), update access time */
	pm_runtime_mark_last_busy(dev);

	return 0;

err_recovery:
	/* Do not fail to not mess up our PCI device state, the device likely
	 * lost power (d3cold) and we simply need to reset it from the recovery
	 * procedure, trigger the recovery asynchronously to prevent system
	 * suspend exit delaying.
	 */
	queue_work(system_long_wq, &mhi_pdev->recovery_work);
	pm_runtime_mark_last_busy(dev);

	return 0;
}

static int fx3_sys_suspend(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int err;

	cancel_work_sync(&mhi_pdev->link_recover_work);
	mutex_lock(&mhi_pdev->pm_mutex);

	if (!test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status) ||
	    mhi_cntrl->ee != MHI_EE_AMSS || atomic_read(&fx3_esoc_crashed)) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	del_timer_sync(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);

	err = mhi_pm_suspend(mhi_cntrl);
	if (err) {
		dev_err(dev, "FX3 %s: M3 suspend failed: %d\n", FX3_MHI_BUILD_ID, err);
		mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return -EBUSY;
	}
	set_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status);

	/* A saved state makes the PCI core skip its own D-state handling. */
	pci_save_state(pdev);
	kfree(mhi_pdev->sys_pci_state);
	mhi_pdev->sys_pci_state = pci_store_saved_state(pdev);

	if (sys_link_mode >= 2) {
		pci_set_power_state(pdev, PCI_D3hot);
		err = msm_pcie_pm_control(MSM_PCIE_SUSPEND, pci_domain_nr(pdev->bus),
					  pdev, NULL, 0);
		if (err)
			dev_err(dev, "FX3 %s: sys RC%d suspend failed: %d (link stays up)\n",
				FX3_MHI_BUILD_ID, pci_domain_nr(pdev->bus), err);
		else
			set_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status);
	}

	mutex_unlock(&mhi_pdev->pm_mutex);
	return 0;
}

static int fx3_sys_resume(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int i, err = 0;

	mutex_lock(&mhi_pdev->pm_mutex);

	if (!test_and_clear_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status)) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	if (test_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status)) {
		for (i = 0; i < 3; i++) {
			err = msm_pcie_pm_control(MSM_PCIE_RESUME, pci_domain_nr(pdev->bus),
						  pdev, NULL, 0);
			if (!err)
				break;
			dev_warn(dev, "FX3 %s: sys RC%d resume try %d failed: %d\n",
				 FX3_MHI_BUILD_ID, pci_domain_nr(pdev->bus), i + 1, err);
			msleep(50 * (i + 1));
		}
		if (err)
			goto recover;
		clear_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status);
	}

	pci_set_power_state(pdev, PCI_D0);
	if (mhi_pdev->sys_pci_state)
		pci_load_saved_state(pdev, mhi_pdev->sys_pci_state);
	pci_restore_state(pdev);
	pci_set_master(pdev);

	err = fx3_mhi_pci_audit(pdev);
	if (err)
		goto recover;

	err = mhi_pm_resume(mhi_cntrl);
	if (err) {
		dev_err(dev, "FX3 %s: M0 resume failed: %d\n", FX3_MHI_BUILD_ID, err);
		goto recover;
	}

	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
	mutex_unlock(&mhi_pdev->pm_mutex);
	return 0;

recover:
	clear_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status);
	mutex_unlock(&mhi_pdev->pm_mutex);
	queue_work(system_long_wq, &mhi_pdev->link_recover_work);
	return 0;
}

static int  __maybe_unused mhi_pci_suspend(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);

	pm_runtime_disable(dev);
	if (mhi_pdev->esoc_hook_registered && sys_link_mode)
		return fx3_sys_suspend(dev);
	return mhi_pci_runtime_suspend(dev);
}

static int __maybe_unused mhi_pci_resume(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	int ret;

	/* Depending the platform, device may have lost power (d3cold), we need
	 * to resume it now to check its state and recover when necessary.
	 */
	if (mhi_pdev->esoc_hook_registered && sys_link_mode)
		ret = fx3_sys_resume(dev);
	else
		ret = mhi_pci_runtime_resume(dev);
	pm_runtime_enable(dev);

	return ret;
}

static int __maybe_unused mhi_pci_freeze(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	/* We want to stop all operations, hibernation does not guarantee that
	 * device will be in the same state as before freezing, especially if
	 * the intermediate restore kernel reinitializes MHI device with new
	 * context.
	 */
	flush_work(&mhi_pdev->recovery_work);
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status)) {
		mhi_power_down(mhi_cntrl, true);
		mhi_unprepare_after_power_down(mhi_cntrl);
	}

	return 0;
}

static int __maybe_unused mhi_pci_restore(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);

	/* Reinitialize the device */
	queue_work(system_long_wq, &mhi_pdev->recovery_work);

	return 0;
}

static const struct dev_pm_ops mhi_pci_pm_ops = {
	SET_RUNTIME_PM_OPS(mhi_pci_runtime_suspend, mhi_pci_runtime_resume, NULL)
#ifdef CONFIG_PM_SLEEP
	.suspend = mhi_pci_suspend,
	.resume = mhi_pci_resume,
	.freeze = mhi_pci_freeze,
	.thaw = mhi_pci_restore,
	.poweroff = mhi_pci_freeze,
	.restore = mhi_pci_restore,
#endif
};

static struct pci_driver mhi_pci_driver = {
	.name		= "mhi-pci-generic",
	.id_table	= mhi_pci_id_table,
	.probe		= mhi_pci_probe,
	.remove		= mhi_pci_remove,
	.shutdown	= mhi_pci_shutdown,
	.err_handler	= &mhi_pci_err_handler,
	.driver.pm	= &mhi_pci_pm_ops
};
module_pci_driver(mhi_pci_driver);

MODULE_AUTHOR("Loic Poulain <loic.poulain@linaro.org>");
MODULE_DESCRIPTION("Modem Host Interface (MHI) PCI controller driver");
MODULE_LICENSE("GPL");
