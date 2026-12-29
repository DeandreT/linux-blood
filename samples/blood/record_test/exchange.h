/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_RECORD_EXCHANGE_H
#define BLOOD_RECORD_EXCHANGE_H

#include "records.h"

#define RVX_ID 0xce
#define RVX_ROLE 78

enum rvx_op { RVX_INSPECT = 0xe0, RVX_STAGE, RVX_RECHECK };

/* Private, synchronous authority. Offer IDs are never reused within an owner. */
struct rvx_grant {
	struct rv_owner *owner;
	u16 generation;
	u8 index, offer_id;
	bool exchange;
};

struct rvx_tx {
	const struct rvx_tx *binding;
	struct rvx_grant grant;
	struct rv_record *incoming, *outgoing;
	struct bk_call expected;
};

static int rvx_check(struct rv_owner *v, const struct rvx_grant *g)
{
	lockdep_assert_held(&v->lock);
	if (v->closed)
		return -ESHUTDOWN;
	if (!g->exchange || g->owner != v)
		return -EACCES;
	if (v->borrower)
		return -EBUSY;
	if (!v->offer)
		return -ENOENT;
	if (v->generation != g->generation || v->offer->id != g->offer_id)
		return -ESTALE;
	if (v->generation == U16_MAX)
		return -EOVERFLOW;
	if (g->index >= v->len)
		return -ERANGE;
	return 0;
}

static int rvx_begin(struct rvx_tx *tx, struct rv_owner *v, const struct rvx_grant *g)
{
	int ret = rvx_check(v, g);

	if (ret)
		return ret;
	*tx = (struct rvx_tx) {
		.binding = tx, .grant = *g,
		.incoming = v->offer, .outgoing = v->items[g->index],
		.expected = { .entry = RVX_ID, .bus = RVX_ID, .channel = g->index },
	};
	return 0;
}

static int rvx_word(const struct rv_record *item)
{
	return (item->tag << 16) | item->value;
}

static int rvx_dispatch(struct rvx_tx *tx, const struct bk_call *call,
			const struct bk_request *req)
{
	const struct bk_call *e = &tx->expected;
	struct rv_owner *v;
	int ret;

	if (tx->binding != tx)
		return -ESTALE;
	/* An error or terminal call consumes this conversation. */
	tx->binding = NULL;
	v = tx->grant.owner;
	ret = rvx_check(v, &tx->grant);
	if (ret)
		return ret;
	if (v->offer != tx->incoming || v->items[tx->grant.index] != tx->outgoing)
		return -ESTALE;
	if (call->entry != e->entry || call->bus != e->bus || call->channel != e->channel ||
	    call->pc != e->pc || call->saved != e->saved || call->reply != e->reply)
		return -EPROTO;

	if (req->op == BK_OP_FINISH) {
		if ((e->pc != 2 && e->pc != 3) ||
		    !bk_match(req, BK_OP_FINISH, 0, 0, tx->outgoing->value))
			return -EPROTO;
		/* Transfer the two owning references intact. A pin is independent. */
		swap(v->items[tx->grant.index], v->offer);
		v->generation++;
		return 0;
	}

	switch (e->pc) {
	case 0:
		if (!bk_match(req, RVX_INSPECT, RVX_ROLE, 1, 0))
			return -EPROTO;
		ret = rvx_word(tx->incoming);
		break;
	case 1:
		if (req->op != RVX_STAGE || req->role != RVX_ROLE || req->resume != 2 ||
		    req->saved != tx->incoming->tag || req->arg != tx->grant.index)
			return -EPROTO;
		ret = rvx_word(tx->outgoing);
		break;
	case 2:
		if (req->op != RVX_RECHECK || req->role != RVX_ROLE || req->resume != 3 ||
		    req->saved != tx->outgoing->value || req->arg)
			return -EPROTO;
		ret = rvx_word(tx->incoming);
		break;
	default:
		return -EPROTO;
	}
	bk_resume(&tx->expected, req, ret);
	tx->binding = tx;
	return ret;
}

/* The owner mutex covers admission, all policy steps and terminal publication. */
#define RVX_BIND(name, leaf)							\
extern u64 leaf(u64 event, u64 reply);						\
BK_DEFINE_RUNNER(name##_pump, leaf, rvx_dispatch, struct rvx_tx)			\
static int name(struct rv_owner *v, const struct rvx_grant *g, s32 *out)		\
{										\
	struct rvx_tx tx;							\
	int ret;								\
										\
	if (!out)								\
		return -EINVAL;							\
	guard(mutex)(&v->lock);							\
	ret = rvx_begin(&tx, v, g);						\
	if (ret)								\
		return ret;							\
	return name##_pump(&tx, RVX_ID, RVX_ID, tx.grant.index, out);		\
}
#endif
