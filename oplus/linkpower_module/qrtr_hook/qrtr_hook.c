/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 *
 * SM8250 5.15 adaptation:
 *   Probe qrtr_print_wakeup_reason at function entry (offset 0) instead of
 *   SM8550 hardcoded offsets (0x134 / 0x184) and register indices (x24 / x6).
 *   Decode QRTR v1/v2 headers directly from arg0 (const void *data) and resolve
 *   service_id via exported qrtr_get_service_id() under rcu_read_lock(),
 *   matching PHB110 16-bit QMI msg_id extraction.
 *   Missing kprobe target is handled gracefully without failing module init.
 */

#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include "../linkpower_netlink/linkpower_netlink.h"

extern int qrtr_get_service_id(unsigned int node_id, unsigned int port_id);

#define QRTR_PRINT_WAKEUP_REASON_NAME "qrtr_print_wakeup_reason"
#define QRTR_PROTO_VER_1 1
#define QRTR_PROTO_VER_2 3
#define QRTR_PORT_CTRL   0xfffffffeU

struct lp_qrtr_hdr_v1 {
	__le32 version;
	__le32 type;
	__le32 src_node_id;
	__le32 src_port_id;
	__le32 confirm_rx;
	__le32 size;
	__le32 dst_node_id;
	__le32 dst_port_id;
} __packed;

struct lp_qrtr_hdr_v2 {
	u8 version;
	u8 type;
	u8 flags;
	u8 optlen;
	__le32 size;
	__le16 src_node_id;
	__le16 src_port_id;
	__le16 dst_node_id;
	__le16 dst_port_id;
} __packed;

#define QRTR_WAKEUP_ARRAY_LEN 30
struct qrtr_wakeup_st {
	uint16_t service_id;
	uint16_t msg_id;
	uint32_t count;
};

static struct qrtr_wakeup_st qrtr_wakeup_array[QRTR_WAKEUP_ARRAY_LEN];
static DEFINE_SPINLOCK(qrtr_wakeup_lock);
static bool kp_qrtr_registered;

static int handler_qrtr_print_wakeup_reason(struct kprobe *kp, struct pt_regs *regs)
{
	const u8 *data = (const u8 *)regs->regs[0];
	unsigned int ver, size, src_node, src_port, dst_node, dst_port;
	size_t hdrlen;
	int service_id;
	u64 preview = 0;
	u32 preview_lo, preview_hi;
	u16 msg_id;
	unsigned long flags;
	bool array_overflow = true;
	int i;

	if (!data)
		return 0;

	ver = data[0];
	switch (ver) {
	case QRTR_PROTO_VER_1: {
		const struct lp_qrtr_hdr_v1 *v1 = (const struct lp_qrtr_hdr_v1 *)data;

		hdrlen = sizeof(*v1);
		src_node = le32_to_cpu(v1->src_node_id);
		src_port = le32_to_cpu(v1->src_port_id);
		dst_node = le32_to_cpu(v1->dst_node_id);
		dst_port = le32_to_cpu(v1->dst_port_id);
		size = le32_to_cpu(v1->size);
		break;
	}
	case QRTR_PROTO_VER_2: {
		const struct lp_qrtr_hdr_v2 *v2 = (const struct lp_qrtr_hdr_v2 *)data;

		hdrlen = sizeof(*v2) + v2->optlen;
		src_node = le16_to_cpu(v2->src_node_id);
		src_port = le16_to_cpu(v2->src_port_id);
		dst_node = le16_to_cpu(v2->dst_node_id);
		dst_port = le16_to_cpu(v2->dst_port_id);
		if (src_port == (u16)QRTR_PORT_CTRL)
			src_port = QRTR_PORT_CTRL;
		if (dst_port == (u16)QRTR_PORT_CTRL)
			dst_port = QRTR_PORT_CTRL;
		size = le32_to_cpu(v2->size);
		break;
	}
	default:
		return 0;
	}

	rcu_read_lock();
	service_id = qrtr_get_service_id(src_node, src_port);
	if (service_id < 0)
		service_id = qrtr_get_service_id(dst_node, dst_port);
	rcu_read_unlock();

	if (size > sizeof(preview))
		size = sizeof(preview);
	memcpy(&preview, data + hdrlen, size);

	preview_lo = (u32)preview;
	preview_hi = (u32)(preview >> 32);
	/* QMI header: cntl_flag(1B) + txn_id(2B) + msg_id(2B LE) */
	msg_id = (u16)(((preview_hi & 0xffU) << 8) | ((preview_lo >> 24) & 0xffU));

	if (service_id < 0 || (service_id & 0xffff0000) != 0 || msg_id == 0) {
		pr_debug("[qrtr_hook] skip invalid format svc=0x%x preview=[0x%08x 0x%08x]\n",
			 service_id, preview_lo, preview_hi);
		return 0;
	}

	spin_lock_irqsave(&qrtr_wakeup_lock, flags);
	for (i = 0; i < QRTR_WAKEUP_ARRAY_LEN; i++) {
		if (qrtr_wakeup_array[i].service_id == (u16)service_id &&
		    qrtr_wakeup_array[i].msg_id == msg_id) {
			qrtr_wakeup_array[i].count++;
			array_overflow = false;
			break;
		}
		if (qrtr_wakeup_array[i].service_id == 0 &&
		    qrtr_wakeup_array[i].msg_id == 0) {
			qrtr_wakeup_array[i].service_id = (u16)service_id;
			qrtr_wakeup_array[i].msg_id = msg_id;
			qrtr_wakeup_array[i].count = 1;
			array_overflow = false;
			break;
		}
	}
	spin_unlock_irqrestore(&qrtr_wakeup_lock, flags);

	if (array_overflow)
		pr_info("[qrtr_hook] service_id=0x%x msg_id=0x%x, array overflow!\n",
			service_id, msg_id);
	else
		pr_info("[qrtr_hook] service_id=0x%x msg_id=0x%x\n",
			service_id, msg_id);

	return 0;
}

static struct kprobe kp_qrtr_print_wakeup_reason = {
	.symbol_name = QRTR_PRINT_WAKEUP_REASON_NAME,
	.pre_handler = handler_qrtr_print_wakeup_reason,
	.offset = 0,
};

static int request_qrtr_wakeup(void)
{
	struct qrtr_wakeup_st msg_buf[QRTR_WAKEUP_ARRAY_LEN];
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&qrtr_wakeup_lock, flags);
	memcpy(msg_buf, qrtr_wakeup_array, sizeof(msg_buf));
	memset(qrtr_wakeup_array, 0, sizeof(qrtr_wakeup_array));
	spin_unlock_irqrestore(&qrtr_wakeup_lock, flags);

	ret = netlink_send_to_user(NETLINK_RESPONSE_QRTR_WAKEUP,
				   (char *)msg_buf, sizeof(msg_buf));
	if (ret < 0)
		pr_err("[qrtr_hook] request_qrtr_wakeup failed, netlink_send_to_user ret=%d.\n", ret);

	pr_info("[qrtr_hook] request and reset qrtr wakeup!\n");
	return ret;
}

int qrtr_hook_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info)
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
	case NETLINK_REQUEST_QRTR_WAKEUP:
		return request_qrtr_wakeup();
	default:
		pr_debug("[qrtr_hook] unknown nla type=%d.\n", nla_type);
		return -EINVAL;
	}
}

int qrtr_hook_init(void)
{
	int ret;

	memset(qrtr_wakeup_array, 0, sizeof(qrtr_wakeup_array));

	ret = register_kprobe(&kp_qrtr_print_wakeup_reason);
	if (ret < 0) {
		pr_warn("[qrtr_hook] register %s kprobe failed with %d (continuing without QRTR wakeup stats)\n",
			QRTR_PRINT_WAKEUP_REASON_NAME, ret);
		kp_qrtr_registered = false;
	} else {
		kp_qrtr_registered = true;
	}

	pr_info("[qrtr_hook] module init successfully!\n");
	return 0;
}

void qrtr_hook_fini(void)
{
	if (kp_qrtr_registered) {
		unregister_kprobe(&kp_qrtr_print_wakeup_reason);
		kp_qrtr_registered = false;
	}
}
