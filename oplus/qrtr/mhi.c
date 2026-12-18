// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 *
 * QRTR over MHI (IPCR) transport for the SM8250 + SDX55M 5.15 port.
 *
 * Derived from the QTI msm-5.15 qrtr-mhi driver that was shipped as
 * /vendor/lib/modules/5.15/qrtr_mhi.ko, with these SM8250 changes:
 *  - UL ring full (-EAGAIN) no longer drops the packet after ~10 ms of
 *    retries: the sender waits for UL completions to free a descriptor,
 *    bounded by ul_wait_ms, like the stock 4.19 driver that blocked each
 *    packet until the modem consumed it. On final failure the skb and its
 *    socket reference are released instead of leaked.
 *  - qcom,net-id / qcom,low-latency are read from the stock DT node
 *    mhi_devices/<child with mhi,chan = channel> under the controller, so
 *    the modem gets net-id 3 as on stock instead of the AUTO fallback.
 *  - The AP's unsolicited HELLO is held until the modem's own HELLO arrives
 *    (bounded by hello_defer_ms): SDX55 only publishes RFS/5003 on node 2,
 *    and then DMS/NAS/UIM on node 3, when its router initiates the HELLO.
 *  - The first ctrl_log_max control packets per direction, and the first
 *    packet of each data flow, crossing IPCR are logged, and UL waits/drops
 *    are counted, to trace the modem HELLO / service sync control plane.
 */

#include <linux/jiffies.h>
#include <linux/mhi.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/qrtr.h>
#include <linux/skbuff.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <net/sock.h>

#include "qrtr.h"

static unsigned int ul_wait_ms = 3000;
module_param(ul_wait_ms, uint, 0644);
MODULE_PARM_DESC(ul_wait_ms, "Max wait (ms) for a free IPCR UL descriptor before dropping a packet");

static unsigned int hello_defer_ms = 5000;
module_param(hello_defer_ms, uint, 0644);
MODULE_PARM_DESC(hello_defer_ms, "Hold the AP's unsolicited IPCR HELLO until the modem says HELLO, at most this long (ms, 0=send at once)");

static unsigned int ctrl_log_max = 400;
module_param(ctrl_log_max, uint, 0644);
MODULE_PARM_DESC(ctrl_log_max, "Log the first N IPCR control packets per direction and link (0=off)");

static unsigned int flow_log_max = 64;
module_param(flow_log_max, uint, 0644);
MODULE_PARM_DESC(flow_log_max, "Log the first packet of up to N distinct IPCR data flows per link (0=off)");

static unsigned int data_log_max;
module_param(data_log_max, uint, 0644);
MODULE_PARM_DESC(data_log_max, "Log the QMI header of the first N IPCR data packets per direction and link (0=off)");

static unsigned long tx_pkts;
module_param(tx_pkts, ulong, 0444);
static unsigned long tx_ring_full;
module_param(tx_ring_full, ulong, 0444);
static unsigned long tx_drops;
module_param(tx_drops, ulong, 0444);
static unsigned int tx_max_wait_ms;
module_param(tx_max_wait_ms, uint, 0444);
static unsigned long rx_pkts;
module_param(rx_pkts, ulong, 0444);

struct qrtr_mhi_dev {
	struct qrtr_endpoint ep;
	struct mhi_device *mhi_dev;
	struct device *dev;
	struct completion prepared;
	wait_queue_head_t ul_wq;
	atomic_t rx_logged;
	atomic_t tx_logged;
	atomic_t rx_data_logged;
	atomic_t tx_data_logged;
	atomic_t rx_first;
	spinlock_t flow_lock;
	unsigned int nr_flows;
	u64 flows[64];
	spinlock_t hello_lock;
	struct sk_buff *held_hello;
	unsigned long hello_held_at;
	struct delayed_work hello_work;
	bool rx_hello_seen;
	bool dead;
};

static const char * const qrtr_mhi_type_names[] = {
	[QRTR_TYPE_DATA] = "DATA",
	[QRTR_TYPE_HELLO] = "HELLO",
	[QRTR_TYPE_BYE] = "BYE",
	[QRTR_TYPE_NEW_SERVER] = "NEW_SERVER",
	[QRTR_TYPE_DEL_SERVER] = "DEL_SERVER",
	[QRTR_TYPE_DEL_CLIENT] = "DEL_CLIENT",
	[QRTR_TYPE_RESUME_TX] = "RESUME_TX",
	[QRTR_TYPE_EXIT] = "EXIT",
	[QRTR_TYPE_PING] = "PING",
	[QRTR_TYPE_NEW_LOOKUP] = "NEW_LOOKUP",
	[QRTR_TYPE_DEL_LOOKUP] = "DEL_LOOKUP",
};

struct qrtr_mhi_pkt_info {
	u32 type;
	u32 src_node, src_port, dst_node, dst_port;
	const struct qrtr_ctrl_pkt *ctrl;
	const u8 *payload;
	size_t payload_len;
};

/* Mirrors struct qrtr_hdr_v1 / qrtr_hdr_v2 (version byte 3) in af_qrtr.c. */
static bool qrtr_mhi_parse(const void *data, size_t len,
			   struct qrtr_mhi_pkt_info *pi)
{
	const u8 *p = data;
	size_t hdrlen;

	if (len < 16)
		return false;

	if (p[0] == 1) {
		const __le32 *v1 = data;

		hdrlen = 32;
		if (len < hdrlen)
			return false;
		pi->type = le32_to_cpu(v1[1]);
		pi->src_node = le32_to_cpu(v1[2]);
		pi->src_port = le32_to_cpu(v1[3]);
		pi->dst_node = le32_to_cpu(v1[6]);
		pi->dst_port = le32_to_cpu(v1[7]);
	} else if (p[0] == 3) {	/* QRTR_PROTO_VER_2 */
		const __le16 *v2 = (const __le16 *)(p + 8);

		hdrlen = 16 + p[3] * 4;
		pi->type = p[1];
		pi->src_node = le16_to_cpu(v2[0]);
		pi->src_port = le16_to_cpu(v2[1]);
		pi->dst_node = le16_to_cpu(v2[2]);
		pi->dst_port = le16_to_cpu(v2[3]);
	} else {
		return false;
	}

	pi->payload = p + hdrlen;
	pi->payload_len = len > hdrlen ? len - hdrlen : 0;
	pi->ctrl = (pi->type != QRTR_TYPE_DATA &&
		    len >= hdrlen + sizeof(*pi->ctrl)) ? (const void *)(p + hdrlen) : NULL;
	return true;
}

static bool qrtr_mhi_new_flow(struct qrtr_mhi_dev *qdev, bool rx,
			      const struct qrtr_mhi_pkt_info *pi)
{
	u64 key = ((u64)rx << 63) | ((u64)(pi->src_node & 0xff) << 48) |
		  ((u64)(pi->src_port & 0xffff) << 32) |
		  ((u64)(pi->dst_node & 0xff) << 16) | (pi->dst_port & 0xffff);
	unsigned long flags;
	bool added = false;
	unsigned int i, max = min_t(unsigned int, READ_ONCE(flow_log_max),
				    ARRAY_SIZE(qdev->flows));

	spin_lock_irqsave(&qdev->flow_lock, flags);
	for (i = 0; i < qdev->nr_flows; i++)
		if (qdev->flows[i] == key)
			goto out;
	if (qdev->nr_flows < max) {
		qdev->flows[qdev->nr_flows++] = key;
		added = true;
	}
out:
	spin_unlock_irqrestore(&qdev->flow_lock, flags);
	return added;
}

static void qrtr_mhi_log_pkt(struct qrtr_mhi_dev *qdev, bool rx,
			     const void *data, size_t len)
{
	const char *dir = rx ? "rx" : "tx";
	struct qrtr_mhi_pkt_info pi;
	const struct qrtr_ctrl_pkt *c;
	const char *name;

	if (rx && atomic_inc_return(&qdev->rx_first) == 1)
		dev_info(qdev->dev, "ipcr rx first len=%zu %*ph\n", len,
			 (int)min_t(size_t, len, 48), data);

	if (!qrtr_mhi_parse(data, len, &pi))
		return;

	if (pi.type == QRTR_TYPE_DATA) {
		if (pi.payload_len >= 7 &&
		    atomic_inc_return(rx ? &qdev->rx_data_logged : &qdev->tx_data_logged) <=
		    READ_ONCE(data_log_max)) {
			const u8 *q = pi.payload;

			dev_info(qdev->dev,
				 "ipcr %s QMI %u:%x->%u:%x t=%u txn=%u msg=0x%x len=%u %*ph\n",
				 dir, pi.src_node, pi.src_port, pi.dst_node, pi.dst_port,
				 q[0], q[1] | (q[2] << 8), q[3] | (q[4] << 8),
				 q[5] | (q[6] << 8),
				 (int)min_t(size_t, pi.payload_len - 7, 24), q + 7);
			return;
		}
		if (READ_ONCE(flow_log_max) && qrtr_mhi_new_flow(qdev, rx, &pi))
			dev_info(qdev->dev, "ipcr %s DATA flow %u:%x->%u:%x len=%zu\n",
				 dir, pi.src_node, pi.src_port, pi.dst_node,
				 pi.dst_port, len);
		return;
	}

	if (atomic_inc_return(rx ? &qdev->rx_logged : &qdev->tx_logged) >
	    READ_ONCE(ctrl_log_max))
		return;

	name = pi.type < ARRAY_SIZE(qrtr_mhi_type_names) &&
	       qrtr_mhi_type_names[pi.type] ? qrtr_mhi_type_names[pi.type] : "?";
	c = pi.ctrl;

	switch (pi.type) {
	case QRTR_TYPE_NEW_SERVER:
	case QRTR_TYPE_DEL_SERVER:
	case QRTR_TYPE_NEW_LOOKUP:
	case QRTR_TYPE_DEL_LOOKUP:
		if (c) {
			dev_info(qdev->dev,
				 "ipcr %s %s %u:%x->%u:%x svc=0x%x inst=0x%x @%u:%x\n",
				 dir, name, pi.src_node, pi.src_port,
				 pi.dst_node, pi.dst_port,
				 le32_to_cpu(c->server.service),
				 le32_to_cpu(c->server.instance),
				 le32_to_cpu(c->server.node),
				 le32_to_cpu(c->server.port));
			return;
		}
		break;
	case QRTR_TYPE_DEL_CLIENT:
	case QRTR_TYPE_BYE:
		if (c) {
			dev_info(qdev->dev,
				 "ipcr %s %s %u:%x->%u:%x client=%u:%x\n",
				 dir, name, pi.src_node, pi.src_port,
				 pi.dst_node, pi.dst_port,
				 le32_to_cpu(c->client.node),
				 le32_to_cpu(c->client.port));
			return;
		}
		break;
	}

	dev_info(qdev->dev, "ipcr %s %s %u:%x->%u:%x\n", dir, name,
		 pi.src_node, pi.src_port, pi.dst_node, pi.dst_port);
}

static struct sk_buff *qrtr_mhi_take_held_hello(struct qrtr_mhi_dev *qdev,
						bool rx_hello)
{
	struct sk_buff *skb;
	unsigned long flags;

	spin_lock_irqsave(&qdev->hello_lock, flags);
	if (rx_hello)
		WRITE_ONCE(qdev->rx_hello_seen, true);
	skb = qdev->held_hello;
	qdev->held_hello = NULL;
	spin_unlock_irqrestore(&qdev->hello_lock, flags);
	return skb;
}

/*
 * SDX55 publishes RFS/5003 on node 2 (and then the cellular services on node 3)
 * only when its router sends the first HELLO itself. If the AP's unsolicited
 * HELLO from qrtr_endpoint_register() reaches it first, it answers with a
 * directed HELLO and node 2 never registers RFS. Release the held AP HELLO
 * as the answer to the modem's HELLO, before that HELLO is posted to the
 * QRTR core, so it still precedes the nameservice announcements.
 */
static void qrtr_mhi_rx_hello_check(struct qrtr_mhi_dev *qdev,
				    const void *data, size_t len)
{
	struct qrtr_mhi_pkt_info pi;
	unsigned long flags;
	struct sk_buff *skb;
	int rc;

	if (!qrtr_mhi_parse(data, len, &pi) || pi.type != QRTR_TYPE_HELLO)
		return;

	skb = qrtr_mhi_take_held_hello(qdev, true);
	if (!skb)
		return;

	cancel_delayed_work(&qdev->hello_work);
	if (skb->sk)
		sock_hold(skb->sk);
	rc = mhi_queue_skb(qdev->mhi_dev, DMA_TO_DEVICE, skb, skb->len, MHI_EOT);
	dev_info(qdev->dev, "ipcr AP HELLO released on modem HELLO (dst %u) after %u ms rc=%d\n",
		 pi.dst_node, jiffies_to_msecs(jiffies - qdev->hello_held_at), rc);
	if (!rc) {
		WRITE_ONCE(tx_pkts, tx_pkts + 1);
		return;
	}
	if (skb->sk)
		sock_put(skb->sk);
	/* Ring busy: let the worker send it with the blocking UL path. */
	spin_lock_irqsave(&qdev->hello_lock, flags);
	if (!qdev->held_hello && !qdev->dead) {
		qdev->held_hello = skb;
		skb = NULL;
	}
	spin_unlock_irqrestore(&qdev->hello_lock, flags);
	if (skb)
		kfree_skb(skb);
	else
		schedule_delayed_work(&qdev->hello_work, 0);
}

/* From MHI to QRTR */
static void qcom_mhi_qrtr_dl_callback(struct mhi_device *mhi_dev,
				      struct mhi_result *mhi_res)
{
	struct qrtr_mhi_dev *qdev = dev_get_drvdata(&mhi_dev->dev);
	int rc;

	if (!qdev || mhi_res->transaction_status)
		return;

	WRITE_ONCE(rx_pkts, rx_pkts + 1);
	qrtr_mhi_log_pkt(qdev, true, mhi_res->buf_addr, mhi_res->bytes_xferd);
	if (!READ_ONCE(qdev->rx_hello_seen))
		qrtr_mhi_rx_hello_check(qdev, mhi_res->buf_addr, mhi_res->bytes_xferd);

	rc = qrtr_endpoint_post(&qdev->ep, mhi_res->buf_addr,
				mhi_res->bytes_xferd);
	if (rc == -EINVAL)
		dev_err(qdev->dev, "invalid ipcrouter packet\n");
}

/* From QRTR to MHI */
static void qcom_mhi_qrtr_ul_callback(struct mhi_device *mhi_dev,
				      struct mhi_result *mhi_res)
{
	struct qrtr_mhi_dev *qdev = dev_get_drvdata(&mhi_dev->dev);
	struct sk_buff *skb = mhi_res->buf_addr;

	if (skb->sk)
		sock_put(skb->sk);
	consume_skb(skb);

	if (qdev)
		wake_up(&qdev->ul_wq);
}

static bool qrtr_mhi_ul_ready(struct qrtr_mhi_dev *qdev)
{
	return READ_ONCE(qdev->dead) ||
	       !mhi_queue_is_full(qdev->mhi_dev, DMA_TO_DEVICE);
}

/* Send data over MHI; always consumes @skb. */
static int qrtr_mhi_xmit(struct qrtr_mhi_dev *qdev, struct sk_buff *skb)
{
	unsigned long start = jiffies;
	unsigned long deadline = start + msecs_to_jiffies(ul_wait_ms);
	bool waited = false;
	unsigned int waited_ms;
	long left;
	int rc;

	rc = wait_for_completion_interruptible(&qdev->prepared);
	if (!rc && READ_ONCE(qdev->dead))
		rc = -ENODEV;
	if (!rc)
		rc = skb_linearize(skb);
	if (rc)
		goto free_skb;

	/* Log before queueing: the UL completion may free skb at any time. */
	qrtr_mhi_log_pkt(qdev, false, skb->data, skb->len);

	for (;;) {
		if (skb->sk)
			sock_hold(skb->sk);
		rc = mhi_queue_skb(qdev->mhi_dev, DMA_TO_DEVICE, skb, skb->len,
				   MHI_EOT);
		if (!rc)
			break;
		if (skb->sk)
			sock_put(skb->sk);
		if (rc != -EAGAIN)
			goto drop;

		if (!waited) {
			waited = true;
			WRITE_ONCE(tx_ring_full, tx_ring_full + 1);
		}
		left = (long)deadline - (long)jiffies;
		if (left <= 0)
			goto drop;
		left = wait_event_killable_timeout(qdev->ul_wq,
						   qrtr_mhi_ul_ready(qdev), left);
		if (left < 0) {
			rc = left;
			goto drop;
		}
		if (READ_ONCE(qdev->dead)) {
			rc = -ENODEV;
			goto drop;
		}
	}

	WRITE_ONCE(tx_pkts, tx_pkts + 1);
	if (waited) {
		waited_ms = jiffies_to_msecs(jiffies - start);
		if (waited_ms > READ_ONCE(tx_max_wait_ms))
			WRITE_ONCE(tx_max_wait_ms, waited_ms);
		dev_info_ratelimited(qdev->dev, "ipcr tx queued after %u ms ring-full wait\n",
				     waited_ms);
	}
	return 0;

drop:
	WRITE_ONCE(tx_drops, tx_drops + 1);
	{
		struct qrtr_mhi_pkt_info pi = { .type = U32_MAX };

		qrtr_mhi_parse(skb->data, skb->len, &pi);
		dev_warn_ratelimited(qdev->dev,
				     "ipcr tx drop rc=%d type=%u %u:%x->%u:%x after %u ms (drops=%lu)\n",
				     rc, pi.type, pi.src_node, pi.src_port,
				     pi.dst_node, pi.dst_port,
				     jiffies_to_msecs(jiffies - start), tx_drops);
	}
free_skb:
	kfree_skb(skb);
	return rc;
}

static void qrtr_mhi_hello_timeout(struct work_struct *work)
{
	struct qrtr_mhi_dev *qdev = container_of(to_delayed_work(work),
						 struct qrtr_mhi_dev, hello_work);
	struct sk_buff *skb = qrtr_mhi_take_held_hello(qdev, false);

	if (!skb)
		return;
	if (!READ_ONCE(qdev->rx_hello_seen))
		dev_warn(qdev->dev, "ipcr no modem HELLO within %u ms; sending AP HELLO\n",
			 jiffies_to_msecs(jiffies - qdev->hello_held_at));
	qrtr_mhi_xmit(qdev, skb);
}

static int qcom_mhi_qrtr_send(struct qrtr_endpoint *ep, struct sk_buff *skb)
{
	struct qrtr_mhi_dev *qdev = container_of(ep, struct qrtr_mhi_dev, ep);
	unsigned int defer_ms = READ_ONCE(hello_defer_ms);
	struct qrtr_mhi_pkt_info pi;
	unsigned long flags;
	bool held = false;

	if (defer_ms && !READ_ONCE(qdev->rx_hello_seen) &&
	    qrtr_mhi_parse(skb->data, skb->len, &pi) &&
	    pi.type == QRTR_TYPE_HELLO) {
		spin_lock_irqsave(&qdev->hello_lock, flags);
		if (!qdev->rx_hello_seen && !qdev->held_hello && !qdev->dead) {
			qdev->held_hello = skb;
			qdev->hello_held_at = jiffies;
			held = true;
		}
		spin_unlock_irqrestore(&qdev->hello_lock, flags);
		if (held) {
			qrtr_mhi_log_pkt(qdev, false, skb->data, skb->len);
			dev_info(qdev->dev, "ipcr holding AP HELLO until modem HELLO (max %u ms)\n",
				 defer_ms);
			schedule_delayed_work(&qdev->hello_work, msecs_to_jiffies(defer_ms));
			return 0;
		}
	}
	return qrtr_mhi_xmit(qdev, skb);
}

static struct device_node *qrtr_mhi_find_dt_node(struct mhi_device *mhi_dev)
{
	struct device *cdev = mhi_dev->mhi_cntrl->cntrl_dev;
	struct device_node *devs, *child;
	const char *chan;

	if (!cdev || !cdev->of_node)
		return NULL;

	devs = of_get_child_by_name(cdev->of_node, "mhi_devices");
	if (!devs)
		return NULL;

	for_each_available_child_of_node(devs, child) {
		if (!of_property_read_string(child, "mhi,chan", &chan) &&
		    mhi_dev->name && !strcmp(chan, mhi_dev->name))
			break;
	}
	of_node_put(devs);
	return child;
}

static void qrtr_mhi_of_parse(struct mhi_device *mhi_dev,
			      u32 *net_id, bool *rt)
{
	struct mhi_controller *mhi_cntrl = mhi_dev->mhi_cntrl;
	struct device_node *np;
	struct pci_dev *pci_device;
	u32 dev_id, nid;

	*net_id = QRTR_EP_NET_ID_AUTO;
	*rt = false;

	/* Stock SM8250 DT: <mhi controller>/mhi_devices/mhi_qrtr */
	np = qrtr_mhi_find_dt_node(mhi_dev);
	if (np) {
		if (!of_property_read_u32(np, "qcom,net-id", &nid))
			*net_id = nid;
		*rt = of_property_read_bool(np, "qcom,low-latency");
		of_node_put(np);
		return;
	}

	/* msm-5.15 style DT: standalone qcom,qrtr-mhi node keyed by dev-id */
	np = of_find_compatible_node(NULL, NULL, "qcom,qrtr-mhi");
	if (!np)
		return;

	if (!of_property_read_u32(np, "qcom,dev-id", &dev_id) &&
	    dev_is_pci(mhi_cntrl->cntrl_dev)) {
		pci_device = to_pci_dev(mhi_cntrl->cntrl_dev);
		if (pci_device->device == dev_id) {
			if (!of_property_read_u32(np, "qcom,net-id", &nid))
				*net_id = nid;
			*rt = of_property_read_bool(np, "qcom,low-latency");
		}
	}
	of_node_put(np);
}

static int qcom_mhi_qrtr_probe(struct mhi_device *mhi_dev,
			       const struct mhi_device_id *id)
{
	struct qrtr_mhi_dev *qdev;
	u32 net_id;
	bool rt;
	int rc;

	qdev = devm_kzalloc(&mhi_dev->dev, sizeof(*qdev), GFP_KERNEL);
	if (!qdev)
		return -ENOMEM;

	qdev->mhi_dev = mhi_dev;
	qdev->dev = &mhi_dev->dev;
#ifdef CONFIG_OPLUS_POWERINFO_STANDBY_DEBUG
	qdev->ep.dev = &mhi_dev->dev;
#endif
	qdev->ep.xmit = qcom_mhi_qrtr_send;
	init_completion(&qdev->prepared);
	init_waitqueue_head(&qdev->ul_wq);
	spin_lock_init(&qdev->flow_lock);
	spin_lock_init(&qdev->hello_lock);
	INIT_DELAYED_WORK(&qdev->hello_work, qrtr_mhi_hello_timeout);

	dev_set_drvdata(&mhi_dev->dev, qdev);

	qrtr_mhi_of_parse(mhi_dev, &net_id, &rt);

	rc = qrtr_endpoint_register(&qdev->ep, net_id, rt, NULL);
	if (rc)
		return rc;

	/* start channels */
	rc = mhi_prepare_for_transfer(mhi_dev);
	if (rc) {
		WRITE_ONCE(qdev->dead, true);
		complete_all(&qdev->prepared);
		cancel_delayed_work_sync(&qdev->hello_work);
		kfree_skb(qrtr_mhi_take_held_hello(qdev, false));
		qrtr_endpoint_unregister(&qdev->ep);
		dev_set_drvdata(&mhi_dev->dev, NULL);
		return rc;
	}

	complete_all(&qdev->prepared);
	dev_info(qdev->dev, "qrtr_mhi: IPCR up net_id=%u rt=%d ul_wait_ms=%u hello_defer_ms=%u ctrl_log_max=%u\n",
		 net_id, rt, ul_wait_ms, hello_defer_ms, ctrl_log_max);

	return 0;
}

static void qcom_mhi_qrtr_remove(struct mhi_device *mhi_dev)
{
	struct qrtr_mhi_dev *qdev = dev_get_drvdata(&mhi_dev->dev);

	WRITE_ONCE(qdev->dead, true);
	wake_up_all(&qdev->ul_wq);
	cancel_delayed_work_sync(&qdev->hello_work);
	kfree_skb(qrtr_mhi_take_held_hello(qdev, false));
	qrtr_endpoint_unregister(&qdev->ep);
	mhi_unprepare_from_transfer(mhi_dev);
	dev_set_drvdata(&mhi_dev->dev, NULL);
	dev_info(&mhi_dev->dev,
		 "qrtr_mhi: IPCR down tx=%lu ring_full=%lu drops=%lu max_wait=%ums rx=%lu\n",
		 tx_pkts, tx_ring_full, tx_drops, tx_max_wait_ms, rx_pkts);
}

static const struct mhi_device_id qcom_mhi_qrtr_id_table[] = {
	{ .chan = "IPCR" },
	{}
};
MODULE_DEVICE_TABLE(mhi, qcom_mhi_qrtr_id_table);

static struct mhi_driver qcom_mhi_qrtr_driver = {
	.probe = qcom_mhi_qrtr_probe,
	.remove = qcom_mhi_qrtr_remove,
	.dl_xfer_cb = qcom_mhi_qrtr_dl_callback,
	.ul_xfer_cb = qcom_mhi_qrtr_ul_callback,
	.id_table = qcom_mhi_qrtr_id_table,
	.driver = {
		.name = "qcom_mhi_qrtr",
	},
};

module_mhi_driver(qcom_mhi_qrtr_driver);

MODULE_AUTHOR("Chris Lew <clew@codeaurora.org>");
MODULE_AUTHOR("Manivannan Sadhasivam <manivannan.sadhasivam@linaro.org>");
MODULE_DESCRIPTION("Qualcomm IPC-Router MHI interface driver");
MODULE_LICENSE("GPL v2");
