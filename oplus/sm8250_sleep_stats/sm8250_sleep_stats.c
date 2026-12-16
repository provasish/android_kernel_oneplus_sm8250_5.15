// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 (Kona) SoC, APSS Master & Subsystem RPMh Sleep Stats Observer
 *
 * Exposes /sys/kernel/debug/sm8250_sleep_stats/stats with three sections:
 *  1. SoC sleep stats (AOSD / CXSD / DDR) from qcom,rpm-stats@c3f0004.
 *  2. APSS RPMh master stats accumulated from the hardware profiling
 *     registers at qcom,rpmh-master-stats@b221200 (qcom,rpmh-master-stats-v1)
 *     on last-CPU CPU_PM_EXIT, PM_POST_SUSPEND, and debugfs reads.
 *  3. Per-subsystem sleep stats from QCOM SMEM.
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cpu_pm.h>
#include <linux/cpumask.h>
#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/percpu.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <clocksource/arm_arch_timer.h>

#define RPMH_STATS_NUM_RECORDS	3
#define ARCH_TIMER_FREQ_HZ	19200000ULL

/* qcom,rpmh-master-stats-v1 APSS RSC hardware profiling register layout */
#define APSS_UNIT_DIST		0x14
#define APSS_REG_VALID		0x0
#define APSS_REG_DATA_LO	0x4
#define APSS_REG_DATA_HI	0x8
#define APSS_UNIT_ADDR(reg, u)	((reg) + (APSS_UNIT_DIST * (u)))

enum apss_profile_unit {
	APSS_POWER_DOWN_START = 0,
	APSS_POWER_UP_END = 1,
	APSS_POWER_DOWN_END = 2,
	APSS_POWER_UP_START = 3,
	APSS_NUM_UNITS = 4,
};

#define APSS_STATS_MIN_SIZE	(APSS_NUM_UNITS * APSS_UNIT_DIST)

struct sleep_stats {
	u32 stat_type;
	u32 count;
	u64 last_entered_at;
	u64 last_exited_at;
	u64 accumulated;
};

struct apss_hw_unit_val {
	u32 valid;
	u64 value;
};

struct subsystem_entry {
	const char *name;
	u32 smem_item;
	u32 pid;
};

static const struct subsystem_entry sm8250_subsystems[] = {
	/* APSS is tracked via 0x0b221200 HW profiling; SMEM item 631 exceeds SM8250's 625-item table. */
	{ "modem",       605, 1 },
	{ "adsp",        606, 2 },
	{ "adsp_island", 613, 2 },
	{ "cdsp",        607, 5 },
	{ "slpi",        608, 3 },
	{ "slpi_island", 613, 3 },
	{ "gpu",         609, 0 },
	{ "display",     610, 0 },
};

static void __iomem *soc_stats_reg;
static phys_addr_t soc_stats_phys;
static u32 soc_stats_num_records = RPMH_STATS_NUM_RECORDS;

static void __iomem *apss_stats_reg;
static phys_addr_t apss_stats_phys;
static struct sleep_stats apss_hw_stats;
static DEFINE_RAW_SPINLOCK(apss_stats_lock);
static DEFINE_PER_CPU(bool, cpu_entered_pm);
static atomic_t cpus_in_pm = ATOMIC_INIT(0);
static bool cpu_pm_registered;
static bool pm_notifier_registered;

static struct dentry *dbg_dir;

static u64 ticks_to_ms(u64 ticks)
{
	return div64_u64(ticks * 1000ULL, ARCH_TIMER_FREQ_HZ);
}

static void apss_hw_read_unit(unsigned int unit, struct apss_hw_unit_val *out)
{
	u32 lo, hi;

	out->valid = readl_relaxed(apss_stats_reg +
				   APSS_UNIT_ADDR(APSS_REG_VALID, unit));
	lo = readl_relaxed(apss_stats_reg +
			   APSS_UNIT_ADDR(APSS_REG_DATA_LO, unit));
	hi = readl_relaxed(apss_stats_reg +
			   APSS_UNIT_ADDR(APSS_REG_DATA_HI, unit));
	out->value = ((u64)hi << 32) | lo;
}

static void apss_hw_sample_locked(struct apss_hw_unit_val raw[APSS_NUM_UNITS])
{
	struct apss_hw_unit_val pd_end, pu_start;

	if (raw) {
		unsigned int i;

		for (i = 0; i < APSS_NUM_UNITS; i++)
			apss_hw_read_unit(i, &raw[i]);
		pd_end = raw[APSS_POWER_DOWN_END];
		pu_start = raw[APSS_POWER_UP_START];
	} else {
		apss_hw_read_unit(APSS_POWER_DOWN_END, &pd_end);
		apss_hw_read_unit(APSS_POWER_UP_START, &pu_start);
	}

	if (!(pd_end.valid & BIT(0)) || !(pu_start.valid & BIT(0)))
		return;
	if (pu_start.value <= pd_end.value)
		return;

	if (pd_end.value != apss_hw_stats.last_entered_at ||
	    pu_start.value != apss_hw_stats.last_exited_at) {
		apss_hw_stats.count++;
		apss_hw_stats.last_entered_at = pd_end.value;
		apss_hw_stats.last_exited_at = pu_start.value;
		apss_hw_stats.accumulated += pu_start.value - pd_end.value;
	}
}

static void apss_hw_sample(void)
{
	unsigned long flags;

	if (!apss_stats_reg)
		return;

	raw_spin_lock_irqsave(&apss_stats_lock, flags);
	apss_hw_sample_locked(NULL);
	raw_spin_unlock_irqrestore(&apss_stats_lock, flags);
}

static int apss_cpu_pm_cb(struct notifier_block *nb, unsigned long action,
			  void *unused)
{
	switch (action) {
	case CPU_PM_ENTER:
		if (!__this_cpu_read(cpu_entered_pm)) {
			__this_cpu_write(cpu_entered_pm, true);
			atomic_inc(&cpus_in_pm);
		}
		break;
	case CPU_PM_ENTER_FAILED:
		if (__this_cpu_read(cpu_entered_pm)) {
			__this_cpu_write(cpu_entered_pm, false);
			atomic_dec(&cpus_in_pm);
		}
		break;
	case CPU_PM_EXIT:
		if (__this_cpu_read(cpu_entered_pm)) {
			int prev = atomic_fetch_sub(1, &cpus_in_pm);

			__this_cpu_write(cpu_entered_pm, false);
			if (prev >= num_online_cpus())
				apss_hw_sample();
		}
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block apss_cpu_pm_nb = {
	.notifier_call = apss_cpu_pm_cb,
};

static int apss_pm_cb(struct notifier_block *nb, unsigned long event,
		      void *unused)
{
	if (event == PM_POST_SUSPEND)
		apss_hw_sample();

	return NOTIFY_DONE;
}

static struct notifier_block apss_pm_nb = {
	.notifier_call = apss_pm_cb,
};

static void print_entry(struct seq_file *s, const char *name,
			const struct sleep_stats *st)
{
	u64 acc = st->accumulated;
	bool in_sleep = st->last_entered_at > st->last_exited_at;

	if (in_sleep) {
		u64 now = __arch_counter_get_cntvct();

		if (now > st->last_entered_at)
			acc += now - st->last_entered_at;
	}

	seq_printf(s, "%-12s count=%-8u acc_ms=%-10llu active_sleep=%d last_in=%llu last_out=%llu\n",
		   name, st->count, ticks_to_ms(acc), in_sleep ? 1 : 0,
		   st->last_entered_at, st->last_exited_at);
}

static int sm8250_sleep_stats_show(struct seq_file *s, void *unused)
{
	u32 i;

	seq_printf(s, "=== SOC SLEEP STATS (RPMh @ %pa) ===\n", &soc_stats_phys);
	if (soc_stats_reg) {
		for (i = 0; i < soc_stats_num_records; i++) {
			struct sleep_stats st;
			char tag[5];
			void __iomem *rec = soc_stats_reg +
					    i * sizeof(struct sleep_stats);

			memcpy_fromio(&st, rec, sizeof(st));
			tag[0] = st.stat_type & 0xff;
			tag[1] = (st.stat_type >> 8) & 0xff;
			tag[2] = (st.stat_type >> 16) & 0xff;
			tag[3] = (st.stat_type >> 24) & 0xff;
			tag[4] = '\0';
			if (tag[0] < 0x20 || tag[0] > 0x7e) {
				tag[0] = (st.stat_type >> 24) & 0xff;
				tag[1] = (st.stat_type >> 16) & 0xff;
				tag[2] = (st.stat_type >> 8) & 0xff;
				tag[3] = st.stat_type & 0xff;
			}
			print_entry(s, tag, &st);
		}
	} else {
		seq_puts(s, "(qcom,rpm-stats DT node not mapped)\n");
	}

	seq_printf(s, "\n=== APSS RPMH MASTER STATS (HW @ %pa) ===\n",
		   &apss_stats_phys);
	if (apss_stats_reg) {
		struct sleep_stats apss_snap;
		struct apss_hw_unit_val raw[APSS_NUM_UNITS];
		unsigned long flags;

		raw_spin_lock_irqsave(&apss_stats_lock, flags);
		apss_hw_sample_locked(raw);
		apss_snap = apss_hw_stats;
		raw_spin_unlock_irqrestore(&apss_stats_lock, flags);

		print_entry(s, "apss_hw", &apss_snap);
		seq_printf(s, "  pd_start   valid=0x%-8x val=%llu\n",
			   raw[APSS_POWER_DOWN_START].valid,
			   raw[APSS_POWER_DOWN_START].value);
		seq_printf(s, "  pd_end     valid=0x%-8x val=%llu\n",
			   raw[APSS_POWER_DOWN_END].valid,
			   raw[APSS_POWER_DOWN_END].value);
		seq_printf(s, "  pu_start   valid=0x%-8x val=%llu\n",
			   raw[APSS_POWER_UP_START].valid,
			   raw[APSS_POWER_UP_START].value);
		seq_printf(s, "  pu_end     valid=0x%-8x val=%llu\n",
			   raw[APSS_POWER_UP_END].valid,
			   raw[APSS_POWER_UP_END].value);
	} else {
		seq_puts(s, "(qcom,rpmh-master-stats-v1 DT node not mapped)\n");
	}

	seq_puts(s, "\n=== SUBSYSTEM SLEEP STATS (SMEM) ===\n");
	for (i = 0; i < ARRAY_SIZE(sm8250_subsystems); i++) {
		const struct subsystem_entry *e = &sm8250_subsystems[i];
		struct sleep_stats *st;
		size_t sz = 0;

		st = qcom_smem_get(e->pid, e->smem_item, &sz);
		if (IS_ERR(st) || sz < sizeof(*st))
			continue;
		print_entry(s, e->name, st);
	}

	return 0;
}

DEFINE_SHOW_ATTRIBUTE(sm8250_sleep_stats);

static int __init sm8250_sleep_stats_init(void)
{
	struct device_node *np;
	struct resource res_base, res_off;

	np = of_find_compatible_node(NULL, NULL, "qcom,rpm-stats");
	if (!np)
		np = of_find_compatible_node(NULL, NULL, "qcom,rpmh-sleep-stats");
	if (np) {
		if (!of_address_to_resource(np, 0, &res_base) &&
		    !of_address_to_resource(np, 1, &res_off)) {
			void __iomem *off_io = ioremap(res_off.start,
						       resource_size(&res_off));
			if (off_io) {
				u32 off_val = readl_relaxed(off_io);

				iounmap(off_io);
				soc_stats_phys = res_base.start | off_val;
				soc_stats_reg = ioremap(soc_stats_phys,
							resource_size(&res_base));
			}
			of_property_read_u32(np, "qcom,num-records",
					     &soc_stats_num_records);
			if (soc_stats_num_records == 0 ||
			    soc_stats_num_records > 8)
				soc_stats_num_records = RPMH_STATS_NUM_RECORDS;
		}
		of_node_put(np);
	}

	np = of_find_compatible_node(NULL, NULL, "qcom,rpmh-master-stats-v1");
	if (np) {
		if (!of_address_to_resource(np, 0, &res_base) &&
		    resource_size(&res_base) >= APSS_STATS_MIN_SIZE) {
			apss_stats_phys = res_base.start;
			apss_stats_reg = ioremap(res_base.start,
						 resource_size(&res_base));
		}
		of_node_put(np);
	}

	if (apss_stats_reg) {
		apss_hw_sample();
		if (!cpu_pm_register_notifier(&apss_cpu_pm_nb))
			cpu_pm_registered = true;
		if (!register_pm_notifier(&apss_pm_nb))
			pm_notifier_registered = true;
	}

	dbg_dir = debugfs_create_dir("sm8250_sleep_stats", NULL);
	if (!IS_ERR_OR_NULL(dbg_dir))
		debugfs_create_file("stats", 0444, dbg_dir, NULL,
				    &sm8250_sleep_stats_fops);

	pr_info("sm8250_sleep_stats: initialized (soc=%pa records=%u apss=%pa)\n",
		&soc_stats_phys, soc_stats_num_records, &apss_stats_phys);
	return 0;
}

static void __exit sm8250_sleep_stats_exit(void)
{
	debugfs_remove_recursive(dbg_dir);
	if (pm_notifier_registered) {
		unregister_pm_notifier(&apss_pm_nb);
		pm_notifier_registered = false;
	}
	if (cpu_pm_registered) {
		cpu_pm_unregister_notifier(&apss_cpu_pm_nb);
		cpu_pm_registered = false;
	}
	if (apss_stats_reg) {
		iounmap(apss_stats_reg);
		apss_stats_reg = NULL;
	}
	if (soc_stats_reg) {
		iounmap(soc_stats_reg);
		soc_stats_reg = NULL;
	}
}

module_init(sm8250_sleep_stats_init);
module_exit(sm8250_sleep_stats_exit);
MODULE_DESCRIPTION("SM8250 RPMh SoC, APSS Master & Subsystem Sleep Stats Observer");
MODULE_LICENSE("GPL v2");
