// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 */

#include <linux/sched.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/hashtable.h>
#include <linux/sched/signal.h>
#include <linux/sched/cpufreq.h>
#include <linux/timekeeping.h>
#include <linux/arch_topology.h>
#include <trace/hooks/sched.h>
#include <trace/events/task.h>
#include <fs/proc/internal.h>
#include <kernel/sched/sched.h>
#include "task_load.h"
#include "../sched_assist/sa_common.h"


#define TARGET_PROCESS_NUM 3
static atomic64_t target_process_runtime[TARGET_PROCESS_NUM] = {ATOMIC64_INIT(0)};
static int target_pid_num = -1;

static unsigned int monitor_status;
static atomic64_t all_running_time = ATOMIC64_INIT(0);
static atomic64_t realtime_base = ATOMIC64_INIT(0);
static atomic64_t normalize_all_running_time = ATOMIC64_INIT(0);

struct rt_task_info {
	pid_t pid;
	char comm[TASK_COMM_LEN];
	u64 duration;
};

struct rt_task_info rt_task_info;


#if defined(CONFIG_SCHED_WALT) && defined(CONFIG_OPLUS_SYSTEM_KERNEL_QCOM)
static inline u64 scale_exec_time(u64 delta, struct rq *rq)
{
	struct walt_rq *wrq = (struct walt_rq *) rq->android_vendor_data1;

	return (delta * wrq->task_exec_scale) >> 10;
}
#else
static inline u64 scale_exec_time(u64 delta, struct rq *rq)
{
	return delta;
}
#endif /* defined(CONFIG_SCHED_WALT) && defined(CONFIG_OPLUS_SYSTEM_KERNEL_QCOM) */

/* Keep the process classification with the leader, including across PID reuse. */
static void account_target_runtime(struct task_struct *task,
				   struct oplus_task_struct *ots, u64 delta)
{
	int index = READ_ONCE(ots->target_process);

	if (index < 0 && !thread_group_leader(task)) {
		struct oplus_task_struct *leader;

		rcu_read_lock();
		leader = get_oplus_task_struct(READ_ONCE(task->group_leader));
		if (leader)
			index = READ_ONCE(leader->target_process);
		rcu_read_unlock();
	}
	if (index >= 0 && index < TARGET_PROCESS_NUM)
		atomic64_add(delta, &target_process_runtime[index]);
}

static int proc_target_process_show(struct seq_file *m, void *v)
{
	u64 show_target_process_runtime;
	int index = READ_ONCE(target_pid_num);

	if (!READ_ONCE(monitor_status))
		return -EFAULT;
	if (index < 0 || index >= TARGET_PROCESS_NUM) {
		task_load_err("get target pid fail\n");
		goto ERROR_INFO;
	}
	show_target_process_runtime = atomic64_read(&target_process_runtime[index]);
	seq_printf(m, "%llu\n", show_target_process_runtime >> 20);

	return 0;

ERROR_INFO:
	seq_puts(m, "0\n");
	return 0;
}

static int proc_target_process_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_target_process_show, inode);
}

static ssize_t proc_target_process_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	char buffer[PROC_NUMBUF];
	unsigned int target_process_num;
	int err;

	memset(buffer, 0, sizeof(buffer));

	if (count > sizeof(buffer) - 1)
		return -EINVAL;

	if (copy_from_user(buffer, buf, count))
		return -EFAULT;

	err = kstrtouint(strstrip(buffer), 0, &target_process_num);
	if (err)
		return err;

	if (target_process_num >= TARGET_PROCESS_NUM)
		return -EINVAL;

	WRITE_ONCE(target_pid_num, target_process_num);

	return count;
}


static const struct proc_ops proc_target_process_operations = {
	.proc_open	= proc_target_process_open,
	.proc_write	= proc_target_process_write,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int proc_running_time_show(struct seq_file *m, void *v)
{
	u64 show_all_running_time;
	if (!READ_ONCE(monitor_status))
		return -EFAULT;

	show_all_running_time = atomic64_read(&all_running_time);
	seq_printf(m, "%llu\n", show_all_running_time>>20);

	return 0;
}

static int proc_running_time_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_running_time_show, inode);
}

static const struct proc_ops proc_running_time_operations = {
	.proc_open	= proc_running_time_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int proc_normalize_running_time_show(struct seq_file *m, void *v)
{
	u64 show_normalize_all_running_time;
	if (!READ_ONCE(monitor_status))
		return -EFAULT;

	show_normalize_all_running_time = atomic64_read(&normalize_all_running_time);
	seq_printf(m, "%llu\n", show_normalize_all_running_time>>20);

	return 0;
}

static int proc_normalize_running_time_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_normalize_running_time_show, inode);
}

static const struct proc_ops proc_normalize_running_time_operations = {
	.proc_open	= proc_normalize_running_time_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int proc_real_time_show(struct seq_file *m, void *v)
{
	struct timespec64 ts;
	u64 wall_time;
	u64 show_realtime_base;

	if (!READ_ONCE(monitor_status))
		return -EFAULT;

	show_realtime_base = atomic64_read(&realtime_base);
	ktime_get_real_ts64(&ts);
	wall_time = (u64)ts.tv_sec * (u64)NSEC_PER_SEC + (u64)ts.tv_nsec - show_realtime_base;
	seq_printf(m, "%llu\n", wall_time>>20);

	return 0;
}

static int proc_real_time_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_real_time_show, inode);
}

static const struct proc_ops proc_real_time_operations = {
	.proc_open	= proc_real_time_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int proc_normalize_real_time_show(struct seq_file *m, void *v)
{
	int i;
	struct timespec64 ts;
	u64 wall_time = 0;
	u64 normalize_wall_time = 0;
	u64 show_realtime_base;

	if (!READ_ONCE(monitor_status))
		return -EFAULT;

	show_realtime_base = atomic64_read(&realtime_base);
	ktime_get_real_ts64(&ts);
	wall_time = (u64)ts.tv_sec * (u64)NSEC_PER_SEC + (u64)ts.tv_nsec - show_realtime_base;

	for_each_possible_cpu(i) {
		normalize_wall_time += wall_time * (u64)per_cpu(cpu_scale, i);
	}

	seq_printf(m, "%llu\n", normalize_wall_time>>30);

	return 0;
}

static int proc_normalize_real_time_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_normalize_real_time_show, inode);
}


static const struct proc_ops proc_normalize_real_time_operations = {
	.proc_open	= proc_normalize_real_time_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};


static int proc_max_rt_runtime_show(struct seq_file *m, void *v)
{
	unsigned long im_flag = IM_FLAG_NONE;

	if (!rt_task_info.duration) {
		seq_printf(m, "rt task duration is 0\n");
		return 0;
	}
	seq_printf(m, "%s, %d, %lu\n", rt_task_info.comm, rt_task_info.pid, rt_task_info.duration);
	if (current->group_leader)
		im_flag = oplus_get_im_flag(current->group_leader);
	if (test_bit(IM_FLAG_MIDASD, &im_flag)) {
		rt_task_info.duration = 0;
		rt_task_info.pid = 0;
		memset(rt_task_info.comm, 0, TASK_COMM_LEN);
	}
	return 0;
}


static int proc_max_rt_runtime_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_max_rt_runtime_show, inode);
}

static const struct proc_ops proc_max_rt_runtime_operations = {
	.proc_open      = proc_max_rt_runtime_open,
	.proc_read      = seq_read,
	.proc_lseek     = seq_lseek,
	.proc_release   = single_release,
};

static ssize_t proc_monitor_status_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	char buffer[PROC_NUMBUF];
	unsigned int enable;
	int err;
	struct timespec64 ts;
	int num = 0;

	memset(buffer, 0, sizeof(buffer));

	if (count > sizeof(buffer) - 1)
		count = sizeof(buffer) - 1;

	if (copy_from_user(buffer, buf, count))
		return -EFAULT;

	err = kstrtouint(strstrip(buffer), 0, &enable);
	if (err)
		return err;

	ktime_get_real_ts64(&ts);
	WRITE_ONCE(monitor_status, enable);
	atomic64_set(&realtime_base, (u64)ts.tv_sec * (u64)NSEC_PER_SEC + (u64)ts.tv_nsec);

	if (!enable) {
		for (num = 0; num < TARGET_PROCESS_NUM; num++)
			atomic64_set(&target_process_runtime[num], 0);

		atomic64_set(&all_running_time, 0);
		atomic64_set(&normalize_all_running_time, 0);
	}

	return count;
}

static ssize_t proc_monitor_status_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	char buffer[PROC_NUMBUF];

	size_t len = 0;

	len = snprintf(buffer, sizeof(buffer), "%u\n", READ_ONCE(monitor_status));

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}


static const struct proc_ops proc_monitor_status_operations = {
	.proc_write	= proc_monitor_status_write,
	.proc_read	= proc_monitor_status_read,
	.proc_lseek	= default_llseek,
};

static void task_load_info_init(void)
{
	monitor_status = 0;
	atomic64_set(&all_running_time, 0);
	atomic64_set(&realtime_base, 0);
	atomic64_set(&normalize_all_running_time, 0);
}

#define RUNTIME_DIR "task_info"
#define TASK_LOAD_NODE "task_load_info"
#define TASK_LOAD_EXIST_NODE "task_info/task_load_info"

static int __init proc_task_load_init(void)
{
	struct proc_dir_entry *proc_entry, *task_runtime, *parent = NULL;

	/* Prefer existing /proc/task_info (created by oplus_bsp_task_cpustats) to avoid proc_register WARN(1). */
	task_runtime = proc_mkdir(TASK_LOAD_EXIST_NODE, NULL);
	if (!task_runtime) {
		parent = proc_mkdir(RUNTIME_DIR, NULL);
		if (parent)
			task_runtime = proc_mkdir(TASK_LOAD_NODE, parent);
	}

	if (!task_runtime) {
		task_load_err("create task_load_info fail\n");
		goto ERROR_INIT_VERSION;
	}

	proc_entry = proc_create("monitor_status", 0664, task_runtime, &proc_monitor_status_operations);
	if (!proc_entry) {
		task_load_err("create monitor_status fail\n");
		goto ERROR_INIT_VERSION;
	}
	proc_set_user(proc_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	proc_entry = proc_create("running_time", 0444, task_runtime, &proc_running_time_operations);
	if (!proc_entry) {
		task_load_err("create running_time fail\n");
		goto ERROR_INIT_VERSION;
	}

	proc_entry = proc_create("normalize_running_time", 0444, task_runtime, &proc_normalize_running_time_operations);
	if (!proc_entry) {
		task_load_err("create normalize_running_time fail\n");
		goto ERROR_INIT_VERSION;
	}

	proc_entry = proc_create("real_time", 0444, task_runtime, &proc_real_time_operations);
	if (!proc_entry) {
		task_load_err("create real_time fail\n");
		goto ERROR_INIT_VERSION;
	}

	proc_entry = proc_create("max_rt_runtime", 0444, task_runtime, &proc_max_rt_runtime_operations);
	if (!proc_entry) {
		task_load_err("create max_rt_runtime fail\n");
		goto ERROR_INIT_VERSION;
	}

	proc_entry = proc_create("normalize_real_time", 0444, task_runtime, &proc_normalize_real_time_operations);
	if (!proc_entry) {
		task_load_err("create normalize_real_time fail\n");
		goto ERROR_INIT_VERSION;
	}

	proc_entry = proc_create("target_process", 0664, task_runtime, &proc_target_process_operations);
	if (!proc_entry) {
		task_load_err("create target_process fail\n");
		goto ERROR_INIT_VERSION;
	}
	proc_set_user(proc_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	return 0;

ERROR_INIT_VERSION:
	/* Leave the shared /proc/task_info parent available to task_cpustats. */
	proc_remove(task_runtime);
	return -ENOMEM;
}

static void account_normalize_runtime_handler(void *data, struct rq *rq)
{
	u64 normalize_delta = 0;
	struct task_struct *curr = rq->curr;
	struct oplus_task_struct *ots_cur = get_oplus_task_struct(curr);
	u64 delta = 0;

	if (IS_ERR_OR_NULL(ots_cur) || !READ_ONCE(monitor_status))
		return;

	if (!test_bit(IS_UPDATE_RUNTIME_BIT, &ots_cur->common_flags)) {
		ots_cur->exec_calc_runtime = curr->se.sum_exec_runtime;
		set_bit(IS_UPDATE_RUNTIME_BIT, &ots_cur->common_flags);
	}

	if (curr->se.sum_exec_runtime > ots_cur->exec_calc_runtime) {
		delta = curr->se.sum_exec_runtime - ots_cur->exec_calc_runtime;
		normalize_delta = scale_exec_time(delta, rq);
		atomic64_add(delta, &all_running_time);
		atomic64_add(normalize_delta, &normalize_all_running_time);

		account_target_runtime(curr, ots_cur, delta);

		ots_cur->exec_calc_runtime = curr->se.sum_exec_runtime;
	}
}

static void update_rt_runtime(struct task_struct *tsk,  u64 duration)
{
	if (!rt_task(tsk))
		return;
	if (duration > rt_task_info.duration) {
		rt_task_info.duration = duration;
		rt_task_info.pid = tsk->pid;
		memcpy(rt_task_info.comm, tsk->comm, TASK_COMM_LEN);
	}
}

static void update_runtime_handler(void *data, bool preempt, struct task_struct *prev, struct task_struct *next)
{
	u64 normalize_delta = 0;
	u64 delta = 0;
	struct oplus_task_struct *ots_prev = get_oplus_task_struct(prev);
	struct oplus_task_struct *ots_next = get_oplus_task_struct(next);

	if (IS_ERR_OR_NULL(ots_prev) || IS_ERR_OR_NULL(ots_next) || !READ_ONCE(monitor_status))
		return;

	if (!test_bit(IS_UPDATE_RUNTIME_BIT, &ots_prev->common_flags)) {
		ots_next->exec_calc_runtime = next->se.sum_exec_runtime;
		set_bit(IS_UPDATE_RUNTIME_BIT, &ots_next->common_flags);
	} else {
		if (prev->se.sum_exec_runtime > ots_prev->exec_calc_runtime) {
			delta = prev->se.sum_exec_runtime - ots_prev->exec_calc_runtime;
			update_rt_runtime(prev, delta);
			normalize_delta = scale_exec_time(delta, cpu_rq(prev->cpu));
			atomic64_add(delta, &all_running_time);
			atomic64_add(normalize_delta, &normalize_all_running_time);

			account_target_runtime(prev, ots_prev, delta);
		}
		ots_prev->exec_calc_runtime = 0;
		clear_bit(IS_UPDATE_RUNTIME_BIT, &ots_prev->common_flags);

		ots_next->exec_calc_runtime = next->se.sum_exec_runtime;
		set_bit(IS_UPDATE_RUNTIME_BIT, &ots_next->common_flags);
	}
}

static void get_target_process_handler(void *data, struct task_struct *task, const char *comm)
{
	struct oplus_task_struct *ots = get_oplus_task_struct(task);
	int index = -1;

	if (!ots)
		return;

	/* On rename, task->comm still contains the old name under task_lock. */
	if (strstr(comm, "om.oplus.camera"))
		index = CAMERA;
	else if (thread_group_leader(task)) {
		if (strstr(comm, "cameraserver"))
			index = CAMERASERVER;
#ifdef CONFIG_OPLUS_SYSTEM_KERNEL_QCOM
		else if (strstr(comm, "vendor.qti.came"))
#else
		else if (strstr(comm, "camerahalserver"))
#endif
			index = CAMERAPROVIDER;
	}
	WRITE_ONCE(ots->target_process, index);
}

static void __init classify_existing_leaders(void)
{
	struct task_struct *task;

	/* Serialize with __set_task_comm() after the rename hook is installed. */
	rcu_read_lock();
	for_each_process(task) {
		task_lock(task);
		get_target_process_handler(NULL, task, task->comm);
		task_unlock(task);
	}
	rcu_read_unlock();
}

static int __init oplus_task_load_init(void)
{
	int rc;

	task_load_info_init();

	rc = register_trace_sched_switch(update_runtime_handler, NULL);
	if (rc)
		return rc;
	rc = register_trace_android_vh_scheduler_tick(account_normalize_runtime_handler, NULL);
	if (rc)
		goto unregister_switch;
	rc = register_trace_task_rename(get_target_process_handler, NULL);
	if (rc)
		goto unregister_tick;

	classify_existing_leaders();
	rc = proc_task_load_init();
	if (!rc)
		return 0;

	unregister_trace_task_rename(get_target_process_handler, NULL);
unregister_tick:
	unregister_trace_android_vh_scheduler_tick(account_normalize_runtime_handler, NULL);
unregister_switch:
	unregister_trace_sched_switch(update_runtime_handler, NULL);
	tracepoint_synchronize_unregister();
	return rc;
}

module_init(oplus_task_load_init);
MODULE_DESCRIPTION("Oplus Task Load Vender Hooks Driver");
MODULE_LICENSE("GPL v2");
