// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * Adapted from SM8550 5.15 donor (vmalloc_track_simple.c):
 * - Use simple_read_from_buffer() to properly honor non-zero read offsets.
 */
#define pr_fmt(fmt) "vmalloc_debug: " fmt

#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#define KBUF_LEN 64

static struct proc_dir_entry *spentry;

static ssize_t vmalloc_used_read(struct file *filp,
		char __user *buff, size_t count, loff_t *off)
{
	char kbuf[KBUF_LEN] = { '\0' };
	int len;

	len = scnprintf(kbuf, KBUF_LEN, "%ld\n", vmalloc_nr_pages() << 2);
	if (len <= 0)
		return 0;

	return simple_read_from_buffer(buff, count, off, kbuf, len);
}

static const struct proc_ops vmalloc_used_fops = {
	.proc_read	= vmalloc_used_read,
	.proc_lseek	= default_llseek,
};

int __init create_vmalloc_debug(struct proc_dir_entry *parent)
{
	spentry = proc_create("vmalloc_used", 0444, parent, &vmalloc_used_fops);
	if (!spentry) {
		pr_err("create vmalloc_used proc failed.\n");
		return -ENOMEM;
	}

	return 0;
}

void vmalloc_debug_exit(void)
{
	proc_remove(spentry);
	spentry = NULL;
}
