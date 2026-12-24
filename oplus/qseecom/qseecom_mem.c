// SPDX-License-Identifier: GPL-2.0
/*
 * QSEE reserved-CMA dma-buf heap exporters, derived from the CMA heap
 *
 * Copyright (C) 2012, 2019, 2020 Linaro Ltd.
 * Author: <benjamin.gaignard@linaro.org> for ST-Ericsson.
 *
 * Also utilizing parts of Andrew Davis' SRAM heap:
 * Copyright (C) 2019 Texas Instruments Incorporated - http://www.ti.com/
 *	Andrew F. Davis <afd@ti.com>
 */
#include <linux/atomic.h>
#include <linux/cma.h>
#include <linux/delay.h>
#include <linux/sched/signal.h>
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include "qseecom_mem.h"

#define ION_FLAG_CACHED 1U
#define ION_FLAG_CP_CDSP (1U << 29)
#define ION_FLAG_SECURE (1U << 31)
#define ION_HEAP_TYPE_DMA 4U
#define ION_SPSS_HEAP_ID 14
#define ION_HEAP_TYPE_SECURE_CARVEOUT 20U


struct cma_heap {
	struct dma_heap *heap;
	struct cma *cma;
};

struct cma_heap_buffer {
	struct cma_heap *heap;
	struct list_head attachments;
	struct mutex lock;
	unsigned long len;
	struct page *cma_pages;
	struct page **pages;
	pgoff_t pagecount;
	int vmap_cnt;
	bool cached;
	void *vaddr;
};

struct dma_heap_attachment {
	struct device *dev;
	struct sg_table table;
	struct list_head list;
	bool mapped;
};

static int cma_heap_attach(struct dma_buf *dmabuf,
			   struct dma_buf_attachment *attachment)
{
	struct cma_heap_buffer *buffer = dmabuf->priv;
	struct dma_heap_attachment *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = sg_alloc_table_from_pages(&a->table, buffer->pages,
					buffer->pagecount, 0,
					buffer->pagecount << PAGE_SHIFT,
					GFP_KERNEL);
	if (ret) {
		kfree(a);
		return ret;
	}

	a->dev = attachment->dev;
	INIT_LIST_HEAD(&a->list);
	a->mapped = false;

	attachment->priv = a;

	mutex_lock(&buffer->lock);
	list_add(&a->list, &buffer->attachments);
	mutex_unlock(&buffer->lock);

	return 0;
}

static void cma_heap_detach(struct dma_buf *dmabuf,
			    struct dma_buf_attachment *attachment)
{
	struct cma_heap_buffer *buffer = dmabuf->priv;
	struct dma_heap_attachment *a = attachment->priv;

	mutex_lock(&buffer->lock);
	list_del(&a->list);
	mutex_unlock(&buffer->lock);

	sg_free_table(&a->table);
	kfree(a);
}

static struct sg_table *cma_heap_map_dma_buf(struct dma_buf_attachment *attachment,
					     enum dma_data_direction direction)
{
	struct cma_heap_buffer *buffer = attachment->dmabuf->priv;
	struct dma_heap_attachment *a = attachment->priv;
	struct sg_table *table = &a->table;
	int attrs = attachment->dma_map_attrs;
	int ret;

	if (!buffer->cached)
		attrs |= DMA_ATTR_SKIP_CPU_SYNC;

	ret = dma_map_sgtable(attachment->dev, table, direction, attrs);
	if (ret)
		return ERR_PTR(-ENOMEM);
	a->mapped = true;
	return table;
}

static void cma_heap_unmap_dma_buf(struct dma_buf_attachment *attachment,
				   struct sg_table *table,
				   enum dma_data_direction direction)
{
	struct cma_heap_buffer *buffer = attachment->dmabuf->priv;
	struct dma_heap_attachment *a = attachment->priv;
	int attrs = attachment->dma_map_attrs;

	if (!buffer->cached)
		attrs |= DMA_ATTR_SKIP_CPU_SYNC;

	a->mapped = false;
	dma_unmap_sgtable(attachment->dev, table, direction, attrs);
}

static int cma_heap_dma_buf_begin_cpu_access(struct dma_buf *dmabuf,
					     enum dma_data_direction direction)
{
	struct cma_heap_buffer *buffer = dmabuf->priv;
	struct dma_heap_attachment *a;

	if (!buffer->cached)
		return 0;

	mutex_lock(&buffer->lock);

	if (buffer->vmap_cnt)
		invalidate_kernel_vmap_range(buffer->vaddr, buffer->len);

	list_for_each_entry(a, &buffer->attachments, list) {
		if (!a->mapped)
			continue;
		dma_sync_sgtable_for_cpu(a->dev, &a->table, direction);
	}
	mutex_unlock(&buffer->lock);

	return 0;
}

static int cma_heap_dma_buf_end_cpu_access(struct dma_buf *dmabuf,
					   enum dma_data_direction direction)
{
	struct cma_heap_buffer *buffer = dmabuf->priv;
	struct dma_heap_attachment *a;

	if (!buffer->cached)
		return 0;

	mutex_lock(&buffer->lock);

	if (buffer->vmap_cnt)
		flush_kernel_vmap_range(buffer->vaddr, buffer->len);

	list_for_each_entry(a, &buffer->attachments, list) {
		if (!a->mapped)
			continue;
		dma_sync_sgtable_for_device(a->dev, &a->table, direction);
	}
	mutex_unlock(&buffer->lock);

	return 0;
}

static vm_fault_t cma_heap_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct cma_heap_buffer *buffer = vma->vm_private_data;

	if (vmf->pgoff >= buffer->pagecount)
		return VM_FAULT_SIGBUS;

	vmf->page = buffer->pages[vmf->pgoff];
	get_page(vmf->page);

	return 0;
}

static const struct vm_operations_struct dma_heap_vm_ops = {
	.fault = cma_heap_vm_fault,
};

static int cma_heap_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct cma_heap_buffer *buffer = dmabuf->priv;

	if ((vma->vm_flags & (VM_SHARED | VM_MAYSHARE)) == 0)
		return -EINVAL;

	if (!buffer->cached)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);

	vma->vm_ops = &dma_heap_vm_ops;
	vma->vm_private_data = buffer;

	return 0;
}

static void *cma_heap_do_vmap(struct cma_heap_buffer *buffer)
{
	void *vaddr;

	vaddr = vmap(buffer->pages, buffer->pagecount, VM_MAP,
		    buffer->cached ? PAGE_KERNEL : pgprot_writecombine(PAGE_KERNEL));
	if (!vaddr)
		return ERR_PTR(-ENOMEM);

	return vaddr;
}

static int cma_heap_vmap(struct dma_buf *dmabuf, struct dma_buf_map *map)
{
	struct cma_heap_buffer *buffer = dmabuf->priv;
	void *vaddr;
	int ret = 0;

	mutex_lock(&buffer->lock);
	if (buffer->vmap_cnt) {
		buffer->vmap_cnt++;
		dma_buf_map_set_vaddr(map, buffer->vaddr);
		goto out;
	}

	vaddr = cma_heap_do_vmap(buffer);
	if (IS_ERR(vaddr)) {
		ret = PTR_ERR(vaddr);
		goto out;
	}
	buffer->vaddr = vaddr;
	buffer->vmap_cnt++;
	dma_buf_map_set_vaddr(map, buffer->vaddr);
out:
	mutex_unlock(&buffer->lock);

	return ret;
}

static void cma_heap_vunmap(struct dma_buf *dmabuf, struct dma_buf_map *map)
{
	struct cma_heap_buffer *buffer = dmabuf->priv;

	mutex_lock(&buffer->lock);
	if (!--buffer->vmap_cnt) {
		vunmap(buffer->vaddr);
		buffer->vaddr = NULL;
	}
	mutex_unlock(&buffer->lock);
	dma_buf_map_clear(map);
}

static void cma_heap_dma_buf_release(struct dma_buf *dmabuf)
{
	struct cma_heap_buffer *buffer = dmabuf->priv;
	struct cma_heap *cma_heap = buffer->heap;

	if (buffer->vmap_cnt > 0) {
		WARN(1, "%s: buffer still mapped in the kernel\n", __func__);
		vunmap(buffer->vaddr);
		buffer->vaddr = NULL;
	}

	/* free page list */
	kfree(buffer->pages);
	/* release memory */
	cma_release(cma_heap->cma, buffer->cma_pages, buffer->pagecount);
	kfree(buffer);
}

static const struct dma_buf_ops cma_heap_buf_ops = {
	.attach = cma_heap_attach,
	.detach = cma_heap_detach,
	.map_dma_buf = cma_heap_map_dma_buf,
	.unmap_dma_buf = cma_heap_unmap_dma_buf,
	.begin_cpu_access = cma_heap_dma_buf_begin_cpu_access,
	.end_cpu_access = cma_heap_dma_buf_end_cpu_access,
	.mmap = cma_heap_mmap,
	.vmap = cma_heap_vmap,
	.vunmap = cma_heap_vunmap,
	.release = cma_heap_dma_buf_release,
};

static struct device *qseecom_mem_dev;

static struct dma_buf *cma_heap_allocate(struct cma_heap *cma_heap,
					 unsigned long size,
					 unsigned long fd_flags, bool cached)
{
	struct cma_heap_buffer *buffer;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	pgoff_t pagecount = size >> PAGE_SHIFT;
	unsigned long align = get_order(size);
	struct page *cma_pages;
	struct dma_buf *dmabuf;
	int ret = -ENOMEM;
	int tries;
	pgoff_t pg;

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->len = size;
	buffer->cached = cached;

	if (align > CONFIG_CMA_ALIGNMENT)
		align = CONFIG_CMA_ALIGNMENT;

	/*
	 * Early in boot pages of the region are often pinned for a moment.
	 * Try again for up to a quarter of a second before giving up.
	 */
	for (tries = 0; ; tries++) {
		bool last = tries == 5;

		cma_pages = cma_alloc(cma_heap->cma, pagecount, align, !last);
		if (cma_pages || last)
			break;
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			break;
		}
		msleep(50);
	}
	if (!cma_pages)
		goto free_buffer;

	/* Clear the cma pages */
	if (PageHighMem(cma_pages)) {
		unsigned long nr_clear_pages = pagecount;
		struct page *page = cma_pages;

		while (nr_clear_pages > 0) {
			void *vaddr = kmap_atomic(page);

			memset(vaddr, 0, PAGE_SIZE);
			kunmap_atomic(vaddr);
			/*
			 * Avoid wasting time zeroing memory if the process
			 * has been killed by by SIGKILL
			 */
			if (fatal_signal_pending(current)) {
				ret = -EINTR;
				goto free_cma;
			}
			page++;
			nr_clear_pages--;
		}
	} else {
		memset(page_address(cma_pages), 0, size);
	}

	/*
	 * Zeroing above runs through the cached kernel linear mapping.  For
	 * uncached (write-combine) allocations, clean and invalidate those
	 * lines to PoC before returning the buffer so dirty zero lines cannot
	 * later overwrite userspace write-combine payload writes.
	 */
	if (!cached && qseecom_mem_dev) {
		dma_addr_t dma_addr = dma_map_page_attrs(qseecom_mem_dev,
				cma_pages, 0, size, DMA_BIDIRECTIONAL, 0);

		if (!dma_mapping_error(qseecom_mem_dev, dma_addr))
			dma_unmap_page_attrs(qseecom_mem_dev, dma_addr, size,
					     DMA_BIDIRECTIONAL, 0);
	}

	buffer->pages = kmalloc_array(pagecount, sizeof(*buffer->pages), GFP_KERNEL);
	if (!buffer->pages) {
		ret = -ENOMEM;
		goto free_cma;
	}

	for (pg = 0; pg < pagecount; pg++)
		buffer->pages[pg] = &cma_pages[pg];

	buffer->cma_pages = cma_pages;
	buffer->heap = cma_heap;
	buffer->pagecount = pagecount;

	/* create the dmabuf */
	exp_info.exp_name = dma_heap_get_name(cma_heap->heap);
	exp_info.ops = &cma_heap_buf_ops;
	exp_info.size = buffer->len;
	exp_info.flags = fd_flags;
	exp_info.priv = buffer;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto free_pages;
	}
	return dmabuf;

free_pages:
	kfree(buffer->pages);
free_cma:
	cma_release(cma_heap->cma, cma_pages, pagecount);
free_buffer:
	kfree(buffer);

	return ERR_PTR(ret);
}

static struct dma_buf *qsee_dma_heap_allocate(struct dma_heap *heap,
					      unsigned long len,
					      unsigned long fd_flags,
					      unsigned long heap_flags)
{
	if (heap_flags)
		return ERR_PTR(-EOPNOTSUPP);

	return cma_heap_allocate(dma_heap_get_drvdata(heap), len, fd_flags, true);
}

static const struct dma_heap_ops cma_heap_ops = {
	.allocate = qsee_dma_heap_allocate,
};

static struct cma_heap *qsee_add_cma_heap(struct cma *cma)
{
	struct cma_heap *cma_heap;
	struct dma_heap_export_info exp_info;

	cma_heap = kzalloc(sizeof(*cma_heap), GFP_KERNEL);
	if (!cma_heap)
		return ERR_PTR(-ENOMEM);
	cma_heap->cma = cma;

	exp_info.name = cma_get_name(cma);
	exp_info.ops = &cma_heap_ops;
	exp_info.priv = cma_heap;

	cma_heap->heap = dma_heap_add(&exp_info);
	if (IS_ERR(cma_heap->heap)) {
		int ret = PTR_ERR(cma_heap->heap);

		kfree(cma_heap);
		return ERR_PTR(ret);
	}

	return cma_heap;
}


/* r47 QSEE binding: legacy kona ION heap ids backed by reusable reserved CMA. */

struct qseecom_mem_region {
	u32 ion_id;
	const char *ion_name;
	phys_addr_t base;
	size_t size;
	struct cma_heap *heap;
};

static struct qseecom_mem_region qseecom_regions[QSEECOM_MEM_NR] = {
	[QSEECOM_MEM_TA] = { .ion_id = 19, .ion_name = "qsecom_ta" },
	[QSEECOM_MEM_QSEECOM] = { .ion_id = 27, .ion_name = "qsecom" },
	[QSEECOM_MEM_USER_CONTIG] = { .ion_id = 26, .ion_name = "user_contig" },
};

struct qseecom_cma_lookup {
	struct cma *cma;
	bool found;
};

static int qseecom_cma_match(struct cma *cma, void *data)
{
	struct qseecom_cma_lookup *lookup = data;

	if (cma != lookup->cma)
		return 0;
	lookup->found = true;
	return 1;
}

/*
 * cma_get_base()/cma_get_size() are not exported to modules by this kernel.
 * rmem_cma_setup() names the area after the reserved-memory node, so require
 * rmem->priv to be a registered CMA area carrying that name.
 */
static bool qseecom_rmem_is_cma(struct reserved_mem *rmem)
{
	struct qseecom_cma_lookup lookup = { .cma = rmem->priv };

	cma_for_each_area(qseecom_cma_match, &lookup);
	return lookup.found && rmem->name &&
		!strcmp(cma_get_name(lookup.cma), rmem->name);
}

static int qseecom_mem_probe_region(struct device_node *ion,
				    struct qseecom_mem_region *region)
{
	struct device_node *heap, *mem_node;
	struct reserved_mem *rmem;
	struct cma_heap *cma_heap;
	const char *type;
	u32 id;
	int ret = -ENODEV;

	for_each_available_child_of_node(ion, heap) {
		if (of_property_read_u32(heap, "reg", &id) || id != region->ion_id)
			continue;
		if (of_property_read_string(heap, "qcom,ion-heap-type", &type) ||
		    strcmp(type, "DMA")) {
			ret = -EINVAL;
			goto out_heap;
		}
		mem_node = of_parse_phandle(heap, "memory-region", 0);
		if (!mem_node) {
			ret = -EINVAL;
			goto out_heap;
		}
		rmem = of_reserved_mem_lookup(mem_node);
		if (!of_device_is_compatible(mem_node, "shared-dma-pool") ||
		    !of_property_read_bool(mem_node, "reusable") ||
		    of_property_read_bool(mem_node, "no-map"))
			rmem = NULL;
		of_node_put(mem_node);
		if (!rmem || !rmem->priv || !rmem->size ||
		    !qseecom_rmem_is_cma(rmem)) {
			ret = -EINVAL;
			goto out_heap;
		}
		cma_heap = qsee_add_cma_heap(rmem->priv);
		if (IS_ERR(cma_heap)) {
			ret = PTR_ERR(cma_heap);
			goto out_heap;
		}
		region->base = rmem->base;
		region->size = rmem->size;
		region->heap = cma_heap;
		ret = 0;
out_heap:
		of_node_put(heap);
		break;
	}
	return ret;
}

int qseecom_mem_init(struct device *dev)
{
	struct device_node *ion;
	int i, ret, first_err = 0;
	bool valid;

	qseecom_mem_dev = dev;

	ion = of_find_compatible_node(NULL, NULL, "qcom,msm-ion");
	if (!ion)
		return -ENODEV;

	for (i = 0; i < QSEECOM_MEM_NR; i++) {
		if (qseecom_regions[i].heap)
			continue;
		ret = qseecom_mem_probe_region(ion, &qseecom_regions[i]);
		if (ret && !first_err)
			first_err = ret;
	}
	of_node_put(ion);

	valid = qseecom_regions[QSEECOM_MEM_TA].heap &&
		qseecom_regions[QSEECOM_MEM_QSEECOM].heap &&
		qseecom_regions[QSEECOM_MEM_USER_CONTIG].heap;
	return valid ? 0 : (first_err ?: -ENODEV);
}

bool qseecom_mem_region_valid(enum qseecom_mem_region_id id)
{
	return id < QSEECOM_MEM_NR && qseecom_regions[id].heap;
}

phys_addr_t qseecom_mem_region_base(enum qseecom_mem_region_id id)
{
	return qseecom_mem_region_valid(id) ? qseecom_regions[id].base : 0;
}

size_t qseecom_mem_region_size(enum qseecom_mem_region_id id)
{
	return qseecom_mem_region_valid(id) ? qseecom_regions[id].size : 0;
}

/* Fixed-width fd-returning ION ABI from the kona 4.19 UAPI. */
struct ion_allocation_data {
	__u64 len;
	__u32 heap_id_mask;
	__u32 flags;
	__u32 fd;
	__u32 unused;
};

struct ion_heap_data {
	char name[32];
	__u32 type;
	__u32 heap_id;
	__u32 reserved[3];
};

struct ion_heap_query {
	__u32 cnt;
	__u32 reserved0;
	__u64 heaps;
	__u32 reserved1;
	__u32 reserved2;
};

#define ION_IOC_ALLOC		_IOWR('I', 0, struct ion_allocation_data)
#define ION_IOC_HEAP_QUERY	_IOWR('I', 8, struct ion_heap_query)

#define ION_SYSTEM_HEAP_ID	25
#define ION_HEAP_TYPE_SYSTEM	0U

enum qsee_ion_ext_heap {
	QSEE_ION_HEAP_SYSTEM = 0,
	QSEE_ION_HEAP_SYSTEM_UNCACHED,
	QSEE_ION_HEAP_SECURE_CDSP,
	QSEE_ION_HEAP_NR,
};

static const char * const qsee_ion_ext_heap_names[QSEE_ION_HEAP_NR] = {
	[QSEE_ION_HEAP_SYSTEM] = "qcom,system",
	[QSEE_ION_HEAP_SYSTEM_UNCACHED] = "qcom,system-uncached",
	[QSEE_ION_HEAP_SECURE_CDSP] = "qcom,secure-cdsp",
};

static struct dma_heap *qsee_ion_ext_heaps[QSEE_ION_HEAP_NR];

/*
 * External dma-buf heaps (qcom,system*, qcom,secure-cdsp) are registered by
 * qcom_dma_heaps.ko / qcom_dma_heap_probe.ko after qseecom.ko loads. Cache
 * handles lazily on first successful lookup so hot allocations avoid taking
 * dma-heap's global heap_list_lock, without negative-caching NULL.
 */
static struct dma_heap *qsee_ion_get_heap(enum qsee_ion_ext_heap id)
{
	struct dma_heap *heap, *prev;

	heap = smp_load_acquire(&qsee_ion_ext_heaps[id]);
	if (likely(heap))
		return heap;

	heap = dma_heap_find(qsee_ion_ext_heap_names[id]);
	if (!heap)
		return NULL;

	prev = cmpxchg_release(&qsee_ion_ext_heaps[id], NULL, heap);
	if (unlikely(prev)) {
		dma_heap_put(heap);
		return prev;
	}
	return heap;
}

static void qsee_ion_put_heaps(void)
{
	int i;

	for (i = 0; i < QSEE_ION_HEAP_NR; i++) {
		struct dma_heap *heap = xchg(&qsee_ion_ext_heaps[i], NULL);

		if (heap)
			dma_heap_put(heap);
	}
}

static struct dma_buf *qsee_ion_cdsp_allocate(unsigned long size)
{
	struct dma_heap *heap = qsee_ion_get_heap(QSEE_ION_HEAP_SECURE_CDSP);

	if (!heap)
		return ERR_PTR(-ENODEV);

	return dma_heap_buffer_alloc(heap, size, O_RDWR, 0);
}

static bool qsee_ion_cdsp_heap_present(void)
{
	return qsee_ion_get_heap(QSEE_ION_HEAP_SECURE_CDSP) != NULL;
}

static struct dma_buf *qsee_ion_system_allocate(unsigned long size,
						unsigned int flags)
{
	enum qsee_ion_ext_heap id = (flags & ION_FLAG_CACHED) ?
				    QSEE_ION_HEAP_SYSTEM :
				    QSEE_ION_HEAP_SYSTEM_UNCACHED;
	struct dma_heap *heap = qsee_ion_get_heap(id);

	if (!heap)
		return ERR_PTR(-ENODEV);

	return dma_heap_buffer_alloc(heap, size, O_RDWR, 0);
}

static bool qsee_ion_system_heap_present(void)
{
	return qsee_ion_get_heap(QSEE_ION_HEAP_SYSTEM) ||
	       qsee_ion_get_heap(QSEE_ION_HEAP_SYSTEM_UNCACHED);
}

static long qsee_ion_allocate(void __user *argp)
{
	struct ion_allocation_data data;
	struct dma_buf *buf = ERR_PTR(-ENODEV);
	const char *chosen = NULL;
	unsigned long size;
	bool secure_cdsp;
	int fd, i;

	if (copy_from_user(&data, argp, sizeof(data)))
		return -EFAULT;
	if (!data.len || data.len > ULONG_MAX - (PAGE_SIZE - 1) ||
	    !data.heap_id_mask)
		return -EINVAL;
	/* Find X3 Goodix G3S passes ION_FLAG_SECURE | ION_FLAG_CP_CDSP (0xa0000000),
	 * while OnePlus 8T Goodix G6 passes ION_FLAG_CP_CDSP alone (0x20000000).
	 */
	secure_cdsp = data.heap_id_mask == BIT(ION_SPSS_HEAP_ID) &&
		      (data.flags == (ION_FLAG_SECURE | ION_FLAG_CP_CDSP) ||
		       data.flags == ION_FLAG_CP_CDSP);
	if ((data.flags & ~ION_FLAG_CACHED) && !secure_cdsp) {
		pr_info_ratelimited("qsee_ion_allocate: unsupported flags %#x mask %#x\n",
				    data.flags, data.heap_id_mask);
		return -EOPNOTSUPP;
	}

	/* The fd-returning ABI has no alignment field. */
	size = PAGE_ALIGN(data.len);
	if (secure_cdsp) {
		chosen = "qcom,secure-cdsp";
		buf = qsee_ion_cdsp_allocate(size);
		if (IS_ERR(buf)) {
			pr_info_ratelimited("qsee_ion_allocate: %s size=%lu err=%ld\n",
					    chosen, size, PTR_ERR(buf));
			return PTR_ERR(buf);
		}
		goto got_buf;
	}
	if (data.heap_id_mask & BIT(ION_SYSTEM_HEAP_ID)) {
		chosen = (data.flags & ION_FLAG_CACHED) ?
			 "qcom,system" : "qcom,system-uncached";
		buf = qsee_ion_system_allocate(size,
					       data.flags & ION_FLAG_CACHED);
		if (!IS_ERR(buf))
			goto got_buf;
		pr_info_ratelimited("qsee_ion_allocate: %s size=%lu err=%ld\n",
				    chosen, size, PTR_ERR(buf));
		if (data.heap_id_mask == BIT(ION_SYSTEM_HEAP_ID))
			return PTR_ERR(buf);
	}
	for (i = QSEECOM_MEM_NR - 1; i >= 0; i--) {
		struct qseecom_mem_region *region = &qseecom_regions[i];

		if (!(BIT(region->ion_id) & data.heap_id_mask))
			continue;
		if (size > region->size) {
			buf = ERR_PTR(-ENOMEM);
			continue;
		}
		buf = cma_heap_allocate(region->heap, size, O_RDWR,
					data.flags & ION_FLAG_CACHED);
		if (!IS_ERR(buf) || PTR_ERR(buf) == -EINTR)
			break;
	}
	if (IS_ERR(buf))
		return PTR_ERR(buf);

got_buf:
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buf);
		return fd;
	}
	data.fd = fd;
	data.unused = 0;
	if (copy_to_user(argp, &data, sizeof(data))) {
		put_unused_fd(fd);
		dma_buf_put(buf);
		return -EFAULT;
	}
	fd_install(fd, buf->file);
	return 0;
}

static long qsee_ion_query(void __user *argp)
{
	struct ion_heap_query query;
	struct ion_heap_data __user *out;
	unsigned int count = 0;
	unsigned int total = QSEECOM_MEM_NR;
	bool have_system, have_cdsp;
	int i;

	if (copy_from_user(&query, argp, sizeof(query)))
		return -EFAULT;
	if (query.reserved0 || query.reserved1 || query.reserved2)
		return -EINVAL;

	have_system = qsee_ion_system_heap_present();
	if (have_system)
		total++;
	have_cdsp = qsee_ion_cdsp_heap_present();
	if (have_cdsp)
		total++;

	out = u64_to_user_ptr(query.heaps);
	if (!out) {
		count = total;
	} else {
		if (!query.cnt || query.cnt > INT_MAX)
			return -EINVAL;
		if (have_system && count < query.cnt) {
			struct ion_heap_data heap = {
				.type = ION_HEAP_TYPE_SYSTEM,
				.heap_id = ION_SYSTEM_HEAP_ID,
			};

			strscpy(heap.name, "system", sizeof(heap.name));
			if (copy_to_user(&out[count], &heap, sizeof(heap)))
				return -EFAULT;
			count++;
		}
		if (have_cdsp && count < query.cnt) {
			struct ion_heap_data heap = {
				.type = ION_HEAP_TYPE_SECURE_CARVEOUT,
				.heap_id = ION_SPSS_HEAP_ID,
			};

			strscpy(heap.name, "spss", sizeof(heap.name));
			if (copy_to_user(&out[count], &heap, sizeof(heap)))
				return -EFAULT;
			count++;
		}
		for (i = QSEECOM_MEM_NR - 1; i >= 0 && count < query.cnt; i--) {
			const struct qseecom_mem_region *region = &qseecom_regions[i];
			struct ion_heap_data heap = {
				.type = ION_HEAP_TYPE_DMA,
				.heap_id = region->ion_id,
			};

			strscpy(heap.name, region->ion_name, sizeof(heap.name));
			if (copy_to_user(&out[count], &heap, sizeof(heap)))
				return -EFAULT;
			count++;
		}
	}

	query.cnt = count;
	return copy_to_user(argp, &query, sizeof(query)) ? -EFAULT : 0;
}

static long qsee_ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *argp = (void __user *)arg;

	switch (cmd) {
	case ION_IOC_ALLOC:
		return qsee_ion_allocate(argp);
	case ION_IOC_HEAP_QUERY:
		return qsee_ion_query(argp);
	default:
		/* Includes libion's legacy FREE probe. */
		pr_info_ratelimited("qsee_ion_ioctl: cmd=%#x -> ENOTTY\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations qsee_ion_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = qsee_ion_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
	.llseek = no_llseek,
};

static struct miscdevice qsee_ion_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &qsee_ion_fops,
};

int qseecom_ion_register(void)
{
	return misc_register(&qsee_ion_dev);
}

void qseecom_ion_unregister(void)
{
	misc_deregister(&qsee_ion_dev);
	qsee_ion_put_heaps();
}
