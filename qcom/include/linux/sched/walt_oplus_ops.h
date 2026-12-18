/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Optional runtime callback interface exported by sched-walt.ko so vendor
 * Oplus scheduling modules (via oplus_bsp_walt_adapter.ko) can cooperate with
 * WALT without introducing boot-stage reverse dependencies or breaking
 * existing boot/vendor rollback compatibility.
 */

#ifndef _LINUX_SCHED_WALT_OPLUS_OPS_H
#define _LINUX_SCHED_WALT_OPLUS_OPS_H

#include <linux/cpumask.h>
#include <linux/types.h>

struct rq;
struct sched_entity;
struct task_struct;

#define WALT_OPLUS_OPS_ABI_VERSION		1U

/*
 * Runtime feature gate bits (default 0: original WALT behavior even after ops
 * registration; enabled incrementally per Phase 5B sub-stage).
 */
#define WALT_OPLUS_FEAT_CFS_SELECT		(1U << 0)
#define WALT_OPLUS_FEAT_RT_PREEMPT		(1U << 1)
#define WALT_OPLUS_FEAT_FBG_FREQ		(1U << 2)
#define WALT_OPLUS_FEAT_REPLACE_NEXT		(1U << 3)
#define WALT_OPLUS_FEAT_MASK_ALL		(WALT_OPLUS_FEAT_CFS_SELECT | \
						 WALT_OPLUS_FEAT_RT_PREEMPT | \
						 WALT_OPLUS_FEAT_FBG_FREQ | \
						 WALT_OPLUS_FEAT_REPLACE_NEXT)

/*
 * Frame-boost cpufreq flags (matching oplus/frame_boost/frame_group.h; bit 5
 * (0x20) is deliberately unused here because WALT_CPUFREQ_BOOST_UPDATE == 0x20).
 */
#define WALT_OPLUS_CPUFREQ_DEF_FRAMEBOOST	(1U << 6)
#define WALT_OPLUS_CPUFREQ_SF_FRAMEBOOST	(1U << 7)
#define WALT_OPLUS_CPUFREQ_EARLY_DET		(1U << 8)

struct walt_oplus_ops {
	/* SA CFS placement & WALT-internal migration filtering (5B-3) */
	bool (*task_tpd_check)(struct task_struct *tsk, int dst_cpu);
	void (*task_tpd_mask)(struct task_struct *tsk, cpumask_t *request);
	bool (*should_ux_task_skip_cpu)(struct task_struct *task, unsigned int dst_cpu);
	bool (*should_ux_task_skip_eas)(struct task_struct *p);
	bool (*set_ux_task_to_prefer_cpu)(struct task_struct *task, int *orig_target_cpu);
	bool (*test_task_ux)(struct task_struct *task);

	/* SA RT avoidance, non-MVP wakeup preemption & audio wakeup (5B-4) */
	void (*adjust_rt_lowest_mask)(struct task_struct *p, struct cpumask *local_cpu_mask,
				      int ret, bool force_adjust);
	bool (*sa_skip_rt_sync)(struct rq *rq, struct task_struct *p, bool *sync);
	void (*check_preempt_wakeup)(struct rq *rq, struct task_struct *p,
				     bool *preempt, bool *nopreempt);
	void (*audio_set_wake_up_idle)(struct task_struct *p);

	/* Experimental next-task replacement when wrq->mvp_tasks is empty (5B-7) */
	void (*replace_next_task_fair)(void *unused, struct rq *rq,
				       struct task_struct **p, struct sched_entity **se,
				       bool *repick, bool simple, struct task_struct *prev);

	/* FBG placement & migration filtering (5B-3 / 5B-4) */
	bool (*fbg_set_prefer_cpu)(struct task_struct *p, int *target_cpu);
	bool (*fbg_need_up_migration)(struct task_struct *p, struct rq *rq);
	bool (*fbg_skip_migration)(struct task_struct *tsk, int src_cpu, int dst_cpu);
	bool (*fbg_rt_task_fits_capacity)(struct task_struct *tsk, int cpu);
	bool (*fbg_is_task)(struct task_struct *p);
	bool (*fbg_enabled)(void);

	/* FBG cpufreq policy util & game early-detection (5B-6) */
	bool (*fbg_freq_policy_util)(unsigned int policy_flags,
				     const struct cpumask *query_cpus,
				     unsigned long *util);
	void (*fbg_game_ed)(struct rq *rq);
};

int walt_register_oplus_ops(u32 abi_version, const struct walt_oplus_ops *ops);
u32 walt_get_oplus_feature_mask(void);
int walt_set_oplus_feature_mask(u32 mask);
bool walt_fbg_request_freq(int cpu, unsigned int flags);
const struct cpumask *walt_get_cpu_halt_mask(void);

#endif /* _LINUX_SCHED_WALT_OPLUS_OPS_H */
