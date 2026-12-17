// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2019, The Linux Foundation. All rights reserved.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include "pll_drv.h"
#include "dsi_pll.h"

int mdss_pll_resource_enable(struct mdss_pll_resources *res, bool enable)
{
	int ret;

	/* Keep the bootloader PLL and its interface clock during handoff. */
	if (res->handoff_resources && (!enable || res->resource_enable))
		return 0;

	if (enable) {
		if (!res->resource_ref_cnt) {
			ret = clk_prepare_enable(res->iface_clk);
			if (ret)
				return ret;
			res->resource_enable = true;
		}
		res->resource_ref_cnt++;
	} else if (res->resource_ref_cnt && !--res->resource_ref_cnt) {
		clk_disable_unprepare(res->iface_clk);
		res->resource_enable = false;
	}
	return 0;
}

static void __iomem *map_pll_range(struct platform_device *pdev,
				  const char *name)
{
	struct resource *r = platform_get_resource_byname(pdev,
							 IORESOURCE_MEM, name);
	void __iomem *base;

	if (!r)
		return ERR_PTR(-EINVAL);

	/* PHY and GDSC ranges are shared with the PHY and clock drivers. */
	base = devm_ioremap(&pdev->dev, r->start, resource_size(r));
	return base ?: ERR_PTR(-ENOMEM);
}

static int mdss_pll_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct mdss_pll_resources *res;
	const char *ssc_mode;
	int ret;

	res = devm_kzalloc(dev, sizeof(*res), GFP_KERNEL);
	if (!res)
		return -ENOMEM;

	ret = of_property_read_u32(np, "cell-index", &res->index);
	if (ret || res->index >= 2)
		return -EINVAL;

	/* This provider implements the FX3 interface-clock-only binding. */
	if (of_property_count_strings(np, "clock-names") != 1 ||
	    of_find_property(np, "qcom,platform-supply-entries", NULL))
		return -EINVAL;

	res->iface_clk = devm_clk_get(dev, "iface_clk");
	if (IS_ERR(res->iface_clk))
		return dev_err_probe(dev, PTR_ERR(res->iface_clk), "iface_clk\n");

	res->pll_base = map_pll_range(pdev, "pll_base");
	if (IS_ERR(res->pll_base))
		return PTR_ERR(res->pll_base);
	res->phy_base = map_pll_range(pdev, "phy_base");
	if (IS_ERR(res->phy_base))
		return PTR_ERR(res->phy_base);
	res->gdsc_base = map_pll_range(pdev, "gdsc_base");
	if (IS_ERR(res->gdsc_base))
		return PTR_ERR(res->gdsc_base);
	res->dyn_pll_base = map_pll_range(pdev, "dynamic_pll_base");
	if (IS_ERR(res->dyn_pll_base))
		return PTR_ERR(res->dyn_pll_base);

	res->pll_interface_type = MDSS_DSI_PLL_7NM_V4_1;
	res->ssc_en = of_property_read_bool(np, "qcom,dsi-pll-ssc-en");
	if (res->ssc_en) {
		of_property_read_u32(np, "qcom,ssc-frequency-hz", &res->ssc_freq);
		of_property_read_u32(np, "qcom,ssc-ppm", &res->ssc_ppm);
		if (!of_property_read_string(np, "qcom,dsi-pll-ssc-mode", &ssc_mode))
			res->ssc_center = !strcmp(ssc_mode, "center-spread");
	}

	/* Leave the reserved bootloader DFPS table untouched for first probe. */
	return dsi_pll_clock_register_7nm(pdev, res);
}

static int mdss_pll_remove(struct platform_device *pdev)
{
	of_clk_del_provider(pdev->dev.of_node);
	return 0;
}

static const struct of_device_id mdss_pll_dt_match[] = {
	{ .compatible = "qcom,mdss_dsi_pll_7nm_v4_1" },
	{}
};
MODULE_DEVICE_TABLE(of, mdss_pll_dt_match);

static struct platform_driver mdss_pll_driver = {
	.probe = mdss_pll_probe,
	.remove = mdss_pll_remove,
	.driver = {
		.name = "mdss_pll",
		.of_match_table = mdss_pll_dt_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mdss_pll_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Kona v4.1 standalone DSI PLL");
