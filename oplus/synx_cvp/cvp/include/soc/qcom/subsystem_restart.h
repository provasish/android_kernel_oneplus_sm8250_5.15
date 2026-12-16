/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CVP_SUBSYS_RESTART_COMPAT_H_
#define _CVP_SUBSYS_RESTART_COMPAT_H_

#include <linux/printk.h>

static inline void subsystem_crashed(const char *subsys_name)
{
	pr_warn("msm_cvp: subsystem_crashed(%s)\n", subsys_name ? subsys_name : "");
}

#endif
