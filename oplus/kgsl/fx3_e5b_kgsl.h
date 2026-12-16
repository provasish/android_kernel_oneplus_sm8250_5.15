/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Force-included after include/linux/kconfig.h. Keep the
 * remaining E5BS stubs. The packed mem_buf_dev now supplies its real
 * dma-buf ownership and VM permissions APIs.
 */
#undef CONFIG_QCOM_LLCC
#undef CONFIG_QCOM_LLCC_MODULE
#undef CONFIG_MSM_PERFORMANCE
#undef CONFIG_MSM_PERFORMANCE_MODULE
#undef CONFIG_QCOM_DCVS
#undef CONFIG_QCOM_DCVS_MODULE
#undef CONFIG_QCOM_VA_MINIDUMP
#undef CONFIG_QCOM_VA_MINIDUMP_MODULE

/* Out-of-tree provider module configs (present in vendor-out, unset in GKI KOUT) */
#ifndef CONFIG_ARM_SMMU_MODULE
#define CONFIG_ARM_SMMU_MODULE 1
#endif
#ifndef CONFIG_QCOM_COMMAND_DB_MODULE
#define CONFIG_QCOM_COMMAND_DB_MODULE 1
#endif
#ifndef CONFIG_QCOM_SOCINFO_MODULE
#define CONFIG_QCOM_SOCINFO_MODULE 1
#endif
#ifndef CONFIG_QCOM_MDT_LOADER_MODULE
#define CONFIG_QCOM_MDT_LOADER_MODULE 1
#endif
#ifndef CONFIG_QCOM_SECURE_BUFFER_MODULE
#define CONFIG_QCOM_SECURE_BUFFER_MODULE 1
#endif
#ifndef CONFIG_QCOM_MEM_BUF_MODULE
#define CONFIG_QCOM_MEM_BUF_MODULE 1
#endif
#ifndef CONFIG_COMMON_CLK_QCOM_MODULE
#define CONFIG_COMMON_CLK_QCOM_MODULE 1
#endif
