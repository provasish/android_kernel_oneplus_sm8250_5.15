// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 (Kona) APSS RSC PDC Wakeup Timer Programming Driver (v2, Linux 5.15)
 *
 * Stock SM8250 4.19 TZ firmware expects HLOS to program APSS RSC DRV-2's
 * write-only PDC wakeup timer registers (RSC_PDC_DRV_DATA at +0x38/+0x40)
 * before APSS power collapse; otherwise APSS RSC falls through within ~23 us
 * (pd_end valid=0) and blocks APSS/CXSD/AOSD power collapse.
 *
 * On Linux 5.15, arch_mem_timer (SPI 38) is wired directly to GICv3 rather
 * than PDC, so allowing APSS power collapse during normal cpuidle with an
 * infinite (~0ULL) PDC timeout risks a silent unrecoverable hang. During
 * s2idle, however, all CPUs enter __psci_enter_domain_idle_state(..., true)
 * with arch_mem_timer disabled (CNTV_CTL=0x0) and wake via PDC-backed IRQs
 * (PMIC RTC, PON power key, PCIe wake, etc.).
 *
 * This driver hooks android_vh_cpuidle_psci_enter/exit to strictly separate
 * s2idle from normal cpuidle:
 *  - s2idle last-CPU enter: write ~0ULL (0x80ffffff / 0xffffffff) so APSS
 *    RSC commits full power collapse (pd_end) and stays down until a PDC IRQ.
 *  - normal cpuidle last-CPU enter: write expired CNTVCT ('now') so normal
 *    idle never inherits a stale infinite PDC timeout.
 *  - s2idle first-CPU exit, PM_POST_SUSPEND, reboot, and module exit: clear
 *    RSC_PDC_DRV_DATA back to expired CNTVCT ('now').
 *
 * WARNING:
 *  - Never read RSC_PDC_DRV_DATA (+0x38/+0x40); write-only under TZ XPU.
 *  - Never read APSS master stats (0x0b221200) here; leave valid-bit latch
 *    ownership exclusively to sm8250_sleep_stats.
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cpuidle.h>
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
#include <linux/suspend.h>
#include <clocksource/arm_arch_timer.h>
#include <trace/hooks/cpuidle_psci.h>

/* APSS RSC DRV-2 register offsets (ver 2.7 / SM8250) */
#define RSC_DRV2_MAP_SIZE	0x100
#define RSC_DRV_ID_OFF		0x00
#define RSC_SOLVER_CFG_OFF	0x04
#define RSC_HW_SOLVER_BIT	BIT(24)
#define RSC_PDC_DRV_DATA0	0x38 /* write-only: valid | upper 24b */
#define RSC_PDC_DRV_DATA1	0x40 /* write-only: lower 32b */

/* Optional ARM memory-mapped timer virtual frame offsets (telemetry only) */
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

static bool enabled = true;
module_param(enabled, bool, 0644);
MODULE_PARM_DESC(enabled,
		 "Program APSS RSC PDC wakeup timer (~0ULL) on last-CPU s2idle entry (default=1)");

static void __iomem *rsc_base;
static void __iomem *tmr_base;
static phys_addr_t rsc_phys;
static phys_addr_t tmr_phys;
static u32 rsc_drv_id;
static u32 tmr_frame_num;
static struct dentry *dbg_dir;

static DEFINE_PER_CPU(bool, cpu_in_psci);
static atomic_t cpus_in_psci = ATOMIC_INIT(0);
static atomic_t pdc_armed_inf = ATOMIC_INIT(0);

static atomic64_t s2idle_last_entries = ATOMIC64_INIT(0);
static atomic64_t s2idle_pdc_writes = ATOMIC64_INIT(0);
static atomic64_t s2idle_pdc_clears = ATOMIC64_INIT(0);
static atomic64_t normal_last_entries = ATOMIC64_INIT(0);
static atomic64_t normal_pdc_clears = ATOMIC64_INIT(0);
static atomic64_t post_suspend_clears = ATOMIC64_INIT(0);

static u32 last_s2_ctl;
static u64 last_s2_write_now;
static bool hooks_registered;
static bool pm_registered;
static bool reboot_registered;

static void write_pdc_raw(u32 lo, u32 hi)
{
	u32 cmd0 = (hi & PDC_TIME_UPPER_MASK) | PDC_TIME_VALID_BIT;

	/* Write-only RSC PDC wakeup registers; do not read back. */
	writel_relaxed(cmd0, rsc_base + RSC_PDC_DRV_DATA0);
	writel_relaxed(lo, rsc_base + RSC_PDC_DRV_DATA1);
	mb();
}

static void write_pdc_expired_now(void)
{
	u64 now = __arch_counter_get_cntvct();

	write_pdc_raw((u32)now, (u32)(now >> 32));
	atomic_set(&pdc_armed_inf, 0);
}

static void pdc_psci_enter(void *unused, struct cpuidle_device *dev, bool s2idle)
{
	int cur;

	if (__this_cpu_read(cpu_in_psci))
		return;
	__this_cpu_write(cpu_in_psci, true);
	cur = atomic_inc_return(&cpus_in_psci);
	if (cur < num_online_cpus())
		return;

	if (!READ_ONCE(enabled)) {
		if (atomic_read(&pdc_armed_inf))
			write_pdc_expired_now();
		return;
	}

	if (s2idle) {
		atomic64_inc(&s2idle_last_entries);
		if (tmr_base)
			last_s2_ctl = readl_relaxed(tmr_base + TMR_CNTV_CTL);
		last_s2_write_now = __arch_counter_get_cntvct();
		write_pdc_raw(~0U, ~0U);
		atomic_set(&pdc_armed_inf, 1);
		atomic64_inc(&s2idle_pdc_writes);
	} else {
		atomic64_inc(&normal_last_entries);
		write_pdc_expired_now();
		atomic64_inc(&normal_pdc_clears);
	}
}

static void pdc_psci_exit(void *unused, struct cpuidle_device *dev, bool s2idle)
{
	int prev;

	if (!__this_cpu_read(cpu_in_psci))
		return;
	prev = atomic_fetch_sub(1, &cpus_in_psci);
	__this_cpu_write(cpu_in_psci, false);

	if (s2idle && prev >= num_online_cpus()) {
		write_pdc_expired_now();
		atomic64_inc(&s2idle_pdc_clears);
	}
}

static int pdc_pm_cb(struct notifier_block *nb, unsigned long event,
		     void *unused)
{
	if (event == PM_POST_SUSPEND) {
		write_pdc_expired_now();
		atomic64_inc(&post_suspend_clears);
	}
	return NOTIFY_DONE;
}

static struct notifier_block pdc_pm_nb = {
	.notifier_call = pdc_pm_cb,
};

static int pdc_reboot_cb(struct notifier_block *nb, unsigned long action,
			 void *unused)
{
	WRITE_ONCE(enabled, false);
	if (rsc_base)
		write_pdc_expired_now();
	return NOTIFY_DONE;
}

static struct notifier_block pdc_reboot_nb = {
	.notifier_call = pdc_reboot_cb,
};

static int sm8250_pdc_wakeup_show(struct seq_file *s, void *unused)
{
	u64 now = __arch_counter_get_cntvct();
	u32 drv_id = readl_relaxed(rsc_base + RSC_DRV_ID_OFF);
	u32 solver = readl_relaxed(rsc_base + RSC_SOLVER_CFG_OFF);

	seq_printf(s, "version         = v2-s2idle-only\n");
	seq_printf(s, "enabled         = %d  armed_inf=%d\n",
		   READ_ONCE(enabled) ? 1 : 0, atomic_read(&pdc_armed_inf));
	seq_printf(s, "rsc_drv         = %pa (drv-%u id=0x%08x solver=0x%08x)\n",
		   &rsc_phys, rsc_drv_id, drv_id, solver);
	if (tmr_base) {
		u32 cnt_lo = readl_relaxed(tmr_base + TMR_CNTVCT_LO);
		u32 cnt_hi = readl_relaxed(tmr_base + TMR_CNTVCT_HI);
		u32 cntfrq = readl_relaxed(tmr_base + TMR_CNTFRQ);
		u32 v_lo = readl_relaxed(tmr_base + TMR_CNTV_CVAL_LO);
		u32 v_hi = readl_relaxed(tmr_base + TMR_CNTV_CVAL_HI);
		u32 v_tval = readl_relaxed(tmr_base + TMR_CNTV_TVAL);
		u32 v_ctl = readl_relaxed(tmr_base + TMR_CNTV_CTL);

		seq_printf(s, "mem_timer_frame = %pa (frame=%u cntfrq=%u)\n",
			   &tmr_phys, tmr_frame_num, cntfrq);
		seq_printf(s, "cntvct_now      = %llu  tmr_cntvct=%llu\n",
			   now, (((u64)cnt_hi) << 32) | cnt_lo);
		seq_printf(s, "tmr_cntv        : ctl=0x%08x tval=%d cval=%llu\n",
			   v_ctl, (s32)v_tval, (((u64)v_hi) << 32) | v_lo);
	} else {
		seq_printf(s, "cntvct_now      = %llu\n", now);
	}
	seq_printf(s, "s2idle          : last=%lld writes=%lld clears=%lld post_susp_clears=%lld (last_ctl=0x%x now=%llu)\n",
		   (long long)atomic64_read(&s2idle_last_entries),
		   (long long)atomic64_read(&s2idle_pdc_writes),
		   (long long)atomic64_read(&s2idle_pdc_clears),
		   (long long)atomic64_read(&post_suspend_clears),
		   last_s2_ctl, last_s2_write_now);
	seq_printf(s, "normal_idle     : last=%lld clears=%lld\n",
		   (long long)atomic64_read(&normal_last_entries),
		   (long long)atomic64_read(&normal_pdc_clears));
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
	rsc_phys = rsc_res.start;

	if (!resolve_mem_timer_frame(&tmr_res, &tmr_frame_num)) {
		tmr_base = ioremap(tmr_res.start, resource_size(&tmr_res));
		if (tmr_base)
			tmr_phys = tmr_res.start;
	}

	/* Ensure RSC_PDC_DRV_DATA starts disarmed before hooks attach. */
	write_pdc_expired_now();

	ret = register_trace_android_vh_cpuidle_psci_enter(pdc_psci_enter, NULL);
	if (ret) {
		pr_err("sm8250_pdc_wakeup: register psci_enter hook failed (%d)\n", ret);
		goto err_unmap;
	}

	ret = register_trace_android_vh_cpuidle_psci_exit(pdc_psci_exit, NULL);
	if (ret) {
		pr_err("sm8250_pdc_wakeup: register psci_exit hook failed (%d)\n", ret);
		unregister_trace_android_vh_cpuidle_psci_enter(pdc_psci_enter, NULL);
		goto err_unmap;
	}
	hooks_registered = true;

	if (!register_pm_notifier(&pdc_pm_nb))
		pm_registered = true;

	if (!register_reboot_notifier(&pdc_reboot_nb))
		reboot_registered = true;

	dbg_dir = debugfs_create_dir("sm8250_pdc_wakeup", NULL);
	if (!IS_ERR_OR_NULL(dbg_dir))
		debugfs_create_file("status", 0444, dbg_dir, NULL,
				    &sm8250_pdc_wakeup_fops);

	pr_info("sm8250_pdc_wakeup: v2 s2idle-only active (rsc=%pa drv-%u timer=%pa frame=%u enabled=%d)\n",
		&rsc_phys, rsc_drv_id, &tmr_phys, tmr_frame_num,
		enabled ? 1 : 0);
	return 0;

err_unmap:
	if (tmr_base) {
		iounmap(tmr_base);
		tmr_base = NULL;
	}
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
	if (pm_registered) {
		unregister_pm_notifier(&pdc_pm_nb);
		pm_registered = false;
	}
	if (hooks_registered) {
		unregister_trace_android_vh_cpuidle_psci_exit(pdc_psci_exit, NULL);
		unregister_trace_android_vh_cpuidle_psci_enter(pdc_psci_enter, NULL);
		hooks_registered = false;
	}
	if (rsc_base) {
		write_pdc_expired_now();
		iounmap(rsc_base);
		rsc_base = NULL;
	}
	if (tmr_base) {
		iounmap(tmr_base);
		tmr_base = NULL;
	}
	pr_info("sm8250_pdc_wakeup: v2 unloaded (s2_writes=%lld s2_clears=%lld norm_clears=%lld)\n",
		(long long)atomic64_read(&s2idle_pdc_writes),
		(long long)atomic64_read(&s2idle_pdc_clears),
		(long long)atomic64_read(&normal_pdc_clears));
}

module_init(sm8250_pdc_wakeup_init);
module_exit(sm8250_pdc_wakeup_exit);
MODULE_DESCRIPTION("SM8250 APSS RSC PDC Wakeup Timer Programming Driver (s2idle-only v2)");
MODULE_LICENSE("GPL v2");
