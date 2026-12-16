// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 (Kona) APSS RSC PDC Wakeup Timer Programming Driver (Linux 5.15)
 *
 * Stock SM8250 4.19 TZ firmware relies on HLOS to program the next broadcast
 * timer wakeup timestamp into APSS RSC DRV-2's write-only PDC registers
 * (RSC_PDC_DRV_DATA at +0x38/+0x40, handled in 4.19 by system_pm.c).
 *
 * Linux 5.15 removed system_pm.c, leaving RSC_PDC_DRV_DATA stale; APSS RSC
 * power-down sequences consequently fall through within ~23 us (pd_end
 * valid=0) and block APSS/CXSD/AOSD power collapse.
 *
 * This driver resolves apps_rsc DRV-2 and the active arm,armv7-timer-mem
 * frame purely from Device Tree, and on last-CPU CPU_PM_ENTER (priority 0,
 * after rpmh-rsc flushes SLEEP/WAKE TCSes at INT_MAX) writes the current
 * CNTV_CVAL (or ~0ULL when broadcast timer is masked/disabled during s2idle)
 * to RSC_PDC_DRV_DATA.
 *
 * WARNING: Never read RSC_PDC_DRV_DATA (+0x38/+0x40); those offsets are
 * write-only under SM8250 TZ XPU policy.
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cpu_pm.h>
#include <linux/cpumask.h>
#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/percpu.h>
#include <linux/reboot.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <clocksource/arm_arch_timer.h>

/* APSS RSC DRV-2 register offsets (ver 2.7 / SM8250) */
#define RSC_DRV2_MAP_SIZE	0x100
#define RSC_DRV_ID_OFF		0x00
#define RSC_SOLVER_CFG_OFF	0x04
#define RSC_HW_SOLVER_BIT	BIT(24)
#define RSC_PRNT_CHLD_OFF	0x0c
#define RSC_PDC_DRV_DATA0	0x38 /* write-only: valid | upper 24b */
#define RSC_PDC_DRV_DATA1	0x40 /* write-only: lower 32b */

/* ARM memory-mapped architectural timer virtual frame offsets */
#define MEM_TIMER_MIN_SIZE	0x40
#define TMR_CNTVCT_LO		0x08
#define TMR_CNTVCT_HI		0x0c
#define TMR_CNTFRQ		0x10
#define TMR_CNTV_CVAL_LO	0x30
#define TMR_CNTV_CVAL_HI	0x34
#define TMR_CNTV_TVAL		0x38
#define TMR_CNTV_CTL		0x3c

#define PDC_TIME_VALID_BIT	BIT(31)
#define PDC_TIME_UPPER_MASK	0x00ffffffU
#define ARCH_TIMER_ENABLE	BIT(0)
#define ARCH_TIMER_IMASK	BIT(1)

static bool enabled = true;
module_param(enabled, bool, 0644);
MODULE_PARM_DESC(enabled,
		 "Program APSS RSC PDC wakeup timer on last-CPU CPU_PM_ENTER (default=1)");

static void __iomem *rsc_base;
static void __iomem *tmr_base;
static phys_addr_t rsc_phys;
static phys_addr_t tmr_phys;
static u32 rsc_drv_id;
static u32 tmr_frame_num;
static struct dentry *dbg_dir;

static DEFINE_PER_CPU(bool, cpu_entered_pm);
static atomic_t cpus_in_pm = ATOMIC_INIT(0);
static atomic64_t last_cpu_entries = ATOMIC64_INIT(0);
static atomic64_t pdc_writes = ATOMIC64_INIT(0);
static atomic64_t pdc_writes_inf = ATOMIC64_INIT(0);
static u32 last_cmd0;
static u32 last_cmd1;
static u32 last_ctl;
static u64 last_write_now;
static bool cpu_pm_registered;
static bool reboot_registered;

static void read_mem_timer_cval(u32 *lo, u32 *hi, u32 *ctl_out)
{
	u32 vctl = readl_relaxed(tmr_base + TMR_CNTV_CTL);

	*ctl_out = vctl;
	if ((vctl & ARCH_TIMER_ENABLE) && !(vctl & ARCH_TIMER_IMASK)) {
		*lo = readl_relaxed(tmr_base + TMR_CNTV_CVAL_LO);
		*hi = readl_relaxed(tmr_base + TMR_CNTV_CVAL_HI);
	} else {
		*lo = ~0U;
		*hi = ~0U;
	}
}

static void program_pdc_wakeup(void)
{
	u32 lo, hi, ctl, cmd0, cmd1;

	read_mem_timer_cval(&lo, &hi, &ctl);
	cmd0 = (hi & PDC_TIME_UPPER_MASK) | PDC_TIME_VALID_BIT;
	cmd1 = lo;

	/* Write-only RSC PDC wakeup registers; do not read back. */
	writel_relaxed(cmd0, rsc_base + RSC_PDC_DRV_DATA0);
	writel_relaxed(cmd1, rsc_base + RSC_PDC_DRV_DATA1);
	mb();

	last_cmd0 = cmd0;
	last_cmd1 = cmd1;
	last_ctl = ctl;
	last_write_now = __arch_counter_get_cntvct();
	atomic64_inc(&pdc_writes);
	if (lo == ~0U && hi == ~0U)
		atomic64_inc(&pdc_writes_inf);
}

static int pdc_cpu_pm_cb(struct notifier_block *nb, unsigned long action,
			 void *unused)
{
	switch (action) {
	case CPU_PM_ENTER:
		if (!__this_cpu_read(cpu_entered_pm)) {
			int cur = atomic_inc_return(&cpus_in_pm);

			__this_cpu_write(cpu_entered_pm, true);
			if (cur >= num_online_cpus()) {
				atomic64_inc(&last_cpu_entries);
				if (READ_ONCE(enabled))
					program_pdc_wakeup();
			}
		}
		break;
	case CPU_PM_ENTER_FAILED:
	case CPU_PM_EXIT:
		if (__this_cpu_read(cpu_entered_pm)) {
			__this_cpu_write(cpu_entered_pm, false);
			atomic_dec(&cpus_in_pm);
		}
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block pdc_cpu_pm_nb = {
	.notifier_call = pdc_cpu_pm_cb,
	.priority = 0,
};

static int pdc_reboot_cb(struct notifier_block *nb, unsigned long action,
			 void *unused)
{
	WRITE_ONCE(enabled, false);
	return NOTIFY_DONE;
}

static struct notifier_block pdc_reboot_nb = {
	.notifier_call = pdc_reboot_cb,
};

static int sm8250_pdc_wakeup_show(struct seq_file *s, void *unused)
{
	u64 now = __arch_counter_get_cntvct();
	u32 cnt_lo = readl_relaxed(tmr_base + TMR_CNTVCT_LO);
	u32 cnt_hi = readl_relaxed(tmr_base + TMR_CNTVCT_HI);
	u32 cntfrq = readl_relaxed(tmr_base + TMR_CNTFRQ);
	u32 v_lo = readl_relaxed(tmr_base + TMR_CNTV_CVAL_LO);
	u32 v_hi = readl_relaxed(tmr_base + TMR_CNTV_CVAL_HI);
	u32 v_tval = readl_relaxed(tmr_base + TMR_CNTV_TVAL);
	u32 v_ctl = readl_relaxed(tmr_base + TMR_CNTV_CTL);
	u32 drv_id = readl_relaxed(rsc_base + RSC_DRV_ID_OFF);
	u32 solver = readl_relaxed(rsc_base + RSC_SOLVER_CFG_OFF);

	seq_printf(s, "enabled         = %d\n", READ_ONCE(enabled) ? 1 : 0);
	seq_printf(s, "rsc_drv         = %pa (drv-%u id=0x%08x solver=0x%08x)\n",
		   &rsc_phys, rsc_drv_id, drv_id, solver);
	seq_printf(s, "mem_timer_frame = %pa (frame=%u cntfrq=%u)\n",
		   &tmr_phys, tmr_frame_num, cntfrq);
	seq_printf(s, "cntvct_now      = %llu  tmr_cntvct=%llu\n",
		   now, (((u64)cnt_hi) << 32) | cnt_lo);
	seq_printf(s, "tmr_cntv        : ctl=0x%08x tval=%d cval=%llu\n",
		   v_ctl, (s32)v_tval, (((u64)v_hi) << 32) | v_lo);
	seq_printf(s, "last_cpu_entries= %lld  pdc_writes=%lld  pdc_writes_inf=%lld\n",
		   (long long)atomic64_read(&last_cpu_entries),
		   (long long)atomic64_read(&pdc_writes),
		   (long long)atomic64_read(&pdc_writes_inf));
	seq_printf(s, "last_write      : cmd0=0x%08x cmd1=0x%08x ctl=0x%x now=%llu\n",
		   last_cmd0, last_cmd1, last_ctl, last_write_now);
	return 0;
}

DEFINE_SHOW_ATTRIBUTE(sm8250_pdc_wakeup);

static int resolve_apps_rsc_drv(struct resource *res_out, u32 *drv_id_out)
{
	struct device_node *np = NULL;
	int ret = -ENODEV;

	while ((np = of_find_compatible_node(np, NULL, "qcom,rpmh-rsc")) != NULL) {
		const char *label = NULL;
		char reg_name[16];
		u32 drv_id = 2;
		int idx;

		if (!of_device_is_available(np))
			continue;
		if (of_property_read_string(np, "label", &label) ||
		    strcmp(label, "apps_rsc"))
			continue;

		of_property_read_u32(np, "qcom,drv-id", &drv_id);
		scnprintf(reg_name, sizeof(reg_name), "drv-%u", drv_id);
		idx = of_property_match_string(np, "reg-names", reg_name);
		if (idx < 0)
			idx = drv_id;

		if (!of_address_to_resource(np, idx, res_out) &&
		    resource_size(res_out) >= RSC_DRV2_MAP_SIZE) {
			*drv_id_out = drv_id;
			ret = 0;
			of_node_put(np);
			break;
		}
	}

	return ret;
}

static int resolve_mem_timer_frame(struct resource *res_out, u32 *frame_num_out)
{
	struct device_node *np, *child;
	struct resource first_res;
	u32 first_frame = 0;
	bool have_first = false;

	np = of_find_compatible_node(NULL, NULL, "arm,armv7-timer-mem");
	if (!np)
		return -ENODEV;

	for_each_available_child_of_node(np, child) {
		struct resource res;
		u32 fnum = 0;

		if (of_address_to_resource(child, 0, &res) ||
		    resource_size(&res) < MEM_TIMER_MIN_SIZE)
			continue;
		of_property_read_u32(child, "frame-number", &fnum);
		if (fnum == 0) {
			*res_out = res;
			*frame_num_out = fnum;
			of_node_put(child);
			of_node_put(np);
			return 0;
		}
		if (!have_first) {
			first_res = res;
			first_frame = fnum;
			have_first = true;
		}
	}

	of_node_put(np);
	if (have_first) {
		*res_out = first_res;
		*frame_num_out = first_frame;
		return 0;
	}

	return -ENODEV;
}

static int __init sm8250_pdc_wakeup_init(void)
{
	struct resource rsc_res, tmr_res;
	u32 solver_cfg;
	int ret;

	ret = resolve_apps_rsc_drv(&rsc_res, &rsc_drv_id);
	if (ret) {
		pr_err("sm8250_pdc_wakeup: apps_rsc DT node not found (%d)\n", ret);
		return ret;
	}

	ret = resolve_mem_timer_frame(&tmr_res, &tmr_frame_num);
	if (ret) {
		pr_err("sm8250_pdc_wakeup: armv7-timer-mem frame not found (%d)\n", ret);
		return ret;
	}

	rsc_base = ioremap(rsc_res.start, RSC_DRV2_MAP_SIZE);
	if (!rsc_base)
		return -ENOMEM;

	solver_cfg = readl_relaxed(rsc_base + RSC_SOLVER_CFG_OFF);
	if (solver_cfg & RSC_HW_SOLVER_BIT) {
		pr_info("sm8250_pdc_wakeup: RSC HW solver active (0x%08x), skipping\n",
			solver_cfg);
		iounmap(rsc_base);
		rsc_base = NULL;
		return -ENODEV;
	}

	tmr_base = ioremap(tmr_res.start, resource_size(&tmr_res));
	if (!tmr_base) {
		iounmap(rsc_base);
		rsc_base = NULL;
		return -ENOMEM;
	}

	rsc_phys = rsc_res.start;
	tmr_phys = tmr_res.start;

	ret = cpu_pm_register_notifier(&pdc_cpu_pm_nb);
	if (ret) {
		pr_err("sm8250_pdc_wakeup: cpu_pm_register_notifier failed (%d)\n", ret);
		goto err_unmap;
	}
	cpu_pm_registered = true;

	if (!register_reboot_notifier(&pdc_reboot_nb))
		reboot_registered = true;

	dbg_dir = debugfs_create_dir("sm8250_pdc_wakeup", NULL);
	if (!IS_ERR_OR_NULL(dbg_dir))
		debugfs_create_file("status", 0444, dbg_dir, NULL,
				    &sm8250_pdc_wakeup_fops);

	pr_info("sm8250_pdc_wakeup: active (rsc=%pa drv-%u timer=%pa frame=%u enabled=%d)\n",
		&rsc_phys, rsc_drv_id, &tmr_phys, tmr_frame_num,
		enabled ? 1 : 0);
	return 0;

err_unmap:
	iounmap(tmr_base);
	tmr_base = NULL;
	iounmap(rsc_base);
	rsc_base = NULL;
	return ret;
}

static void __exit sm8250_pdc_wakeup_exit(void)
{
	WRITE_ONCE(enabled, false);
	debugfs_remove_recursive(dbg_dir);
	if (reboot_registered) {
		unregister_reboot_notifier(&pdc_reboot_nb);
		reboot_registered = false;
	}
	if (cpu_pm_registered) {
		cpu_pm_unregister_notifier(&pdc_cpu_pm_nb);
		cpu_pm_registered = false;
	}
	if (tmr_base) {
		iounmap(tmr_base);
		tmr_base = NULL;
	}
	if (rsc_base) {
		iounmap(rsc_base);
		rsc_base = NULL;
	}
	pr_info("sm8250_pdc_wakeup: unloaded (writes=%lld inf=%lld)\n",
		(long long)atomic64_read(&pdc_writes),
		(long long)atomic64_read(&pdc_writes_inf));
}

module_init(sm8250_pdc_wakeup_init);
module_exit(sm8250_pdc_wakeup_exit);
MODULE_DESCRIPTION("SM8250 APSS RSC PDC Wakeup Timer Programming Driver");
MODULE_LICENSE("GPL v2");
