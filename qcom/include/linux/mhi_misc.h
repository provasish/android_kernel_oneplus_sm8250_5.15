/* Minimal stand-in for the msm-kernel <linux/mhi_misc.h>.
 *
 * mhi_uci.c only needs enum MHI_DEBUG_LEVEL (IPC-log verbosity).  The rest of
 * mhi_misc.h declares the MHI_BUS_MISC controller API, which this module never
 * calls: it is built against the deployed upstream-ABI mhi.ko.
 */
#ifndef _MHI_MISC_SHIM_H_
#define _MHI_MISC_SHIM_H_

enum MHI_DEBUG_LEVEL {
	MHI_MSG_LVL_VERBOSE,
	MHI_MSG_LVL_INFO,
	MHI_MSG_LVL_ERROR,
	MHI_MSG_LVL_CRITICAL,
	MHI_MSG_LVL_MASK_ALL,
	MHI_MSG_LVL_MAX,
};

#endif /* _MHI_MISC_SHIM_H_ */
