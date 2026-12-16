// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/device.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/sched.h>
#include <linux/sysfs.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>
#include <trace/hooks/creds.h>

#define RPROC_BOOT_MAX_RETRIES 90
#define RPROC_BOOT_RETRY_MS 1000

struct dsp_boot_ctx {
	const char *name;
	const char *compat;
	struct delayed_work work;
	struct rproc *rproc;
	bool booted;
	unsigned int retries;
};

static struct dsp_boot_ctx cdsp_ctx = {
	.name = "CDSP",
	.compat = "qcom,kona-cdsp-pas",
};

static struct dsp_boot_ctx adsp_ctx = {
	.name = "ADSP",
	.compat = "qcom,kona-adsp-pas",
};

static struct dsp_boot_ctx slpi_ctx = {
	.name = "SLPI",
	.compat = "qcom,kona-slpi-pas",
};

static struct kobject *boot_cdsp_kobj;
static DEFINE_MUTEX(dsp_boot_lock);
static struct task_struct *dsp_boot_task;

/*
 * _request_firmware() internally calls prepare_kernel_cred(NULL) followed by
 * override_creds(kern_cred) before opening firmware files, which overwrites
 * any outer fsuid override back to 0:0. On OnePlus 8T, stock fstab mounts
 * /vendor/firmware_mnt as vfat uid=1000,gid=1000,dmask=227,fmask=337
 * (0550/0440), so uid=0 fails DAC and hits SELinux Enforcing denial on
 * CAP_DAC_READ_SEARCH/CAP_DAC_OVERRIDE.
 *
 * Intercept the freshly allocated private kern_cred via GKI vendor hook
 * android_rvh_override_creds only while this module is inside rproc_boot(),
 * setting fsuid/fsgid=1000 while keeping u:r:kernel:s0 intact.
 */
static void sm8250_rvh_override_creds(void *data, const struct task_struct *task,
				   const struct cred *new)
{
	struct cred *mut;

	if (task != READ_ONCE(dsp_boot_task) || !new || new == task->real_cred)
		return;

	if (!uid_eq(new->fsuid, GLOBAL_ROOT_UID) ||
	    !gid_eq(new->fsgid, GLOBAL_ROOT_GID))
		return;

	mut = (struct cred *)new;
	mut->fsuid = KUIDT_INIT(1000);
	mut->fsgid = KGIDT_INIT(1000);
}

/*
 * Stock OnePlus 8T 4.19 DTBO sets oplus,mbhc-use-usbc-detect = <1> on
 * qcom,kona-asoc-snd without declaring a 5.15 "usb_typec_mode" IIO channel.
 * In 5.15 mbhc_dlkm, wcd_mbhc_init() treats a missing "usb_typec_mode" IIO
 * channel as fatal (-ENOENT), aborting snd_soc_register_card() and leaving
 * /dev/snd without controlC0 (which stalls SoundTriggerMiddlewareService).
 *
 * Strip oplus,mbhc-use-usbc-detect before ADSP populates the sound node when
 * no io-channel-names property is present (matching Find X3's working DT).
 */
static void sanitize_sound_mbhc_dt(void)
{
	struct device_node *snd_np;
	struct property *prop;
	int rc;

	snd_np = of_find_compatible_node(NULL, NULL, "qcom,kona-asoc-snd");
	if (!snd_np)
		return;

	if (!of_find_property(snd_np, "io-channel-names", NULL)) {
		prop = of_find_property(snd_np, "oplus,mbhc-use-usbc-detect",
					NULL);
		if (prop) {
			rc = of_remove_property(snd_np, prop);
			pr_info("sm8250_cdsp_boot: removed oplus,mbhc-use-usbc-detect (no io-channel-names) rc=%d\n",
				rc);
		}
	}
	of_node_put(snd_np);
}

static int match_rproc_child(struct device *dev, void *data)
{
	return dev->class && dev->class->name &&
	       !strcmp(dev->class->name, "remoteproc");
}

static struct rproc *find_rproc_by_compat(const char *compat)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct device *child;
	struct rproc *rproc;

	np = of_find_compatible_node(NULL, NULL, compat);
	if (!np)
		return NULL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return NULL;
	child = device_find_child(&pdev->dev, NULL, match_rproc_child);
	put_device(&pdev->dev);
	if (!child)
		return NULL;
	rproc = container_of(child, struct rproc, dev);
	if (rproc->dev.parent && rproc->dev.parent->driver &&
	    !try_module_get(rproc->dev.parent->driver->owner)) {
		put_device(child);
		return NULL;
	}
	return rproc;
}

static int rproc_boot_as_system(struct rproc *rproc)
{
	int rc;

	mutex_lock(&dsp_boot_lock);
	WRITE_ONCE(dsp_boot_task, current);
	rc = rproc_boot(rproc);
	WRITE_ONCE(dsp_boot_task, NULL);
	mutex_unlock(&dsp_boot_lock);
	return rc;
}

static void dsp_boot_work_fn(struct work_struct *work)
{
	struct dsp_boot_ctx *ctx =
		container_of(work, struct dsp_boot_ctx, work.work);
	int rc;

	if (ctx->booted)
		return;

	if (!ctx->rproc)
		ctx->rproc = find_rproc_by_compat(ctx->compat);

	if (!ctx->rproc) {
		if (ctx->retries < RPROC_BOOT_MAX_RETRIES) {
			ctx->retries++;
			schedule_delayed_work(&ctx->work,
					      msecs_to_jiffies(RPROC_BOOT_RETRY_MS));
		} else {
			pr_err("sm8250_cdsp_boot: %s remoteproc not found after %u retries\n",
			       ctx->name, ctx->retries);
		}
		return;
	}

	rc = rproc_boot_as_system(ctx->rproc);
	if (rc) {
		if (ctx->retries < RPROC_BOOT_MAX_RETRIES) {
			ctx->retries++;
			pr_info("sm8250_cdsp_boot: %s rproc_boot rc=%d retry=%u\n",
				ctx->name, rc, ctx->retries);
			schedule_delayed_work(&ctx->work,
					      msecs_to_jiffies(RPROC_BOOT_RETRY_MS));
		} else {
			pr_err("sm8250_cdsp_boot: %s rproc_boot failed rc=%d\n",
			       ctx->name, rc);
		}
		return;
	}

	ctx->booted = true;
	pr_info("sm8250_cdsp_boot: %s rproc_boot ok retries=%u\n",
		ctx->name, ctx->retries);
}

static ssize_t cdsp_boot_store(struct kobject *kobj,
			       struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	unsigned long val = 0;

	if (kstrtoul(buf, 0, &val) == 0 && val == 1)
		schedule_delayed_work(&cdsp_ctx.work, 0);
	return count;
}

static struct kobj_attribute cdsp_boot_attr =
	__ATTR(boot, 0220, NULL, cdsp_boot_store);

static int __init sm8250_cdsp_boot_init(void)
{
	int rc;

	INIT_DELAYED_WORK(&cdsp_ctx.work, dsp_boot_work_fn);
	INIT_DELAYED_WORK(&adsp_ctx.work, dsp_boot_work_fn);
	INIT_DELAYED_WORK(&slpi_ctx.work, dsp_boot_work_fn);

	sanitize_sound_mbhc_dt();

	rc = register_trace_android_rvh_override_creds(sm8250_rvh_override_creds,
						       NULL);
	if (rc)
		pr_warn("sm8250_cdsp_boot: rvh_override_creds register rc=%d\n", rc);
	else
		pr_info("sm8250_cdsp_boot: rvh_override_creds registered\n");

	boot_cdsp_kobj = kobject_create_and_add("boot_cdsp", kernel_kobj);
	if (boot_cdsp_kobj) {
		if (sysfs_create_file(boot_cdsp_kobj, &cdsp_boot_attr.attr))
			pr_warn("sm8250_cdsp_boot: failed to create /sys/kernel/boot_cdsp/boot\n");
	}

	schedule_delayed_work(&cdsp_ctx.work, msecs_to_jiffies(2000));
	schedule_delayed_work(&adsp_ctx.work, msecs_to_jiffies(3000));
	schedule_delayed_work(&slpi_ctx.work, msecs_to_jiffies(4000));
	pr_info("sm8250_cdsp_boot: initialized native CDSP+ADSP+SLPI loader (rvh_override_creds + mbhc DT sanitize)\n");
	return 0;
}

module_init(sm8250_cdsp_boot_init);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Native kernel-side CDSP+ADSP remoteproc loader + MBHC DT compat for SM8250 5.15");
