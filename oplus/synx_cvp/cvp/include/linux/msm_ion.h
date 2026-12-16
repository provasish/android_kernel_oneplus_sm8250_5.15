/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CVP_MSM_ION_COMPAT_H_
#define _CVP_MSM_ION_COMPAT_H_

#include <linux/bitops.h>

#define ION_FLAG_CACHED         BIT(0)
#define ION_FLAG_CP_TOUCH       BIT(17)
#define ION_FLAG_CP_BITSTREAM   BIT(18)
#define ION_FLAG_CP_PIXEL       BIT(19)
#define ION_FLAG_CP_NON_PIXEL   BIT(20)
#define ION_FLAG_CP_CAMERA      BIT(21)
#define ION_FLAG_CP_SEC_DISPLAY BIT(25)
#define ION_FLAG_CP_APP         BIT(26)
#define ION_FLAG_SECURE         BIT(31)

#define ION_SYSTEM_HEAP_ID      25
#define ION_ADSP_HEAP_ID        22
#define ION_SECURE_HEAP_ID      9
#define ION_HEAP(bit)           (1U << (bit))

#endif
