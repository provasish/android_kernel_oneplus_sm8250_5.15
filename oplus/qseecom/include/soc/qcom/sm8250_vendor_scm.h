/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Interface of the initramfs vendor SCM module (qcom-scm.ko, name qcom_scm)
 * as seen by the SM8250 QSEECOM module.  Layouts are copied from the
 * msm-kernel headers that module was built with:
 *   include/soc/qcom/qseecom_scm.h   (struct qseecom_scm_desc)
 *   include/linux/qtee_shmbridge.h   (struct qtee_shm, bridge API)
 *   include/soc/qcom/secure_buffer.h (VMID_HLOS, PERM_*)
 * MODVERSIONS CRCs for these imports come from that module's Module.symvers.
 */
#ifndef __SM8250_VENDOR_SCM_H__
#define __SM8250_VENDOR_SCM_H__

#include <linux/types.h>

#define SCM_SVC_INFO		0x6
#define SCM_SVC_TZSCHEDULER	0xFC

#define MAX_SCM_ARGS 10
#define MAX_SCM_RETS 3

#define VMID_HLOS		0x3
#define PERM_READ		0x4
#define PERM_WRITE		0x2

struct qseecom_scm_desc {
	u32 arginfo;
	u64 args[MAX_SCM_ARGS];
	u64 ret[MAX_SCM_RETS];
};

struct qtee_shm {
	phys_addr_t paddr;
	void *vaddr;
	size_t size;
};

bool qcom_scm_is_available(void);
int qcom_scm_qseecom_call(u32 cmd_id, struct qseecom_scm_desc *desc,
			  bool retry);

bool qtee_shmbridge_is_enabled(void);
int32_t qtee_shmbridge_register(phys_addr_t paddr, size_t size,
				uint32_t *ns_vmid_list,
				uint32_t *ns_vm_perm_list,
				uint32_t ns_vmid_num, uint32_t tz_perm,
				uint64_t *handle);
int32_t qtee_shmbridge_deregister(uint64_t handle);
int32_t qtee_shmbridge_allocate_shm(size_t size, struct qtee_shm *shm);
void qtee_shmbridge_free_shm(struct qtee_shm *shm);
void qtee_shmbridge_flush_shm_buf(struct qtee_shm *shm);
void qtee_shmbridge_inv_shm_buf(struct qtee_shm *shm);

#endif
