// SPDX-License-Identifier: GPL-2.0-only
/*
 * CPU frequency based bus scaling for Kona (SM8250).
 *
 * The slow paths of the dcvs driver start at their highest frequency and
 * nothing in this tree lowers them again, because the memlat and bwmon
 * governors that did so on 4.19 are not available. Vote the DDR, LLCC and L3
 * frequencies from the CPU frequencies instead, with the frequency
 * maps of the memlat nodes. All other masters place their own interconnect votes.
 *
 * Raising a vote happens right after a CPU frequency change. Lowering one is
 * left to a deferrable timer, so an idle system is not woken up for it.
 */

#define pr_fmt(fmt) "dcvs-cpufreq: " fmt

#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/irq_work.h>
#include <linux/kernel_stat.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/suspend.h>
#include <linux/tick.h>
#include <linux/timer.h>
#include <trace/events/power.h>

#include "dcvs_private.h"

#define VOTER_NAME		"cpufreq-bus"
#define START_DELAY_MS		60000
#define SAMPLE_MS		40
#define IDLE_BUSY_PCT		5
#define NUM_CLUSTERS		3

struct bus_map {
	u32 cpu_khz;
	u32 freq[NUM_DCVS_HW_TYPES];
};

/* { cpu frequency up to which the row holds, { DDR, LLCC, L3, DDRQOS } } */
static const struct bus_map silver_map[] = {
	{  300000, {  200000, 150000,  300000, 0 } },
	{  403200, {  451000, 300000,  403200, 0 } },
	{  518400, {  451000, 300000,  518400, 0 } },
	{  633600, {  451000, 300000,  614400, 0 } },
	{  729600, {  451000, 300000,  729600, 0 } },
	{  825600, {  547000, 466008,  729600, 0 } },
	{  921600, {  547000, 466008,  825600, 0 } },
	{ 1036800, {  547000, 466008,  921600, 0 } },
	{ 1132800, {  547000, 466008, 1036800, 0 } },
	{ 1228800, {  768000, 466008, 1132800, 0 } },
	{ 1401600, {  768000, 466008, 1228800, 0 } },
	{ 1497600, {  768000, 466008, 1305600, 0 } },
	{ U32_MAX, { 1017032, 600000, 1382400, 0 } },
};

static const struct bus_map gold_map[] = {
	{  300000, {  200000,  150000,  300000, 0 } },
	{  691200, {  451000,  300000,  614400, 0 } },
	{  806400, {  547000,  466008,  614400, 0 } },
	{ 1017600, {  768000,  466008,  729600, 0 } },
	{ 1228800, { 1017032,  600000,  921600, 0 } },
	{ 1689600, { 1555000,  806000, 1228800, 0 } },
	{ 1804800, { 1555000,  806000, 1305600, 1 } },
	{ 2227200, { 1804000,  932984, 1382400, 1 } },
	{ 2380800, { 2092048, 1000000, 1382400, 1 } },
	{ U32_MAX, { 2735968, 1000000, 1612800, 1 } },
};

static const struct {
	unsigned int first_cpu;
	unsigned int num_cpus;
	const struct bus_map *map;
	unsigned int len;
} clusters[NUM_CLUSTERS] = {
	{ 0, 4, silver_map, ARRAY_SIZE(silver_map) },
	{ 4, 3, gold_map, ARRAY_SIZE(gold_map) },
	{ 7, 1, gold_map, ARRAY_SIZE(gold_map) },
};

static u32 cluster_khz[NUM_CLUSTERS];
static u64 prev_idle[NR_CPUS];
static u64 prev_wall;
static u32 cur_vote[NUM_DCVS_HW_TYPES];

static struct kthread_worker *worker;
static struct kthread_work raise_work;
static struct kthread_work sample_work;
static struct irq_work raise_irq_work;
static struct timer_list sample_timer;
static struct delayed_work start_work;
static bool active;
static bool suspended;

static bool bus_scaling = true;

static const struct bus_map *lookup(int c, u32 khz)
{
	unsigned int i;

	for (i = 0; i < clusters[c].len - 1; i++)
		if (khz <= clusters[c].map[i].cpu_khz)
			break;
	return &clusters[c].map[i];
}

/* Busiest CPU of a cluster since the last sample, in percent */
static unsigned int cluster_busy(int c, u64 wall_us)
{
	unsigned int cpu, busy = 0;
	u64 idle, delta;

	for (cpu = clusters[c].first_cpu;
	     cpu < clusters[c].first_cpu + clusters[c].num_cpus; cpu++) {
		idle = get_cpu_idle_time_us(cpu, NULL);
		if (idle == (u64)-1)
			return 100;
		delta = min(idle - prev_idle[cpu], wall_us);
		prev_idle[cpu] = idle;
		if (wall_us)
			busy = max(busy, (unsigned int)
				   div64_u64((wall_us - delta) * 100, wall_us));
	}
	return busy;
}

/* Runs on the worker only, so cur_vote needs no lock */
static void apply(const u32 *want, bool lower)
{
	struct dcvs_freq votes[NUM_DCVS_HW_TYPES] = { };
	u32 mask = 0;
	bool above_min = false;
	int i;

	for (i = 0; i < NUM_DCVS_HW_TYPES; i++) {
		if (want[i] > cur_vote[i] || (lower && want[i] < cur_vote[i])) {
			votes[i].ib = want[i];
			votes[i].hw_type = i;
			mask |= BIT(i);
		}
	}

	if (mask) {
		if (qcom_dcvs_update_votes(VOTER_NAME, votes, mask,
					   DCVS_SLOW_PATH) < 0)
			pr_err_ratelimited("bus vote failed\n");
		else
			for (i = 0; i < NUM_DCVS_HW_TYPES; i++)
				if (mask & BIT(i))
					cur_vote[i] = want[i];
	}

	for (i = 0; i < NUM_DCVS_HW_TYPES; i++)
		if (cur_vote[i] > silver_map[0].freq[i])
			above_min = true;

	if (above_min && READ_ONCE(active) && !READ_ONCE(suspended) &&
	    !timer_pending(&sample_timer))
		mod_timer(&sample_timer, jiffies + msecs_to_jiffies(SAMPLE_MS));
}

static void raise_fn(struct kthread_work *work)
{
	u32 want[NUM_DCVS_HW_TYPES] = { };
	const struct bus_map *m;
	int c, i;

	if (!READ_ONCE(active) || READ_ONCE(suspended))
		return;

	for (c = 0; c < NUM_CLUSTERS; c++) {
		m = lookup(c, READ_ONCE(cluster_khz[c]));
		for (i = 0; i < NUM_DCVS_HW_TYPES; i++)
			want[i] = max(want[i], m->freq[i]);
	}
	apply(want, false);
}

static void sample_fn(struct kthread_work *work)
{
	u32 want[NUM_DCVS_HW_TYPES] = { };
	const struct bus_map *m;
	u64 now = ktime_to_us(ktime_get());
	u64 wall = now - prev_wall;
	int c, i;

	prev_wall = now;
	if (!READ_ONCE(active))
		return;

	for (c = 0; c < NUM_CLUSTERS; c++) {
		/* An idle cluster keeps reporting its last frequency */
		if (cluster_busy(c, wall) < IDLE_BUSY_PCT ||
		    READ_ONCE(suspended))
			m = &clusters[c].map[0];
		else
			m = lookup(c, READ_ONCE(cluster_khz[c]));
		for (i = 0; i < NUM_DCVS_HW_TYPES; i++)
			want[i] = max(want[i], m->freq[i]);
	}
	apply(want, true);
}

static void raise_irq_fn(struct irq_work *work)
{
	kthread_queue_work(worker, &raise_work);
}

static void sample_timer_fn(struct timer_list *t)
{
	kthread_queue_work(worker, &sample_work);
}

/* Called with the runqueue lock held on the fast switch path */
static void cpu_frequency_probe(void *unused, unsigned int khz,
				unsigned int cpu)
{
	int c = cpu >= 7 ? 2 : cpu >= 4 ? 1 : 0;
	u32 old = READ_ONCE(cluster_khz[c]);

	if (old == khz)
		return;
	WRITE_ONCE(cluster_khz[c], khz);
	if (khz > old && READ_ONCE(active) && !READ_ONCE(suspended) &&
	    lookup(c, khz) != lookup(c, old))
		irq_work_queue(&raise_irq_work);
}

static int pm_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
		WRITE_ONCE(suspended, true);
		del_timer_sync(&sample_timer);
		kthread_queue_work(worker, &sample_work);
		kthread_flush_work(&sample_work);
		break;
	case PM_POST_SUSPEND:
		WRITE_ONCE(suspended, false);
		kthread_queue_work(worker, &raise_work);
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block pm_nb = { .notifier_call = pm_notify };

static void release_boost(bool release)
{
	int i;

	for (i = 0; i < NUM_DCVS_HW_TYPES; i++)
		qcom_dcvs_set_max_boost(i, !release);
}

static int bus_scaling_set(const char *val, const struct kernel_param *kp)
{
	bool old = bus_scaling;
	int ret = param_set_bool(val, kp);

	if (!ret && old != bus_scaling && READ_ONCE(active))
		release_boost(bus_scaling);
	return ret;
}

static const struct kernel_param_ops bus_scaling_ops = {
	.set = bus_scaling_set,
	.get = param_get_bool,
};
module_param_cb(bus_scaling, &bus_scaling_ops, &bus_scaling, 0644);
MODULE_PARM_DESC(bus_scaling, "Scale DDR, LLCC and L3 with the CPUs (0 = keep them at maximum)");

static void start_fn(struct work_struct *work)
{
	int i, ret;

	for (i = 0; i < NUM_DCVS_HW_TYPES; i++) {
		ret = qcom_dcvs_register_voter(VOTER_NAME, i, DCVS_SLOW_PATH);
		if (ret) {
			pr_err("cannot vote for hw %d: %d, buses stay at maximum\n",
			       i, ret);
			goto unregister;
		}
	}

	worker = kthread_create_worker(0, "dcvs_cpufreq");
	if (IS_ERR(worker)) {
		pr_err("no worker, buses stay at maximum\n");
		goto unregister;
	}
	sched_set_fifo(worker->task);

	for (i = 0; i < NUM_CLUSTERS; i++)
		cmpxchg(&cluster_khz[i], 0,
			cpufreq_quick_get(clusters[i].first_cpu) ?: U32_MAX);

	ret = register_trace_cpu_frequency(cpu_frequency_probe, NULL);
	if (ret) {
		pr_err("no frequency trace: %d, buses stay at maximum\n", ret);
		kthread_destroy_worker(worker);
		i = NUM_DCVS_HW_TYPES;
		goto unregister;
	}
	register_pm_notifier(&pm_nb);

	WRITE_ONCE(active, true);
	kthread_queue_work(worker, &raise_work);
	kthread_flush_work(&raise_work);
	if (bus_scaling)
		release_boost(true);
	pr_info("bus scaling started\n");
	return;

unregister:
	while (--i >= 0)
		qcom_dcvs_unregister_voter(VOTER_NAME, i, DCVS_SLOW_PATH);
}

void dcvs_cpufreq_init(void)
{
	/* The trace probe and the timers cannot outlive this module */
	__module_get(THIS_MODULE);

	kthread_init_work(&raise_work, raise_fn);
	kthread_init_work(&sample_work, sample_fn);
	init_irq_work(&raise_irq_work, raise_irq_fn);
	timer_setup(&sample_timer, sample_timer_fn, TIMER_DEFERRABLE);
	INIT_DELAYED_WORK(&start_work, start_fn);
	/* Boot at full speed, as before */
	schedule_delayed_work(&start_work, msecs_to_jiffies(START_DELAY_MS));
}
