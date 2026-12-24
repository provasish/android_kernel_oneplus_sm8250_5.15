// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 */

#include <linux/module.h>
#include <linux/oom.h>
#include <trace/hooks/mm.h>
#include <trace/hooks/signal.h>
#include <trace/hooks/vmscan.h>
#include <linux/printk.h>
#include <linux/dma-mapping.h>
#include <linux/dma-direct.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include <linux/swap.h>
#include <linux/pagemap.h>
#include <linux/init.h>
#include <linux/highmem.h>
#include <linux/vmstat.h>
#include <linux/mm_inline.h>
#include <linux/rmap.h>
#include <linux/rwsem.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/freezer.h>
#include <linux/memcontrol.h>
#include <linux/psi.h>
#include <linux/proc_fs.h>
#include <linux/cpufreq.h>

#include "internal.h"
#if IS_ENABLED(CONFIG_OPLUS_FEATURE_MM_OSVELTE)
#include "mm-config.h"
#endif /* CONFIG_OPLUS_FEATURE_MM_OSVELTE */

#define SHRINK_LRUVECD_HIGH (0x1000)  /* 16Mbytes */

#define PG_nolockdelay (__NR_PAGEFLAGS + 2)
#define SetPageNoLockDelay(page) set_bit(PG_nolockdelay, &(page)->flags)
#define TestPageNoLockDelay(page) test_bit(PG_nolockdelay, &(page)->flags)
#define TestClearPageNoLockDelay(page) test_and_clear_bit(PG_nolockdelay, &(page)->flags)
#define ClearPageNoLockDelay(page) clear_bit(PG_nolockdelay, &(page)->flags)

#define PG_skiped_lock (__NR_PAGEFLAGS + 3)
#define SetPageSkipedLock(page) set_bit(PG_skiped_lock, &(page)->flags)
#define ClearPageSkipedLock(page) clear_bit(PG_skiped_lock, &(page)->flags)
#define PageSkipedLock(page) test_bit(PG_skiped_lock, &(page)->flags)
#define TestClearPageSkipedLock(page) test_and_clear_bit(PG_skiped_lock, &(page)->flags)

extern unsigned long reclaim_pages(struct list_head *page_list);
static bool async_shrink_lruvec_setup = false;
static struct task_struct *shrink_lruvec_tsk = NULL;
static atomic_t shrink_lruvec_runnable = ATOMIC_INIT(0);
static unsigned long shrink_lruvec_pages = 0;
static unsigned long shrink_lruvec_pages_max = 0;
static unsigned long shrink_lruvec_handle_pages = 0;
static wait_queue_head_t shrink_lruvec_wait;
static spinlock_t l_inactive_lock;
static LIST_HEAD(lru_inactive);
static struct proc_dir_entry *kshrink_lruvecd_proc_entry;

static bool process_is_shrink_lruvecd(struct task_struct *tsk)
{
	return shrink_lruvec_tsk && (shrink_lruvec_tsk->pid == tsk->pid);
}

static void add_to_lruvecd_inactive_list(struct page *page)
{
	list_move(&page->lru, &lru_inactive);

	/* account how much pages in lru_inactive */
	shrink_lruvec_pages += thp_nr_pages(page);
	if (shrink_lruvec_pages > shrink_lruvec_pages_max)
		shrink_lruvec_pages_max = shrink_lruvec_pages;
}

static void handle_failed_page_trylock(void *data, struct list_head *page_list)
{
	struct page *page, *next;
	bool shrink_lruvecd_is_full = false;
	bool pages_should_be_reclaim = false;
	LIST_HEAD(tmp_lru_inactive);

	if (unlikely(!async_shrink_lruvec_setup))
		return;

	if (list_empty(page_list))
		return;

	if (unlikely(shrink_lruvec_pages > SHRINK_LRUVECD_HIGH))
		shrink_lruvecd_is_full = true;

	list_for_each_entry_safe(page, next, page_list, lru) {
		ClearPageNoLockDelay(page);
		if (unlikely(TestClearPageSkipedLock(page))) {
			/* trylock failed and been skipped */
			ClearPageActive(page);
			if (!shrink_lruvecd_is_full)
				list_move(&page->lru, &tmp_lru_inactive);
		}
	}

	if (unlikely(!list_empty(&tmp_lru_inactive))) {
		spin_lock_irq(&l_inactive_lock);
		list_for_each_entry_safe(page, next, &tmp_lru_inactive, lru) {
			if (likely(!shrink_lruvecd_is_full)) {
				pages_should_be_reclaim = true;
				add_to_lruvecd_inactive_list(page);
			}
		}
		spin_unlock_irq(&l_inactive_lock);
	}

	if (shrink_lruvecd_is_full || !pages_should_be_reclaim)
		return;

	if (atomic_read(&shrink_lruvec_runnable) == 1)
		return;

	atomic_set(&shrink_lruvec_runnable, 1);
	wake_up_interruptible(&shrink_lruvec_wait);
}

static void set_shrink_lruvecd_cpus(void)
{
	struct cpumask mask;
	struct cpumask *cpumask = &mask;
	pg_data_t *pgdat = NODE_DATA(0);
	unsigned int cpu = 0, cpufreq_max_tmp = 0;
	struct cpufreq_policy *policy_max = NULL;
	static bool set_slabd_cpus_success = false;

	if (unlikely(!async_shrink_lruvec_setup))
		return;

	if (likely(set_slabd_cpus_success))
		return;

	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);

		if (policy == NULL)
			continue;

		if (policy->cpuinfo.max_freq >= cpufreq_max_tmp) {
			cpufreq_max_tmp = policy->cpuinfo.max_freq;
			if (policy_max)
				cpufreq_cpu_put(policy_max);
			policy_max = policy;
		} else {
			cpufreq_cpu_put(policy);
		}
	}

	if (!policy_max)
		return;

	cpumask_copy(cpumask, cpumask_of_node(pgdat->node_id));
	cpumask_andnot(cpumask, cpumask, policy_max->related_cpus);
	cpufreq_cpu_put(policy_max);

	if (!cpumask_empty(cpumask)) {
		set_cpus_allowed_ptr(shrink_lruvec_tsk, cpumask);
		set_slabd_cpus_success = true;
	}
}

static int shrink_lruvecd(void *p)
{
	LIST_HEAD(tmp_lru_inactive);
	struct page *page, *next;

	current->flags |= PF_MEMALLOC | PF_SWAPWRITE | PF_KSWAPD;
	set_freezable();

	while (!kthread_should_stop()) {
		wait_event_freezable(shrink_lruvec_wait,
			(atomic_read(&shrink_lruvec_runnable) == 1) ||
			kthread_should_stop());
		if (kthread_should_stop())
			break;

		set_shrink_lruvecd_cpus();
retry_reclaim:
		spin_lock_irq(&l_inactive_lock);
		if (list_empty(&lru_inactive)) {
			spin_unlock_irq(&l_inactive_lock);
			atomic_set(&shrink_lruvec_runnable, 0);
			continue;
		}
		list_for_each_entry_safe(page, next, &lru_inactive, lru) {
			list_move(&page->lru, &tmp_lru_inactive);
			shrink_lruvec_pages -= thp_nr_pages(page);
			shrink_lruvec_handle_pages += thp_nr_pages(page);
		}
		spin_unlock_irq(&l_inactive_lock);

		reclaim_pages(&tmp_lru_inactive);
		if (!kthread_should_stop())
			goto retry_reclaim;
	}
	current->flags &= ~(PF_MEMALLOC | PF_SWAPWRITE | PF_KSWAPD);

	return 0;
}

static void page_trylock_set(void *data, struct page *page)
{
	if (unlikely(!async_shrink_lruvec_setup))
		return;

	ClearPageSkipedLock(page);

	if (unlikely(process_is_shrink_lruvecd(current))) {
		ClearPageNoLockDelay(page);
		return;
	}

	SetPageNoLockDelay(page);
}

static void page_trylock_clear(void *data, struct page *page)
{
	ClearPageNoLockDelay(page);
	ClearPageSkipedLock(page);
}

static void page_trylock_get_result(void *data, struct page *page, bool *trylock_fail)
{
	ClearPageNoLockDelay(page);

	if (unlikely(!async_shrink_lruvec_setup) ||
			unlikely(process_is_shrink_lruvecd(current))) {
		*trylock_fail = false;
		return;
	}

	if (PageSkipedLock(page))
		*trylock_fail = true; /* page trylock failed and been skipped */
}

static void do_page_trylock(void *data, struct page *page, struct rw_semaphore *sem,
		bool *got_lock, bool *success)
{
	*success = false;
	if (unlikely(!async_shrink_lruvec_setup))
		return;

	if (TestClearPageNoLockDelay(page)) {
		*success = true;

		if (sem == NULL)
			return;

		if (down_read_trylock(sem)) {   /* return 1 successful */
			*got_lock = true;
		} else {
			SetPageSkipedLock(page);  /* trylock failed and skipped */
			*got_lock = false;
		}
	}
}

static int kshrink_lruvecd_status_show(struct seq_file *m, void *arg)
{
	seq_printf(m,
		   "kshrink_lruvecd_setup:     %s\n"
		   "shrink_lruvec_pages:     %lu\n"
		   "shrink_lruvec_handle_pages:     %lu\n"
		   "shrink_lruvec_pages_max:     %lu\n",
		   async_shrink_lruvec_setup ? "enable" : "disable",
		   shrink_lruvec_pages,
		   shrink_lruvec_handle_pages,
		   shrink_lruvec_pages_max);
	seq_putc(m, '\n');

	return 0;
}

static void unregister_kshrink_lruvecd_hooks(void)
{
	unregister_trace_android_vh_do_page_trylock(do_page_trylock, NULL);
	unregister_trace_android_vh_page_trylock_get_result(page_trylock_get_result, NULL);
	unregister_trace_android_vh_page_trylock_clear(page_trylock_clear, NULL);
	unregister_trace_android_vh_page_trylock_set(page_trylock_set, NULL);
	unregister_trace_android_vh_handle_failed_page_trylock(handle_failed_page_trylock, NULL);
}

static int __init kshrink_lruvec_init(void)
{
	pg_data_t *pgdat = NODE_DATA(0);
	int ret;

	BUILD_BUG_ON(PG_skiped_lock >= LRU_REFS_PGOFF);

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_MM_OSVELTE)
	{
		struct config_ezreclaimd *config_ezr;

		config_ezr = oplus_read_mm_config(module_name_ezreclaimd);
		if (config_ezr && config_ezr->enable) {
			pr_info("%s is disabled by EZR\n", __func__);
			return 0;
		}
	}
#endif /* CONFIG_OPLUS_FEATURE_MM_OSVELTE */

	init_waitqueue_head(&shrink_lruvec_wait);
	spin_lock_init(&l_inactive_lock);

	shrink_lruvec_tsk = kthread_run(shrink_lruvecd, pgdat, "kshrink_lruvecd");
	if (IS_ERR_OR_NULL(shrink_lruvec_tsk)) {
		pr_err("Failed to start shrink_lruvec on node 0\n");
		ret = PTR_ERR(shrink_lruvec_tsk);
		shrink_lruvec_tsk = NULL;
		return ret;
	}

	ret = register_trace_android_vh_handle_failed_page_trylock(handle_failed_page_trylock, NULL);
	if (ret)
		goto err_stop_kthread;
	ret = register_trace_android_vh_page_trylock_set(page_trylock_set, NULL);
	if (ret)
		goto err_unreg_handle;
	ret = register_trace_android_vh_page_trylock_clear(page_trylock_clear, NULL);
	if (ret)
		goto err_unreg_set;
	ret = register_trace_android_vh_page_trylock_get_result(page_trylock_get_result, NULL);
	if (ret)
		goto err_unreg_clear;
	ret = register_trace_android_vh_do_page_trylock(do_page_trylock, NULL);
	if (ret)
		goto err_unreg_get;

	kshrink_lruvecd_proc_entry = proc_create_single("kshrink_lruvecd_status", 0, NULL,
							kshrink_lruvecd_status_show);
	async_shrink_lruvec_setup = true;

	pr_info("async_shrink_lruvec_init succeed!\n");
	return 0;

err_unreg_get:
	unregister_trace_android_vh_page_trylock_get_result(page_trylock_get_result, NULL);
err_unreg_clear:
	unregister_trace_android_vh_page_trylock_clear(page_trylock_clear, NULL);
err_unreg_set:
	unregister_trace_android_vh_page_trylock_set(page_trylock_set, NULL);
err_unreg_handle:
	unregister_trace_android_vh_handle_failed_page_trylock(handle_failed_page_trylock, NULL);
err_stop_kthread:
	kthread_stop(shrink_lruvec_tsk);
	shrink_lruvec_tsk = NULL;
	return ret;
}

static void __exit kshrink_lruvec_exit(void)
{
	if (!async_shrink_lruvec_setup)
		return;

	async_shrink_lruvec_setup = false;
	unregister_kshrink_lruvecd_hooks();
	if (kshrink_lruvecd_proc_entry) {
		proc_remove(kshrink_lruvecd_proc_entry);
		kshrink_lruvecd_proc_entry = NULL;
	}
	if (shrink_lruvec_tsk) {
		kthread_stop(shrink_lruvec_tsk);
		shrink_lruvec_tsk = NULL;
	}
}

module_init(kshrink_lruvec_init);
module_exit(kshrink_lruvec_exit);

MODULE_LICENSE("GPL v2");
