// SPDX-License-Identifier: GPL-2.0-only
#ifndef FX3_PROBE_DIAG_H
#define FX3_PROBE_DIAG_H

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>

/*
 * Keep the latest Kona ADSP probe separately from the printk ring, which
 * can wrap before the first ADB connection. A module has its own buffer.
 */
static char fx3_probe_trace[1536] = "not_probed";
module_param_string(fx3_probe_trace, fx3_probe_trace, sizeof(fx3_probe_trace), 0444);
MODULE_PARM_DESC(fx3_probe_trace, "Latest Kona ADSP probe steps and return codes");

static bool fx3_is_adsp(struct device *dev)
{
	return of_device_is_compatible(dev->of_node, "qcom,kona-adsp-pas");
}

static void fx3_probe_begin(struct device *dev)
{
	if (!fx3_is_adsp(dev))
		return;

	kernel_param_lock(THIS_MODULE);
	strscpy(fx3_probe_trace, "begin", sizeof(fx3_probe_trace));
	kernel_param_unlock(THIS_MODULE);
	dev_info(dev, "FX3E5BC %s begin\n", FX3_PROBE_COMPONENT);
}

static void fx3_probe_detail(struct device *dev, const char *step, int rc)
{
	size_t used;

	if (!fx3_is_adsp(dev))
		return;

	kernel_param_lock(THIS_MODULE);
	used = strlen(fx3_probe_trace);
	scnprintf(fx3_probe_trace + used, sizeof(fx3_probe_trace) - used,
		  ";%s=%d", step, rc);
	kernel_param_unlock(THIS_MODULE);
	dev_info(dev, "FX3E5BC %s %s rc=%d\n", FX3_PROBE_COMPONENT, step, rc);
}

static void fx3_probe_step(struct device *dev, const char *step, int rc)
{
	fx3_probe_detail(dev, step, rc);
	if (rc == -EPROBE_DEFER && fx3_is_adsp(dev))
		dev_err_probe(dev, rc, "FX3E5BC %s %s\n", FX3_PROBE_COMPONENT, step);
}

#endif
