/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_NETWORK_WIDE_H
#define BLOOD_NETWORK_WIDE_H

/* Included by the serialized network fixture; no registration or join edges. */
#define WIDE_ID 0xcf
#define WIDE_ROLE 79
enum wide_op { W_QUERY = 0xe0, W_BEGIN, W_KIND, W_LOW, W_HIGH, W_SEND };
enum wide_kind { W_TOTAL = 3, W_MASK = 4 };
enum { W_ATTR_VALUE = 3 };

/* Native stack authority for exactly one synchronous invocation. */
struct wide_grant {
	struct bk_notice *owner;
	u32 input;
	u8 parameter, kind;
	bool allow, fail_alloc;
};

struct wide_tx {
	const struct wide_tx *binding;
	struct network_fixture *fixture;
	struct bk_notice_tx msg;
	struct bk_call expected;
	u32 input;
	u16 low;
	u8 kind;
	bool fail_alloc;
};

static int wide_open(struct wide_tx *tx, struct network_fixture *f,
		     struct wide_grant *g, enum wide_kind kind)
{
	struct bk_notice *n = &f->notice;

	if (!g->allow)
		return -EACCES;
	g->allow = false;
	if (!f->enabled || g->owner != n || n->family != &test_family ||
	    g->kind != kind || (kind != W_TOTAL && kind != W_MASK))
		return -EACCES;
	if (!n->registered || !n->net || net_eq(n->net, &init_net))
		return -ENODEV;
	*tx = (struct wide_tx) {
		.binding = tx, .fixture = f, .msg.owner = n,
		.expected = { .entry = WIDE_ID, .bus = WIDE_ID, .channel = g->parameter },
		.input = g->input, .kind = kind, .fail_alloc = g->fail_alloc,
	};
	return 0;
}

static void wide_release(struct wide_tx *tx)
{
	struct bk_notice_tx *m = &tx->msg;

	tx->binding = NULL;
	if (m->skb) {
		if (m->hdr)
			genlmsg_cancel(m->skb, m->hdr);
		nlmsg_free(m->skb);
		m->owner->cancelled++;
		m->skb = NULL;
		m->hdr = NULL;
	}
}

static int wide_dispatch(struct wide_tx *tx, const struct bk_call *c,
			 const struct bk_request *r)
{
	struct bk_notice_tx *m = &tx->msg;
	struct bk_notice *n = m->owner;
	struct bk_call *e = &tx->expected;
	struct sk_buff *skb;
	int ret;

	if (tx->binding != tx)
		return -ESTALE;
	tx->binding = NULL;
	if (!tx->fixture->enabled || n != &tx->fixture->notice || n->family != &test_family)
		return -EACCES;
	if (!n->registered || !n->net || net_eq(n->net, &init_net))
		return -ENODEV;
	if (c->entry != e->entry || c->bus != e->bus || c->channel != e->channel ||
	    c->pc != e->pc || c->saved != e->saved || c->reply != e->reply)
		return -EPROTO;
	if (c->pc == 6)
		return bk_match(r, BK_OP_FINISH, 0, 0, 0) ? 0 : -EPROTO;
	if (c->pc > 5 || r->op != W_QUERY + c->pc || r->role != WIDE_ROLE ||
	    r->resume != c->pc + 1 || (c->pc >= 2 && (!m->skb || !m->hdr)))
		return -EPROTO;
	switch (r->op) {
	case W_QUERY:
		if (r->saved || r->arg)
			return -EPROTO;
		ret = genl_has_listeners(n->family, n->net, 0);
		if (ret >= 0)
			ret = ret && n->joined && n->rx && net_eq(sock_net(n->rx->sk), n->net);
		break;
	case W_BEGIN:
		if (r->saved || r->arg || (u32)c->reply != 1 || !n->joined || !n->rx)
			return -EPROTO;
		if (tx->fail_alloc)
			return -ENOMEM;
		/* The legacy allocation holds exactly two aligned attributes. */
		if (nla_total_size(sizeof(u32)) != nla_total_size(sizeof(u16)))
			return -EMSGSIZE;
		ret = bk_notice_begin(m);
		if (!ret)
			ret = (u16)tx->input;
		break;
	case W_KIND:
		if (r->saved != (u16)tx->input || r->arg != tx->kind)
			return -EPROTO;
		ret = nla_put_u8(m->skb, BK_NOTICE_KIND, tx->kind);
		if (!ret)
			ret = tx->input >> 16;
		break;
	case W_LOW:
		if (r->arg > U16_MAX)
			return -EPROTO;
		tx->low = r->arg;
		ret = 0;
		break;
	case W_HIGH:
		if (r->saved || r->arg != c->saved)
			return -EPROTO;
		ret = nla_put_u32(m->skb, W_ATTR_VALUE, (r->arg << 16) | tx->low);
		break;
	case W_SEND:
		if (r->saved || r->arg)
			return -EPROTO;
		skb = m->skb;
		genlmsg_end(skb, m->hdr);
		m->skb = NULL;
		m->hdr = NULL;
		n->handed++;
		ret = genlmsg_multicast_netns_filtered(n->family, n->net, skb, 0, 0,
						       GFP_KERNEL, bk_notice_filter, n);
		break;
	default:
		return -EPROTO;
	}
	if (ret >= 0) {
		bk_resume(e, r, ret);
		tx->binding = tx;
	}
	return ret;
}

#define WIDE_BIND(name, leaf, kind_id)							\
extern u64 leaf(u64 event, u64 reply);							\
BK_DEFINE_RUNNER(name##_steps, leaf, wide_dispatch, struct wide_tx)			\
static int name(struct network_fixture *f, struct wide_grant *g, s32 *out)		\
{											\
	struct wide_tx tx;								\
	int ret = wide_open(&tx, f, g, kind_id);						\
											\
	if (ret)									\
		return ret;								\
	ret = name##_steps(&tx, WIDE_ID, WIDE_ID, tx.expected.channel, out);		\
	wide_release(&tx);								\
	return ret;									\
}
WIDE_BIND(wide_total_run, bk_notice_total_v1, W_TOTAL)
WIDE_BIND(wide_mask_run, bk_notice_mask_v1, W_MASK)
#endif
