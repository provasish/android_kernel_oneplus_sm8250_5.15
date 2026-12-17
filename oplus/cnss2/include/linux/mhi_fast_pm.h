/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MHI_FAST_PM_H
#define _LINUX_MHI_FAST_PM_H

#include <linux/mhi.h>

int mhi_pm_fast_suspend(struct mhi_controller *mhi_cntrl, bool notify_clients);
int mhi_pm_fast_resume(struct mhi_controller *mhi_cntrl, bool notify_clients);
void mhi_set_m2_timeout_ms(struct mhi_controller *mhi_cntrl, u32 timeout);

#endif /* _LINUX_MHI_FAST_PM_H */
