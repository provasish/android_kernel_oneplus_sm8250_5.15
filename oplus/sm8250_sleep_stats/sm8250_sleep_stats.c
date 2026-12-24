// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 (Kona) SoC, APSS Master, Subsystem & DDR RPMh Sleep Stats Observer
 *
 * Exposes:
 *  1. /sys/kernel/debug/sm8250_sleep_stats/stats (diagnostic summary)
 *  2. /sys/power/rpmh_stats/{master_stats,oplus_rpmh_master_stats}
 *  3. /sys/power/soc_sleep/{stats,oplus_rpmh_stats}
 *  4. /sys/power/system_sleep/{stats,oplus_rpmh_stats}
 *  5. /sys/power/ddr/residency
 *
 * Data sources (all DT-bound, zero hardcoded MMIO):
 *  - SoC sleep stats (AOSD / CXSD / DDR) from qcom,rpm-stats@c3f0004
 *  - APSS RPMh master stats from qcom,rpmh-master-stats@b221200
 *  - Subsystem sleep stats (MPSS / ADSP / CDSP / SLPI / GPU / DISPLAY) via SMEM
 *  - DDR LPM & frequency residency stats from qcom,ddr-stats@c3f0000
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cpu_pm.h>
#include <linux/cpumask.h>
#include <linux/ctype.h>
#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/kprobes.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/percpu.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <clocksource/arm_arch_timer.h>

#define RPMH_STATS_NUM_RECORDS	3
#define ARCH_TIMER_FREQ_HZ	19200000ULL

/* qcom,rpmh-master-stats-v1 APSS RSC hardware profiling register layout */
#define APSS_UNIT_DIST		0x14
#define APSS_REG_VALID		0x0
#define APSS_REG_DATA_LO	0x4
#define APSS_REG_DATA_HI	0x8
#define APSS_UNIT_ADDR(reg, u)	((reg) + (APSS_UNIT_DIST * (u)))

/* qcom,ddr-stats AOP MSG_RAM layout (matches 4.19 ddr_stats.c) */
#define DDR_STATS_MAGIC_KEY	0xA1157A75U
#define DDR_STATS_MAX_MODES	0x14U
#define AOP_MSG_RAM_MAX_OFF	0x100000U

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

struct ddr_stats_entry {
	u32 name;
	u32 count;
	u64 duration;
};

struct ddr_stats_header {
	u32 key;
	u32 entry_count;
};

struct subsystem_entry {
	const char *dbg_name;
	const char *hal_name;
	u32 smem_item;
	u32 pid;
};

static const struct subsystem_entry sm8250_subsystems[] = {
	/* APSS is tracked via 0x0b221200 HW profiling; SMEM item 631 exceeds SM8250's 625-item table. */
	{ "modem",       "MPSS",        605, 1 },
	{ "adsp",        "ADSP",        606, 2 },
	{ "adsp_island", "ADSP_ISLAND", 613, 2 },
	{ "cdsp",        "CDSP",        607, 5 },
	{ "slpi",        "SLPI",        608, 3 },
	{ "slpi_island", "SLPI_ISLAND", 613, 3 },
	{ "gpu",         "GPU",         609, 0 },
	{ "display",     "DISPLAY",     610, 0 },
};

static void __iomem *soc_stats_reg;
static phys_addr_t soc_stats_phys;
static u32 soc_stats_num_records = RPMH_STATS_NUM_RECORDS;

static void __iomem *ddr_stats_reg;
static phys_addr_t ddr_stats_phys;

static void __iomem *apss_stats_reg;
static phys_addr_t apss_stats_phys;
static struct sleep_stats apss_hw_stats = {
	.stat_type = 0x1,
};
static DEFINE_RAW_SPINLOCK(apss_stats_lock);
static DEFINE_PER_CPU(bool, cpu_entered_pm);
static atomic_t cpus_in_pm = ATOMIC_INIT(0);
static bool cpu_pm_registered;
static bool pm_notifier_registered;

static struct dentry *dbg_dir;

static struct kobject *rpmh_stats_kobj;
static struct kobject *soc_sleep_kobj;
static struct kobject *system_sleep_kobj;
static struct kobject *ddr_stats_kobj;

static u64 ticks_to_ms(u64 ticks)
{
	return div64_u64(ticks * 1000ULL, ARCH_TIMER_FREQ_HZ);
}

static u64 ticks_to_sec(u64 ticks)
{
	return div64_u64(ticks, ARCH_TIMER_FREQ_HZ);
}

static u64 adjusted_accumulated_ticks(const struct sleep_stats *st)
{
	u64 acc = st->accumulated;

	if (st->last_entered_at > st->last_exited_at) {
		u64 now = __arch_counter_get_cntvct();

		if (now > st->last_entered_at)
			acc += now - st->last_entered_at;
	}

	return acc;
}

static void extract_stat_tag(u32 stat_type, char tag[5], bool lower_trim)
{
	int i;

	tag[0] = stat_type & 0xff;
	tag[1] = (stat_type >> 8) & 0xff;
	tag[2] = (stat_type >> 16) & 0xff;
	tag[3] = (stat_type >> 24) & 0xff;
	tag[4] = '\0';

	if (tag[0] < 0x20 || tag[0] > 0x7e) {
		tag[0] = (stat_type >> 24) & 0xff;
		tag[1] = (stat_type >> 16) & 0xff;
		tag[2] = (stat_type >> 8) & 0xff;
		tag[3] = stat_type & 0xff;
	}

	if (lower_trim) {
		for (i = 0; i < 4; i++) {
			if (tag[i] == '\0')
				break;
			tag[i] = tolower((unsigned char)tag[i]);
		}
		for (i = 3; i >= 0; i--) {
			if (tag[i] == ' ' || tag[i] == '\0')
				tag[i] = '\0';
			else
				break;
		}
	}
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

static void apss_hw_snapshot(struct sleep_stats *snap,
			     struct apss_hw_unit_val raw[APSS_NUM_UNITS])
{
	unsigned long flags;

	raw_spin_lock_irqsave(&apss_stats_lock, flags);
	if (apss_stats_reg)
		apss_hw_sample_locked(raw);
	*snap = apss_hw_stats;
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

/* --- Debugfs observer (/sys/kernel/debug/sm8250_sleep_stats/stats) --- */

static void print_entry(struct seq_file *s, const char *name,
			const struct sleep_stats *st)
{
	u64 acc = adjusted_accumulated_ticks(st);
	bool in_sleep = st->last_entered_at > st->last_exited_at;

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
			extract_stat_tag(st.stat_type, tag, false);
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

		apss_hw_snapshot(&apss_snap, raw);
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
		print_entry(s, e->dbg_name, st);
	}

	return 0;
}

DEFINE_SHOW_ATTRIBUTE(sm8250_sleep_stats);

/* --- ColorOS HAL sysfs interfaces under /sys/power/ --- */

static ssize_t append_master_stats(char *buf, ssize_t len, const char *name,
				   const struct sleep_stats *st)
{
	u64 acc = adjusted_accumulated_ticks(st);
	u64 acc_ms = ticks_to_ms(acc);

	return len + sysfs_emit_at(buf, len,
		"%s\n"
		"\tVersion:0x%x\n"
		"\tSleep Count:0x%x\n"
		"\tSleep Last Entered At:0x%llx\n"
		"\tSleep Last Exited At:0x%llx\n"
		"\tSleep Accumulated Duration:0x%llx\n"
		"\tSleep Accumulated Duration(mS):0x%llx\n"
		"\tSleep Accumulated Duration(mS):%llu\n\n",
		name, st->stat_type, st->count,
		st->last_entered_at, st->last_exited_at,
		acc, acc_ms, acc_ms);
}

static ssize_t master_stats_show(struct kobject *kobj,
				 struct kobj_attribute *attr, char *buf)
{
	struct sleep_stats apss_snap;
	ssize_t len = 0;
	u32 i;

	apss_hw_snapshot(&apss_snap, NULL);
	len = append_master_stats(buf, len, "APSS", &apss_snap);

	for (i = 0; i < ARRAY_SIZE(sm8250_subsystems); i++) {
		const struct subsystem_entry *e = &sm8250_subsystems[i];
		struct sleep_stats *st;
		size_t sz = 0;

		st = qcom_smem_get(e->pid, e->smem_item, &sz);
		if (IS_ERR_OR_NULL(st) || sz < sizeof(*st))
			continue;
		len = append_master_stats(buf, len, e->hal_name, st);
	}

	return len;
}

static ssize_t oplus_rpmh_master_stats_show(struct kobject *kobj,
					    struct kobj_attribute *attr,
					    char *buf)
{
	struct sleep_stats apss_snap;
	ssize_t len = 0;
	u32 i;

	apss_hw_snapshot(&apss_snap, NULL);
	len += sysfs_emit_at(buf, len, "%s:%x:%llx\n", "APSS",
			     apss_snap.count,
			     ticks_to_ms(adjusted_accumulated_ticks(&apss_snap)));

	for (i = 0; i < ARRAY_SIZE(sm8250_subsystems); i++) {
		const struct subsystem_entry *e = &sm8250_subsystems[i];
		struct sleep_stats *st;
		size_t sz = 0;

		st = qcom_smem_get(e->pid, e->smem_item, &sz);
		if (IS_ERR_OR_NULL(st) || sz < sizeof(*st))
			continue;
		len += sysfs_emit_at(buf, len, "%s:%x:%llx\n", e->hal_name,
				     st->count,
				     ticks_to_ms(adjusted_accumulated_ticks(st)));
	}

	return len;
}

/*
 * /sys/power/soc_sleep/stats format expected by ColorOS 17
 * vendor.oplus.hardware.rpmh-V1-service (QcomSubsystemStateParser 8350):
 *   - Line splitter: ':'
 *   - Subsystem tags: lowercase "aosd", "cxsd", "ddr"
 *   - Keys: "Count" (base-10) and "Accumulated Duration(sec)" (base-10, *1000->ms)
 */
static ssize_t soc_sleep_stats_show(struct kobject *kobj,
				    struct kobj_attribute *attr, char *buf)
{
	ssize_t len = 0;
	u32 i;

	if (!soc_stats_reg)
		return 0;

	for (i = 0; i < soc_stats_num_records; i++) {
		struct sleep_stats st;
		char tag[5];
		u64 acc;
		void __iomem *rec = soc_stats_reg +
				    i * sizeof(struct sleep_stats);

		memcpy_fromio(&st, rec, sizeof(st));
		extract_stat_tag(st.stat_type, tag, true);
		acc = adjusted_accumulated_ticks(&st);

		len += sysfs_emit_at(buf, len,
			"%s\n"
			"\tCount:%u\n"
			"\tLast Entered At:%llu\n"
			"\tLast Exited At:%llu\n"
			"\tAccumulated Duration(sec):%llu\n\n",
			tag, st.count, st.last_entered_at, st.last_exited_at,
			ticks_to_sec(acc));
	}

	return len;
}

/* /sys/power/system_sleep/stats (4.19 rpm_stats.c compatibility) */
static ssize_t system_sleep_stats_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	u64 now = __arch_counter_get_cntvct();
	ssize_t len = 0;
	u32 i;

	if (!soc_stats_reg)
		return 0;

	for (i = 0; i < soc_stats_num_records; i++) {
		struct sleep_stats st;
		char tag[5];
		u64 last_mode_ms = 0;
		u64 since_last_sec = 0;
		u64 actual_ms;
		void __iomem *rec = soc_stats_reg +
				    i * sizeof(struct sleep_stats);

		memcpy_fromio(&st, rec, sizeof(st));
		extract_stat_tag(st.stat_type, tag, false);

		if (st.last_exited_at > st.last_entered_at)
			last_mode_ms = ticks_to_ms(st.last_exited_at -
						   st.last_entered_at);
		if (st.last_exited_at && now > st.last_exited_at)
			since_last_sec = ticks_to_sec(now - st.last_exited_at);
		actual_ms = ticks_to_ms(adjusted_accumulated_ticks(&st));

		len += sysfs_emit_at(buf, len,
			"RPM Mode:%s\n"
			"\t count:%u\n"
			"time in last mode(msec):%llu\n"
			"time since last mode(sec):%llu\n"
			"actual last sleep(msec):%llu\n\n",
			tag, st.count, last_mode_ms, since_last_sec, actual_ms);
	}

	return len;
}

/* /sys/power/{soc_sleep,system_sleep}/oplus_rpmh_stats */
static ssize_t oplus_rpmh_stats_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	ssize_t len = 0;
	u32 i, n;

	if (!soc_stats_reg)
		return 0;

	n = min_t(u32, soc_stats_num_records, 2U);
	for (i = 0; i < n; i++) {
		struct sleep_stats st;
		u64 ms;
		void __iomem *rec = soc_stats_reg +
				    i * sizeof(struct sleep_stats);

		memcpy_fromio(&st, rec, sizeof(st));
		ms = ticks_to_ms(adjusted_accumulated_ticks(&st));
		if (i == 0)
			len += sysfs_emit_at(buf, len, "vlow:%x:%llx\n",
					     st.count, ms);
		else
			len += sysfs_emit_at(buf, len, "vmin:%x:%llx\r\n",
					     st.count, ms);
	}

	return len;
}

/* /sys/power/ddr/residency (4.19 ddr_stats.c format for power.stats HAL) */
static ssize_t ddr_residency_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
	struct ddr_stats_entry entries[DDR_STATS_MAX_MODES];
	void __iomem *reg;
	u64 acc_ms = 0;
	u32 key, entry_count, i;
	int lpm_count = 0;
	ssize_t len = 0;

	if (!ddr_stats_reg)
		return 0;

	key = readl_relaxed(ddr_stats_reg + offsetof(struct ddr_stats_header, key));
	if (key != DDR_STATS_MAGIC_KEY) {
		pr_warn_ratelimited("sm8250_sleep_stats: invalid ddr_stats key 0x%x\n",
				    key);
		return 0;
	}

	entry_count = readl_relaxed(ddr_stats_reg +
				    offsetof(struct ddr_stats_header, entry_count));
	if (entry_count > DDR_STATS_MAX_MODES) {
		pr_warn_ratelimited("sm8250_sleep_stats: invalid ddr_stats count %u\n",
				    entry_count);
		return 0;
	}

	reg = ddr_stats_reg + sizeof(struct ddr_stats_header);
	for (i = 0; i < entry_count; i++) {
		entries[i].name = readl_relaxed(reg +
					offsetof(struct ddr_stats_entry, name));
		entries[i].count = readl_relaxed(reg +
					offsetof(struct ddr_stats_entry, count));
		entries[i].duration = readq_relaxed(reg +
					offsetof(struct ddr_stats_entry, duration));
		entries[i].duration = ticks_to_ms(entries[i].duration);
		acc_ms += entries[i].duration;
		reg += sizeof(struct ddr_stats_entry);
	}

	for (i = 0; i < entry_count; i++) {
		u32 kind = (entries[i].name >> 8) & 0xff;
		u32 pct = acc_ms ? (u32)div64_u64(entries[i].duration * 100ULL,
						  acc_ms) : 0;

		if (kind == 0x0) {
			u32 lpm_name = entries[i].name & 0xff;

			lpm_count++;
			len += sysfs_emit_at(buf, len,
				"LPM %d:\tName:0x%x\tcount:%u\tTime(msec):%llu (~%u%%)\n",
				lpm_count, lpm_name, entries[i].count,
				entries[i].duration, pct);
		} else if (kind == 0x1) {
			u32 cp_idx = entries[i].name & 0x1f;
			u32 freq_mhz = entries[i].name >> 16;

			if (!freq_mhz || !entries[i].count)
				continue;
			len += sysfs_emit_at(buf, len,
				"Freq %uMhz:\tCP IDX:%u\tcount:%u\tTime(msec):%llu (~%u%%)\n",
				freq_mhz, cp_idx, entries[i].count,
				entries[i].duration, pct);
		}
	}

	return len;
}

static struct kobj_attribute master_stats_attr = __ATTR_RO(master_stats);
static struct kobj_attribute oplus_rpmh_master_stats_attr =
	__ATTR_RO(oplus_rpmh_master_stats);
static struct kobj_attribute soc_sleep_stats_attr =
	__ATTR(stats, 0444, soc_sleep_stats_show, NULL);
static struct kobj_attribute soc_oplus_rpmh_stats_attr =
	__ATTR(oplus_rpmh_stats, 0444, oplus_rpmh_stats_show, NULL);
static struct kobj_attribute system_sleep_stats_attr =
	__ATTR(stats, 0444, system_sleep_stats_show, NULL);
static struct kobj_attribute sys_oplus_rpmh_stats_attr =
	__ATTR(oplus_rpmh_stats, 0444, oplus_rpmh_stats_show, NULL);
static struct kobj_attribute ddr_residency_attr =
	__ATTR(residency, 0444, ddr_residency_show, NULL);

typedef unsigned long (*kallsyms_lookup_name_t)(const char *name);

/*
 * With CONFIG_CFI_CLANG=y, kprobe.addr points to the raw function address
 * rather than kallsyms_lookup_name.cfi_jt, so isolate the indirect call in
 * a noinline __nocfi helper.
 */
static noinline unsigned long __nocfi
lookup_symbol_nocfi(kallsyms_lookup_name_t fn, const char *name)
{
	return fn(name);
}

static struct kobject *resolve_power_kobj(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	kallsyms_lookup_name_t lookup_fn;
	unsigned long addr;
	struct kobject **pp;
	int ret;

	ret = register_kprobe(&kp);
	if (ret < 0) {
		pr_warn("sm8250_sleep_stats: kprobe kallsyms_lookup_name failed (%d)\n",
			ret);
		return NULL;
	}
	lookup_fn = (kallsyms_lookup_name_t)kp.addr;
	unregister_kprobe(&kp);
	if (!lookup_fn)
		return NULL;

	addr = lookup_symbol_nocfi(lookup_fn, "power_kobj");
	if (!addr) {
		pr_warn("sm8250_sleep_stats: power_kobj symbol not found\n");
		return NULL;
	}

	pp = (struct kobject **)addr;
	return *pp;
}

static void destroy_power_sysfs(void)
{
	if (ddr_stats_kobj) {
		sysfs_remove_file(ddr_stats_kobj, &ddr_residency_attr.attr);
		kobject_put(ddr_stats_kobj);
		ddr_stats_kobj = NULL;
	}
	if (system_sleep_kobj) {
		sysfs_remove_file(system_sleep_kobj, &sys_oplus_rpmh_stats_attr.attr);
		sysfs_remove_file(system_sleep_kobj, &system_sleep_stats_attr.attr);
		kobject_put(system_sleep_kobj);
		system_sleep_kobj = NULL;
	}
	if (soc_sleep_kobj) {
		sysfs_remove_file(soc_sleep_kobj, &soc_oplus_rpmh_stats_attr.attr);
		sysfs_remove_file(soc_sleep_kobj, &soc_sleep_stats_attr.attr);
		kobject_put(soc_sleep_kobj);
		soc_sleep_kobj = NULL;
	}
	if (rpmh_stats_kobj) {
		sysfs_remove_file(rpmh_stats_kobj, &oplus_rpmh_master_stats_attr.attr);
		sysfs_remove_file(rpmh_stats_kobj, &master_stats_attr.attr);
		kobject_put(rpmh_stats_kobj);
		rpmh_stats_kobj = NULL;
	}
}

static void create_power_sysfs(void)
{
	struct kobject *pkobj = resolve_power_kobj();
	int ret;

	if (!pkobj) {
		pr_warn("sm8250_sleep_stats: /sys/power kobj unavailable; HAL sysfs skipped\n");
		return;
	}

	rpmh_stats_kobj = kobject_create_and_add("rpmh_stats", pkobj);
	if (rpmh_stats_kobj) {
		ret = sysfs_create_file(rpmh_stats_kobj, &master_stats_attr.attr);
		if (ret)
			pr_warn("sm8250_sleep_stats: create rpmh_stats/master_stats failed (%d)\n", ret);
		ret = sysfs_create_file(rpmh_stats_kobj, &oplus_rpmh_master_stats_attr.attr);
		if (ret)
			pr_warn("sm8250_sleep_stats: create rpmh_stats/oplus_rpmh_master_stats failed (%d)\n", ret);
	}

	if (soc_stats_reg) {
		soc_sleep_kobj = kobject_create_and_add("soc_sleep", pkobj);
		if (soc_sleep_kobj) {
			ret = sysfs_create_file(soc_sleep_kobj, &soc_sleep_stats_attr.attr);
			if (ret)
				pr_warn("sm8250_sleep_stats: create soc_sleep/stats failed (%d)\n", ret);
			ret = sysfs_create_file(soc_sleep_kobj, &soc_oplus_rpmh_stats_attr.attr);
			if (ret)
				pr_warn("sm8250_sleep_stats: create soc_sleep/oplus_rpmh_stats failed (%d)\n", ret);
		}

		system_sleep_kobj = kobject_create_and_add("system_sleep", pkobj);
		if (system_sleep_kobj) {
			ret = sysfs_create_file(system_sleep_kobj, &system_sleep_stats_attr.attr);
			if (ret)
				pr_warn("sm8250_sleep_stats: create system_sleep/stats failed (%d)\n", ret);
			ret = sysfs_create_file(system_sleep_kobj, &sys_oplus_rpmh_stats_attr.attr);
			if (ret)
				pr_warn("sm8250_sleep_stats: create system_sleep/oplus_rpmh_stats failed (%d)\n", ret);
		}
	}

	if (ddr_stats_reg) {
		ddr_stats_kobj = kobject_create_and_add("ddr", pkobj);
		if (ddr_stats_kobj) {
			ret = sysfs_create_file(ddr_stats_kobj, &ddr_residency_attr.attr);
			if (ret)
				pr_warn("sm8250_sleep_stats: create ddr/residency failed (%d)\n", ret);
		}
	}
}

static int __init sm8250_sleep_stats_init(void)
{
	struct device_node *np;
	struct resource res_base, res_off;
	u32 ddr_key = 0, ddr_cnt = 0;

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
				if (off_val && off_val < AOP_MSG_RAM_MAX_OFF) {
					soc_stats_phys = res_base.start + off_val;
					soc_stats_reg = ioremap(soc_stats_phys,
								resource_size(&res_base));
				}
			}
			of_property_read_u32(np, "qcom,num-records",
					     &soc_stats_num_records);
			if (soc_stats_num_records == 0 ||
			    soc_stats_num_records > 8)
				soc_stats_num_records = RPMH_STATS_NUM_RECORDS;
		}
		of_node_put(np);
	}

	np = of_find_compatible_node(NULL, NULL, "qcom,ddr-stats");
	if (np) {
		if (!of_address_to_resource(np, 0, &res_base) &&
		    !of_address_to_resource(np, 1, &res_off)) {
			void __iomem *off_io = ioremap(res_off.start,
						       resource_size(&res_off));
			if (off_io) {
				u32 off_val = readl_relaxed(off_io);

				iounmap(off_io);
				if (off_val && off_val < AOP_MSG_RAM_MAX_OFF) {
					ddr_stats_phys = res_base.start + off_val;
					ddr_stats_reg = ioremap(ddr_stats_phys,
								resource_size(&res_base));
				}
			}
		}
		of_node_put(np);
	}

	if (ddr_stats_reg) {
		ddr_key = readl_relaxed(ddr_stats_reg +
					offsetof(struct ddr_stats_header, key));
		ddr_cnt = readl_relaxed(ddr_stats_reg +
					offsetof(struct ddr_stats_header, entry_count));
		if (ddr_key != DDR_STATS_MAGIC_KEY ||
		    ddr_cnt > DDR_STATS_MAX_MODES) {
			pr_warn("sm8250_sleep_stats: ddr_stats @ %pa unexpected header key=0x%x cnt=%u; disabling\n",
				&ddr_stats_phys, ddr_key, ddr_cnt);
			iounmap(ddr_stats_reg);
			ddr_stats_reg = NULL;
		}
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

	create_power_sysfs();

	dbg_dir = debugfs_create_dir("sm8250_sleep_stats", NULL);
	if (!IS_ERR_OR_NULL(dbg_dir))
		debugfs_create_file("stats", 0444, dbg_dir, NULL,
				    &sm8250_sleep_stats_fops);

	pr_info("sm8250_sleep_stats: initialized (soc=%pa records=%u apss=%pa ddr=%pa entries=%u sysfs=%s)\n",
		&soc_stats_phys, soc_stats_num_records, &apss_stats_phys,
		&ddr_stats_phys, ddr_stats_reg ? ddr_cnt : 0,
		rpmh_stats_kobj ? "ready" : "unavailable");
	return 0;
}

static void __exit sm8250_sleep_stats_exit(void)
{
	debugfs_remove_recursive(dbg_dir);
	destroy_power_sysfs();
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
	if (ddr_stats_reg) {
		iounmap(ddr_stats_reg);
		ddr_stats_reg = NULL;
	}
	if (soc_stats_reg) {
		iounmap(soc_stats_reg);
		soc_stats_reg = NULL;
	}
}

module_init(sm8250_sleep_stats_init);
module_exit(sm8250_sleep_stats_exit);
MODULE_DESCRIPTION("SM8250 RPMh SoC, APSS Master, Subsystem & DDR Sleep Stats Observer");
MODULE_LICENSE("GPL v2");
