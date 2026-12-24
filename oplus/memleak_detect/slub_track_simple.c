// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * Adapted from SM8550 5.15 donor (slub_track_simple.c):
 * - Reuse oplus_mem_proc_root() from oplus_bsp_mm_osvelte to avoid colliding
 *   on /proc/oplus_mem.
 * - Report KMALLOC_CGROUP (type 40) when distinct from KMALLOC_NORMAL so
 *   CONFIG_MEMCG_KMEM slabs are accurately counted without double-counting.
 */
#define pr_fmt(fmt) "kmalloc_debug: " fmt

#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "slab.h"
#include "oplus_mem_proc.h"

int kmalloc_debug = 1;
int vmalloc_debug = 1;
module_param_named(kmalloc_debug, kmalloc_debug, int, 0444);
module_param_named(vmalloc_debug, vmalloc_debug, int, 0444);

extern int __init create_vmalloc_debug(struct proc_dir_entry *parent);
extern void vmalloc_debug_exit(void);

#define KMALLOC_USED_LEN 4096

static struct proc_dir_entry *upentry;
struct proc_dir_entry *memleak_detect_dir;

static __always_inline unsigned int kmalloc_size(unsigned int n)
{
	if (n > 2)
		return 1U << n;

	if (n == 1 && KMALLOC_MIN_SIZE <= 32)
		return 96;

	if (n == 2 && KMALLOC_MIN_SIZE <= 64)
		return 192;

	return 0;
}

static inline int type_to_num(int type)
{
	switch (type) {
	case KMALLOC_NORMAL:
		return 10;
	case KMALLOC_RECLAIM:
		return 20;
#ifdef CONFIG_ZONE_DMA
	case KMALLOC_DMA:
		return 30;
#endif
#ifdef CONFIG_MEMCG_KMEM
	case KMALLOC_CGROUP:
		return 40;
#endif
	default:
		return -1;
	}
}

static unsigned long calculate_kmalloc_slab_size(struct kmem_cache *s)
{
	struct slabinfo sinfo;

	memset(&sinfo, 0, sizeof(sinfo));
	get_slabinfo(s, &sinfo);
	return sinfo.num_objs * s->object_size;
}

static ssize_t kmalloc_used_read(struct file *file,
		char __user *buffer, size_t count, loff_t *off)
{
	char *kbuf;
	int len = 0;
	int i, type;
	ssize_t ret;

	kbuf = vzalloc(KMALLOC_USED_LEN);
	if (!kbuf)
		return -ENOMEM;

	for (i = 0; i <= KMALLOC_SHIFT_HIGH; i++) {
		for (type = KMALLOC_NORMAL; type < NR_KMALLOC_TYPES; type++) {
			struct kmem_cache *s;
			unsigned long slab_size = 0;
			int type_num = type_to_num(type);

			if (type_num < 0)
				continue;

			s = kmalloc_caches[type][i];
			if (!s)
				continue;

#ifdef CONFIG_MEMCG_KMEM
			/* Avoid double-counting when cgroup_memory_nokmem aliases NORMAL. */
			if (type == KMALLOC_CGROUP &&
			    s == kmalloc_caches[KMALLOC_NORMAL][i])
				continue;
#endif

			slab_size = calculate_kmalloc_slab_size(s);
			if (slab_size != 0)
				len += scnprintf(&kbuf[len],
						KMALLOC_USED_LEN - 1 - len, "%d%-19d %lu\n",
						type_num,
						kmalloc_size(i),
						slab_size >> 10);

			if (len >= KMALLOC_USED_LEN - 1)
				break;
		}
		if (len >= KMALLOC_USED_LEN - 1)
			break;
	}

	if ((len > 0) && (kbuf[len - 1] != '\n'))
		kbuf[len++] = '\n';

	ret = simple_read_from_buffer(buffer, count, off, kbuf, len);
	vfree(kbuf);
	return ret;
}

static const struct proc_ops kmalloc_used_ops = {
	.proc_read	= kmalloc_used_read,
	.proc_lseek	= default_llseek,
};

static int __init create_kmalloc_debug(struct proc_dir_entry *parent)
{
	upentry = proc_create("kmalloc_used", 0444, parent, &kmalloc_used_ops);
	if (!upentry) {
		pr_err("create kmalloc_used proc failed.\n");
		return -ENOMEM;
	}
	return 0;
}

static void destroy_kmalloc_debug(void)
{
	proc_remove(upentry);
	upentry = NULL;
}

static int __init memleak_detect_init(void)
{
	struct proc_dir_entry *oplus_mem_dir;
	int ret;

	oplus_mem_dir = oplus_mem_proc_root();
	if (!oplus_mem_dir) {
		pr_err("shared /proc/oplus_mem root unavailable\n");
		return -ENOENT;
	}

	memleak_detect_dir = proc_mkdir("memleak_detect", oplus_mem_dir);
	if (!memleak_detect_dir) {
		pr_err("create memleak_detect proc failed.\n");
		return -ENOMEM;
	}

	if (kmalloc_debug) {
		ret = create_kmalloc_debug(memleak_detect_dir);
		if (ret) {
			pr_err("create_kmalloc_debug failed\n");
			goto fail_out;
		}
	}

	if (vmalloc_debug) {
		ret = create_vmalloc_debug(memleak_detect_dir);
		if (ret) {
			pr_err("create_vmalloc_debug failed\n");
			goto destroy_kmalloc_debug;
		}
	}

	return 0;

destroy_kmalloc_debug:
	if (kmalloc_debug)
		destroy_kmalloc_debug();
fail_out:
	proc_remove(memleak_detect_dir);
	memleak_detect_dir = NULL;
	return ret;
}

static void __exit memleak_detect_exit(void)
{
	if (vmalloc_debug)
		vmalloc_debug_exit();

	if (kmalloc_debug)
		destroy_kmalloc_debug();

	proc_remove(memleak_detect_dir);
	memleak_detect_dir = NULL;
}

module_init(memleak_detect_init);
module_exit(memleak_detect_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kmalloc vmalloc memleak debugging feature");
MODULE_IMPORT_NS(MINIDUMP);
