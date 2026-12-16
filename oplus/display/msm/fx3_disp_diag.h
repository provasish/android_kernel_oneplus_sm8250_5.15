/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _FX3_DISP_DIAG_H_
#define _FX3_DISP_DIAG_H_

#include <linux/atomic.h>

extern atomic_t fx3_disp_enables;
extern atomic_t fx3_disp_disables;
extern atomic_t fx3_disp_set_power_cnt;
extern atomic_t fx3_disp_last_power_mode;
extern atomic_t fx3_disp_allow_bl;
extern atomic_t fx3_disp_unset_bl;
extern atomic_t fx3_disp_last_bl_req;
extern atomic_t fx3_disp_last_bl_wire;
extern atomic_t fx3_disp_bl_inv;
extern atomic_t fx3_disp_last_esd_0a;
extern atomic_t fx3_disp_esd_cnt;
extern atomic_t fx3_disp_commits;
extern atomic_t fx3_disp_kickoffs;
extern atomic_t fx3_disp_wr_ptr_irqs;
extern atomic_t fx3_disp_rd_ptr_irqs;
extern atomic_t fx3_disp_pp_done_irqs;
extern atomic_t fx3_disp_ctl_done_irqs;
extern atomic_t fx3_disp_last_crtc_active;
extern atomic_t fx3_disp_last_plane_cnt;
extern atomic_t fx3_disp_last_fb_id;
extern atomic_t fx3_disp_last_fb_w;
extern atomic_t fx3_disp_last_fb_h;
extern atomic_t fx3_disp_last_fb_fmt;
extern atomic_t fx3_disp_last_lp_prop;

void fx3_disp_log(const char *fmt, ...);

#endif /* _FX3_DISP_DIAG_H_ */
