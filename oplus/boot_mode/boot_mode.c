// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 first-stage provider for get_boot_mode() imported by display and
 * audio SmartPA drivers (msm_drm, tfa98xx-v6_dlkm).
 *
 * Returns the OPLUS boot mode enum (0 = MSM_BOOT_MODE__NORMAL).
 */

#include <linux/module.h>

int get_boot_mode(void)
{
	return 0;
}
EXPORT_SYMBOL(get_boot_mode);

MODULE_DESCRIPTION("SM8250 get_boot_mode first-stage provider");
MODULE_LICENSE("GPL v2");
