/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/compiler.h>
#include "linkpower_netlink.h"

#define LINKPOWER_NETLINK_MSG_MAX (__LINKPOWER_NETLINK_MSG_MAX - 1)
#define LINKPOWER_NETLINK_CMD_MAX (__LINKPOWER_NETLINK_CMD_MAX - 1)
#define LINKPOWER_NETLINK_FAMILY_NAME "linkpower"
#define LINKPOWER_NETLINK_FAMILY_VERSION 1

extern int sk_pid_hook_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info);
extern int data_wakeup_hook_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info);
#if defined QCOM_PLATFORM
extern int qrtr_hook_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info);
#endif

static u32 linkpower_netlink_pid;

static int linkpower_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info);
static const struct genl_ops linkpower_netlink_genl_ops[] = {
	{
		.cmd = LINKPOWER_NETLINK_CMD_DOWNLINK,
		.flags = 0,
		.doit = linkpower_netlink_nlmsg_handle,
		.dumpit = NULL,
	},
};

static struct genl_family linkpower_netlink_genl_family = {
	.id = 0,
	.hdrsize = 0,
	.name = LINKPOWER_NETLINK_FAMILY_NAME,
	.version = LINKPOWER_NETLINK_FAMILY_VERSION,
	.maxattr = LINKPOWER_NETLINK_MSG_MAX,
	.ops = linkpower_netlink_genl_ops,
	.n_ops = ARRAY_SIZE(linkpower_netlink_genl_ops),
};

/**
 * @brief      Sets the netlink pid.
 */
static int set_android_pid(struct nlmsghdr *nlhdr)
{
	WRITE_ONCE(linkpower_netlink_pid, nlhdr->nlmsg_pid);
	return 0;
}

static int genl_msg_prepare_usr_msg(u8 cmd, size_t size, pid_t pid, struct sk_buff **skbp)
{
	struct sk_buff *skb;

	skb = genlmsg_new(size, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	genlmsg_put(skb, pid, 0, &linkpower_netlink_genl_family, 0, cmd);
	*skbp = skb;

	return 0;
}

static int genl_msg_mk_usr_msg(struct sk_buff *skb, int type, void *data, int len)
{
	return nla_put(skb, type, len, data);
}

/**
 * @brief      Send netlink packet to user space.
 */
int netlink_send_to_user(int msg_type, char *data, int data_len)
{
	int ret = 0;
	void *head;
	struct sk_buff *skbuff;
	size_t size;
	u32 pid = READ_ONCE(linkpower_netlink_pid);

	if (!pid) {
		pr_err("[linkpower_netlink] netlink_send_to_user failed, linkpower_netlink_pid=0.\n");
		return -EINVAL;
	}

	size = nla_total_size(data_len);
	ret = genl_msg_prepare_usr_msg(LINKPOWER_NETLINK_CMD_UPLINK, size, pid, &skbuff);
	if (ret < 0) {
		pr_err("[linkpower_netlink] netlink_send_to_user failed, prepare_usr_msg ret=%d.\n", ret);
		return ret;
	}

	ret = genl_msg_mk_usr_msg(skbuff, msg_type, data, data_len);
	if (ret < 0) {
		pr_err("[linkpower_netlink] netlink_send_to_user failed, mk_usr_msg ret=%d.\n", ret);
		kfree_skb(skbuff);
		return ret;
	}

	head = genlmsg_data(nlmsg_data(nlmsg_hdr(skbuff)));
	genlmsg_end(skbuff, head);

	ret = genlmsg_unicast(&init_net, skbuff, pid);
	if (ret < 0) {
		pr_err("[linkpower_netlink] netlink_send_to_user failed, genlmsg_unicast ret=%d.\n", ret);
		return ret;
	}

	return 0;
}

/**
 * @brief      The handler of linkpower netlink message from user space.
 */
static int linkpower_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info)
{
	int nla_type = -1;
	struct nlmsghdr *nlhdr;
	struct genlmsghdr *genlhdr;
	struct nlattr *nla;

	if (!skb)
		return -EINVAL;

	nlhdr = nlmsg_hdr(skb);
	if (!nlhdr || nlmsg_len(nlhdr) < GENL_HDRLEN + NLA_HDRLEN)
		return -EINVAL;

	genlhdr = nlmsg_data(nlhdr);
	nla = genlmsg_data(genlhdr);
	set_android_pid(nlhdr);
	nla_type = nla->nla_type & NLA_TYPE_MASK;

	if ((nla_type > NETLINK_ID_SK_PID_HOOK_BEGIN) && (nla_type < NETLINK_ID_SK_PID_HOOK_END)) {
		return sk_pid_hook_netlink_nlmsg_handle(skb, info);
#if defined QCOM_PLATFORM
	} else if ((nla_type > NETLINK_ID_QRTR_HOOK_BEGIN) && (nla_type < NETLINK_ID_QRTR_HOOK_END)) {
		return qrtr_hook_netlink_nlmsg_handle(skb, info);
#endif
	} else if ((nla_type > NETLINK_ID_DATA_WAKEUP_HOOK_BEGIN) && (nla_type < NETLINK_ID_DATA_WAKEUP_HOOK_END)) {
		return data_wakeup_hook_netlink_nlmsg_handle(skb, info);
	}

	pr_debug("[linkpower_netlink] linkpower_netlink_nlmsg_handle failed, unknown nla type=%d.\n", nla_type);
	return -EINVAL;
}

/**
 * @brief      Initialize linkpower netlink.
 */
int linkpower_netlink_init(void)
{
	int ret = 0;

	ret = genl_register_family(&linkpower_netlink_genl_family);
	if (ret < 0) {
		pr_err("[linkpower_netlink] module failed to init netlink (%d).\n", ret);
		return ret;
	}

	pr_info("[linkpower_netlink] genl_register_family complete, id=%d.\n",
		linkpower_netlink_genl_family.id);
	pr_info("[linkpower_netlink] module init successfully!\n");
	return 0;
}

/**
 * @brief      Uninstall linkpower netlink.
 */
void linkpower_netlink_fini(void)
{
	genl_unregister_family(&linkpower_netlink_genl_family);
}
