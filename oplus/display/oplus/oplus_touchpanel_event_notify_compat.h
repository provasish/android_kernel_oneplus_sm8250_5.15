/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_TOUCHPANEL_EVENT_NOTIFY_COMPAT_H_
#define _OPLUS_TOUCHPANEL_EVENT_NOTIFY_COMPAT_H_

/*
 * The Kona external display-module build does not have the OPlus touchpanel
 * notifier provider.  Keep the data structures ABI-compatible and make the
 * registration hooks inert; fingerprint press handling through the display
 * sysfs remains available, but touch-driven notifications are absent.
 */

#define EVENT_ACTION_FOR_FINGPRINT 0x01

struct touchpanel_event {
	int touchpanel_id;
	int x;
	int y;
	int fid;
	char type;
	int touch_state;
	int area_rate;
};

#define EVENT_TYPE_DOWN    'D'
#define EVENT_TYPE_MOVE    'M'
#define EVENT_TYPE_UP      'U'

struct notifier_block;

static inline int touchpanel_event_register_notifier(struct notifier_block *nb)
{
	return 0;
}

static inline int touchpanel_event_unregister_notifier(struct notifier_block *nb)
{
	return 0;
}

#endif /* _OPLUS_TOUCHPANEL_EVENT_NOTIFY_COMPAT_H_ */
