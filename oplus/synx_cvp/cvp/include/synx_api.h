/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CVP_SYNX_COMPAT_H_
#define _CVP_SYNX_COMPAT_H_

#include <linux/types.h>

#define SYNX_STATE_INVALID           0
#define SYNX_STATE_ACTIVE            1
#define SYNX_STATE_SIGNALED_SUCCESS  2
#define SYNX_STATE_SIGNALED_ERROR    3
#define SYNX_STATE_SIGNALED_CANCEL   4
#define SYNX_STATE_SIGNALED_EXTERNAL 5

int cvp_synx_initialize(void *params);
int cvp_synx_uninitialize(void);
int cvp_synx_import(s32 h_synx, u32 secure_key, s32 *new_h_synx);
int cvp_synx_wait(s32 h_synx, u64 timeout_ms);
int cvp_synx_signal(s32 h_synx, u32 status);
int cvp_synx_release(s32 h_synx);

#define synx_initialize(p)         cvp_synx_initialize(p)
#define synx_uninitialize()        cvp_synx_uninitialize()
#define synx_import(h, k, nh)      cvp_synx_import((h), (k), (nh))
#define synx_wait(h, t)            cvp_synx_wait((h), (t))
#define synx_signal(h, s)          cvp_synx_signal((h), (s))
#define synx_release(h)            cvp_synx_release(h)

#endif
