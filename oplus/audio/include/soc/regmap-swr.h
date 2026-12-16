/* SPDX-License-Identifier: GPL-2.0-only */
/* P5 proposal: public declaration for the P2 SoundWire regmap backend. */
#ifndef _SOC_REGMAP_SWR_H
#define _SOC_REGMAP_SWR_H
#include <linux/regmap.h>
#include <soc/soundwire.h>
struct regmap *__devm_regmap_init_swr(struct swr_device *swr,
				      const struct regmap_config *config,
				      struct lock_class_key *lock_key,
				      const char *lock_name);
#define devm_regmap_init_swr(swr, config) \
	__regmap_lockdep_wrapper(__devm_regmap_init_swr, #config, swr, config)
#endif
