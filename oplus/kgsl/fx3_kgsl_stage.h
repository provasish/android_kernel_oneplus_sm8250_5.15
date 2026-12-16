/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _FX3_KGSL_STAGE_H
#define _FX3_KGSL_STAGE_H

#include <linux/kernel.h>

extern int fx3_kgsl_stop_stage;
extern int fx3_kgsl_wdt_sec;
extern int fx3_kgsl_last_stage;
extern int fx3_kgsl_done_stage;
extern int fx3_kgsl_boot_attempt;
extern const char *fx3_kgsl_last_name;

static inline bool fx3_kgsl_should_log(void)
{
	return fx3_kgsl_boot_attempt <= 3;
}

static inline bool fx3_kgsl_stage_enter(int stage, const char *name)
{
	if (fx3_kgsl_stop_stage > 0 && fx3_kgsl_stop_stage == stage) {
		if (fx3_kgsl_should_log())
			pr_debug("FX3_KGSL: stage %d STOP %s (stop_stage=%d)\n",
				 stage, name, fx3_kgsl_stop_stage);
		return true;
	}
	fx3_kgsl_last_stage = stage;
	fx3_kgsl_last_name = name;
	if (fx3_kgsl_should_log())
		pr_debug("FX3_KGSL: stage %d ENTER %s\n", stage, name);
	return false;
}

static inline void fx3_kgsl_stage_exit(int stage, const char *name, int ret)
{
	if (!ret && stage > fx3_kgsl_done_stage)
		fx3_kgsl_done_stage = stage;
	if (fx3_kgsl_should_log())
		pr_debug("FX3_KGSL: stage %d EXIT %s ret=%d\n",
			 stage, name, ret);
}

#endif /* _FX3_KGSL_STAGE_H */
