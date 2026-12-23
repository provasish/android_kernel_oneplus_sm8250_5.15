// SPDX-License-Identifier: GPL-2.0-only
/*
 * Late loading of driver modules carried in the boot ramdisk.
 *
 * The Wi-Fi, Bluetooth and camera modules can only be initialised once the
 * vendor and persist partitions are mounted, which is long after first stage
 * init has loaded the regular ramdisk modules and thrown the ramdisk away.
 * Read them into memory while the ramdisk is still there and load them from a
 * kernel thread as soon as /data is mounted, which init does last. This way
 * they do not depend on anything stored in /data.
 *
 * /eld/modules.list holds one "file.ko [parameters]" per line, in load order.
 * Without that file nothing happens.
 */
#define pr_fmt(fmt) "el-diablo: " fmt

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/initrd.h>
#include <linux/jiffies.h>
#include <linux/kernel_read_file.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/magic.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/path.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include "module-internal.h"

#define ELD_DIR			"/eld/"
#define ELD_LIST_MAX		SZ_16K
#define ELD_MODULE_MAX		SZ_64M
#define ELD_FAST_POLL		(60 * HZ)
#define ELD_GIVE_UP		(600 * HZ)
#define ELD_DENIED_WAIT		(15 * HZ)

struct eld_module {
	struct list_head node;
	void *buf;
	size_t len;
	char *args;
	char name[];
};

static LIST_HEAD(eld_modules);

static void eld_free(struct eld_module *m)
{
	list_del(&m->node);
	vfree(m->buf);
	kfree(m->args);
	kfree(m);
}

/* 1: mounted, 0: not yet, negative: cannot tell */
static int eld_data_mounted(void)
{
	struct path path;
	unsigned long magic;
	int ret;

	ret = kern_path("/data", LOOKUP_FOLLOW, &path);
	if (ret)
		return ret == -ENOENT ? 0 : ret;
	magic = path.mnt->mnt_sb->s_magic;
	path_put(&path);
	return magic == F2FS_SUPER_MAGIC || magic == EXT4_SUPER_MAGIC;
}

static bool eld_wait_for_data(void)
{
	unsigned long start = jiffies, denied = 0;

	for (;;) {
		int ret = eld_data_mounted();

		if (ret > 0)
			return true;
		if (ret < 0) {
			if (!denied)
				denied = jiffies | 1;
			else if (time_after(jiffies, denied + ELD_DENIED_WAIT)) {
				pr_warn("cannot look up /data (%d), going on\n", ret);
				return true;
			}
		} else {
			denied = 0;
		}
		if (time_after(jiffies, start + ELD_GIVE_UP))
			return false;
		msleep(time_after(jiffies, start + ELD_FAST_POLL) ? 1000 : 50);
	}
}

static int eld_thread(void *unused)
{
	struct eld_module *m, *tmp;
	int ok = 0, present = 0, failed = 0;
	bool ready = eld_wait_for_data();

	if (!ready)
		pr_info("/data never mounted, late modules not loaded\n");

	list_for_each_entry_safe(m, tmp, &eld_modules, node) {
		if (ready) {
			void *buf = m->buf;
			int ret;

			/* the module loader frees the buffer, also on error */
			m->buf = NULL;
			ret = eld_load_module(buf, m->len, m->args);
			if (!ret) {
				ok++;
			} else if (ret == -EEXIST) {
				present++;
			} else {
				failed++;
				pr_err("%s failed: %d\n", m->name, ret);
			}
		}
		eld_free(m);
	}
	if (ready)
		pr_info("late modules: %d loaded, %d already there, %d failed\n",
			ok, present, failed);
	return 0;
}

static void __init eld_read_module(const char *name, const char *args)
{
	struct eld_module *m;
	char *path;
	int len;

	m = kzalloc(struct_size(m, name, strlen(name) + 1), GFP_KERNEL);
	path = kasprintf(GFP_KERNEL, ELD_DIR "%s", name);
	if (!m || !path)
		goto err;
	strcpy(m->name, name);
	m->args = kstrdup(args, GFP_KERNEL);
	if (!m->args)
		goto err;

	len = kernel_read_file_from_path(path, 0, &m->buf, ELD_MODULE_MAX, NULL,
					 READING_MODULE);
	if (len <= 0) {
		pr_err("cannot read %s: %d\n", path, len);
		goto err;
	}
	m->len = len;
	list_add_tail(&m->node, &eld_modules);
	kfree(path);
	return;
err:
	kfree(path);
	if (m)
		kfree(m->args);
	kfree(m);
}

static int __init eld_modules_init(void)
{
	void *buf = NULL;
	char *list, *line, *p;
	struct task_struct *t;
	int len;

	wait_for_initramfs();

	len = kernel_read_file_from_path(ELD_DIR "modules.list", 0, &buf,
					 ELD_LIST_MAX, NULL, READING_UNKNOWN);
	if (len <= 0)
		return 0;
	list = kstrndup(buf, len, GFP_KERNEL);
	vfree(buf);
	if (!list)
		return -ENOMEM;

	p = list;
	while ((line = strsep(&p, "\n"))) {
		char *name;

		line = strim(line);
		if (!*line || *line == '#')
			continue;
		name = strsep(&line, " \t");
		eld_read_module(name, line ? skip_spaces(line) : "");
	}
	kfree(list);

	if (list_empty(&eld_modules))
		return 0;

	t = kthread_run(eld_thread, NULL, "eld_modules");
	if (IS_ERR(t)) {
		struct eld_module *m, *tmp;

		list_for_each_entry_safe(m, tmp, &eld_modules, node)
			eld_free(m);
		return PTR_ERR(t);
	}
	return 0;
}
late_initcall_sync(eld_modules_init);
