/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QSEECOM_MEM_H__
#define __QSEECOM_MEM_H__

#include <linux/types.h>

enum qseecom_mem_region_id {
	QSEECOM_MEM_TA = 0,
	QSEECOM_MEM_USER_CONTIG,
	QSEECOM_MEM_QSEECOM,
	QSEECOM_MEM_NR,
};

struct device;

int qseecom_mem_init(struct device *dev);
int qseecom_ion_register(void);
void qseecom_ion_unregister(void);
bool qseecom_mem_region_valid(enum qseecom_mem_region_id id);
phys_addr_t qseecom_mem_region_base(enum qseecom_mem_region_id id);
size_t qseecom_mem_region_size(enum qseecom_mem_region_id id);

#endif
