// SPDX-License-Identifier: GPL-2.0-only
/*
 * Activate the vendor qcom-dma-heap driver and add the legacy SPSS/CDSP
 * carveout as a DMA heap alongside qcom_dma_heaps.ko.
 */
#include <linux/dma-heap.h>
#include <linux/err.h>
#include <linux/genalloc.h>
#include <linux/highmem.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/resource.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/mem-buf-exporter.h>
#include <linux/qcom_dma_heap.h>
#include <linux/vmalloc.h>
#include <soc/qcom/secure_buffer.h>

#include "qcom_sg_ops.h"

#define QCOM_CDSP_HEAP_NAME "qcom,secure-cdsp"
#define QCOM_CDSP_RESERVED_NODE "cdsp_secure_heap"
#define QCOM_CDSP_BASE ((phys_addr_t)0x94100000)
#define QCOM_CDSP_SIZE ((size_t)0x04600000)
#define QCOM_CDSP_ZERO_BATCH 32

struct qcom_cdsp_heap {
	struct dma_heap *heap;
	struct gen_pool *pool;
	phys_addr_t base;
	size_t size;
	atomic_long_t allocated;
};

static struct platform_device *qcom_dma_heap_pdev;
static struct platform_device *qcom_cdsp_pm_pdev;
static bool qcom_cdsp_pm_driver_registered;
static struct qcom_cdsp_heap *qcom_cdsp_heap;

static void qcom_cdsp_buffer_free(struct qcom_sg_buffer *buffer);

static int qcom_cdsp_validate_legacy_ion_entry(struct device_node *reserved)
{
	struct device_node *ion, *heap_node, *cdsp_node, *mem_node;
	const char *heap_type;
	u32 heap_id, token;
	int ret = -ENOENT;

	ion = of_find_compatible_node(NULL, NULL, "qcom,msm-ion");
	if (!ion)
		return -ENOENT;

	for_each_available_child_of_node(ion, heap_node) {
		if (of_property_read_u32(heap_node, "reg", &heap_id) ||
		    heap_id != 14)
			continue;

		ret = of_property_read_string(heap_node, "qcom,ion-heap-type",
					      &heap_type);
		if (ret || strcmp(heap_type, "SECURE_CARVEOUT")) {
			ret = -EINVAL;
			goto out_put_heap;
		}

		cdsp_node = of_get_child_by_name(heap_node, "cdsp");
		if (!cdsp_node) {
			ret = -EINVAL;
			goto out_put_heap;
		}
		ret = of_property_read_u32(cdsp_node, "token", &token);
		if (ret || token != QCOM_DMA_HEAP_FLAG_CP_CDSP) {
			ret = -EINVAL;
			goto out_put_cdsp;
		}

		mem_node = of_parse_phandle(cdsp_node, "memory-region", 0);
		if (!mem_node || mem_node != reserved)
			ret = -EINVAL;
		else
			ret = 0;
		of_node_put(mem_node);

out_put_cdsp:
		of_node_put(cdsp_node);
out_put_heap:
		of_node_put(heap_node);
		break;
	}

	of_node_put(ion);
	return ret;
}

static int qcom_cdsp_reserved_region(phys_addr_t *base, size_t *size)
{
	struct device_node *node;
	struct reserved_mem *rmem;
	struct resource res;
	const char *compat;
	int ret;

	node = of_find_node_by_name(NULL, QCOM_CDSP_RESERVED_NODE);
	if (!node)
		return -ENOENT;

	if (!node->parent || strcmp(node->parent->name, "reserved-memory") ||
	    !of_property_read_bool(node, "no-map")) {
		ret = -EINVAL;
		goto out_put_node;
	}

	ret = of_property_read_string(node, "compatible", &compat);
	if (ret || strcmp(compat, "removed-dma-pool")) {
		ret = -EINVAL;
		goto out_put_node;
	}

	ret = of_address_to_resource(node, 0, &res);
	if (ret)
		goto out_put_node;

	rmem = of_reserved_mem_lookup(node);
	if (!rmem || res.start != QCOM_CDSP_BASE ||
	    resource_size(&res) != QCOM_CDSP_SIZE ||
	    rmem->base != QCOM_CDSP_BASE || rmem->size != QCOM_CDSP_SIZE) {
		ret = -ERANGE;
		goto out_put_node;
	}

	ret = qcom_cdsp_validate_legacy_ion_entry(node);
	if (ret)
		goto out_put_node;

	*base = res.start;
	*size = resource_size(&res);
	ret = 0;

out_put_node:
	of_node_put(node);
	return ret;
}

/* Match the vendor secure carveout's write-combine zeroing before HYP assign. */
static int qcom_cdsp_zero_region(phys_addr_t base, size_t size)
{
	unsigned long pfn = PFN_DOWN(base);
	unsigned long nr_pages = size >> PAGE_SHIFT;
	struct page *pages[QCOM_CDSP_ZERO_BATCH];
	unsigned long i;
	unsigned int count;
	void *vaddr;

	if (!IS_ALIGNED(base, PAGE_SIZE) || !IS_ALIGNED(size, PAGE_SIZE))
		return -EINVAL;

	while (nr_pages) {
		count = min_t(unsigned long, nr_pages, ARRAY_SIZE(pages));
		for (i = 0; i < count; i++) {
			if (!pfn_valid(pfn + i))
				return -EINVAL;
			pages[i] = pfn_to_page(pfn + i);
		}

		vaddr = vmap(pages, count, VM_MAP,
			     pgprot_writecombine(PAGE_KERNEL));
		if (!vaddr)
			return -ENOMEM;
		memset(vaddr, 0, (size_t)count * PAGE_SIZE);
		vunmap(vaddr);

		pfn += count;
		nr_pages -= count;
	}

	return 0;
}

static struct dma_buf *qcom_cdsp_heap_allocate(struct dma_heap *dma_heap,
					      unsigned long len,
					      unsigned long fd_flags,
					      unsigned long heap_flags)
{
	struct qcom_cdsp_heap *heap = dma_heap_get_drvdata(dma_heap);
	struct qcom_sg_buffer *buffer;
	struct dma_buf_export_info exp_info;
	struct dma_buf *dmabuf;
	int vmid = VMID_CP_CDSP;
	int perms = msm_secure_get_vmid_perms(VMID_CP_CDSP);
	phys_addr_t paddr;
	int ret;

	(void)heap_flags;
	if (!len || len > SIZE_MAX - (PAGE_SIZE - 1))
		return ERR_PTR(-EINVAL);
	len = PAGE_ALIGN(len);
	if (len > heap->size)
		return ERR_PTR(-ENOMEM);

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->heap = dma_heap;
	buffer->len = len;
	buffer->uncached = true;
	buffer->free = qcom_cdsp_buffer_free;

	ret = sg_alloc_table(&buffer->sg_table, 1, GFP_KERNEL);
	if (ret)
		goto err_free_buffer;

	paddr = gen_pool_alloc(heap->pool, len);
	if (!paddr) {
		ret = -ENOMEM;
		goto err_free_table;
	}

	sg_set_page(buffer->sg_table.sgl,
		    pfn_to_page(PFN_DOWN(paddr)), len, 0);
	buffer->vmperm = mem_buf_vmperm_alloc_staticvm(&buffer->sg_table,
						      &vmid, &perms, 1);
	if (IS_ERR_OR_NULL(buffer->vmperm)) {
		ret = buffer->vmperm ? PTR_ERR(buffer->vmperm) : -ENOMEM;
		goto err_free_pool;
	}

	memset(&exp_info, 0, sizeof(exp_info));
	exp_info.exp_name = dma_heap_get_name(dma_heap);
	exp_info.size = len;
	exp_info.flags = fd_flags;
	exp_info.priv = buffer;
	dmabuf = mem_buf_dma_buf_export(&exp_info, &qcom_sg_buf_ops);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto err_free_vmperm;
	}

	atomic_long_add(len, &heap->allocated);
	return dmabuf;

err_free_vmperm:
	mem_buf_vmperm_release(buffer->vmperm);
err_free_pool:
	gen_pool_free(heap->pool, paddr, len);
err_free_table:
	sg_free_table(&buffer->sg_table);
err_free_buffer:
	kfree(buffer);
	return ERR_PTR(ret);
}

static void qcom_cdsp_buffer_free(struct qcom_sg_buffer *buffer)
{
	struct qcom_cdsp_heap *heap = dma_heap_get_drvdata(buffer->heap);
	phys_addr_t paddr = page_to_phys(sg_page(buffer->sg_table.sgl));

	/* The SPSS/CDSP token is not HLOS-accessible; mirror secure carveout free. */
	gen_pool_free(heap->pool, paddr, buffer->len);
	sg_free_table(&buffer->sg_table);
	atomic_long_sub(buffer->len, &heap->allocated);
	kfree(buffer);
}

static const struct dma_heap_ops qcom_cdsp_heap_ops = {
	.allocate = qcom_cdsp_heap_allocate,
};

static int qcom_cdsp_heap_freeze(struct device *dev)
{
	long allocated = atomic_long_read(&qcom_cdsp_heap->allocated);

	if (allocated) {
		dev_err(dev, "%s has %ld bytes outstanding; refusing freeze\n",
			QCOM_CDSP_HEAP_NAME, allocated);
		return -EBUSY;
	}

	return 0;
}

static int qcom_cdsp_heap_restore(struct device *dev)
{
	u32 src_vmid = VMID_HLOS;
	int dest_vmid = VMID_CP_CDSP;
	int dest_perms = msm_secure_get_vmid_perms(VMID_CP_CDSP);
	int ret;

	ret = hyp_assign_phys(qcom_cdsp_heap->base, qcom_cdsp_heap->size,
			      &src_vmid, 1, &dest_vmid, &dest_perms, 1);
	if (ret)
		dev_err(dev, "failed to restore CDSP carveout ownership: %d\n", ret);
	return ret;
}

static const struct dev_pm_ops qcom_cdsp_heap_pm_ops = {
	.freeze_late = qcom_cdsp_heap_freeze,
	.restore_early = qcom_cdsp_heap_restore,
};

static int qcom_cdsp_heap_pm_probe(struct platform_device *pdev)
{
	return 0;
}

static struct platform_driver qcom_cdsp_heap_pm_driver = {
	.probe = qcom_cdsp_heap_pm_probe,
	.driver = {
		.name = "qcom-secure-cdsp-heap-pm",
		.pm = &qcom_cdsp_heap_pm_ops,
	},
};

static bool qcom_cdsp_cleanup_unpublished(bool assigned)
{
	if (assigned) {
		u32 src_vmid = VMID_CP_CDSP;
		int dest_vmid = VMID_HLOS;
		int dest_perms = msm_secure_get_vmid_perms(VMID_HLOS);
		int ret;

		ret = hyp_assign_phys(qcom_cdsp_heap->base, qcom_cdsp_heap->size,
				      &src_vmid, 1, &dest_vmid, &dest_perms, 1);
		if (ret) {
			pr_crit("qcom_dma_heap_probe: CDSP carveout rollback failed: %d\n",
				ret);
			/* Keep the ownership record and restore callback resident. */
			__module_get(THIS_MODULE);
			return true;
		}
	}
	if (qcom_cdsp_pm_pdev) {
		platform_device_unregister(qcom_cdsp_pm_pdev);
		qcom_cdsp_pm_pdev = NULL;
	}
	if (qcom_cdsp_pm_driver_registered) {
		platform_driver_unregister(&qcom_cdsp_heap_pm_driver);
		qcom_cdsp_pm_driver_registered = false;
	}
	if (qcom_cdsp_heap) {
		if (qcom_cdsp_heap->pool)
			gen_pool_destroy(qcom_cdsp_heap->pool);
		kfree(qcom_cdsp_heap);
		qcom_cdsp_heap = NULL;
	}
	return false;
}

static int qcom_cdsp_heap_register(void)
{
	struct dma_heap_export_info exp_info = { };
	u32 src_vmid = VMID_HLOS;
	int dest_vmid = VMID_CP_CDSP;
	int dest_perms = msm_secure_get_vmid_perms(VMID_CP_CDSP);
	int ret;
	bool assigned = false;

	qcom_cdsp_heap = kzalloc(sizeof(*qcom_cdsp_heap), GFP_KERNEL);
	if (!qcom_cdsp_heap)
		return -ENOMEM;

	ret = qcom_cdsp_reserved_region(&qcom_cdsp_heap->base,
					&qcom_cdsp_heap->size);
	if (ret)
		goto err_cleanup;

	if (!dest_perms) {
		ret = -EINVAL;
		goto err_cleanup;
	}

	ret = qcom_cdsp_zero_region(qcom_cdsp_heap->base, qcom_cdsp_heap->size);
	if (ret)
		goto err_cleanup;

	qcom_cdsp_heap->pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!qcom_cdsp_heap->pool) {
		ret = -ENOMEM;
		goto err_cleanup;
	}
	ret = gen_pool_add(qcom_cdsp_heap->pool,
			   (unsigned long)qcom_cdsp_heap->base,
			   qcom_cdsp_heap->size, -1);
	if (ret)
		goto err_cleanup;
	atomic_long_set(&qcom_cdsp_heap->allocated, 0);

	ret = platform_driver_register(&qcom_cdsp_heap_pm_driver);
	if (ret)
		goto err_cleanup;
	qcom_cdsp_pm_driver_registered = true;
	qcom_cdsp_pm_pdev = platform_device_register_simple(
			"qcom-secure-cdsp-heap-pm", -1, NULL, 0);
	if (IS_ERR(qcom_cdsp_pm_pdev)) {
		ret = PTR_ERR(qcom_cdsp_pm_pdev);
		qcom_cdsp_pm_pdev = NULL;
		goto err_cleanup;
	}

	ret = hyp_assign_phys(qcom_cdsp_heap->base, qcom_cdsp_heap->size,
			      &src_vmid, 1, &dest_vmid, &dest_perms, 1);
	if (ret)
		goto err_cleanup;
	assigned = true;

	exp_info.name = QCOM_CDSP_HEAP_NAME;
	exp_info.ops = &qcom_cdsp_heap_ops;
	exp_info.priv = qcom_cdsp_heap;
	qcom_cdsp_heap->heap = dma_heap_add(&exp_info);
	if (IS_ERR(qcom_cdsp_heap->heap)) {
		ret = PTR_ERR(qcom_cdsp_heap->heap);
		qcom_cdsp_heap->heap = NULL;
		goto err_cleanup;
	}

	/* dma_heap_add() has no matching unregister; keep its callbacks resident. */
	__module_get(THIS_MODULE);
	pr_info("registered %s at %pa size=%#zx via qcom_sg_buf_ops\n",
		QCOM_CDSP_HEAP_NAME, &qcom_cdsp_heap->base, qcom_cdsp_heap->size);
	return 0;

err_cleanup:
	if (qcom_cdsp_cleanup_unpublished(assigned))
		return 0;
	return ret;
}

static int __init qcom_dma_heap_probe_init(void)
{
	int ret;

	qcom_dma_heap_pdev = platform_device_register_simple("qcom-dma-heap",
							     -1, NULL, 0);
	if (IS_ERR(qcom_dma_heap_pdev))
		return PTR_ERR(qcom_dma_heap_pdev);

	pr_info("registered vendor provider trigger %s\n",
		qcom_dma_heap_pdev->name);

	ret = qcom_cdsp_heap_register();
	if (ret) {
		pr_err("failed to register %s: %d\n", QCOM_CDSP_HEAP_NAME, ret);
		platform_device_unregister(qcom_dma_heap_pdev);
		qcom_dma_heap_pdev = NULL;
		return ret;
	}

	return 0;
}

static void __exit qcom_dma_heap_probe_exit(void)
{
	if (qcom_dma_heap_pdev)
		platform_device_unregister(qcom_dma_heap_pdev);
}

module_init(qcom_dma_heap_probe_init);
module_exit(qcom_dma_heap_probe_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Trigger Qualcomm DMA heaps and register the legacy SPSS CDSP carveout");
