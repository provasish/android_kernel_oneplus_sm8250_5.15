// SPDX-License-Identifier: GPL-2.0-only
/*
 * Battery readings of the PMIC current limiter (BCL) as thermal sensors:
 * battery current in mA, battery/system voltage in mV, and the charge level
 * in percent.
 *
 * Based on bcl_pmic5.c and bcl_soc.c of the 4.19 kernel,
 * Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 *
 * As on the stock kernel of this phone the limiter itself is kept off, so
 * the drivers only report. No trip is programmed and no interrupt is used.
 */

#define pr_fmt(fmt) "bcl-sensors: " fmt

#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/thermal.h>

#define BCL_IRQ_STATUS		0x08
#define BCL_MONITOR_EN		0x46
#define BCL_MONITOR_ON		BIT(7)
#define BCL_VBAT_READ		0x76
#define BCL_IBAT_READ		0x86

#define BCL_IBAT_SCALING_UA	78127
#define BCL_VBAT_SCALING_UV	49827
#define BCL_VBAT_NO_READING	127

/* The order is the sensor number in the device tree */
enum bcl_sensor_id {
	BCL_IBAT_LVL0,
	BCL_IBAT_LVL1,
	BCL_VBAT_LVL0,
	BCL_VBAT_LVL1,
	BCL_VBAT_LVL2,
	BCL_LVL0,
	BCL_LVL1,
	BCL_LVL2,
	BCL_SENSOR_MAX,
};

struct bcl_device;

struct bcl_sensor {
	struct bcl_device *bcl;
	enum bcl_sensor_id id;
	int last;
	bool valid;
};

struct bcl_device {
	struct regmap *regmap;
	u32 base;
	bool ibat_half;
	struct bcl_sensor sensor[BCL_SENSOR_MAX];
};

static int bcl_get_temp(void *data, int *temp)
{
	struct bcl_sensor *s = data;
	struct bcl_device *bcl = s->bcl;
	unsigned int val;
	int ret;

	switch (s->id) {
	case BCL_IBAT_LVL0:
	case BCL_IBAT_LVL1:
		ret = regmap_read(bcl->regmap, bcl->base + BCL_IBAT_READ, &val);
		if (ret)
			return ret;
		/* 0 can also mean that no new sample is ready */
		if (val || !s->valid) {
			s->last = (int)div_s64((s64)sign_extend32(val, 7) *
					       BCL_IBAT_SCALING_UA,
					       bcl->ibat_half ? 2000 : 1000);
			s->valid = true;
		}
		*temp = s->last;
		return 0;
	case BCL_VBAT_LVL0:
	case BCL_VBAT_LVL1:
	case BCL_VBAT_LVL2:
		ret = regmap_read(bcl->regmap, bcl->base + BCL_VBAT_READ, &val);
		if (ret)
			return ret;
		if (val != BCL_VBAT_NO_READING) {
			s->last = val * BCL_VBAT_SCALING_UV / 1000;
			s->valid = true;
		}
		if (!s->valid)
			return -EAGAIN;
		*temp = s->last;
		return 0;
	default:
		/* An alarm level means nothing while the limiter is off */
		ret = regmap_read(bcl->regmap, bcl->base + BCL_MONITOR_EN,
				  &val);
		if (ret)
			return ret;
		*temp = 0;
		if (!(val & BCL_MONITOR_ON))
			return 0;
		ret = regmap_read(bcl->regmap, bcl->base + BCL_IRQ_STATUS,
				  &val);
		if (ret)
			return ret;
		*temp = val & BIT(s->id - BCL_LVL0);
		return 0;
	}
}

static const struct thermal_zone_of_device_ops bcl_ops = {
	.get_temp = bcl_get_temp,
};

static int bcl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_zone_device *tz;
	struct bcl_device *bcl;
	const __be32 *prop;
	unsigned int old;
	int i, ret, count = 0;

	bcl = devm_kzalloc(dev, sizeof(*bcl), GFP_KERNEL);
	if (!bcl)
		return -ENOMEM;

	bcl->regmap = dev_get_regmap(dev->parent, NULL);
	if (!bcl->regmap)
		return -ENODEV;

	prop = of_get_address(dev->of_node, 0, NULL, NULL);
	if (!prop)
		return -ENODEV;
	bcl->base = be32_to_cpu(*prop);
	bcl->ibat_half = of_property_read_bool(dev->of_node,
					       "qcom,ibat-use-qg-adc-5a");

	/* Keep the limiter off, as the stock kernel does */
	ret = regmap_read(bcl->regmap, bcl->base + BCL_MONITOR_EN, &old);
	if (!ret)
		ret = regmap_write(bcl->regmap, bcl->base + BCL_MONITOR_EN, 0);
	if (ret)
		return ret;

	for (i = 0; i < BCL_SENSOR_MAX; i++) {
		bcl->sensor[i].bcl = bcl;
		bcl->sensor[i].id = i;
		tz = devm_thermal_zone_of_sensor_register(dev, i,
							  &bcl->sensor[i],
							  &bcl_ops);
		if (!IS_ERR(tz))
			count++;
		else if (PTR_ERR(tz) != -ENODEV)
			dev_err(dev, "sensor %d failed: %ld\n", i, PTR_ERR(tz));
	}
	dev_info(dev, "%d sensors, limiter was 0x%02x\n", count, old);

	return 0;
}

static const struct of_device_id bcl_match[] = {
	{ .compatible = "qcom,bcl-v5" },
	{}
};
MODULE_DEVICE_TABLE(of, bcl_match);

static struct platform_driver bcl_driver = {
	.probe = bcl_probe,
	.driver = {
		.name = "bcl_pmic5",
		.of_match_table = bcl_match,
	},
};

static int bcl_soc_get_temp(void *data, int *temp)
{
	union power_supply_propval val = {0,};
	struct power_supply *psy;
	int ret;

	psy = power_supply_get_by_name("battery");
	if (!psy)
		return -EAGAIN;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CAPACITY, &val);
	power_supply_put(psy);
	if (!ret)
		*temp = val.intval;

	return ret;
}

static const struct thermal_zone_of_device_ops bcl_soc_ops = {
	.get_temp = bcl_soc_get_temp,
};

static int bcl_soc_probe(struct platform_device *pdev)
{
	struct thermal_zone_device *tz;

	tz = devm_thermal_zone_of_sensor_register(&pdev->dev, 0, NULL,
						  &bcl_soc_ops);
	return PTR_ERR_OR_ZERO(tz);
}

static const struct of_device_id bcl_soc_match[] = {
	{ .compatible = "qcom,msm-bcl-soc" },
	{}
};
MODULE_DEVICE_TABLE(of, bcl_soc_match);

static struct platform_driver bcl_soc_driver = {
	.probe = bcl_soc_probe,
	.driver = {
		.name = "bcl_soc_peripheral",
		.of_match_table = bcl_soc_match,
	},
};

static struct platform_driver * const bcl_drivers[] = {
	&bcl_driver,
	&bcl_soc_driver,
};

static int __init bcl_sensors_init(void)
{
	return platform_register_drivers(bcl_drivers, ARRAY_SIZE(bcl_drivers));
}
module_init(bcl_sensors_init);

static void __exit bcl_sensors_exit(void)
{
	platform_unregister_drivers(bcl_drivers, ARRAY_SIZE(bcl_drivers));
}
module_exit(bcl_sensors_exit);

MODULE_DESCRIPTION("Battery readings of the PMIC current limiter");
MODULE_LICENSE("GPL v2");
