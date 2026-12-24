// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * SM8250 5.15 adaptation:
 * - Track per-tgid fdleak state internally in a bounded hashtable keyed by
 *   (tgid, start_time) instead of ots->fdleak_flag, because live
 *   oplus_bsp_sched_assist.ko is built without CONFIG_OPLUS_FEATURE_FDLEAK_CHECK.
 * - Return whitelist thresholds via output pointers (no racy global mutation).
 * - Bound sscanf width and use strscpy() in proc write handler.
 */
#include <linux/types.h>
#include <linux/string.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/limits.h>
#include <linux/printk.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/hashtable.h>
#include <linux/slab.h>
#include <linux/fcntl.h>
#include <linux/version.h>
#include <linux/proc_fs.h>
#include <linux/atomic.h>

#define FDLEAK_CHECK_LOG_TAG "[fdleak_check]"
#define FD_MAX 32768
#define DEFAULT_THRESHOLD (FD_MAX / 2)
#define DEFAULT_DUMP_THRESHOLD (DEFAULT_THRESHOLD + 500)
#define FDLEAK_ALREADY_TRIGGER_FLAG 0x55
#define FDLEAK_ALREADY_DUMP_FLAG 0x56
#define SIG_FDLEAK_CHECK_TRIGGER (SIGRTMIN + 10)
#define BIONIC_SIGNAL_FDTRACK (SIGRTMIN + 7)
#define TASK_COMM_LEN 16
#define THRESHOLD_LEN 10
#define MAX_SYMBOL_LEN 64
#define TASK_WHITE_LIST_MAX 128
#define FDLEAK_HT_BITS 7
#define FDLEAK_HT_MAX_ENTRIES 256

#if (LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0))
static char symbol[MAX_SYMBOL_LEN] = "__alloc_fd";
#else
static char symbol[MAX_SYMBOL_LEN] = "get_unused_fd_flags";
#endif

module_param_string(symbol, symbol, sizeof(symbol), 0644);

struct fdleak_white_list_struct {
	char comm[TASK_COMM_LEN];
	int load_threshold;
	int dump_threshold;
};

static DEFINE_SPINLOCK(wl_lock);
static int min_load_threshold = DEFAULT_THRESHOLD;
static struct fdleak_white_list_struct white_list[TASK_WHITE_LIST_MAX] = {
	{"fdleak_example", 2048, 2560},
	{"composer", 19500, 20000},
	{"surfaceflinger", 19500, 20000},
};

struct fdleak_state_entry {
	struct hlist_node node;
	pid_t tgid;
	u64 start_time;
	u8 flag;
};

static DEFINE_SPINLOCK(ht_lock);
static DEFINE_HASHTABLE(fdleak_ht, FDLEAK_HT_BITS);
static int ht_count;

static void recompute_min_threshold_locked(void)
{
	int i;
	int min_th = DEFAULT_THRESHOLD;

	for (i = 0; i < ARRAY_SIZE(white_list); i++) {
		if (!white_list[i].comm[0])
			break;
		if (white_list[i].load_threshold > 0 &&
		    white_list[i].load_threshold < min_th)
			min_th = white_list[i].load_threshold;
	}
	WRITE_ONCE(min_load_threshold, min_th);
}

static ssize_t fdleak_proc_read(struct file *file, char __user *buf,
				size_t count, loff_t *off)
{
	char *page;
	unsigned long flags;
	int len = 0;
	int i;
	ssize_t ret;

	page = kzalloc(2048, GFP_KERNEL);
	if (!page)
		return -ENOMEM;

	spin_lock_irqsave(&wl_lock, flags);
	for (i = 0; i < ARRAY_SIZE(white_list); i++) {
		if (!white_list[i].comm[0])
			break;
		len += scnprintf(page + len, 2048 - len,
				 "fdleak_detect_task = %s load_threshold = %d dump_threshold = %d\n",
				 white_list[i].comm, white_list[i].load_threshold,
				 white_list[i].dump_threshold);
	}
	spin_unlock_irqrestore(&wl_lock, flags);

	ret = simple_read_from_buffer(buf, count, off, page, len);
	kfree(page);
	return ret;
}

static ssize_t fdleak_proc_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *off)
{
	int tmp_load_threshold = 0;
	int tmp_dump_threshold = 0;
	char tmp_task[TASK_COMM_LEN] = {0};
	int ret = 0;
	char buffer[64] = {0};
	int max_len[] = {TASK_COMM_LEN - 1, THRESHOLD_LEN, THRESHOLD_LEN};
	int part;
	char delim[] = {' ', ' ', '\n'};
	char *start, *end;
	unsigned long flags;
	int i;

	if (count > sizeof(buffer) - 1)
		count = sizeof(buffer) - 1;

	if (copy_from_user(buffer, buf, count)) {
		pr_err(FDLEAK_CHECK_LOG_TAG "%s: read proc input error.\n", __func__);
		return -EFAULT;
	}

	buffer[count] = '\0';

	start = buffer;
	for (part = 0; part < 3; part++) {
		end = strchr(start, delim[part]);
		if (end == NULL || (end - start) > max_len[part])
			return count;
		start = end + 1;
	}

	ret = sscanf(buffer, "%15s %d %d", tmp_task, &tmp_load_threshold, &tmp_dump_threshold);
	if (ret != 3 || tmp_load_threshold <= 0 || tmp_dump_threshold < tmp_load_threshold) {
		pr_err(FDLEAK_CHECK_LOG_TAG "%s: input error\n", __func__);
		return count;
	}

	spin_lock_irqsave(&wl_lock, flags);
	for (i = 0; i < ARRAY_SIZE(white_list); i++) {
		if (white_list[i].comm[0] && !strcmp(white_list[i].comm, tmp_task)) {
			white_list[i].load_threshold = tmp_load_threshold;
			white_list[i].dump_threshold = tmp_dump_threshold;
			break;
		} else if (!white_list[i].comm[0]) {
			strscpy(white_list[i].comm, tmp_task, TASK_COMM_LEN);
			white_list[i].load_threshold = tmp_load_threshold;
			white_list[i].dump_threshold = tmp_dump_threshold;
			break;
		}
	}
	recompute_min_threshold_locked();
	spin_unlock_irqrestore(&wl_lock, flags);

	return count;
}

static const struct proc_ops fdleak_proc_pops = {
	.proc_read = fdleak_proc_read,
	.proc_write = fdleak_proc_write,
	.proc_lseek = default_llseek,
};

static atomic_t error_is_handling;

static inline void handle_fdleak_error(struct task_struct *task)
{
	get_task_struct(task);
	send_sig(SIG_FDLEAK_CHECK_TRIGGER, task, 0);
	put_task_struct(task);
	atomic_set(&error_is_handling, 0);
}

static int white_list_check(struct task_struct *p, int *load_th, int *dump_th)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&wl_lock, flags);
	for (i = 0; i < ARRAY_SIZE(white_list); i++) {
		if (!white_list[i].comm[0])
			break;

		if (strnstr(p->comm, white_list[i].comm, strlen(white_list[i].comm))) {
			*load_th = white_list[i].load_threshold;
			*dump_th = white_list[i].dump_threshold;
			spin_unlock_irqrestore(&wl_lock, flags);
			return 0;
		}
	}
	spin_unlock_irqrestore(&wl_lock, flags);

	*load_th = DEFAULT_THRESHOLD;
	*dump_th = DEFAULT_DUMP_THRESHOLD;
	return -1;
}

static struct fdleak_state_entry *fdleak_state_get(struct task_struct *t, bool create)
{
	struct fdleak_state_entry *entry;
	pid_t tgid = t->tgid;
	u64 st = t->start_time;

	hash_for_each_possible(fdleak_ht, entry, node, tgid) {
		if (entry->tgid == tgid) {
			if (entry->start_time != st) {
				entry->start_time = st;
				entry->flag = 0;
			}
			return entry;
		}
	}

	if (!create || ht_count >= FDLEAK_HT_MAX_ENTRIES)
		return NULL;

	entry = kzalloc(sizeof(*entry), GFP_ATOMIC);
	if (!entry)
		return NULL;

	entry->tgid = tgid;
	entry->start_time = st;
	entry->flag = 0;
	hash_add(fdleak_ht, &entry->node, tgid);
	ht_count++;
	return entry;
}

static void fdleak_check(int fd)
{
	int load_th, dump_th;
	struct fdleak_state_entry *entry;
	unsigned long flags;
	u8 action = 0;

	/* Lockless fast path for normal fd values */
	if (likely(fd < READ_ONCE(min_load_threshold)))
		return;

	if (!current->sighand || current->pid != current->tgid)
		return;

	if (current->sighand->action[SIG_FDLEAK_CHECK_TRIGGER - 1].sa.sa_handler == SIG_DFL)
		return;

	if (white_list_check(current, &load_th, &dump_th) != 0)
		return;

	if (fd < load_th)
		return;

	spin_lock_irqsave(&ht_lock, flags);
	entry = fdleak_state_get(current, true);
	if (!entry) {
		spin_unlock_irqrestore(&ht_lock, flags);
		return;
	}

	if (entry->flag == FDLEAK_ALREADY_DUMP_FLAG) {
		action = 0;
	} else if (entry->flag == FDLEAK_ALREADY_TRIGGER_FLAG && fd >= dump_th) {
		entry->flag = FDLEAK_ALREADY_DUMP_FLAG;
		action = FDLEAK_ALREADY_DUMP_FLAG;
	} else if (entry->flag != FDLEAK_ALREADY_TRIGGER_FLAG && fd >= load_th) {
		if (atomic_cmpxchg(&error_is_handling, 0, 1) == 0) {
			entry->flag = FDLEAK_ALREADY_TRIGGER_FLAG;
			action = FDLEAK_ALREADY_TRIGGER_FLAG;
		}
	}
	spin_unlock_irqrestore(&ht_lock, flags);

	if (action == FDLEAK_ALREADY_DUMP_FLAG) {
		send_sig(BIONIC_SIGNAL_FDTRACK, current, 0);
	} else if (action == FDLEAK_ALREADY_TRIGGER_FLAG) {
		pr_err(FDLEAK_CHECK_LOG_TAG "current : %s fd: %d\n", current->comm, fd);
		handle_fdleak_error(current);
	}
}

static int ret_handler(struct kretprobe_instance *kri, struct pt_regs *regs)
{
	int fd = regs_return_value(regs);

	if (fd < 0)
		return -1;

	fdleak_check(fd);
	return 0;
}

static struct kretprobe g_krp = {
	.handler = ret_handler,
	.maxactive = 10,
};

static void fdleak_ht_free_all(void)
{
	struct fdleak_state_entry *entry;
	struct hlist_node *tmp;
	unsigned long flags;
	int bkt;

	spin_lock_irqsave(&ht_lock, flags);
	hash_for_each_safe(fdleak_ht, bkt, tmp, entry, node) {
		hash_del(&entry->node);
		kfree(entry);
	}
	ht_count = 0;
	spin_unlock_irqrestore(&ht_lock, flags);
}

static int __init fdleak_check_init(void)
{
	int ret;
	unsigned long flags;

	spin_lock_irqsave(&wl_lock, flags);
	recompute_min_threshold_locked();
	spin_unlock_irqrestore(&wl_lock, flags);

	g_krp.kp.symbol_name = symbol;
	if (!proc_create("fdleak_detect", 0666, NULL, &fdleak_proc_pops)) {
		pr_err(FDLEAK_CHECK_LOG_TAG "proc node fdleak_detect create failed\n");
		return -ENOENT;
	}
	ret = register_kretprobe(&g_krp);
	if (ret < 0) {
		pr_err(FDLEAK_CHECK_LOG_TAG "oplus_fdleak_check, register_kretprobe failed, return %d\n", ret);
		remove_proc_entry("fdleak_detect", NULL);
		return ret;
	}
	pr_info(FDLEAK_CHECK_LOG_TAG "oplus_fdleak_check, planted kretprobe at %pS\n", g_krp.kp.addr);

	return 0;
}

static void __exit fdleak_check_exit(void)
{
	unregister_kretprobe(&g_krp);
	remove_proc_entry("fdleak_detect", NULL);
	fdleak_ht_free_all();
	pr_info(FDLEAK_CHECK_LOG_TAG "oplus_fdleak_check, kretprobe at %pS unregistered\n", g_krp.kp.addr);
}

MODULE_DESCRIPTION("oplus fdleak check");
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Wei.Li");

module_init(fdleak_check_init);
module_exit(fdleak_check_exit);
