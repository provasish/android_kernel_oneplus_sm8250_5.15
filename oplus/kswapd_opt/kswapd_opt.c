// SPDX-License-Identifier: GPL-2.0-only
/*
 * kswapd_opt: telemetry and opt-in allocation/nice controls for kswapd.
 *
 * Copyright (C) 2023-2025 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "kswapd_opt: " fmt

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_KSWAPD_OPT)
#define CONFIG_ALLOC_ADJUST_FLAGS 1
#define CONFIG_ALLOC_ORDER_STAT 1
#define CONFIG_KSWAPS_LOAD_STAT 1
#define CONFIG_KSWAPD_NICE 1
#endif

#include <linux/atomic.h>
#include <linux/jump_label.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#if IS_ENABLED(CONFIG_ALLOC_ADJUST_FLAGS)
#include <trace/hooks/iommu.h>
#endif
#if IS_ENABLED(CONFIG_ALLOC_ORDER_STAT) || IS_ENABLED(CONFIG_ALLOC_ADJUST_FLAGS)
#include <trace/hooks/mm.h>
#endif
#if IS_ENABLED(CONFIG_KSWAPS_LOAD_STAT)
#include <trace/hooks/vmscan.h>
#include <trace/events/vmscan.h>
#endif

#include "oplus_mem_proc.h"

#define KBUF_LEN 10

static bool is_digit_str(const char *str)
{
	return *str && strspn(str, "+-0123456789") == strlen(str);
}

static int kswapd_parse_int(const char __user *buf, size_t count, int *out)
{
	char kbuf[KBUF_LEN] = {0};
	char *str;

	if (!count || count > KBUF_LEN - 1) {
		pr_warn("input length invalid: %zu\n", count);
		return -EINVAL;
	}

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;

	kbuf[count] = '\0';
	str = strstrip(kbuf);
	if (!str || !*str) {
		pr_warn("input empty\n");
		return -EINVAL;
	}

	if (!is_digit_str(str)) {
		pr_warn("input invalid, not a digit string\n");
		return -EINVAL;
	}

	if (kstrtoint(str, 0, out)) {
		pr_warn("not a valid number\n");
		return -EINVAL;
	}

	return 0;
}

#if IS_ENABLED(CONFIG_ALLOC_ADJUST_FLAGS)
DEFINE_STATIC_KEY_FALSE(alloc_adjust_enable);
static bool g_alloc_adjust_enabled;
static DEFINE_MUTEX(alloc_adjust_lock);
static struct proc_dir_entry *alloc_adjust_ctrl_entry;

static int alloc_adjust_ctrl_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(g_alloc_adjust_enabled) ? 1 : 0);
	return 0;
}

static int alloc_adjust_ctrl_open(struct inode *inode, struct file *file)
{
	return single_open(file, alloc_adjust_ctrl_show, NULL);
}

static ssize_t alloc_adjust_ctrl_write(struct file *file, const char __user *buf,
		size_t count, loff_t *ppos)
{
	int val, ret;
	bool enabled;

	ret = kswapd_parse_int(buf, count, &val);
	if (ret)
		return ret;

	enabled = !!val;
	mutex_lock(&alloc_adjust_lock);
	if (enabled != g_alloc_adjust_enabled) {
		WRITE_ONCE(g_alloc_adjust_enabled, enabled);
		if (enabled)
			static_branch_enable(&alloc_adjust_enable);
		else
			static_branch_disable(&alloc_adjust_enable);
	}
	mutex_unlock(&alloc_adjust_lock);

	return count;
}

static const struct proc_ops proc_alloc_adjust_ctrl_ops = {
	.proc_open = alloc_adjust_ctrl_open,
	.proc_read = seq_read,
	.proc_write = alloc_adjust_ctrl_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int create_alloc_adjust_ctrl_proc(struct proc_dir_entry *parent)
{
	alloc_adjust_ctrl_entry = proc_create("alloc_adjust_ctrl", 0660,
			parent, &proc_alloc_adjust_ctrl_ops);
	if (!alloc_adjust_ctrl_entry) {
		pr_err("alloc_adjust_ctrl proc create failed\n");
		return -ENOMEM;
	}
	return 0;
}

static void remove_alloc_adjust_ctrl_proc(void)
{
	if (alloc_adjust_ctrl_entry) {
		proc_remove(alloc_adjust_ctrl_entry);
		alloc_adjust_ctrl_entry = NULL;
	}
}

static void alloc_adjust_flags(void *data, unsigned int order, gfp_t *flags)
{
	if (!static_branch_unlikely(&alloc_adjust_enable))
		return;

	if (order > PAGE_ALLOC_COSTLY_ORDER)
		*flags &= ~__GFP_RECLAIM;
}

static void kvmalloc_adjust_flags(void *data, size_t size, gfp_t *kvmalloc_flags, bool *unused)
{
	if (!static_branch_unlikely(&alloc_adjust_enable))
		return;

	if (get_order(size) > PAGE_ALLOC_COSTLY_ORDER)
		*kvmalloc_flags &= ~__GFP_RECLAIM;
}

static int register_alloc_adjust_flags(void)
{
	return register_trace_android_vh_adjust_alloc_flags(alloc_adjust_flags, NULL);
}

static void unregister_alloc_adjust_flags(void)
{
	unregister_trace_android_vh_adjust_alloc_flags(alloc_adjust_flags, NULL);
}

static int register_kvmalloc_adjust_flags(void)
{
	return register_trace_android_vh_kvmalloc_node_use_vmalloc(kvmalloc_adjust_flags, NULL);
}

static void unregister_kvmalloc_adjust_flags(void)
{
	unregister_trace_android_vh_kvmalloc_node_use_vmalloc(kvmalloc_adjust_flags, NULL);
}
#else
static int register_alloc_adjust_flags(void) { return 0; }
static void unregister_alloc_adjust_flags(void) {}
static int register_kvmalloc_adjust_flags(void) { return 0; }
static void unregister_kvmalloc_adjust_flags(void) {}
static int create_alloc_adjust_ctrl_proc(struct proc_dir_entry *parent) { return 0; }
static void remove_alloc_adjust_ctrl_proc(void) {}
#endif

#if IS_ENABLED(CONFIG_ALLOC_ORDER_STAT)
DEFINE_STATIC_KEY_FALSE(kswapd_debug);
static bool g_kswapd_debug;
static DEFINE_MUTEX(kswapd_debug_lock);
static atomic64_t alloc_stats[MAX_ORDER];
static struct proc_dir_entry *kswapd_debug_entry;

static int kswapd_debug_show(struct seq_file *m, void *v)
{
	int i;

	if (READ_ONCE(g_kswapd_debug)) {
		seq_printf(m, "order\t count\n");
		for (i = 0; i < MAX_ORDER; i++)
			seq_printf(m, "%d\t %lld\n", i,
				   (long long)atomic64_read(&alloc_stats[i]));
	} else {
		seq_printf(m, "0\n");
	}

	return 0;
}

static int kswapd_debug_open(struct inode *inode, struct file *file)
{
	return single_open(file, kswapd_debug_show, NULL);
}

static ssize_t kswapd_debug_write(struct file *file, const char __user *buf,
		size_t count, loff_t *ppos)
{
	int val, ret;
	bool enabled;

	ret = kswapd_parse_int(buf, count, &val);
	if (ret)
		return ret;

	enabled = !!val;
	mutex_lock(&kswapd_debug_lock);
	if (enabled != g_kswapd_debug) {
		WRITE_ONCE(g_kswapd_debug, enabled);
		if (enabled)
			static_branch_enable(&kswapd_debug);
		else
			static_branch_disable(&kswapd_debug);
	}
	mutex_unlock(&kswapd_debug_lock);

	return count;
}

static const struct proc_ops proc_kswapd_debug_ops = {
	.proc_open = kswapd_debug_open,
	.proc_read = seq_read,
	.proc_write = kswapd_debug_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void alloc_order_stat(void *data, gfp_t gfp_mask, unsigned int order, unsigned long delta)
{
	if (!static_branch_unlikely(&kswapd_debug))
		return;

	if ((gfp_mask & __GFP_KSWAPD_RECLAIM) == 0)
		return;

	if (order >= MAX_ORDER)
		return;

	atomic64_inc(&alloc_stats[order]);
}

static int register_alloc_pages_slowpath(void)
{
	return register_trace_android_vh_alloc_pages_slowpath(alloc_order_stat, NULL);
}

static void unregister_alloc_pages_slowpath(void)
{
	unregister_trace_android_vh_alloc_pages_slowpath(alloc_order_stat, NULL);
}

static int create_kswapd_debug_proc(struct proc_dir_entry *parent)
{
	kswapd_debug_entry = proc_create("kswapd_debug", 0660,
			parent, &proc_kswapd_debug_ops);
	if (!kswapd_debug_entry) {
		pr_err("kswapd_debug proc create failed\n");
		return -ENOMEM;
	}
	return 0;
}

static void remove_kswapd_debug_proc(void)
{
	if (kswapd_debug_entry) {
		proc_remove(kswapd_debug_entry);
		kswapd_debug_entry = NULL;
	}
}
#else
static int register_alloc_pages_slowpath(void) { return 0; }
static void unregister_alloc_pages_slowpath(void) {}
static int create_kswapd_debug_proc(struct proc_dir_entry *parent) { return 0; }
static void remove_kswapd_debug_proc(void) {}
#endif

#if IS_ENABLED(CONFIG_KSWAPS_LOAD_STAT)
#define NS_PER_MS 1000000ULL
static u64 kswapd_start_time[MAX_ORDER];
static struct task_struct *kswapd_start_task[MAX_ORDER];
static bool kswapd_cycle_active[MAX_ORDER];
static atomic64_t kswapd_runtime_sum[MAX_ORDER];
static bool g_kswapd_load_stat_enabled;
static DEFINE_MUTEX(kswapd_load_stat_lock);
static DEFINE_SPINLOCK(kswapd_cycle_lock);
DEFINE_STATIC_KEY_FALSE(kswapd_load_stat_enable);
static struct proc_dir_entry *kswapd_load_stat_entry;

/*
 * Both mm_vmscan_kswapd_wake and android_vh_vmscan_kswapd_done execute in
 * kswapd()'s own thread context (mm/vmscan.c). Preserve current->stime
 * semantics (system CPU time consumed by kswapd) while tracking per-order
 * active cycles and owning task so toggling the enable switch mid-cycle
 * cannot add unpaired cumulative stime.
 */
static void kswapd_load_stat_start(void *data, int nid, int zid, int order)
{
	unsigned long flags;

	if (!static_branch_unlikely(&kswapd_load_stat_enable))
		return;

	if (order >= MAX_ORDER || order < 0)
		return;

	spin_lock_irqsave(&kswapd_cycle_lock, flags);
	if (READ_ONCE(g_kswapd_load_stat_enabled)) {
		kswapd_start_time[order] = current->stime;
		kswapd_start_task[order] = current;
		kswapd_cycle_active[order] = true;
	}
	spin_unlock_irqrestore(&kswapd_cycle_lock, flags);
}

static void kswapd_load_stat_end(void *data, int nid,
		unsigned int highest_zoneidx, unsigned int alloc_order,
		unsigned int reclaim_order)
{
	unsigned long flags;

	if (!static_branch_unlikely(&kswapd_load_stat_enable))
		return;

	if (alloc_order >= MAX_ORDER)
		return;

	spin_lock_irqsave(&kswapd_cycle_lock, flags);
	if (kswapd_cycle_active[alloc_order]) {
		u64 now = current->stime;
		u64 start = kswapd_start_time[alloc_order];
		struct task_struct *owner = kswapd_start_task[alloc_order];

		kswapd_cycle_active[alloc_order] = false;
		kswapd_start_task[alloc_order] = NULL;
		if (READ_ONCE(g_kswapd_load_stat_enabled) &&
		    owner == current && now >= start)
			atomic64_add(now - start, &kswapd_runtime_sum[alloc_order]);
	}
	spin_unlock_irqrestore(&kswapd_cycle_lock, flags);
}

static int register_kswapd_load_stat(void)
{
	int ret;

	ret = register_trace_mm_vmscan_kswapd_wake(kswapd_load_stat_start, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_vmscan_kswapd_done(kswapd_load_stat_end, NULL);
	if (ret) {
		unregister_trace_mm_vmscan_kswapd_wake(kswapd_load_stat_start, NULL);
		tracepoint_synchronize_unregister();
	}

	return ret;
}

static void unregister_kswapd_load_stat(void)
{
	unregister_trace_android_vh_vmscan_kswapd_done(kswapd_load_stat_end, NULL);
	unregister_trace_mm_vmscan_kswapd_wake(kswapd_load_stat_start, NULL);
}

static int kswapd_load_stat_show(struct seq_file *m, void *p)
{
	int i;

	if (READ_ONCE(g_kswapd_load_stat_enabled)) {
		seq_printf(m, "order\t runtime(ms)\n");
		for (i = 0; i < MAX_ORDER; i++)
			seq_printf(m, "%d\t %llu\n", i,
				   (u64)atomic64_read(&kswapd_runtime_sum[i]) / NS_PER_MS);
	} else {
		seq_printf(m, "0\n");
	}

	return 0;
}

static int kswapd_load_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, kswapd_load_stat_show, NULL);
}

static ssize_t kswapd_load_stat_write(struct file *file, const char __user *buf,
		size_t count, loff_t *ppos)
{
	int val, ret;
	bool enabled;
	unsigned long flags;

	ret = kswapd_parse_int(buf, count, &val);
	if (ret)
		return ret;

	enabled = !!val;
	mutex_lock(&kswapd_load_stat_lock);
	if (enabled != g_kswapd_load_stat_enabled) {
		spin_lock_irqsave(&kswapd_cycle_lock, flags);
		memset(kswapd_cycle_active, 0, sizeof(kswapd_cycle_active));
		memset(kswapd_start_task, 0, sizeof(kswapd_start_task));
		WRITE_ONCE(g_kswapd_load_stat_enabled, enabled);
		spin_unlock_irqrestore(&kswapd_cycle_lock, flags);

		if (enabled)
			static_branch_enable(&kswapd_load_stat_enable);
		else
			static_branch_disable(&kswapd_load_stat_enable);
	}
	mutex_unlock(&kswapd_load_stat_lock);

	return count;
}

static const struct proc_ops proc_kswapd_load_stat_ops = {
	.proc_open = kswapd_load_stat_open,
	.proc_read = seq_read,
	.proc_write = kswapd_load_stat_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int create_kswapd_load_stat_proc(struct proc_dir_entry *parent)
{
	kswapd_load_stat_entry = proc_create("kswapd_load_stat", 0660,
			parent, &proc_kswapd_load_stat_ops);
	if (!kswapd_load_stat_entry) {
		pr_err("kswapd_load_stat proc create failed\n");
		return -ENOMEM;
	}
	return 0;
}

static void remove_kswapd_load_stat_proc(void)
{
	if (kswapd_load_stat_entry) {
		proc_remove(kswapd_load_stat_entry);
		kswapd_load_stat_entry = NULL;
	}
}
#else
static int register_kswapd_load_stat(void) { return 0; }
static void unregister_kswapd_load_stat(void) {}
static int create_kswapd_load_stat_proc(struct proc_dir_entry *parent) { return 0; }
static void remove_kswapd_load_stat_proc(void) {}
#endif

#if IS_ENABLED(CONFIG_KSWAPD_NICE)
#define KSWAPD_COMM "kswapd0"
static struct proc_dir_entry *kswapd_nice_entry;
static DEFINE_MUTEX(kswapd_nice_lock);
static int global_kswapd_pid = -1;
static int global_kswapd_nice;

static ssize_t kswapd_nice_write(struct file *file, const char __user *buf,
		size_t count, loff_t *ppos)
{
	int val, ret;
	pid_t pid = -1;
	struct task_struct *tsk = NULL;
	struct task_struct *target = NULL;

	ret = kswapd_parse_int(buf, count, &val);
	if (ret)
		return ret;

	if (val < MIN_NICE || val > MAX_NICE) {
		pr_warn("not a valid nice: %d\n", val);
		return -EINVAL;
	}

	mutex_lock(&kswapd_nice_lock);
	if (val == global_kswapd_nice) {
		mutex_unlock(&kswapd_nice_lock);
		pr_warn("nice unchanged: %d\n", val);
		return -EINVAL;
	}

	rcu_read_lock();
	for_each_process(tsk) {
		if ((tsk->flags & PF_KTHREAD) &&
		    !strcmp(tsk->comm, KSWAPD_COMM)) {
			get_task_struct(tsk);
			target = tsk;
			pid = tsk->pid;
			break;
		}
	}
	rcu_read_unlock();

	if (!target) {
		mutex_unlock(&kswapd_nice_lock);
		return -ESRCH;
	}

	set_user_nice(target, val);
	put_task_struct(target);
	WRITE_ONCE(global_kswapd_pid, pid);
	WRITE_ONCE(global_kswapd_nice, val);
	mutex_unlock(&kswapd_nice_lock);

	return count;
}

static ssize_t kswapd_nice_read(struct file *file, char __user *buf,
		size_t count, loff_t *ppos)
{
	char buffer[64];
	size_t len;

	len = scnprintf(buffer, sizeof(buffer), "pid=%d nice=%d \n",
			READ_ONCE(global_kswapd_pid),
			READ_ONCE(global_kswapd_nice));

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static const struct proc_ops proc_kswapd_nice_ops = {
	.proc_read = kswapd_nice_read,
	.proc_write = kswapd_nice_write,
	.proc_lseek = default_llseek,
};

static int create_kswapd_nice_proc(struct proc_dir_entry *parent)
{
	kswapd_nice_entry = proc_create("kswapd_nice", 0660,
			parent, &proc_kswapd_nice_ops);
	if (!kswapd_nice_entry) {
		pr_err("kswapd_nice proc create failed\n");
		return -ENOMEM;
	}
	return 0;
}

static void remove_kswapd_nice_proc(void)
{
	if (kswapd_nice_entry) {
		proc_remove(kswapd_nice_entry);
		kswapd_nice_entry = NULL;
	}
}
#else
static int create_kswapd_nice_proc(struct proc_dir_entry *parent) { return 0; }
static void remove_kswapd_nice_proc(void) {}
#endif

static int __init kswapd_opt_init(void)
{
	struct proc_dir_entry *parent;
	int ret;

	parent = oplus_mem_proc_root();
	if (!parent) {
		pr_err("shared /proc/oplus_mem root unavailable\n");
		return -ENOENT;
	}

	ret = register_alloc_adjust_flags();
	if (ret) {
		pr_err("alloc_adjust_flags vendor_hook register failed: %d\n", ret);
		return ret;
	}

	ret = register_kvmalloc_adjust_flags();
	if (ret) {
		pr_err("kvmalloc_adjust_flags vendor_hook register failed: %d\n", ret);
		goto err_unreg_alloc_adjust;
	}

	ret = register_alloc_pages_slowpath();
	if (ret) {
		pr_err("alloc_pages_slowpath vendor_hook register failed: %d\n", ret);
		goto err_unreg_kvmalloc;
	}

	ret = register_kswapd_load_stat();
	if (ret) {
		pr_err("kswapd_load_stat vendor_hook register failed: %d\n", ret);
		goto err_unreg_slowpath;
	}

	ret = create_alloc_adjust_ctrl_proc(parent);
	if (ret)
		goto err_unreg_load_stat;

	ret = create_kswapd_debug_proc(parent);
	if (ret)
		goto err_rm_alloc_adjust_proc;

	ret = create_kswapd_load_stat_proc(parent);
	if (ret)
		goto err_rm_debug_proc;

	ret = create_kswapd_nice_proc(parent);
	if (ret)
		goto err_rm_load_stat_proc;

	pr_info("init done\n");
	return 0;

err_rm_load_stat_proc:
	remove_kswapd_load_stat_proc();
err_rm_debug_proc:
	remove_kswapd_debug_proc();
err_rm_alloc_adjust_proc:
	remove_alloc_adjust_ctrl_proc();
err_unreg_load_stat:
	unregister_kswapd_load_stat();
err_unreg_slowpath:
	unregister_alloc_pages_slowpath();
err_unreg_kvmalloc:
	unregister_kvmalloc_adjust_flags();
err_unreg_alloc_adjust:
	unregister_alloc_adjust_flags();
	tracepoint_synchronize_unregister();
	return ret;
}

static void __exit kswapd_opt_exit(void)
{
	remove_kswapd_nice_proc();
	remove_kswapd_load_stat_proc();
	remove_kswapd_debug_proc();
	remove_alloc_adjust_ctrl_proc();

	unregister_kswapd_load_stat();
	unregister_alloc_pages_slowpath();
	unregister_kvmalloc_adjust_flags();
	unregister_alloc_adjust_flags();
	tracepoint_synchronize_unregister();

	pr_info("exit done\n");
}

module_init(kswapd_opt_init);
module_exit(kswapd_opt_exit);
MODULE_LICENSE("GPL v2");
