// SPDX-License-Identifier: GPL-2.0-or-later
/* MHI Network driver - Network over MHI bus
 *
 * Copyright (C) 2020 Linaro Ltd <loic.poulain@linaro.org>
 */

#include <linux/debugfs.h>
#include <linux/if_arp.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/mhi.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/suspend.h>
#include <linux/uaccess.h>
#include <linux/u64_stats_sync.h>
#include "msm_rmnet.h"

#define MHI_NET_MIN_MTU		ETH_MIN_MTU
#define MHI_NET_MAX_MTU		0xffff
#define MHI_NET_DEFAULT_MTU	0x4000

struct mhi_net_stats {
	u64_stats_t rx_packets;
	u64_stats_t rx_bytes;
	u64_stats_t rx_errors;
	u64_stats_t tx_packets;
	u64_stats_t tx_bytes;
	u64_stats_t tx_errors;
	u64_stats_t tx_dropped;
	struct u64_stats_sync tx_syncp;
	struct u64_stats_sync rx_syncp;
};

struct mhi_net_dev {
	struct mhi_device *mdev;
	struct net_device *ndev;
	struct sk_buff *skbagg_head;
	struct sk_buff *skbagg_tail;
	struct delayed_work rx_refill;
	struct mhi_net_stats stats;
	struct mutex wake_lock;
	int wake;
	struct notifier_block pm_nb;
	bool suspend_released;
	u32 rx_queue_sz;
	int msg_enable;
	unsigned int mru;
};

static unsigned int fx3_sleep_off_cnt;
static unsigned int fx3_sleep_on_cnt;
static int fx3_wake_held;
module_param(fx3_sleep_off_cnt, uint, 0444);
MODULE_PARM_DESC(fx3_sleep_off_cnt, "Count of RMNET_IOCTL_SET_SLEEP_STATE(0) LPM-disable votes");
module_param(fx3_sleep_on_cnt, uint, 0444);
MODULE_PARM_DESC(fx3_sleep_on_cnt, "Count of RMNET_IOCTL_SET_SLEEP_STATE(1) LPM-enable releases");
module_param(fx3_wake_held, int, 0444);
MODULE_PARM_DESC(fx3_wake_held, "Current MHI wake vote held by fx3_mhi_net");
static unsigned int fx3_pm_suspend_cnt;
static unsigned int fx3_pm_resume_cnt;
module_param(fx3_pm_suspend_cnt, uint, 0444);
MODULE_PARM_DESC(fx3_pm_suspend_cnt, "Count of PM_SUSPEND_PREPARE wake releases");
module_param(fx3_pm_resume_cnt, uint, 0444);
MODULE_PARM_DESC(fx3_pm_resume_cnt, "Count of PM_POST_SUSPEND wake re-acquires");

struct mhi_device_info {
	const char *netname;
};

#define FX3_TX_TRACE_ENTRIES 1024
#define FX3_TX_TRACE_BYTES 64

struct fx3_tx_trace_entry {
	u64 seq;
	unsigned long jiffies;
	u32 len;
	u32 data_len;
	u32 gso_type;
	u16 gso_size;
	u16 protocol;
	u8 ip_summed;
	u8 nr_frags;
	u8 flags;
	u8 head_len;
	u8 head[FX3_TX_TRACE_BYTES];
};

static struct fx3_tx_trace_entry fx3_tx_trace[FX3_TX_TRACE_ENTRIES];
static DEFINE_SPINLOCK(fx3_tx_trace_lock);
static u64 fx3_tx_enqueue_seq;
static u64 fx3_tx_complete_seq;
static unsigned int fx3_tx_nonlinear_cnt;
static unsigned int fx3_tx_gso_cnt;
static unsigned int fx3_tx_csum_partial_cnt;
static unsigned int fx3_tx_frag_list_cnt;
module_param(fx3_tx_nonlinear_cnt, uint, 0444);
module_param(fx3_tx_gso_cnt, uint, 0444);
module_param(fx3_tx_csum_partial_cnt, uint, 0444);
module_param(fx3_tx_frag_list_cnt, uint, 0444);
static bool fx3_tx_trace_enabled;
module_param(fx3_tx_trace_enabled, bool, 0644);
MODULE_PARM_DESC(fx3_tx_trace_enabled, "Enable TX hot-path trace capture (default false)");

static void fx3_trace_tx(struct sk_buff *skb)
{
	struct fx3_tx_trace_entry *e;
	unsigned long flags;
	u64 seq;

	if (!READ_ONCE(fx3_tx_trace_enabled))
		return;

	spin_lock_irqsave(&fx3_tx_trace_lock, flags);
	seq = ++fx3_tx_enqueue_seq;
	e = &fx3_tx_trace[(seq - 1) & (FX3_TX_TRACE_ENTRIES - 1)];
	memset(e, 0, sizeof(*e));
	e->seq = seq;
	e->jiffies = jiffies;
	e->len = skb->len;
	e->data_len = skb->data_len;
	e->protocol = ntohs(skb->protocol);
	e->ip_summed = skb->ip_summed;
	e->nr_frags = skb_shinfo(skb)->nr_frags;
	e->gso_type = skb_shinfo(skb)->gso_type;
	e->gso_size = skb_shinfo(skb)->gso_size;
	if (skb_is_nonlinear(skb)) {
		e->flags |= BIT(0);
		fx3_tx_nonlinear_cnt++;
	}
	if (skb_is_gso(skb)) {
		e->flags |= BIT(1);
		fx3_tx_gso_cnt++;
	}
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		e->flags |= BIT(2);
		fx3_tx_csum_partial_cnt++;
	}
	if (skb_shinfo(skb)->frag_list) {
		e->flags |= BIT(3);
		fx3_tx_frag_list_cnt++;
	}
	e->head_len = min_t(u32, skb->len, FX3_TX_TRACE_BYTES);
	if (skb_copy_bits(skb, 0, e->head, e->head_len))
		e->head_len = 0;
	spin_unlock_irqrestore(&fx3_tx_trace_lock, flags);
}

static void fx3_trace_tx_complete(void)
{
	unsigned long flags;

	if (!READ_ONCE(fx3_tx_trace_enabled))
		return;

	spin_lock_irqsave(&fx3_tx_trace_lock, flags);
	fx3_tx_complete_seq++;
	spin_unlock_irqrestore(&fx3_tx_trace_lock, flags);
}

static int fx3_xmit_trace_show(struct seq_file *s, void *unused)
{
	u64 enq, comp, first, i;
	unsigned int nonlinear, gso, csum, frag_list;

	spin_lock_irq(&fx3_tx_trace_lock);
	enq = fx3_tx_enqueue_seq;
	comp = fx3_tx_complete_seq;
	nonlinear = fx3_tx_nonlinear_cnt;
	gso = fx3_tx_gso_cnt;
	csum = fx3_tx_csum_partial_cnt;
	frag_list = fx3_tx_frag_list_cnt;
	spin_unlock_irq(&fx3_tx_trace_lock);

	seq_printf(s, "enqueue_seq=%llu complete_seq=%llu outstanding=%lld nonlinear=%u gso=%u csum_partial=%u frag_list=%u\n",
		   enq, comp, (s64)(enq - comp), nonlinear, gso, csum, frag_list);
	seq_puts(s, "flags: bit0=nonlinear bit1=gso bit2=csum_partial bit3=frag_list\n");

	first = enq > FX3_TX_TRACE_ENTRIES ? enq - FX3_TX_TRACE_ENTRIES + 1 : 1;
	for (i = first; i <= enq; i++) {
		struct fx3_tx_trace_entry e;
		unsigned int j;

		spin_lock_irq(&fx3_tx_trace_lock);
		e = fx3_tx_trace[(i - 1) & (FX3_TX_TRACE_ENTRIES - 1)];
		spin_unlock_irq(&fx3_tx_trace_lock);
		if (e.seq != i)
			continue;

		seq_printf(s, "seq=%llu age_ms=%u len=%u data_len=%u proto=0x%04x ip_summed=%u nr_frags=%u gso_type=0x%x gso_size=%u flags=0x%x head=",
			   e.seq, jiffies_to_msecs(jiffies - e.jiffies), e.len,
			   e.data_len, e.protocol, e.ip_summed, e.nr_frags,
			   e.gso_type, e.gso_size, e.flags);
		for (j = 0; j < e.head_len; j++)
			seq_printf(s, "%02x", e.head[j]);
		seq_putc(s, '\n');
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(fx3_xmit_trace);

static struct dentry *fx3_dbg_dir;


static int mhi_ndo_open(struct net_device *ndev)
{
	struct mhi_net_dev *mhi_netdev = netdev_priv(ndev);

	mutex_lock(&mhi_netdev->wake_lock);
	if (!mhi_netdev->wake) {
		mhi_netdev->wake++;
		if (!mhi_netdev->suspend_released) {
			fx3_wake_held = mhi_netdev->wake;
			mhi_device_get(mhi_netdev->mdev);
			netdev_info(ndev, "fx3_mhi_net: open -> mhi_device_get (wake=%d)\n",
				    mhi_netdev->wake);
		}
	}
	mutex_unlock(&mhi_netdev->wake_lock);

	/* Feed the rx buffer pool */
	schedule_delayed_work(&mhi_netdev->rx_refill, 0);

	/* Carrier is established via out-of-band channel (e.g. qmi) */
	netif_carrier_on(ndev);

	netif_start_queue(ndev);

	return 0;
}

static int mhi_ndo_stop(struct net_device *ndev)
{
	struct mhi_net_dev *mhi_netdev = netdev_priv(ndev);

	netif_stop_queue(ndev);
	netif_carrier_off(ndev);
	cancel_delayed_work_sync(&mhi_netdev->rx_refill);

	mutex_lock(&mhi_netdev->wake_lock);
	if (mhi_netdev->wake) {
		mhi_netdev->wake--;
		if (!mhi_netdev->suspend_released) {
			fx3_wake_held = mhi_netdev->wake;
			mhi_device_put(mhi_netdev->mdev);
			netdev_info(ndev, "fx3_mhi_net: stop -> mhi_device_put (wake=%d)\n",
				    mhi_netdev->wake);
		} else {
			mhi_netdev->suspend_released = false;
		}
	}
	mutex_unlock(&mhi_netdev->wake_lock);

	return 0;
}

static netdev_tx_t mhi_ndo_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct mhi_net_dev *mhi_netdev = netdev_priv(ndev);
	struct mhi_device *mdev = mhi_netdev->mdev;
	int err;

	fx3_trace_tx(skb);

	err = mhi_queue_skb(mdev, DMA_TO_DEVICE, skb, skb->len, MHI_EOT);
	if (unlikely(err)) {
		net_err_ratelimited("%s: Failed to queue TX buf (%d)\n",
				    ndev->name, err);
		dev_kfree_skb_any(skb);
		goto exit_drop;
	}

	if (mhi_queue_is_full(mdev, DMA_TO_DEVICE))
		netif_stop_queue(ndev);

	return NETDEV_TX_OK;

exit_drop:
	u64_stats_update_begin(&mhi_netdev->stats.tx_syncp);
	u64_stats_inc(&mhi_netdev->stats.tx_dropped);
	u64_stats_update_end(&mhi_netdev->stats.tx_syncp);

	return NETDEV_TX_OK;
}

static void mhi_ndo_get_stats64(struct net_device *ndev,
				struct rtnl_link_stats64 *stats)
{
	struct mhi_net_dev *mhi_netdev = netdev_priv(ndev);
	unsigned int start;

	do {
		start = u64_stats_fetch_begin_irq(&mhi_netdev->stats.rx_syncp);
		stats->rx_packets = u64_stats_read(&mhi_netdev->stats.rx_packets);
		stats->rx_bytes = u64_stats_read(&mhi_netdev->stats.rx_bytes);
		stats->rx_errors = u64_stats_read(&mhi_netdev->stats.rx_errors);
	} while (u64_stats_fetch_retry_irq(&mhi_netdev->stats.rx_syncp, start));

	do {
		start = u64_stats_fetch_begin_irq(&mhi_netdev->stats.tx_syncp);
		stats->tx_packets = u64_stats_read(&mhi_netdev->stats.tx_packets);
		stats->tx_bytes = u64_stats_read(&mhi_netdev->stats.tx_bytes);
		stats->tx_errors = u64_stats_read(&mhi_netdev->stats.tx_errors);
		stats->tx_dropped = u64_stats_read(&mhi_netdev->stats.tx_dropped);
	} while (u64_stats_fetch_retry_irq(&mhi_netdev->stats.tx_syncp, start));
}


static int fx3_mhi_netdev_ioctl_extended(struct net_device *ndev,
					 struct ifreq *ifr)
{
	struct rmnet_ioctl_extended_s ext_cmd;
	int rc;

	if (copy_from_user(&ext_cmd, ifr->ifr_ifru.ifru_data,
			   sizeof(ext_cmd)))
		return -EFAULT;

	rc = 0;
	switch (ext_cmd.extended_ioctl) {
	case RMNET_IOCTL_GET_SUPPORTED_FEATURES:
		/* This software-QMAP endpoint does not expose hardware endpoint
		 * configuration. Qualcomm's mhi_netdev reports no features here.
		 */
		ext_cmd.u.data = 0;
		break;
	case RMNET_IOCTL_GET_DRIVER_NAME:
		strscpy(ext_cmd.u.if_name, "rmnet_mhi",
			sizeof(ext_cmd.u.if_name));
		break;
	case RMNET_IOCTL_SET_SLEEP_STATE: {
		struct mhi_net_dev *mhi_netdev = netdev_priv(ndev);

		/*
		 * FX3: Keep the MHI wake vote held for the full lifetime of
		 * rmnet_mhi0 (open -> stop/dellink). Allowing netmgrd's
		 * SET_SLEEP_STATE(1) to drop dev_wake to 0 lets SDX55M enter
		 * MHI M1->M2 during idle (e.g. Wi-Fi ON), and 5.15 M2->M0
		 * resume stalls IP_HW0 ch100. Accept the ioctl and count it
		 * for diagnostics without releasing the wake vote.
		 */
		mutex_lock(&mhi_netdev->wake_lock);
		if (ext_cmd.u.data)
			fx3_sleep_on_cnt++;
		else
			fx3_sleep_off_cnt++;
		mutex_unlock(&mhi_netdev->wake_lock);
		break;
	}
	default:
		rc = -EINVAL;
		break;
	}

	if (!rc && copy_to_user(ifr->ifr_ifru.ifru_data, &ext_cmd,
				sizeof(ext_cmd)))
		return -EFAULT;

	return rc;
}

static int fx3_mhi_netdev_ioctl(struct net_device *ndev, struct ifreq *ifr,
					void __user *data, int cmd)
{
	struct rmnet_ioctl_data_s ioctl_data;

	switch (cmd) {
	case RMNET_IOCTL_SET_LLP_IP:
		return 0;
	case RMNET_IOCTL_GET_LLP:
	case RMNET_IOCTL_GET_OPMODE:
		memset(&ioctl_data, 0, sizeof(ioctl_data));
		ioctl_data.u.operation_mode = RMNET_MODE_LLP_IP;
		if (copy_to_user(ifr->ifr_ifru.ifru_data, &ioctl_data,
				 sizeof(ioctl_data)))
			return -EFAULT;
		return 0;
	case RMNET_IOCTL_SET_QOS_ENABLE:
		return -EINVAL;
	case RMNET_IOCTL_SET_QOS_DISABLE:
	case RMNET_IOCTL_OPEN:
	case RMNET_IOCTL_CLOSE:
		return 0;
	case RMNET_IOCTL_EXTENDED:
	case RMNET_IOCTL_EXTENDED_V2:
		return fx3_mhi_netdev_ioctl_extended(ndev, ifr);
	default:
		/* Qualcomm's reference mhi_netdev deliberately returns success
		 * for unknown legacy rmnet ioctls. netmgr probes several IPA-only
		 * ioctls even when the transport is MHI/software-QMAP; failing
		 * those probes prevents it from reaching rtnl rmnet setup.
		 */
		return 0;
	}
}

static const struct net_device_ops mhi_netdev_ops = {
	.ndo_open               = mhi_ndo_open,
	.ndo_stop               = mhi_ndo_stop,
	.ndo_start_xmit         = mhi_ndo_xmit,
	.ndo_get_stats64	= mhi_ndo_get_stats64,
	.ndo_siocdevprivate	= fx3_mhi_netdev_ioctl,
};

static void mhi_net_setup(struct net_device *ndev)
{
	ndev->header_ops = NULL;  /* No header */
	ndev->type = ARPHRD_RAWIP;
	ndev->hard_header_len = 0;
	ndev->addr_len = 0;
	ndev->flags = IFF_POINTOPOINT | IFF_NOARP;
	ndev->netdev_ops = &mhi_netdev_ops;
	ndev->mtu = MHI_NET_DEFAULT_MTU;
	ndev->min_mtu = MHI_NET_MIN_MTU;
	ndev->max_mtu = MHI_NET_MAX_MTU;
	ndev->tx_queue_len = 1000;
}

static struct sk_buff *mhi_net_skb_agg(struct mhi_net_dev *mhi_netdev,
				       struct sk_buff *skb)
{
	struct sk_buff *head = mhi_netdev->skbagg_head;
	struct sk_buff *tail = mhi_netdev->skbagg_tail;

	/* This is non-paged skb chaining using frag_list */
	if (!head) {
		mhi_netdev->skbagg_head = skb;
		return skb;
	}

	if (!skb_shinfo(head)->frag_list)
		skb_shinfo(head)->frag_list = skb;
	else
		tail->next = skb;

	head->len += skb->len;
	head->data_len += skb->len;
	head->truesize += skb->truesize;

	mhi_netdev->skbagg_tail = skb;

	return mhi_netdev->skbagg_head;
}

static void mhi_net_dl_callback(struct mhi_device *mhi_dev,
				struct mhi_result *mhi_res)
{
	struct mhi_net_dev *mhi_netdev = dev_get_drvdata(&mhi_dev->dev);
	struct sk_buff *skb = mhi_res->buf_addr;
	int free_desc_count;

	free_desc_count = mhi_get_free_desc_count(mhi_dev, DMA_FROM_DEVICE);

	if (unlikely(mhi_res->transaction_status)) {
		switch (mhi_res->transaction_status) {
		case -EOVERFLOW:
			/* Packet can not fit in one MHI buffer and has been
			 * split over multiple MHI transfers, do re-aggregation.
			 * That usually means the device side MTU is larger than
			 * the host side MTU/MRU. Since this is not optimal,
			 * print a warning (once).
			 */
			netdev_warn_once(mhi_netdev->ndev,
					 "Fragmented packets received, fix MTU?\n");
			skb_put(skb, mhi_res->bytes_xferd);
			mhi_net_skb_agg(mhi_netdev, skb);
			break;
		case -ENOTCONN:
			/* MHI layer stopping/resetting the DL channel */
			dev_kfree_skb_any(skb);
			return;
		default:
			/* Unknown error, simply drop */
			dev_kfree_skb_any(skb);
			u64_stats_update_begin(&mhi_netdev->stats.rx_syncp);
			u64_stats_inc(&mhi_netdev->stats.rx_errors);
			u64_stats_update_end(&mhi_netdev->stats.rx_syncp);
		}
	} else {
		skb_put(skb, mhi_res->bytes_xferd);

		if (mhi_netdev->skbagg_head) {
			/* Aggregate the final fragment */
			skb = mhi_net_skb_agg(mhi_netdev, skb);
			mhi_netdev->skbagg_head = NULL;
		}

		switch (skb->data[0] & 0xf0) {
		case 0x40:
			skb->protocol = htons(ETH_P_IP);
			break;
		case 0x60:
			skb->protocol = htons(ETH_P_IPV6);
			break;
		default:
			skb->protocol = htons(ETH_P_MAP);
			break;
		}

		u64_stats_update_begin(&mhi_netdev->stats.rx_syncp);
		u64_stats_inc(&mhi_netdev->stats.rx_packets);
		u64_stats_add(&mhi_netdev->stats.rx_bytes, skb->len);
		u64_stats_update_end(&mhi_netdev->stats.rx_syncp);
		netif_rx(skb);
	}

	/* Refill if RX buffers queue becomes low */
	if (free_desc_count >= mhi_netdev->rx_queue_sz / 2)
		schedule_delayed_work(&mhi_netdev->rx_refill, 0);
}

static void mhi_net_ul_callback(struct mhi_device *mhi_dev,
				struct mhi_result *mhi_res)
{
	struct mhi_net_dev *mhi_netdev = dev_get_drvdata(&mhi_dev->dev);
	struct net_device *ndev = mhi_netdev->ndev;
	struct mhi_device *mdev = mhi_netdev->mdev;
	struct sk_buff *skb = mhi_res->buf_addr;

	/* Hardware has consumed the buffer, so free the skb (which is not
	 * freed by the MHI stack) and perform accounting.
	 */
	dev_consume_skb_any(skb);
	fx3_trace_tx_complete();

	u64_stats_update_begin(&mhi_netdev->stats.tx_syncp);
	if (unlikely(mhi_res->transaction_status)) {
		/* MHI layer stopping/resetting the UL channel */
		if (mhi_res->transaction_status == -ENOTCONN) {
			u64_stats_update_end(&mhi_netdev->stats.tx_syncp);
			return;
		}

		u64_stats_inc(&mhi_netdev->stats.tx_errors);
	} else {
		u64_stats_inc(&mhi_netdev->stats.tx_packets);
		u64_stats_add(&mhi_netdev->stats.tx_bytes, mhi_res->bytes_xferd);
	}
	u64_stats_update_end(&mhi_netdev->stats.tx_syncp);

	if (netif_queue_stopped(ndev) && !mhi_queue_is_full(mdev, DMA_TO_DEVICE))
		netif_wake_queue(ndev);
}

static void mhi_net_rx_refill_work(struct work_struct *work)
{
	struct mhi_net_dev *mhi_netdev = container_of(work, struct mhi_net_dev,
						      rx_refill.work);
	struct net_device *ndev = mhi_netdev->ndev;
	struct mhi_device *mdev = mhi_netdev->mdev;
	struct sk_buff *skb;
	unsigned int size;
	int err;

	size = mhi_netdev->mru ? mhi_netdev->mru : READ_ONCE(ndev->mtu);

	while (!mhi_queue_is_full(mdev, DMA_FROM_DEVICE)) {
		skb = netdev_alloc_skb(ndev, size);
		if (unlikely(!skb))
			break;

		err = mhi_queue_skb(mdev, DMA_FROM_DEVICE, skb, size, MHI_EOT);
		if (unlikely(err)) {
			net_err_ratelimited("%s: Failed to queue RX buf (%d)\n",
					    ndev->name, err);
			kfree_skb(skb);
			break;
		}

		/* Do not hog the CPU if rx buffers are consumed faster than
		 * queued (unlikely).
		 */
		cond_resched();
	}

	/* If we're still starved of rx buffers, reschedule later */
	if (mhi_get_free_desc_count(mdev, DMA_FROM_DEVICE) == mhi_netdev->rx_queue_sz)
		schedule_delayed_work(&mhi_netdev->rx_refill, HZ / 2);
}

static int mhi_net_pm_notifier(struct notifier_block *nb,
			       unsigned long action, void *data)
{
	struct mhi_net_dev *mhi_netdev =
		container_of(nb, struct mhi_net_dev, pm_nb);

	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		mutex_lock(&mhi_netdev->wake_lock);
		if (mhi_netdev->wake && !mhi_netdev->suspend_released) {
			mhi_netdev->suspend_released = true;
			fx3_wake_held = 0;
			fx3_pm_suspend_cnt++;
			mhi_device_put(mhi_netdev->mdev);
			netdev_info(mhi_netdev->ndev,
				    "fx3_mhi_net: PM_SUSPEND_PREPARE -> mhi_device_put (cnt=%u)\n",
				    fx3_pm_suspend_cnt);
		}
		mutex_unlock(&mhi_netdev->wake_lock);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		mutex_lock(&mhi_netdev->wake_lock);
		if (mhi_netdev->suspend_released) {
			mhi_netdev->suspend_released = false;
			if (mhi_netdev->wake) {
				fx3_wake_held = mhi_netdev->wake;
				fx3_pm_resume_cnt++;
				mhi_device_get(mhi_netdev->mdev);
				netdev_info(mhi_netdev->ndev,
					    "fx3_mhi_net: PM_POST_SUSPEND -> mhi_device_get (cnt=%u)\n",
					    fx3_pm_resume_cnt);
			}
		}
		mutex_unlock(&mhi_netdev->wake_lock);
		break;
	}
	return NOTIFY_DONE;
}

static int mhi_net_newlink(struct mhi_device *mhi_dev, struct net_device *ndev)
{
	struct mhi_net_dev *mhi_netdev;
	int err;

	mhi_netdev = netdev_priv(ndev);
	mutex_init(&mhi_netdev->wake_lock);
	mhi_netdev->wake = 0;
	mhi_netdev->suspend_released = false;
	mhi_netdev->pm_nb.notifier_call = mhi_net_pm_notifier;

	dev_set_drvdata(&mhi_dev->dev, mhi_netdev);
	mhi_netdev->ndev = ndev;
	mhi_netdev->mdev = mhi_dev;
	mhi_netdev->skbagg_head = NULL;
	mhi_netdev->mru = mhi_dev->mhi_cntrl->mru;

	INIT_DELAYED_WORK(&mhi_netdev->rx_refill, mhi_net_rx_refill_work);
	u64_stats_init(&mhi_netdev->stats.rx_syncp);
	u64_stats_init(&mhi_netdev->stats.tx_syncp);

	/* Start MHI channels */
	err = mhi_prepare_for_transfer(mhi_dev);
	if (err)
		return err;

	/* Number of transfer descriptors determines size of the queue */
	mhi_netdev->rx_queue_sz = mhi_get_free_desc_count(mhi_dev, DMA_FROM_DEVICE);

	err = register_netdev(ndev);
	if (err)
		return err;

	register_pm_notifier(&mhi_netdev->pm_nb);

	return 0;
}

static void mhi_net_dellink(struct mhi_device *mhi_dev, struct net_device *ndev)
{
	struct mhi_net_dev *mhi_netdev = netdev_priv(ndev);

	unregister_pm_notifier(&mhi_netdev->pm_nb);
	unregister_netdev(ndev);

	mutex_lock(&mhi_netdev->wake_lock);
	if (mhi_netdev->wake && !mhi_netdev->suspend_released) {
		mhi_netdev->wake = 0;
		fx3_wake_held = 0;
		mhi_device_put(mhi_dev);
	} else {
		mhi_netdev->wake = 0;
		mhi_netdev->suspend_released = false;
		fx3_wake_held = 0;
	}
	mutex_unlock(&mhi_netdev->wake_lock);

	mhi_unprepare_from_transfer(mhi_dev);

	kfree_skb(mhi_netdev->skbagg_head);

	free_netdev(ndev);

	dev_set_drvdata(&mhi_dev->dev, NULL);
}

static int mhi_net_probe(struct mhi_device *mhi_dev,
			 const struct mhi_device_id *id)
{
	const struct mhi_device_info *info = (struct mhi_device_info *)id->driver_data;
	struct net_device *ndev;
	int err;

	ndev = alloc_netdev(sizeof(struct mhi_net_dev), info->netname,
			    NET_NAME_PREDICTABLE, mhi_net_setup);
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, &mhi_dev->dev);

	if (!fx3_dbg_dir) {
		fx3_dbg_dir = debugfs_create_dir("fx3_mhi_net", NULL);
		debugfs_create_file("xmit_trace", 0444, fx3_dbg_dir, NULL,
				    &fx3_xmit_trace_fops);
	}

	err = mhi_net_newlink(mhi_dev, ndev);
	if (err) {
		free_netdev(ndev);
		return err;
	}

	return 0;
}

static void mhi_net_remove(struct mhi_device *mhi_dev)
{
	struct mhi_net_dev *mhi_netdev = dev_get_drvdata(&mhi_dev->dev);

	mhi_net_dellink(mhi_dev, mhi_netdev->ndev);
	debugfs_remove_recursive(fx3_dbg_dir);
	fx3_dbg_dir = NULL;
}

static const struct mhi_device_info mhi_hwip0 = {
	.netname = "rmnet_mhi%d",
};

static const struct mhi_device_info mhi_swip0 = {
	.netname = "mhi_swip%d",
};

static const struct mhi_device_id mhi_net_id_table[] = {
	/* Hardware accelerated data PATH (to modem IPA), protocol agnostic */
	{ .chan = "IP_HW0", .driver_data = (kernel_ulong_t)&mhi_hwip0 },
	/* Software data PATH (to modem CPU) */
	{ .chan = "IP_SW0", .driver_data = (kernel_ulong_t)&mhi_swip0 },
	{}
};
MODULE_DEVICE_TABLE(mhi, mhi_net_id_table);

static struct mhi_driver mhi_net_driver = {
	.probe = mhi_net_probe,
	.remove = mhi_net_remove,
	.dl_xfer_cb = mhi_net_dl_callback,
	.ul_xfer_cb = mhi_net_ul_callback,
	.id_table = mhi_net_id_table,
	.driver = {
		.name = "mhi_net",
		.owner = THIS_MODULE,
	},
};

module_mhi_driver(mhi_net_driver);

MODULE_AUTHOR("Loic Poulain <loic.poulain@linaro.org>");
MODULE_DESCRIPTION("Network over MHI");
MODULE_LICENSE("GPL v2");
