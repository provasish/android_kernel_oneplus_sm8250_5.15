// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 step throttling for the vendor thermal zones.
 *
 * The vendor device tree describes each die sensor twice: a "-usr" zone that
 * user space watches and a "-step" zone that owns the cooling maps. The
 * mainline thermal core attaches a sensor to one zone only, so the "-step"
 * zones never get a temperature and nothing is throttled. This module
 *
 *  - feeds every "-step" zone from the zone that owns its sensor, and
 *    gpuss-max-step from the hottest GPU zone,
 *  - provides the "qcom,cpu-isolate" cooling devices on top of WALT's pause,
 *  - binds the GPU limits given as an offset from the highest state, which
 *    the mainline core rejects,
 *  - lowers the CPU and GPU maximum frequencies in stages when the board
 *    itself, and with it the phone's surface, stays warm.
 *
 * The sensor interrupts only follow the thresholds of the "-usr" zones, so the
 * "-step" zones are polled, faster as the die gets hotter.
 *
 * The module cannot be unloaded: the thermal zones keep pointers into it.
 */

#define pr_fmt(fmt) "sm8250-thermal: " fmt

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>
#include <linux/sched/walt.h>

#include "thermal_core.h"

#define MAX_STEP_ZONES		32
#define MAX_SOURCES		2

/* from the vendor's dt-bindings/thermal/thermal.h */
#define DT_NO_LIMIT		0xffffffffU
#define DT_MAX_LIMIT		0xfffffffeU

#define POLL_COOL_MS		1000
#define POLL_WARM_MS		250
#define POLL_HOT_MS		100
#define TEMP_WARM		60000
#define TEMP_HOT		85000

/* below the trip by this much, step down even if the temperature is steady */
#define RELEASE_MARGIN		5000

/* the GPU cooler can show up late: look once a second for two minutes */
#define SETUP_TRIES		120

/*
 * Surface control. The camera thermistor is the board sensor that is least
 * affected by short bursts of load: it takes minutes to follow the SoC.
 */
#define SURFACE_ZONE		"camera-therm-usr"
#define SURFACE_STAGES		4
#define SURFACE_POLL_MS		5000
#define SURFACE_HYST		1500
#define SURFACE_MAX_ERRORS	3

struct step_zone {
	struct device_node *np;
	struct thermal_zone_device *tz;
	struct thermal_zone_device *src[MAX_SOURCES];
	int nsrc;
	bool limits_done;
};

struct cpu_cooler {
	int cpu;
	unsigned long state;
	struct thermal_cooling_device *cdev;
};

static struct step_zone step_zones[MAX_STEP_ZONES];
static int nr_step_zones;
static struct delayed_work poll_work;
static unsigned long next_setup;
static int setup_tries;
static bool setup_done;

/* ---- step zones ---- */

static struct step_zone *to_step_zone(struct thermal_zone_device *tz)
{
	int i;

	for (i = 0; i < nr_step_zones; i++)
		if (step_zones[i].tz == tz)
			return &step_zones[i];

	return NULL;
}

/* Runs under the step zone's lock and takes the source's; never the reverse. */
static int step_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct step_zone *z = to_step_zone(tz);
	int i, t, max = INT_MIN;

	if (!z)
		return -EAGAIN;

	for (i = 0; i < z->nsrc; i++)
		if (!thermal_zone_get_temp(z->src[i], &t))
			max = max(max, t);

	if (max == INT_MIN)
		return -EAGAIN;

	*temp = max;
	return 0;
}

/*
 * step_wise only acts on a changing temperature. Honour the trip's hysteresis
 * and make sure a cooler is always released once the zone has cooled down.
 */
static int step_get_trend(struct thermal_zone_device *tz, int trip,
			  enum thermal_trend *trend)
{
	int temp = tz->temperature, last = tz->last_temperature;
	int trip_temp, hyst = 0, ret;

	ret = tz->ops->get_trip_temp(tz, trip, &trip_temp);
	if (ret)
		return ret;
	if (tz->ops->get_trip_hyst)
		tz->ops->get_trip_hyst(tz, trip, &hyst);

	*trend = THERMAL_TREND_STABLE;
	if (temp >= trip_temp) {
		if (hyst || temp > last)
			*trend = THERMAL_TREND_RAISING;
		else if (temp < last)
			*trend = THERMAL_TREND_DROPPING;
	} else if (hyst) {
		if (temp <= trip_temp - hyst)
			*trend = THERMAL_TREND_DROPPING;
	} else if (temp < last || temp <= trip_temp - RELEASE_MARGIN) {
		*trend = THERMAL_TREND_DROPPING;
	}

	return 0;
}

static struct thermal_zone_device *find_source(struct device_node *zones,
					       struct device_node *self,
					       struct of_phandle_args *want)
{
	struct thermal_zone_device *tz;
	struct of_phandle_args args;
	struct device_node *np;
	bool same;

	for_each_available_child_of_node(zones, np) {
		if (np == self)
			continue;
		if (of_parse_phandle_with_args(np, "thermal-sensors",
					       "#thermal-sensor-cells", 0,
					       &args))
			continue;
		same = args.np == want->np &&
		       args.args_count == want->args_count &&
		       (!args.args_count || args.args[0] == want->args[0]);
		of_node_put(args.np);
		if (!same)
			continue;

		tz = thermal_zone_get_zone_by_name(np->name);
		if (IS_ERR(tz) || !tz->ops->get_temp || to_step_zone(tz))
			continue;

		of_node_put(np);
		return tz;
	}

	return NULL;
}

static bool attach_zone(struct device_node *zones, struct step_zone *z)
{
	static const char * const gpu[] = { "gpuss-0-usr", "gpuss-1-usr" };
	struct thermal_zone_device *tz, *src;
	struct of_phandle_args args;
	int i, n = 0;

	if (z->tz)
		return true;

	tz = thermal_zone_get_zone_by_name(z->np->name);
	if (IS_ERR(tz) || tz->ops->get_temp)
		return false;

	if (!strcmp(z->np->name, "gpuss-max-step")) {
		for (i = 0; i < ARRAY_SIZE(gpu); i++) {
			src = thermal_zone_get_zone_by_name(gpu[i]);
			if (!IS_ERR(src) && src->ops->get_temp)
				z->src[n++] = src;
		}
	} else if (!of_parse_phandle_with_args(z->np, "thermal-sensors",
					       "#thermal-sensor-cells", 0,
					       &args)) {
		src = find_source(zones, z->np, &args);
		of_node_put(args.np);
		if (src)
			z->src[n++] = src;
	}
	if (!n)
		return false;

	z->nsrc = n;
	z->tz = tz;

	/* polled from here; the core still does the fast passive polling */
	tz->polling_delay_jiffies = 0;
	tz->ops->get_trend = step_get_trend;
	smp_wmb(); /* everything step_get_temp() needs is in place */
	tz->ops->get_temp = step_get_temp;

	if (thermal_zone_device_enable(tz))
		pr_warn("%s: cannot enable\n", tz->type);

	return true;
}

/* ---- GPU limits relative to the highest state ---- */

static struct thermal_cooling_device *gpu_cooler(void)
{
	struct thermal_cooling_device *cdev = NULL;
	struct thermal_zone_device *tz;
	struct thermal_instance *pos;

	tz = thermal_zone_get_zone_by_name("gpuss-max-step");
	if (IS_ERR(tz))
		return NULL;

	mutex_lock(&tz->lock);
	list_for_each_entry(pos, &tz->thermal_instances, tz_node) {
		cdev = pos->cdev;
		break;
	}
	mutex_unlock(&tz->lock);

	return cdev;
}

static bool is_relative(u32 limit, unsigned long max_state)
{
	return limit != DT_NO_LIMIT && limit <= DT_MAX_LIMIT &&
	       limit >= DT_MAX_LIMIT - max_state;
}

static bool bind_limits(struct step_zone *z, struct thermal_cooling_device *cdev)
{
	struct device_node *maps, *map;
	struct of_phandle_args args;
	unsigned long max_state, lower, upper;
	int ret;

	if (z->limits_done)
		return true;
	if (!z->tz || !cdev || cdev->ops->get_max_state(cdev, &max_state))
		return false;

	z->limits_done = true;
	maps = of_get_child_by_name(z->np, "cooling-maps");
	for_each_child_of_node(maps, map) {
		if (of_parse_phandle_with_args(map, "cooling-device",
					       "#cooling-cells", 0, &args))
			continue;
		of_node_put(args.np);
		if (args.np != cdev->np || args.args_count < 2 ||
		    !is_relative(args.args[0], max_state) ||
		    !is_relative(args.args[1], max_state))
			continue;

		lower = max_state - (DT_MAX_LIMIT - args.args[0]);
		upper = max_state - (DT_MAX_LIMIT - args.args[1]);
		ret = thermal_zone_bind_cooling_device(z->tz, 0, cdev, upper,
						       lower,
						       THERMAL_WEIGHT_DEFAULT);
		if (ret && ret != -EEXIST)
			pr_warn("%s: cannot bind %s: %d\n", z->tz->type,
				cdev->type, ret);
	}
	of_node_put(maps);

	return true;
}

/* ---- surface temperature ---- */

struct surface_cpu {
	int cpu;
	s32 khz[SURFACE_STAGES];
	struct freq_qos_request req;
	bool active;
};

static struct surface_cpu surface_cpus[] = {
	{ .cpu = 0, .khz = { 1804800, 1804800, 1612800, 1420800 } },
	{ .cpu = 4, .khz = { 2054400, 1766400, 1478400, 1171200 } },
	{ .cpu = 7, .khz = { 2361600, 1977600, 1632000, 1305600 } },
};

static const s32 surface_gpu_khz[SURFACE_STAGES] = {
	587000, 525000, 441600, 400000
};

static struct dev_pm_qos_request surface_gpu_req;
static struct device *surface_gpu;
static bool surface_gpu_active;
static struct thermal_zone_device *surface_tz;
static unsigned long next_surface;
static int surface_errors;

static bool surface_enable = true;
module_param(surface_enable, bool, 0644);
MODULE_PARM_DESC(surface_enable, "limit the clocks when the board stays warm");

static int surface_trips[SURFACE_STAGES] = { 42000, 44000, 46000, 48000 };
module_param_array(surface_trips, int, NULL, 0644);
MODULE_PARM_DESC(surface_trips, "stage temperatures in millidegrees, rising");

static int surface_stage;
module_param(surface_stage, int, 0444);
MODULE_PARM_DESC(surface_stage, "current stage, 0 is unlimited");

/* called until everything is found or the setup time is over */
static bool surface_setup(void)
{
	struct thermal_zone_device *tz;
	struct cpufreq_policy *policy;
	struct platform_device *pdev;
	struct device_node *np;
	bool done = true;
	int i;

	for (i = 0; i < ARRAY_SIZE(surface_cpus); i++) {
		struct surface_cpu *c = &surface_cpus[i];

		if (c->active)
			continue;
		policy = cpufreq_cpu_get(c->cpu);
		if (policy) {
			c->active = freq_qos_add_request(&policy->constraints,
							 &c->req, FREQ_QOS_MAX,
							 FREQ_QOS_MAX_DEFAULT_VALUE) >= 0;
			cpufreq_cpu_put(policy);
		}
		done &= c->active;
	}

	if (!surface_gpu_active) {
		np = of_find_compatible_node(NULL, NULL, "qcom,kgsl-3d0");
		pdev = np ? of_find_device_by_node(np) : NULL;
		of_node_put(np);
		/* the request stays, so does the device reference */
		if (pdev) {
			surface_gpu_active =
				dev_pm_qos_add_request(&pdev->dev,
					&surface_gpu_req,
					DEV_PM_QOS_MAX_FREQUENCY,
					PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE) >= 0;
			if (surface_gpu_active)
				surface_gpu = &pdev->dev;
			else
				put_device(&pdev->dev);
		}
		done &= surface_gpu_active;
	}

	if (!surface_tz) {
		tz = thermal_zone_get_zone_by_name(SURFACE_ZONE);
		if (!IS_ERR(tz) && tz->ops->get_temp)
			surface_tz = tz;
		else
			done = false;
	}

	return done;
}

/*
 * KGSL only follows limits that match one of its power levels, so lifting the
 * limit takes the highest real frequency, not the "no limit" value.
 */
static s32 surface_gpu_top(void)
{
	unsigned long freq = ULONG_MAX;
	struct dev_pm_opp *opp;

	opp = dev_pm_opp_find_freq_floor(surface_gpu, &freq);
	if (IS_ERR(opp))
		return surface_gpu_khz[0];
	dev_pm_opp_put(opp);

	return freq / 1000;
}

static void surface_apply(int stage, int temp)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(surface_cpus); i++)
		if (surface_cpus[i].active)
			freq_qos_update_request(&surface_cpus[i].req, stage ?
						surface_cpus[i].khz[stage - 1] :
						FREQ_QOS_MAX_DEFAULT_VALUE);
	if (surface_gpu_active)
		dev_pm_qos_update_request(&surface_gpu_req, stage ?
					  surface_gpu_khz[stage - 1] :
					  surface_gpu_top());

	pr_info("surface stage %d -> %d at %d\n", surface_stage, stage, temp);
	surface_stage = stage;
}

/* one stage at a time, and never stay limited without a valid reading */
static void surface_update(void)
{
	int stage = surface_stage, temp = 0;

	if (!surface_tz)
		return;

	if (!surface_enable) {
		stage = 0;
	} else if (thermal_zone_get_temp(surface_tz, &temp)) {
		if (surface_errors < SURFACE_MAX_ERRORS)
			surface_errors++;
		if (surface_errors == SURFACE_MAX_ERRORS)
			stage = 0;
	} else {
		surface_errors = 0;
		if (stage < SURFACE_STAGES && temp >= surface_trips[stage])
			stage++;
		else if (stage && temp < surface_trips[stage - 1] - SURFACE_HYST)
			stage--;
	}

	if (stage != surface_stage)
		surface_apply(stage, temp);
}

/* ---- polling ---- */

static void setup_zones(void)
{
	struct thermal_cooling_device *gpu = gpu_cooler();
	struct device_node *zones;
	int i, attached = 0, bound = 0;
	bool surface = surface_setup();

	zones = of_find_node_by_name(NULL, "thermal-zones");
	if (!zones)
		return;

	for (i = 0; i < nr_step_zones; i++) {
		attached += attach_zone(zones, &step_zones[i]);
		bound += bind_limits(&step_zones[i], gpu);
	}
	of_node_put(zones);

	setup_done = (bound == nr_step_zones && surface) ||
		     ++setup_tries >= SETUP_TRIES;
	if (setup_done)
		pr_info("%d of %d step zones active, GPU cooler %s, surface control %s\n",
			attached, nr_step_zones, gpu ? "found" : "missing",
			surface ? "ready" : "incomplete");
}

static void poll_fn(struct work_struct *work)
{
	unsigned int delay = POLL_COOL_MS;
	int i, max = INT_MIN;
	bool active = false;

	if (!setup_done && time_after_eq(jiffies, next_setup)) {
		next_setup = jiffies + HZ;
		setup_zones();
	}

	if (time_after_eq(jiffies, next_surface)) {
		next_surface = jiffies + msecs_to_jiffies(SURFACE_POLL_MS);
		surface_update();
	}

	for (i = 0; i < nr_step_zones; i++) {
		struct thermal_zone_device *tz = step_zones[i].tz;

		if (!tz)
			continue;
		thermal_zone_device_update(tz, THERMAL_EVENT_UNSPECIFIED);
		max = max(max, tz->temperature);
		active |= tz->passive > 0;
	}

	if (active || max >= TEMP_HOT)
		delay = POLL_HOT_MS;
	else if (max >= TEMP_WARM)
		delay = POLL_WARM_MS;

	queue_delayed_work(system_freezable_power_efficient_wq, &poll_work,
			   msecs_to_jiffies(delay));
}

/* ---- CPU coolers ---- */

static int cpu_get_max_state(struct thermal_cooling_device *cdev,
			     unsigned long *state)
{
	*state = 1;
	return 0;
}

static int cpu_get_cur_state(struct thermal_cooling_device *cdev,
			     unsigned long *state)
{
	struct cpu_cooler *c = cdev->devdata;

	*state = c->state;
	return 0;
}

/* called with cdev->lock held */
static int cpu_set_cur_state(struct thermal_cooling_device *cdev,
			     unsigned long state)
{
	struct cpu_cooler *c = cdev->devdata;
	struct cpumask mask;
	int ret;

	if (state > 1)
		return -EINVAL;
	if (state == c->state)
		return 0;
	/* the boot CPU has to stay available */
	if (!c->cpu)
		return -EINVAL;

	/* WALT modifies the mask */
	cpumask_copy(&mask, cpumask_of(c->cpu));
	if (state)
		ret = walt_pause_cpus(&mask, PAUSE_THERMAL);
	else
		ret = walt_resume_cpus(&mask, PAUSE_THERMAL);
	if (ret)
		return ret;

	c->state = state;
	pr_info_ratelimited("cpu%d %s\n", c->cpu,
			    state ? "paused, too hot" : "resumed");
	return 0;
}

static const struct thermal_cooling_device_ops cpu_cooler_ops = {
	.get_max_state = cpu_get_max_state,
	.get_cur_state = cpu_get_cur_state,
	.set_cur_state = cpu_set_cur_state,
};

static void register_cpu_coolers(void)
{
	struct device_node *parent, *np, *cpu_np;
	char name[THERMAL_NAME_LENGTH];
	struct cpu_cooler *c;
	int cpu;

	parent = of_find_compatible_node(NULL, NULL, "qcom,cpu-isolate");
	if (!parent) {
		pr_warn("no CPU coolers in the device tree\n");
		return;
	}

	for_each_available_child_of_node(parent, np) {
		cpu_np = of_parse_phandle(np, "qcom,cpu", 0);
		if (!cpu_np)
			continue;
		cpu = of_cpu_node_to_id(cpu_np);
		of_node_put(cpu_np);
		if (cpu < 0)
			continue;

		c = kzalloc(sizeof(*c), GFP_KERNEL);
		if (!c)
			continue;
		c->cpu = cpu;
		snprintf(name, sizeof(name), "cpu-isolate%d", cpu);
		c->cdev = thermal_of_cooling_device_register(np, name, c,
							     &cpu_cooler_ops);
		if (IS_ERR(c->cdev)) {
			pr_warn("%s: %ld\n", name, PTR_ERR(c->cdev));
			kfree(c);
		}
	}
	of_node_put(parent);
}

static int __init sm8250_thermal_init(void)
{
	struct device_node *zones, *np;
	size_t len;

	/* never fail: first-stage init would refuse to boot */
	if (!of_machine_is_compatible("qcom,kona"))
		return 0;

	zones = of_find_node_by_name(NULL, "thermal-zones");
	if (!zones)
		return 0;

	for_each_available_child_of_node(zones, np) {
		len = strlen(np->name);
		if (len < 5 || strcmp(np->name + len - 5, "-step"))
			continue;
		/* apc-*-max-step cool nothing */
		if (!strncmp(np->name, "apc-", 4))
			continue;
		if (of_property_read_bool(np, "disable-thermal-zone") ||
		    of_property_read_bool(np, "tracks-low"))
			continue;
		if (nr_step_zones == MAX_STEP_ZONES) {
			of_node_put(np);
			break;
		}
		step_zones[nr_step_zones++].np = of_node_get(np);
	}
	of_node_put(zones);

	register_cpu_coolers();

	next_setup = jiffies;
	next_surface = jiffies;
	INIT_DELAYED_WORK(&poll_work, poll_fn);
	queue_delayed_work(system_freezable_power_efficient_wq, &poll_work, 0);

	return 0;
}
module_init(sm8250_thermal_init);

MODULE_DESCRIPTION("SM8250 step throttling for the vendor thermal zones");
MODULE_LICENSE("GPL v2");
