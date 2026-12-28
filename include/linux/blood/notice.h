/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_NOTICE_H
#define _LINUX_BLOOD_NOTICE_H

#include <linux/blood/network.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/sched.h>
#include <linux/user_namespace.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>
#include <net/sock.h>

enum bk_notice_action {
	BK_NOTICE_REGISTER, BK_NOTICE_QUERY, BK_NOTICE_IF_PRESENT,
	BK_NOTICE_SEND, BK_NOTICE_CANCEL,
};

enum { BK_NOTICE_KIND = 1, BK_NOTICE_COUNT = 2 };

/* Notification-only. No doit, dump, bind hook, socket fd or user command. */
#define BK_NOTICE_FAMILY(tag, family_name, group_name)				\
	static const struct genl_multicast_group tag##_groups[] = {		\
		{ .name = group_name },						\
	};									\
	static struct genl_family tag = {					\
		.name = family_name, .version = 1, .netnsok = true,		\
		.module = THIS_MODULE, .mcgrps = tag##_groups, .n_mcgrps = 1,	\
	}

/* One serialized, sleepable owner. The registration descriptor is static. */
struct bk_notice {
	struct genl_family *family;
	struct net *net;
	struct socket *rx;
	bool registered;
	bool joined;
	bool short_buffer;
	unsigned int allocated, cancelled, handed;
};

struct bk_notice_tx {
	struct bk_notice *owner;
	struct sk_buff *skb;
	void *hdr;
};

static inline int bk_notice_close(struct bk_notice *n)
{
	int ret = 0;

	if (n->rx) {
		sock_release(n->rx);
		n->rx = NULL;
		n->joined = false;
	}
	if (n->registered) {
		ret = genl_unregister_family(n->family);
		n->registered = false;
	}
	if (n->net) {
		put_net(n->net);
		n->net = NULL;
	}
	return ret;
}

static inline int bk_notice_register(struct bk_notice *n)
{
	struct net *net;
	int ret;

	if (n->net)
		return -EALREADY;
	net = copy_net_ns(CLONE_NEWNET, &init_user_ns, &init_net);
	if (IS_ERR(net))
		return PTR_ERR(net);
	if (net_eq(net, &init_net)) {
		put_net(net);
		return -EOPNOTSUPP;
	}
	n->net = net;
	ret = genl_register_family(n->family);
	if (ret) {
		bk_notice_close(n);
		return ret;
	}
	n->registered = true;
	return 0;
}

static inline int bk_notice_join(struct bk_notice *n)
{
	struct sockaddr_nl address = { .nl_family = AF_NETLINK, .nl_pid = 0x9e01 };
	struct socket *rx;
	unsigned int group;
	int ret;

	if (!n->registered)
		return -ENODEV;
	if (n->rx)
		return -EALREADY;
	ret = sock_create_kern(n->net, AF_NETLINK, SOCK_RAW, NETLINK_GENERIC, &rx);
	if (ret)
		return ret;
	ret = kernel_bind(rx, (struct sockaddr_unsized *)&address, sizeof(address));
	if (!ret) {
		/* setsockopt takes the assigned absolute ID, not a family index. */
		group = n->family->mcgrp_offset;
		ret = rx->ops->setsockopt(rx, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
					  KERNEL_SOCKPTR(&group), sizeof(group));
	}
	if (ret) {
		sock_release(rx);
		return ret;
	}
	n->rx = rx;
	n->joined = true;
	return 0;
}

static inline int bk_notice_leave(struct bk_notice *n)
{
	unsigned int group;
	int ret;

	if (!n->joined)
		return -ENODEV;
	group = n->family->mcgrp_offset;
	ret = n->rx->ops->setsockopt(n->rx, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP,
				     KERNEL_SOCKPTR(&group), sizeof(group));
	if (!ret) {
		n->joined = false;
		sock_release(n->rx);
		n->rx = NULL;
	}
	return ret;
}

static inline int bk_notice_begin(struct bk_notice_tx *tx)
{
	struct bk_notice *n = tx->owner;
	int bytes = nla_total_size(sizeof(u8)) + nla_total_size(sizeof(u16));
	int room;

	if (tx->skb)
		return -EPROTO;
	tx->skb = genlmsg_new(bytes, GFP_KERNEL);
	if (!tx->skb)
		return -ENOMEM;
	n->allocated++;
	/* Remove allocator slack so the short variant really fails nla_put_u16. */
	room = NLMSG_HDRLEN + genlmsg_total_size(n->short_buffer ?
						  nla_total_size(sizeof(u8)) : bytes);
	if (skb_tailroom(tx->skb) < room)
		return -EMSGSIZE;
	skb_reserve(tx->skb, skb_tailroom(tx->skb) - room);
	tx->hdr = genlmsg_put(tx->skb, 0, 1, n->family, 0, 1);
	return tx->hdr ? 0 : -EMSGSIZE;
}

static inline int bk_notice_filter(struct sock *dst, struct sk_buff *skb, void *data)
{
	struct bk_notice *n = data;

	return !n->joined || dst != n->rx->sk || !net_eq(sock_net(dst), n->net);
}

static inline int bk_notice_dispatch(struct bk_notice_tx *tx, const struct bk_call *call,
				      const struct bk_request *req)
{
	struct bk_notice *n = tx->owner;
	struct sk_buff *skb;
	u8 ch = call->channel;

	if (ch > BK_NOTICE_CANCEL)
		return -EPROTO;
	if (ch == BK_NOTICE_REGISTER && !call->pc)
		return bk_network_edge(call, req, 0xf0, 1, 0) ?
			bk_notice_register(n) : -EPROTO;
	if (!n->registered)
		return -ENODEV;
	if (req->op == BK_OP_FINISH) {
		if (ch == BK_NOTICE_REGISTER || ch == BK_NOTICE_QUERY)
			return bk_network_finish(call, req, 1, (u32)call->reply);
		return bk_network_finish(call, req, 5, 0);
	}
	if (!call->pc && (ch == BK_NOTICE_QUERY || ch == BK_NOTICE_IF_PRESENT)) {
		int listeners;

		if (!bk_network_edge(call, req, 0xf1, 1, 0))
			return -EPROTO;
		listeners = genl_has_listeners(n->family, n->net, 0);
		/* The kernel bitmap spans namespaces. Only our membership counts. */
		return listeners < 0 ? listeners : !!listeners && n->joined;
	}
	if (ch < BK_NOTICE_IF_PRESENT)
		return -EPROTO;
	if ((ch == BK_NOTICE_IF_PRESENT && call->pc == 1 && (u32)call->reply == 1) ||
	    (ch != BK_NOTICE_IF_PRESENT && !call->pc))
		return bk_network_edge(call, req, 0xf2, 2, 0) ? bk_notice_begin(tx) : -EPROTO;
	if (!tx->hdr)
		return -EPROTO;
	switch (call->pc) {
	case 2:
		if (!bk_network_edge(call, req, 0xf3, 3, req->arg) ||
		    !req->arg || req->arg > 2)
			return -EPROTO;
		return nla_put_u8(tx->skb, BK_NOTICE_KIND, req->arg);
	case 3:
		if (ch == BK_NOTICE_CANCEL || !bk_network_edge(call, req, 0xf4, 4, req->arg) ||
		    req->arg > U16_MAX)
			return -EPROTO;
		return nla_put_u16(tx->skb, BK_NOTICE_COUNT, req->arg);
	case 4:
		if (!bk_network_edge(call, req, 0xf5, 5, 0))
			return -EPROTO;
		skb = tx->skb;
		genlmsg_end(skb, tx->hdr);
		tx->hdr = NULL;
		tx->skb = NULL;
		n->handed++;
		return genlmsg_multicast_netns_filtered(n->family, n->net, skb,
							0, 0, GFP_KERNEL, bk_notice_filter, n);
	default:
		return -EPROTO;
	}
}

#define BK_DEFINE_NOTICE(tag, policy)							\
extern u64 policy(u64 event, u64 reply);						\
BK_DEFINE_RUNNER(tag##_steps, policy, bk_notice_dispatch, struct bk_notice_tx)		\
static int tag(struct bk_notice *n, enum bk_notice_action action, s32 *out)		\
{											\
	struct bk_notice_tx tx = { .owner = n };						\
	bool was_registered = n->registered;						\
	int ret;									\
	if ((unsigned int)action > BK_NOTICE_CANCEL)					\
		return -EINVAL;								\
	ret = tag##_steps(&tx, BK_NETWORK_DOMAIN, BK_NETWORK_DOMAIN, action, out);	\
											\
	if (tx.skb) {									\
		if (tx.hdr)								\
			genlmsg_cancel(tx.skb, tx.hdr);						\
		nlmsg_free(tx.skb);							\
		n->cancelled++;								\
	}										\
	if (ret && !was_registered && n->registered)					\
		bk_notice_close(n);							\
	return ret;									\
}
#endif
