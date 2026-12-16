/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2023, Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * FX3 A1 out-of-tree subset of msm-kernel drivers/remoteproc/qcom_common.h
 * (msm-kernel 8b939bbf6d30).  Only the declarations consumed by the ESOC
 * sources are kept.  The sysmon prototypes are copied verbatim and are
 * declared unconditionally because the providers live in the already
 * deployed qcom_sysmon.ko while CONFIG_QCOM_SYSMON is unset in the target
 * GKI .config.  Their CRCs are cross-checked by abi-crc-probe/.
 */
#ifndef __RPROC_QCOM_COMMON_H__
#define __RPROC_QCOM_COMMON_H__

#include <linux/remoteproc.h>

struct reg_info {
	struct regulator *reg;
	int uV;
	int uA;
};

struct qcom_sysmon;

struct qcom_sysmon *qcom_add_sysmon_subdev(struct rproc *rproc,
					   const char *name,
					   int ssctl_instance);
void qcom_remove_sysmon_subdev(struct qcom_sysmon *sysmon);
bool qcom_sysmon_shutdown_acked(struct qcom_sysmon *sysmon);
uint32_t qcom_sysmon_get_txn_id(struct qcom_sysmon *sysmon);
int qcom_sysmon_get_reason(struct qcom_sysmon *sysmon, char *buf, size_t len);

#endif
