/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_IPC_LITE_H__
#define __QCOM_IPC_LITE_H__

#include <linux/errno.h>
#include <linux/types.h>

#define IPCC_CLIENT_CDSP 6

typedef int (*IPCC_Client)(uint32_t client_id, uint64_t data, void *priv);

static inline int ipc_lite_register_client(IPCC_Client cb_func_ptr, void *priv)
{
	return 0;
}

static inline int ipc_lite_msg_send(int32_t client_id, uint64_t data, int allow_wait)
{
	return -ENODEV;
}

#endif /* __QCOM_IPC_LITE_H__ */
