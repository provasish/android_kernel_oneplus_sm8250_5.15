// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 first-stage provider for switch_headset_state() imported by
 * mbhc_dlkm during early audio initialization before second-stage
 * touchscreen modules (oplus_bsp_tp_comon.ko) load from /vendor.
 */

#include <linux/module.h>

void switch_headset_state(int headset_state)
{
}
EXPORT_SYMBOL(switch_headset_state);

MODULE_DESCRIPTION("SM8250 first-stage touchpanel headset-state notifier stub");
MODULE_LICENSE("GPL v2");
