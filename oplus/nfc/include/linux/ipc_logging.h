/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SM8250_STUB_IPC_LOGGING_H_
#define _SM8250_STUB_IPC_LOGGING_H_

#include <linux/types.h>

static inline void *ipc_log_context_create(int max_num_pages,
					   const char *modname,
					   uint16_t user_version)
{
	return NULL;
}

static inline int ipc_log_context_destroy(void *ctxt)
{
	return 0;
}

static inline int ipc_log_string(void *ilctxt, const char *fmt, ...)
{
	return 0;
}

#endif /* _SM8250_STUB_IPC_LOGGING_H_ */
