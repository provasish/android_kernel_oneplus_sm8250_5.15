/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * Ported for SM8250 5.15 with verified PHB110 / ColorOS 17
 * NETLINK_REQUEST_IRQ_DATA_WAKEUP (501 -> 502) contract:
 *   Response payload: 9 x uint32_t (36 bytes = 0x24):
 *     [0] IrqUdpIn
 *     [1] IrqUdpOut
 *     [2] IrqUdpClosed
 *     [3] IrqTcpIn
 *     [4] IrqTcpOut
 *     [5] IrqTcpKeep
 *     [6] IrqTcpClosedRst
 *     [7] IrqTcpClosedFin
 *     [8] IrqTcpClosedOther
 *
 * Note on NETLINK_REQUEST_QCOM_HW_IRQ_WAKEUP (504 -> 505):
 *   ColorOS 17 oplus-services.jar (NetlinkLinkPower) expects 2 x int32_t
 *   (RESPONSE_QCOM_HW_IRQ_WAKEUP_INT_LEN = 2); NetworkHealthService
 *   (KernelWakeupInfo.updateKernelWakeup) reads int[0] (unused) and maps
 *   int[1] to "IrqIpa". Because PHB110 16.0.5.1301 production returns -EINVAL
 *   and neither SM8550 donor nor PHB110 defines a producer for int[0]/IPA,
 *   504 intentionally returns -EINVAL without noisy logging.
 */

#include <linux/atomic.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/socket.h>
#include <linux/spinlock.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/version.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/tcp.h>
#include "../linkpower_netlink/linkpower_netlink.h"

struct irq_data_wakeup_st {
	uint32_t udp_in;
	uint32_t udp_out;
	uint32_t udp_closed;
	uint32_t tcp_in;
	uint32_t tcp_out;
	uint32_t tcp_keep;
	uint32_t tcp_closed_rst;
	uint32_t tcp_closed_fin;
	uint32_t tcp_closed_other;
};

static struct irq_data_wakeup_st s_irq_data_wakeup;
static atomic_t my_pm_wakeup = ATOMIC_INIT(0);
static DEFINE_SPINLOCK(pm_wakeup_lock);
static bool kp_pm_wakeup_registered;
static bool nf_hooks_registered;

static unsigned int my_input_hook_v4(void *priv, struct sk_buff *skb, const struct nf_hook_state *state);
static unsigned int my_input_hook_v6(void *priv, struct sk_buff *skb, const struct nf_hook_state *state);
static unsigned int my_output_hook_v4(void *priv, struct sk_buff *skb, const struct nf_hook_state *state);
static unsigned int my_output_hook_v6(void *priv, struct sk_buff *skb, const struct nf_hook_state *state);

static struct nf_hook_ops my_nf_hook_ops[] __read_mostly = {
	{
		.hook = my_input_hook_v4,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FIRST,
	},
	{
		.hook = my_input_hook_v6,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FIRST,
	},
	{
		.hook = my_output_hook_v4,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_LAST,
	},
	{
		.hook = my_output_hook_v6,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_LAST,
	},
};

static int handler_pm_system_irq_wakeup(struct kprobe *kp, struct pt_regs *regs)
{
	atomic_set(&my_pm_wakeup, 1);
	return 0;
}

static struct kprobe kp_pm_system_irq_wakeup = {
	.symbol_name = "pm_system_irq_wakeup",
	.pre_handler = handler_pm_system_irq_wakeup,
};

static uint64_t current_kernel_time_ms(void)
{
	struct timespec64 ts64;

	ktime_get_real_ts64(&ts64);
	return (uint64_t)ts64.tv_sec * 1000ULL + (uint64_t)(ts64.tv_nsec / 1000000L);
}

static uint32_t get_uid_from_sock(const struct sock *sk)
{
	if (!sk || !sk_fullsock(sk) || !sk->sk_socket)
		return 0;
	return __kuid_val(sk->sk_uid);
}

static uint32_t get_pid_from_sock(const struct sock *sk)
{
#ifdef CONFIG_ANDROID_KABI_RESERVE
	if (!sk || !sk_fullsock(sk) || !sk->sk_socket)
		return 0;
	return (uint32_t)sk->android_kabi_reserved7;
#else
	return 0;
#endif
}

static bool extract_l4_info(struct sk_buff *skb, bool is_ipv6, u8 *proto_out,
			    int *thoff_out, int *payload_len_out)
{
	int thoff;
	int payload_len = -1;

	if (!skb)
		return false;

	if (is_ipv6) {
		struct ipv6hdr _iph, *ipv6h;
		__be16 frag_off;
		u8 nexthdr;

		if (skb->protocol != htons(ETH_P_IPV6))
			return false;
		ipv6h = skb_header_pointer(skb, skb_network_offset(skb), sizeof(_iph), &_iph);
		if (!ipv6h)
			return false;
		if (ipv6_addr_loopback(&ipv6h->saddr) || ipv6_addr_loopback(&ipv6h->daddr))
			return false;

		nexthdr = ipv6h->nexthdr;
		thoff = ipv6_skip_exthdr(skb, skb_network_offset(skb) + sizeof(*ipv6h),
					 &nexthdr, &frag_off);
		if (thoff < 0)
			return false;
		if (nexthdr != IPPROTO_TCP && nexthdr != IPPROTO_UDP)
			return false;

		*proto_out = nexthdr;
		*thoff_out = thoff;
		if (ntohs(ipv6h->payload_len) >= (thoff - (skb_network_offset(skb) + sizeof(*ipv6h))))
			payload_len = ntohs(ipv6h->payload_len) -
				      (thoff - (skb_network_offset(skb) + sizeof(*ipv6h)));
		*payload_len_out = payload_len;
		return true;
	} else {
		struct iphdr _iph, *iph;
		int ihl;

		if (skb->protocol != htons(ETH_P_IP))
			return false;
		iph = skb_header_pointer(skb, skb_network_offset(skb), sizeof(_iph), &_iph);
		if (!iph)
			return false;
		if (iph->saddr == htonl(INADDR_LOOPBACK) || iph->daddr == htonl(INADDR_LOOPBACK))
			return false;
		if (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP)
			return false;

		ihl = iph->ihl * 4;
		if (ihl < sizeof(*iph))
			return false;

		*proto_out = iph->protocol;
		*thoff_out = skb_network_offset(skb) + ihl;
		if (ntohs(iph->tot_len) >= ihl)
			payload_len = ntohs(iph->tot_len) - ihl;
		*payload_len_out = payload_len;
		return true;
	}
}

static void my_wakeup_hook(struct sk_buff *skb, bool is_ipv6, bool is_output)
{
	u8 proto = 0;
	int thoff = 0;
	int l4_total_len = -1;
	struct tcphdr _tcph, *tcph = NULL;
	struct udphdr _udph, *udph = NULL;
	struct sock *sk;
	int sk_uid = -1, sk_pid = -1;
	uint16_t sport = 0, dport = 0;
	bool is_tcp;
	unsigned int tcp_fin = 0, tcp_rst = 0, tcp_ack = 0;

	if (likely(atomic_read(&my_pm_wakeup) == 0))
		return;

	if (!extract_l4_info(skb, is_ipv6, &proto, &thoff, &l4_total_len))
		return;

	is_tcp = (proto == IPPROTO_TCP);
	if (is_tcp) {
		tcph = skb_header_pointer(skb, thoff, sizeof(_tcph), &_tcph);
		if (!tcph)
			return;
		sport = ntohs(tcph->source);
		dport = ntohs(tcph->dest);
		tcp_fin = tcph->fin;
		tcp_rst = tcph->rst;
		tcp_ack = tcph->ack;
	} else {
		udph = skb_header_pointer(skb, thoff, sizeof(_udph), &_udph);
		if (!udph)
			return;
		sport = ntohs(udph->source);
		dport = ntohs(udph->dest);
	}

	sk = skb_to_full_sk(skb);
	if (sk) {
		sk_uid = (int)get_uid_from_sock(sk);
		sk_pid = (int)get_pid_from_sock(sk);
	}

	spin_lock_bh(&pm_wakeup_lock);
	if (atomic_read(&my_pm_wakeup) == 0) {
		spin_unlock_bh(&pm_wakeup_lock);
		return;
	}
	atomic_set(&my_pm_wakeup, 0);

	if (is_tcp) {
		if (is_output) {
			s_irq_data_wakeup.tcp_out++;
		} else {
			s_irq_data_wakeup.tcp_in++;
			if (!sk) {
				if (tcp_rst)
					s_irq_data_wakeup.tcp_closed_rst++;
				else if (tcp_fin)
					s_irq_data_wakeup.tcp_closed_fin++;
				else
					s_irq_data_wakeup.tcp_closed_other++;
			} else if (tcp_ack && sk->sk_protocol == IPPROTO_TCP &&
				   sk->sk_state == TCP_ESTABLISHED &&
				   l4_total_len >= tcph->doff * 4) {
				int data_len = l4_total_len - tcph->doff * 4;

				if (data_len == 1 &&
				    ntohl(tcph->seq) == tcp_sk(sk)->rcv_nxt - 1)
					s_irq_data_wakeup.tcp_keep++;
			}
		}
	} else {
		if (is_output) {
			s_irq_data_wakeup.udp_out++;
		} else {
			s_irq_data_wakeup.udp_in++;
			if (!sk)
				s_irq_data_wakeup.udp_closed++;
		}
	}
	spin_unlock_bh(&pm_wakeup_lock);

	pr_info("[data_wakeup_hook] stamp:%llu in:%u protocol:%u port:[%u:%u] uid:[%d:%d] flag:[%u:%u]\n",
		current_kernel_time_ms(), is_output ? 0 : 1,
		proto, sport, dport, sk_uid, sk_pid, tcp_fin, tcp_rst);
}

static unsigned int my_input_hook_v4(void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	my_wakeup_hook(skb, false, false);
	return NF_ACCEPT;
}

static unsigned int my_input_hook_v6(void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	my_wakeup_hook(skb, true, false);
	return NF_ACCEPT;
}

static unsigned int my_output_hook_v4(void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	my_wakeup_hook(skb, false, true);
	return NF_ACCEPT;
}

static unsigned int my_output_hook_v6(void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	my_wakeup_hook(skb, true, true);
	return NF_ACCEPT;
}

static int request_irq_data_wakeup(void)
{
	struct irq_data_wakeup_st snap;
	int ret;

	spin_lock_bh(&pm_wakeup_lock);
	snap = s_irq_data_wakeup;
	memset(&s_irq_data_wakeup, 0, sizeof(s_irq_data_wakeup));
	spin_unlock_bh(&pm_wakeup_lock);

	ret = netlink_send_to_user(NETLINK_RESPONSE_IRQ_DATA_WAKEUP,
				   (char *)&snap, sizeof(snap));
	if (ret < 0)
		pr_err("[data_wakeup_hook] request_irq_data_wakeup failed, netlink_send_to_user ret=%d.\n", ret);
	else
		pr_info("[data_wakeup_hook] request_irq_data_wakeup successfully!\n");

	return ret;
}

int data_wakeup_hook_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info)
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
	case NETLINK_REQUEST_IRQ_DATA_WAKEUP:
		return request_irq_data_wakeup();
	case NETLINK_REQUEST_QCOM_HW_IRQ_WAKEUP:
		/* Match PHB110 production behavior; see file header note. */
		pr_debug("[data_wakeup_hook] qcom hw irq wakeup (504) not implemented.\n");
		return -EINVAL;
	default:
		pr_debug("[data_wakeup_hook] unknown nla type=%d.\n", nla_type);
		return -EINVAL;
	}
}

int data_wakeup_hook_init(void)
{
	int ret;

	memset(&s_irq_data_wakeup, 0, sizeof(s_irq_data_wakeup));

	ret = register_kprobe(&kp_pm_system_irq_wakeup);
	if (ret < 0) {
		pr_warn("[data_wakeup_hook] register pm_system_irq_wakeup kprobe failed with %d\n", ret);
		return 0;
	}
	kp_pm_wakeup_registered = true;

	ret = nf_register_net_hooks(&init_net, my_nf_hook_ops, ARRAY_SIZE(my_nf_hook_ops));
	if (ret < 0) {
		pr_err("[data_wakeup_hook] module failed to init netfilter (%d)!\n", ret);
		unregister_kprobe(&kp_pm_system_irq_wakeup);
		kp_pm_wakeup_registered = false;
		return ret;
	}
	nf_hooks_registered = true;

	pr_info("[data_wakeup_hook] module init successfully!\n");
	return 0;
}

void data_wakeup_hook_fini(void)
{
	if (nf_hooks_registered) {
		nf_unregister_net_hooks(&init_net, my_nf_hook_ops, ARRAY_SIZE(my_nf_hook_ops));
		nf_hooks_registered = false;
	}
	if (kp_pm_wakeup_registered) {
		unregister_kprobe(&kp_pm_system_irq_wakeup);
		kp_pm_wakeup_registered = false;
	}
}
