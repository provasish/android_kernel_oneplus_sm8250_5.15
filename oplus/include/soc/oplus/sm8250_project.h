/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SOC_OPLUS_SM8250_PROJECT_H_
#define _SOC_OPLUS_SM8250_PROJECT_H_

#include <linux/of.h>

/*
 * Return the project identifier encoded by the SM8250 root DT node.
 *
 * Newer trees use oplus,project-id while migrated/vendor trees may only
 * expose oplus,dtsi_no.  Treat a zero project-id as absent so both forms
 * retain the same fallback order at every caller.
 */
static inline u32 oplus_sm8250_dt_project_id(void)
{
	struct device_node *root;
	u32 project = 0;

	root = of_find_node_by_path("/");
	if (!root)
		return 0;

	if (of_property_read_u32(root, "oplus,project-id", &project) || !project)
		of_property_read_u32(root, "oplus,dtsi_no", &project);
	of_node_put(root);

	return project;
}

#endif /* _SOC_OPLUS_SM8250_PROJECT_H_ */
