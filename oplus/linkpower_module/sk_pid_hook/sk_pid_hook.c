/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/socket.h>
#include <linux/spinlock.h>
#include <net/inet_sock.h>
#include "../linkpower_netlink/linkpower_netlink.h"

#define TCP_CONNECT_NAME "tcp_connect"
#define SYSTEM_UID 1000
#define SK_PID_ARRAY_LEN 50

struct sk_pid_st {
	uint16_t sport;
	uint16_t pid;
};

static struct sk_pid_st sk_pid_array[SK_PID_ARRAY_LEN];
static DEFINE_SPINLOCK(sk_pid_lock);
static bool kp_tcp_connect_registered;

static int handler_tcp_connect(struct kprobe *kp, struct pt_regs *regs)
{
	int i;
	bool array_overflow = true;
	u32 uid;
	int sk_pid;
	int inet_sport;
	struct sock *sk;
	struct inet_sock *inet;
	unsigned long flags;

	uid = current_uid().val;
	if (uid != SYSTEM_UID)
		return 0;

	sk_pid = current->tgid;
	sk = (struct sock *)regs->regs[0];
	if (!sk)
		return 0;

	inet = inet_sk(sk);
	inet_sport = ntohs(inet->inet_sport);

	if (inet_sport == 0 || sk_pid == 0)
		return 0;

	spin_lock_irqsave(&sk_pid_lock, flags);
	for (i = 0; i < SK_PID_ARRAY_LEN; i++) {
		if (sk_pid_array[i].sport == 0 && sk_pid_array[i].pid == 0) {
			sk_pid_array[i].sport = (uint16_t)inet_sport;
			sk_pid_array[i].pid = (uint16_t)sk_pid;
			array_overflow = false;
			break;
		}
	}
	spin_unlock_irqrestore(&sk_pid_lock, flags);

	if (array_overflow)
		pr_info("[sk_pid_hook] sk_pid=%d, sport=%d, array overflow!\n", sk_pid, inet_sport);
	else
		pr_info("[sk_pid_hook] sk_pid=%d, sport=%d\n", sk_pid, inet_sport);

	return 0;
}

static struct kprobe kp_tcp_connect = {
	.symbol_name = TCP_CONNECT_NAME,
	.pre_handler = handler_tcp_connect,
};

static int request_sk_port_and_pid(void)
{
	struct sk_pid_st msg_buf[SK_PID_ARRAY_LEN];
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&sk_pid_lock, flags);
	memcpy(msg_buf, sk_pid_array, sizeof(msg_buf));
	memset(sk_pid_array, 0, sizeof(sk_pid_array));
	spin_unlock_irqrestore(&sk_pid_lock, flags);

	ret = netlink_send_to_user(NETLINK_RESPONSE_SK_PORT_AND_PID,
				   (char *)msg_buf, sizeof(msg_buf));
	if (ret < 0)
		pr_err("[sk_pid_hook] request_sk_port_and_pid failed, netlink_send_to_user ret=%d.\n", ret);

	pr_info("[sk_pid_hook] request and reset sk port and pid!\n");
	return ret;
}

int sk_pid_hook_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info)
{
	struct nlmsghdr *nlhdr;
	struct genlmsghdr *genlhdr;
	struct nlattr *nla;
	int nla_type;

	if (!skb)
		return -EINVAL;

	nlhdr = nlmsg_hdr(skb);
	if (!nlhdr || nlmsg_len(nlhdr) < GENL_HDRLEN + NLA_HDRLEN)
		return -EINVAL;

	genlhdr = nlmsg_data(nlhdr);
	nla = genlmsg_data(genlhdr);
	nla_type = nla->nla_type & NLA_TYPE_MASK;

	switch (nla_type) {
	case NETLINK_REQUEST_SK_PORT_AND_PID:
		return request_sk_port_and_pid();
	default:
		pr_debug("[sk_pid_hook] unknown/unsupported nla type=%d.\n", nla_type);
		return -EINVAL;
	}
}

int sk_pid_hook_init(void)
{
	int ret;

	memset(sk_pid_array, 0, sizeof(sk_pid_array));

	ret = register_kprobe(&kp_tcp_connect);
	if (ret < 0) {
		pr_warn("[sk_pid_hook] register tcp_connect kprobe failed with %d (continuing)\n", ret);
		kp_tcp_connect_registered = false;
	} else {
		kp_tcp_connect_registered = true;
	}

	pr_info("[sk_pid_hook] module init successfully!\n");
	return 0;
}

void sk_pid_hook_fini(void)
{
	if (kp_tcp_connect_registered) {
		unregister_kprobe(&kp_tcp_connect);
		kp_tcp_connect_registered = false;
	}
}
