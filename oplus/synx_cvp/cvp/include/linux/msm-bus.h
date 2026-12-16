/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CVP_MSM_BUS_COMPAT_H_
#define _CVP_MSM_BUS_COMPAT_H_

#include <linux/device.h>
#include <linux/interconnect.h>
#include <linux/limits.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>

/* 4.19 Kona msm-bus-ids.h constants */
#define CVP_419_BUS_MASTER_AMPSS_M0	1
#define CVP_419_BUS_MASTER_VIDEO_PROC	138
#define CVP_419_BUS_SLAVE_EBI_CH0	512
#define CVP_419_BUS_SLAVE_VENUS_CFG	596

/* 5.15 qcom,kona.h interconnect node IDs (qnoc_kona) */
#define CVP_515_ICC_MASTER_APPSS_PROC	2
#define CVP_515_ICC_MASTER_VIDEO_PROC	30
#define CVP_515_ICC_MASTER_CRYPTO	31
#define CVP_515_ICC_SLAVE_EBI1		512
#define CVP_515_ICC_SLAVE_VENUS_CFG	549

struct msm_bus_client_handle {
	struct icc_path *path;
	char name[32];
	int src_id;
	int dst_id;
};

static inline struct msm_bus_client_handle *
cvp_icc_bus_register(struct device *dev, u32 mas419, u32 slv419,
		     const char *name)
{
	struct msm_bus_client_handle *cl;
	int src = -1, dst = -1;

	cl = kzalloc(sizeof(*cl), GFP_KERNEL);
	if (!cl)
		return ERR_PTR(-ENOMEM);

	strscpy(cl->name, name ? name : "cvp-bus", sizeof(cl->name));

	if (mas419 == CVP_419_BUS_MASTER_AMPSS_M0 &&
	    slv419 == CVP_419_BUS_SLAVE_VENUS_CFG) {
		src = CVP_515_ICC_MASTER_APPSS_PROC;
		dst = CVP_515_ICC_SLAVE_VENUS_CFG;
	} else if (mas419 == CVP_419_BUS_MASTER_VIDEO_PROC &&
		   slv419 == CVP_419_BUS_SLAVE_EBI_CH0) {
		src = CVP_515_ICC_MASTER_VIDEO_PROC;
		dst = CVP_515_ICC_SLAVE_EBI1;
	}

	cl->src_id = src;
	cl->dst_id = dst;

	if (src > 0 && dst > 0) {
		struct icc_path *path = icc_get(dev, src, dst);

		if (IS_ERR_OR_NULL(path)) {
			pr_err("msm_cvp: icc_get(%s, %d->%d) failed: %ld\n",
			       cl->name, src, dst,
			       IS_ERR(path) ? PTR_ERR(path) : -ENODEV);
			cl->path = NULL;
		} else {
			cl->path = path;
			pr_info("msm_cvp: icc_get(%s, %d->%d) ok\n",
				cl->name, src, dst);
		}
	} else {
		pr_warn("msm_cvp: unmapped 4.19 bus %s (%u->%u)\n",
			cl->name, mas419, slv419);
	}

	return cl;
}

static inline struct msm_bus_client_handle *
msm_bus_scale_register(u32 mas, u32 slv, char *name, bool active_only)
{
	return cvp_icc_bus_register(NULL, mas, slv, name);
}

static inline void msm_bus_scale_unregister(struct msm_bus_client_handle *cl)
{
	if (!cl)
		return;
	if (cl->path) {
		icc_set_bw(cl->path, 0, 0);
		icc_put(cl->path);
		cl->path = NULL;
	}
	kfree(cl);
}

static inline int msm_bus_scale_update_bw(struct msm_bus_client_handle *cl,
					  u64 ab, u64 ib)
{
	u32 avg, peak;
	int rc;

	if (!cl || !cl->path)
		return 0;

	avg = (ab > U32_MAX) ? U32_MAX : (u32)ab;
	peak = ib ? ((ib > U32_MAX) ? U32_MAX : (u32)ib) : avg;

	rc = icc_set_bw(cl->path, avg, peak);
	pr_info_ratelimited("msm_cvp: icc_set_bw(%s, %d->%d, avg=%u, peak=%u) rc=%d\n",
			    cl->name, cl->src_id, cl->dst_id, avg, peak, rc);
	return rc;
}

#endif
