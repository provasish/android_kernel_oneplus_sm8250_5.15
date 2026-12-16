// SPDX-License-Identifier: GPL-2.0-only
/*
 * fx3_esoc_subsys_shim - minimal 4.19 subsystem-restart (SSR) userspace ABI
 * for the external SDX55M of the OPPO Find X3 (PEDM00), backed by the
 * Linux 5.15 ESOC remoteproc ("esoc0", registered by qcom_esoc.ko).
 *
 * Stock vendor userspace (libmdmdetect.so, pm-service, mdm_helper) expects:
 *   /sys/bus/msm_subsys/devices/subsysN/name  -> "esoc0"
 *   /dev/subsys_esoc0                         open() = vote, release() = unvote
 * The subsysN device is parented to the soc:qcom,mdm0 platform device so the
 * existing genfscon label (.../soc:qcom,mdm0/subsys[0-9]+/name ->
 * vendor_sysfs_ssr) applies unchanged.
 *
 * open()    -> rproc_boot(esoc0)      (refcounted by remoteproc core)
 * release() -> rproc_shutdown(esoc0)
 *
 * The module never escalates to an AP restart: restart_level "SYSTEM" is
 * accepted and reported but has no effect.
 */
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/slab.h>
#include <linux/string.h>

#define SHIM_SUBSYS_NAME	"esoc0"

static char *mdm_compatible = "qcom,ext-sdx55m";
module_param(mdm_compatible, charp, 0444);
MODULE_PARM_DESC(mdm_compatible, "compatible of the ESOC (mdm) DT node");

static bool allow_boot = true;
module_param(allow_boot, bool, 0644);
MODULE_PARM_DESC(allow_boot, "Let open(/dev/subsys_esoc0) power up the modem (kill switch)");

struct fx3_subsys {
	struct device dev;		/* subsys0 on the msm_subsys bus */
	struct platform_device *pdev;	/* soc:qcom,mdm0 */
	phandle mdm_phandle;
	dev_t devt;
	struct cdev cdev;
	struct class *class;
	struct device *chardev;
	bool restart_level_system;
	bool system_debug;
};

static struct fx3_subsys *fx3_ss;

#define to_fx3_subsys(d) container_of(d, struct fx3_subsys, dev)

static struct rproc *fx3_ss_get_rproc(struct fx3_subsys *ss)
{
	return rproc_get_by_phandle(ss->mdm_phandle);
}

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", SHIM_SUBSYS_NAME);
}
static DEVICE_ATTR_RO(name);

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rproc *rproc = fx3_ss_get_rproc(to_fx3_subsys(dev));
	const char *state = "OFFLINE";

	if (rproc) {
		if (rproc->state == RPROC_RUNNING)
			state = "ONLINE";
		rproc_put(rproc);
	}
	return sysfs_emit(buf, "%s\n", state);
}
static DEVICE_ATTR_RO(state);

static ssize_t crash_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rproc *rproc = fx3_ss_get_rproc(to_fx3_subsys(dev));
	unsigned int cnt = 0;

	if (rproc) {
		cnt = rproc->crash_cnt;
		rproc_put(rproc);
	}
	return sysfs_emit(buf, "%u\n", cnt);
}
static DEVICE_ATTR_RO(crash_count);

static ssize_t restart_level_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n",
			  to_fx3_subsys(dev)->restart_level_system ? "SYSTEM" : "RELATED");
}

static ssize_t restart_level_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct fx3_subsys *ss = to_fx3_subsys(dev);

	if (sysfs_streq(buf, "SYSTEM") || sysfs_streq(buf, "system")) {
		ss->restart_level_system = true;
		dev_info(dev, "restart_level SYSTEM recorded; AP restart is never triggered\n");
	} else if (sysfs_streq(buf, "RELATED") || sysfs_streq(buf, "related")) {
		ss->restart_level_system = false;
	} else {
		return -EPERM;
	}
	return count;
}
static DEVICE_ATTR_RW(restart_level);

static ssize_t firmware_name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", SHIM_SUBSYS_NAME);
}

static ssize_t firmware_name_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	/* ESOC images are loaded by mdm_helper over MHI; nothing to switch */
	return count;
}
static DEVICE_ATTR_RW(firmware_name);

static ssize_t system_debug_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", to_fx3_subsys(dev)->system_debug ? "set" : "reset");
}

static ssize_t system_debug_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct fx3_subsys *ss = to_fx3_subsys(dev);

	if (sysfs_streq(buf, "set"))
		ss->system_debug = true;
	else if (sysfs_streq(buf, "reset"))
		ss->system_debug = false;
	else
		return -EPERM;
	return count;
}
static DEVICE_ATTR_RW(system_debug);

static struct attribute *fx3_subsys_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_state.attr,
	&dev_attr_crash_count.attr,
	&dev_attr_restart_level.attr,
	&dev_attr_firmware_name.attr,
	&dev_attr_system_debug.attr,
	NULL,
};
ATTRIBUTE_GROUPS(fx3_subsys);

static struct bus_type fx3_msm_subsys_bus = {
	.name		= "msm_subsys",
	.dev_groups	= fx3_subsys_groups,
};

static int fx3_ss_open(struct inode *inode, struct file *file)
{
	struct fx3_subsys *ss = container_of(inode->i_cdev, struct fx3_subsys, cdev);
	struct rproc *rproc;
	int ret;

	if (!READ_ONCE(allow_boot)) {
		dev_info(&ss->dev, "%s: open by %s refused (allow_boot=0)\n",
			 SHIM_SUBSYS_NAME, current->comm);
		return -EAGAIN;
	}

	/* takes a device ref and pins qcom_esoc.ko while the vote is held */
	rproc = fx3_ss_get_rproc(ss);
	if (!rproc) {
		dev_err(&ss->dev, "%s: remoteproc not registered (qcom_esoc loaded?)\n",
			SHIM_SUBSYS_NAME);
		return -ENODEV;
	}

	dev_info(&ss->dev, "%s: power-up vote from %s\n", SHIM_SUBSYS_NAME, current->comm);
	ret = rproc_boot(rproc);
	if (ret) {
		dev_err(&ss->dev, "%s: rproc_boot failed: %d\n", SHIM_SUBSYS_NAME, ret);
		rproc_put(rproc);
		return ret;
	}
	file->private_data = rproc;
	return 0;
}

static int fx3_ss_release(struct inode *inode, struct file *file)
{
	struct fx3_subsys *ss = container_of(inode->i_cdev, struct fx3_subsys, cdev);
	struct rproc *rproc = file->private_data;

	dev_info(&ss->dev, "%s: power-up vote dropped by %s\n", SHIM_SUBSYS_NAME, current->comm);
	rproc_shutdown(rproc);
	rproc_put(rproc);
	return 0;
}

static const struct file_operations fx3_ss_fops = {
	.owner		= THIS_MODULE,
	.open		= fx3_ss_open,
	.release	= fx3_ss_release,
	.llseek		= noop_llseek,
};

static void fx3_ss_dev_release(struct device *dev)
{
	kfree(to_fx3_subsys(dev));
}

static int __init fx3_ss_init(void)
{
	struct device_node *np;
	struct fx3_subsys *ss;
	int ret;

	np = of_find_compatible_node(NULL, NULL, mdm_compatible);
	if (!np) {
		pr_err("fx3_esoc_subsys_shim: no %s node\n", mdm_compatible);
		return -ENODEV;
	}

	ss = kzalloc(sizeof(*ss), GFP_KERNEL);
	if (!ss) {
		of_node_put(np);
		return -ENOMEM;
	}
	ss->mdm_phandle = np->phandle;
	ss->pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!ss->pdev || !ss->mdm_phandle) {
		pr_err("fx3_esoc_subsys_shim: %s platform device/phandle missing\n",
		       mdm_compatible);
		ret = -ENODEV;
		goto err_free;
	}

	ret = bus_register(&fx3_msm_subsys_bus);
	if (ret)
		goto err_free;

	ss->class = class_create(THIS_MODULE, "subsys");
	if (IS_ERR(ss->class)) {
		ret = PTR_ERR(ss->class);
		goto err_bus;
	}

	ret = alloc_chrdev_region(&ss->devt, 0, 1, "subsys");
	if (ret)
		goto err_class;

	device_initialize(&ss->dev);
	ss->dev.bus = &fx3_msm_subsys_bus;
	ss->dev.parent = &ss->pdev->dev;
	ss->dev.release = fx3_ss_dev_release;
	ret = dev_set_name(&ss->dev, "subsys%d", 0);
	if (ret)
		goto err_put_dev;
	ret = device_add(&ss->dev);
	if (ret)
		goto err_put_dev;

	cdev_init(&ss->cdev, &fx3_ss_fops);
	ss->cdev.owner = THIS_MODULE;
	ret = cdev_add(&ss->cdev, ss->devt, 1);
	if (ret)
		goto err_del_dev;

	ss->chardev = device_create(ss->class, &ss->pdev->dev, ss->devt, NULL,
				    "subsys_%s", SHIM_SUBSYS_NAME);
	if (IS_ERR(ss->chardev)) {
		ret = PTR_ERR(ss->chardev);
		goto err_cdev;
	}

	fx3_ss = ss;
	dev_info(&ss->dev, "SSR shim ready: name=%s /dev/subsys_%s (parent %s)\n",
		 SHIM_SUBSYS_NAME, SHIM_SUBSYS_NAME, dev_name(&ss->pdev->dev));
	return 0;

err_cdev:
	cdev_del(&ss->cdev);
err_del_dev:
	device_del(&ss->dev);
err_put_dev:
	unregister_chrdev_region(ss->devt, 1);
	class_destroy(ss->class);
	bus_unregister(&fx3_msm_subsys_bus);
	platform_device_put(ss->pdev);
	put_device(&ss->dev);	/* frees ss */
	return ret;
err_class:
	class_destroy(ss->class);
err_bus:
	bus_unregister(&fx3_msm_subsys_bus);
err_free:
	if (ss->pdev)
		platform_device_put(ss->pdev);
	kfree(ss);
	return ret;
}

static void __exit fx3_ss_exit(void)
{
	struct fx3_subsys *ss = fx3_ss;
	struct platform_device *pdev = ss->pdev;

	device_destroy(ss->class, ss->devt);
	cdev_del(&ss->cdev);
	unregister_chrdev_region(ss->devt, 1);
	class_destroy(ss->class);
	device_unregister(&ss->dev);	/* frees ss */
	bus_unregister(&fx3_msm_subsys_bus);
	platform_device_put(pdev);
}

module_init(fx3_ss_init);
module_exit(fx3_ss_exit);
MODULE_DESCRIPTION("FX3 4.19 SSR char-dev/sysfs ABI shim for the SDX55M ESOC remoteproc");
MODULE_LICENSE("GPL v2");
