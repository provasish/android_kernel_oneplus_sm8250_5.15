/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _Q6_APR_COMPAT_H_
#define _Q6_APR_COMPAT_H_

#include <ipc/apr.h>

/*
 * The 4.19 audio client API is not provided by the 5.15 qcom_apr driver.
 * Keep the wire protocol and the client callback ABI local to the audio
 * cohort, while the actual APR transport remains owned by qcom_apr.
 */
struct apr_svc *q6_apr_register(char *dest, char *svc_name, apr_fn svc_fn,
				uint32_t src_port, void *priv);
int q6_apr_deregister(void *handle);
void q6_apr_reset(void *handle);
int q6_apr_send_pkt(void *handle, uint32_t *buf);
enum apr_subsys_state q6_apr_get_q6_state(void);
enum apr_subsys_state q6_apr_get_modem_state(void);
void q6_apr_set_modem_state(enum apr_subsys_state state);
enum apr_subsys_state q6_apr_get_subsys_state(void);
int q6_apr_start_rx_rt(void *handle);
int q6_apr_end_rx_rt(void *handle);
int q6_apr_compat_init(void);
void q6_apr_compat_exit(void);

#ifndef Q6_APR_COMPAT_IMPLEMENTATION
#define apr_register       q6_apr_register
#define apr_deregister    q6_apr_deregister
#define apr_reset         q6_apr_reset
#define apr_send_pkt      q6_apr_send_pkt
#define apr_get_q6_state  q6_apr_get_q6_state
#define apr_get_modem_state q6_apr_get_modem_state
#define apr_set_modem_state q6_apr_set_modem_state
#define apr_get_subsys_state q6_apr_get_subsys_state
#define apr_start_rx_rt q6_apr_start_rx_rt
#define apr_end_rx_rt q6_apr_end_rx_rt
#endif

#endif
