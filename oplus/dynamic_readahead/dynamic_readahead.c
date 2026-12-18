// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "dynamic_readahead: " fmt

#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/nodemask.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/sched/rt.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <linux/vmstat.h>
#include <trace/hooks/mm.h>

#include "sa_common.h"
#include "osi_healthinfo.h"

#define MAX_BACKGROUND_RA_PAGES 512U

static unsigned long high_wm;
static bool init_done;
static bool hooks_registered;

static DEFINE_SPINLOCK(fault_around_lock);
static unsigned long *fault_around_bytes_ptr;
static unsigned long orig_fault_around_bytes;
static bool fault_around_overridden;

/* true by default, false when oplus_bsp_dynamic_readahead.enable=N in cmdline */
static bool enable = true;
static unsigned long fault_around_bytes_adjustvalue;
static unsigned int background_ra_pages;

static void dra_restore_fault_around_locked(void)
{
	if (fault_around_overridden && fault_around_bytes_ptr) {
		WRITE_ONCE(*fault_around_bytes_ptr, orig_fault_around_bytes);
		WRITE_ONCE(fault_around_overridden, false);
	}
}

static int enable_param_set(const char *val, const struct kernel_param *kp)
{
	bool parsed;
	unsigned long flags;
	int ret;

	ret = kstrtobool(val, &parsed);
	if (ret)
		return ret;

	if (READ_ONCE(init_done) && !READ_ONCE(hooks_registered) && parsed)
		return -ENODEV;

	spin_lock_irqsave(&fault_around_lock, flags);
	WRITE_ONCE(enable, parsed);
	if (!parsed)
		dra_restore_fault_around_locked();
	spin_unlock_irqrestore(&fault_around_lock, flags);

	return 0;
}

static int enable_param_get(char *buffer, const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%c\n",
			 READ_ONCE(enable) ? 'Y' : 'N');
}

static const struct kernel_param_ops enable_param_ops = {
	.set = enable_param_set,
	.get = enable_param_get,
};
module_param_cb(enable, &enable_param_ops, &enable, 0644);

/*
 * Match mm/memory.c:fault_around_bytes_set() bounds and power-of-two rounding:
 *   0                                       -> disable override & restore original
 *   1 .. PTRS_PER_PTE * PAGE_SIZE           -> max(PAGE_SIZE, rounddown_pow_of_two(val))
 *   > PTRS_PER_PTE * PAGE_SIZE or negative  -> -EINVAL
 */
static int fault_around_bytes_param_set(const char *val,
					const struct kernel_param *kp)
{
	unsigned long parsed, norm;
	unsigned long flags;
	int ret;

	ret = kstrtoul(val, 0, &parsed);
	if (ret)
		return ret;

	if (parsed == 0) {
		spin_lock_irqsave(&fault_around_lock, flags);
		WRITE_ONCE(fault_around_bytes_adjustvalue, 0);
		dra_restore_fault_around_locked();
		spin_unlock_irqrestore(&fault_around_lock, flags);
		return 0;
	}

	if (parsed / PAGE_SIZE > PTRS_PER_PTE)
		return -EINVAL;

	if (parsed > PAGE_SIZE)
		norm = rounddown_pow_of_two(parsed);
	else
		norm = PAGE_SIZE;

	spin_lock_irqsave(&fault_around_lock, flags);
	WRITE_ONCE(fault_around_bytes_adjustvalue, norm);
	if (READ_ONCE(enable) && fault_around_bytes_ptr) {
		if (!fault_around_overridden) {
			orig_fault_around_bytes = READ_ONCE(*fault_around_bytes_ptr);
			WRITE_ONCE(fault_around_overridden, true);
		}
		WRITE_ONCE(*fault_around_bytes_ptr, norm);
	}
	spin_unlock_irqrestore(&fault_around_lock, flags);

	return 0;
}

static int fault_around_bytes_param_get(char *buffer,
					const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%lu\n",
			 READ_ONCE(fault_around_bytes_adjustvalue));
}

static const struct kernel_param_ops fault_around_bytes_param_ops = {
	.set = fault_around_bytes_param_set,
	.get = fault_around_bytes_param_get,
};
module_param_cb(fault_around_bytes_adjustvalue, &fault_around_bytes_param_ops,
		&fault_around_bytes_adjustvalue, 0644);

static int background_ra_pages_param_set(const char *val,
					 const struct kernel_param *kp)
{
	unsigned int parsed;
	int ret;

	ret = kstrtouint(val, 0, &parsed);
	if (ret)
		return ret;

	if (parsed > MAX_BACKGROUND_RA_PAGES)
		return -EINVAL;

	WRITE_ONCE(background_ra_pages, parsed);
	return 0;
}

static int background_ra_pages_param_get(char *buffer,
					 const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%u\n",
			 READ_ONCE(background_ra_pages));
}

static const struct kernel_param_ops background_ra_pages_param_ops = {
	.set = background_ra_pages_param_set,
	.get = background_ra_pages_param_get,
};
module_param_cb(background_ra_pages, &background_ra_pages_param_ops,
		&background_ra_pages, 0644);

static unsigned long dra_calc_high_wmark(void)
{
	int nid;
	unsigned long total = 0;

	for_each_online_node(nid) {
		pg_data_t *pgdat = NODE_DATA(nid);
		int z;

		if (!pgdat)
			continue;

		for (z = 0; z < MAX_NR_ZONES; z++) {
			struct zone *zone = &pgdat->node_zones[z];

			if (populated_zone(zone))
				total += high_wmark_pages(zone);
		}
	}

	return total;
}

static inline bool dra_task_is_fg(struct task_struct *tsk)
{
	return is_fg(task_uid(tsk).val);
}

static bool dra_is_key_task(struct task_struct *tsk)
{
	return test_task_ux(tsk) || dra_task_is_fg(tsk) || rt_task(tsk);
}

static inline bool dra_is_lowmem(void)
{
	return global_zone_page_state(NR_FREE_PAGES) < high_wm;
}

static void tune_fault_around_bytes(void *data, unsigned long *fault_around_bytes)
{
	unsigned long target = READ_ONCE(fault_around_bytes_adjustvalue);
	unsigned long flags;

	if (likely((!target || !READ_ONCE(enable)) &&
		   !READ_ONCE(fault_around_overridden)))
		return;

	spin_lock_irqsave(&fault_around_lock, flags);
	if (!fault_around_bytes_ptr)
		fault_around_bytes_ptr = fault_around_bytes;

	target = READ_ONCE(fault_around_bytes_adjustvalue);
	if (READ_ONCE(enable) && target) {
		if (!fault_around_overridden) {
			orig_fault_around_bytes = READ_ONCE(*fault_around_bytes);
			WRITE_ONCE(fault_around_overridden, true);
		}
		if (READ_ONCE(*fault_around_bytes) != target)
			WRITE_ONCE(*fault_around_bytes, target);
	} else if (fault_around_overridden) {
		WRITE_ONCE(*fault_around_bytes, orig_fault_around_bytes);
		WRITE_ONCE(fault_around_overridden, false);
	}
	spin_unlock_irqrestore(&fault_around_lock, flags);
}

static void adjust_readaround(void *data, unsigned int ra_pages, pgoff_t offset,
			      pgoff_t *start, unsigned int *size,
			      unsigned int *async_size)
{
	unsigned int bg_ra, target_ra;
	bool lowmem;

	if (!READ_ONCE(enable))
		return;

	if (dra_is_key_task(current))
		return;

	bg_ra = READ_ONCE(background_ra_pages);
	lowmem = dra_is_lowmem();
	if (!bg_ra && !lowmem)
		return;

	if (!ra_pages)
		return;

	target_ra = bg_ra ? min(ra_pages, bg_ra) : ra_pages;
	if (lowmem)
		target_ra = max_t(unsigned int, 1U, target_ra / 2);

	*start = offset > (target_ra / 2) ? offset - (target_ra / 2) : 0;
	*size = target_ra;
	*async_size = target_ra / 4;
}

static void adjust_readahead(void *data, struct readahead_control *ractl,
			     unsigned long *max_pages)
{
	struct file_ra_state *ra;
	unsigned int bg_ra;
	bool lowmem;

	if (!READ_ONCE(enable))
		return;

	if (!ractl || !ractl->file)
		return;

	if (dra_is_key_task(current))
		return;

	bg_ra = READ_ONCE(background_ra_pages);
	lowmem = dra_is_lowmem();
	if (!bg_ra && !lowmem)
		return;

	ra = &ractl->file->f_ra;
	if (bg_ra)
		*max_pages = min_t(unsigned long, *max_pages, bg_ra);
	if (lowmem && ra->ra_pages) {
		unsigned long cap = max_t(unsigned long, 1UL,
					  (unsigned long)ra->ra_pages / 2);

		*max_pages = min_t(unsigned long, *max_pages, cap);
	}
}

static int __init dynamic_readahead_init(void)
{
	int ret;

	if (!READ_ONCE(enable)) {
		WRITE_ONCE(init_done, true);
		pr_info("disabled in cmdline\n");
		return 0;
	}

	high_wm = dra_calc_high_wmark();
	pr_info("set high_wm=%lu\n", high_wm);

	ret = register_trace_android_vh_tune_mmap_readaround(adjust_readaround,
							     NULL);
	if (ret) {
		pr_err("register_trace_android_vh_tune_mmap_readaround failed: %d\n",
		       ret);
		return ret;
	}

	ret = register_trace_android_vh_ra_tuning_max_page(adjust_readahead,
							   NULL);
	if (ret) {
		pr_err("register_trace_android_vh_ra_tuning_max_page failed: %d\n",
		       ret);
		goto err_unreg_readaround;
	}

	ret = register_trace_android_vh_tune_fault_around_bytes(
		tune_fault_around_bytes, NULL);
	if (ret) {
		pr_err("register_trace_android_vh_tune_fault_around_bytes failed: %d\n",
		       ret);
		goto err_unreg_readahead;
	}

	WRITE_ONCE(hooks_registered, true);
	WRITE_ONCE(init_done, true);
	pr_info("init succeed\n");
	return 0;

err_unreg_readahead:
	unregister_trace_android_vh_ra_tuning_max_page(adjust_readahead, NULL);
err_unreg_readaround:
	unregister_trace_android_vh_tune_mmap_readaround(adjust_readaround,
							 NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void __exit dynamic_readahead_exit(void)
{
	unsigned long flags;

	if (hooks_registered) {
		unregister_trace_android_vh_tune_fault_around_bytes(
			tune_fault_around_bytes, NULL);
		unregister_trace_android_vh_ra_tuning_max_page(
			adjust_readahead, NULL);
		unregister_trace_android_vh_tune_mmap_readaround(
			adjust_readaround, NULL);
		tracepoint_synchronize_unregister();
		hooks_registered = false;
	}

	spin_lock_irqsave(&fault_around_lock, flags);
	dra_restore_fault_around_locked();
	fault_around_bytes_ptr = NULL;
	spin_unlock_irqrestore(&fault_around_lock, flags);

	pr_info("exit succeed\n");
}

module_init(dynamic_readahead_init);
module_exit(dynamic_readahead_exit);

MODULE_LICENSE("GPL v2");
