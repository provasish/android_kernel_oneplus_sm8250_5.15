// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 Oplus. All rights reserved.
 * Linux 5.15 port of SM8250 4.19 game_opt dstate_dump using stack_trace_save*
 * and sched_stat_blocked tracepoint.
 */

#include <trace/events/sched.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/errno.h>
#include <linux/stacktrace.h>
#include <linux/sched/debug.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/spinlock.h>

#include "game_ctrl.h"

#define MAX_INTERESTED_THREAD_NUM 10
#define MAX_DSTATE_STACK_TRACE_DEPTH 32

static DEFINE_RAW_SPINLOCK(dstate_lock);
static atomic_t dump_enable = ATOMIC_INIT(0); /* off until enabled by gameopt-service */
static atomic_t dstate_duration = ATOMIC_INIT(5); /* default 5ms */
static pid_t rt_interested_threads[MAX_RT_NUM];
static int rt_thread_num = 0;
static pid_t interested_threads[MAX_INTERESTED_THREAD_NUM];
static int thread_num = 0;
static struct proc_dir_entry *dstate_dir = NULL;

static void g_dump_stack_entries(unsigned int nr_entries, unsigned long *entries)
{
	int i;

	for (i = (int)nr_entries - 1; i >= 0; i--)
		trace_printk("%pS\n", (void *)entries[i]);
}

static void g_dstate_dump_stack(struct task_struct *task, u64 delay_ms)
{
	void *caller;
	unsigned int waker_nr_entries;
	unsigned long waker_entries[MAX_DSTATE_STACK_TRACE_DEPTH];
	unsigned int wakee_nr_entries;
	unsigned long wakee_entries[MAX_DSTATE_STACK_TRACE_DEPTH];

	waker_nr_entries = stack_trace_save(waker_entries, ARRAY_SIZE(waker_entries), 0);
	wakee_nr_entries = stack_trace_save_tsk(task, wakee_entries, ARRAY_SIZE(wakee_entries), 0);
	caller = (void *)get_wchan(task);

	trace_printk("delay_ms=%llu, waker_nr_entries=%u, wakee_nr_entries=%u, waker:%s tid:%d pid:%d, wakee:%s tid:%d pid:%d, blocked_func=%pS\n",
		     delay_ms, waker_nr_entries, wakee_nr_entries,
		     current->comm, current->pid, current->tgid,
		     task->comm, task->pid, task->tgid, caller);

	g_dump_stack_entries(waker_nr_entries, waker_entries);
	g_dump_stack_entries(wakee_nr_entries, wakee_entries);
}

void rt_set_dstate_interested_threads(pid_t *tids, int num)
{
	unsigned long flags;
	int i;

	num = min(num, MAX_RT_NUM);
	raw_spin_lock_irqsave(&dstate_lock, flags);
	for (i = 0; i < num; i++)
		rt_interested_threads[i] = tids[i];
	rt_thread_num = num;
	raw_spin_unlock_irqrestore(&dstate_lock, flags);
}

static bool is_dstate_interested_threads(pid_t tid)
{
	unsigned long flags;
	int i;
	bool ret = false;

	if (!raw_spin_trylock_irqsave(&dstate_lock, flags))
		return false;

	for (i = 0; i < rt_thread_num; i++) {
		if (tid == rt_interested_threads[i]) {
			ret = true;
			goto unlock;
		}
	}
	for (i = 0; i < thread_num; i++) {
		if (tid == interested_threads[i]) {
			ret = true;
			break;
		}
	}
unlock:
	raw_spin_unlock_irqrestore(&dstate_lock, flags);
	return ret;
}

static void g_sched_stat_blocked_hook(void *unused, struct task_struct *task, u64 delay_ns)
{
	u64 delay_ms;

	if (!atomic_read(&dump_enable) || !task || task->in_iowait)
		return;

	delay_ms = delay_ns >> 20;
	if (delay_ms >= (u64)atomic_read(&dstate_duration) &&
	    is_dstate_interested_threads(task->pid))
		g_dstate_dump_stack(task, delay_ms);
}

static ssize_t dump_enable_proc_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	char page[32] = {0};
	int ret, enable;

	ret = simple_write_to_buffer(page, sizeof(page) - 1, ppos, buf, count);
	if (ret <= 0)
		return -EINVAL;

	if (sscanf(page, "%d", &enable) != 1)
		return -EINVAL;

	atomic_set(&dump_enable, enable > 0 ? 1 : 0);
	return count;
}

static ssize_t dump_enable_proc_read(struct file *file, char __user *buf,
				     size_t count, loff_t *ppos)
{
	char page[32] = {0};
	int len = scnprintf(page, sizeof(page), "%d\n", atomic_read(&dump_enable));

	return simple_read_from_buffer(buf, count, ppos, page, len);
}

static const struct proc_ops dump_enable_proc_ops = {
	.proc_write = dump_enable_proc_write,
	.proc_read  = dump_enable_proc_read,
	.proc_lseek = default_llseek,
};

static ssize_t duration_proc_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	char page[32] = {0};
	int ret, duration;

	ret = simple_write_to_buffer(page, sizeof(page) - 1, ppos, buf, count);
	if (ret <= 0)
		return -EINVAL;

	if (sscanf(page, "%d", &duration) != 1)
		return -EINVAL;

	if (duration >= 0)
		atomic_set(&dstate_duration, duration);

	return count;
}

static ssize_t duration_proc_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	char page[32] = {0};
	int len = scnprintf(page, sizeof(page), "%d\n", atomic_read(&dstate_duration));

	return simple_read_from_buffer(buf, count, ppos, page, len);
}

static const struct proc_ops duration_proc_ops = {
	.proc_write = duration_proc_write,
	.proc_read  = duration_proc_read,
	.proc_lseek = default_llseek,
};

static ssize_t interested_tids_proc_write(struct file *file, const char __user *buf,
					  size_t count, loff_t *ppos)
{
	char page[256] = {0};
	char *iter = page;
	pid_t tid;
	pid_t tids[MAX_INTERESTED_THREAD_NUM];
	unsigned long flags;
	int num = 0, i;

	if (count > sizeof(page) - 1)
		count = sizeof(page) - 1;
	if (copy_from_user(page, buf, count))
		return -EFAULT;

	while (iter != NULL) {
		if (sscanf(iter, "%d", &tid) != 1)
			break;
		iter = strchr(iter + 1, ' ');
		tids[num++] = tid;
		if (num >= MAX_INTERESTED_THREAD_NUM)
			break;
	}

	raw_spin_lock_irqsave(&dstate_lock, flags);
	for (i = 0; i < num; i++)
		interested_threads[i] = tids[i];
	thread_num = num;
	raw_spin_unlock_irqrestore(&dstate_lock, flags);

	return count;
}

static ssize_t interested_tids_proc_read(struct file *file, char __user *buf,
					 size_t count, loff_t *ppos)
{
	char page[256] = {0};
	unsigned long flags;
	ssize_t len = 0;
	int i;

	raw_spin_lock_irqsave(&dstate_lock, flags);
	for (i = 0; i < thread_num; i++)
		len += scnprintf(page + len, sizeof(page) - len, "%d ", interested_threads[i]);
	if (thread_num > 0)
		len += scnprintf(page + len, sizeof(page) - len, "\n");
	else
		len += scnprintf(page + len, sizeof(page) - len, "0\n");
	raw_spin_unlock_irqrestore(&dstate_lock, flags);

	return simple_read_from_buffer(buf, count, ppos, page, len);
}

static const struct proc_ops interested_tids_proc_ops = {
	.proc_write = interested_tids_proc_write,
	.proc_read  = interested_tids_proc_read,
	.proc_lseek = default_llseek,
};

int dstate_dump_init(void)
{
	if (unlikely(!game_opt_dir))
		return -ENOTDIR;

	dstate_dir = proc_mkdir("dstate", game_opt_dir);
	if (!dstate_dir) {
		pr_err("fail to mkdir /proc/game_opt/dstate\n");
		return -ENOMEM;
	}

	register_trace_sched_stat_blocked(g_sched_stat_blocked_hook, NULL);

	proc_create_data("dump_enable", 0664, dstate_dir, &dump_enable_proc_ops, NULL);
	proc_create_data("duration", 0664, dstate_dir, &duration_proc_ops, NULL);
	proc_create_data("interested_tids", 0664, dstate_dir, &interested_tids_proc_ops, NULL);

	return 0;
}
