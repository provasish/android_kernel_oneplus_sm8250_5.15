// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 Oplus. All rights reserved.
 */

#ifndef __GAME_CTRL_H__
#define __GAME_CTRL_H__

#include <linux/sched.h>
#include <kernel/sched/sched.h>

#define MAX_TID_COUNT 256
#define MAX_TASK_NR 15
#define MAX_RT_NUM 2
#define RESULT_PAGE_SIZE 1024

extern struct proc_dir_entry *game_opt_dir;

extern pid_t game_pid;

extern atomic_t need_stat_util;
extern atomic_t need_stat_wake;

int cpu_load_init(void);
int cpufreq_limits_init(void);
int task_util_init(void);
int rt_info_init(void);
int fake_cpufreq_init(void);
int debug_init(void);
int dstate_dump_init(void);
void rt_set_dstate_interested_threads(pid_t *tids, int num);

bool get_task_name(pid_t pid, struct task_struct *in_task, char *name);

#endif /*__GAME_CTRL_H__*/
