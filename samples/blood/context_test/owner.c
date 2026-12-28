// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/context_owner.h>
#include <linux/slab.h>

/* Empty success still owns the provider's descriptor. Never inspect its text. */
void bk_context_drop(struct bk_context_owner *o)
{
	if (o->managed) {
		security_release_secctx(o->managed);
		o->managed = NULL;
	} else if (o->fixture) {
		kfree(o->fixture);
		o->fixture = NULL;
	} else {
		return;
	}
	o->releases++;
}

static int bk_context_bound(const struct bk_context_owner *o)
{
	if (o->status < 0)
		return o->status;
	return o->length > BK_CTX_LIMIT ? BK_CTX_LIMIT + 1 : o->length;
}

static u64 bk_context_reply(u8 op, int value)
{
	return (u64)op << 56 | (u64)BK_CTX_ROLE << 48 | (u32)value;
}

int bk_context_dispatch(struct bk_context_owner *o, const struct bk_call *call,
			const struct bk_request *req)
{
	if (call->entry != BK_CTX_ID || call->bus != BK_CTX_ID ||
	    call->channel || call->saved)
		return -EPROTO;

	switch (call->pc) {
	case 0:
		if (call->reply || o->claimed || o->returned || o->releases ||
		    !bk_match(req, BK_OP_ACQUIRE, BK_CTX_ROLE, 1, 0))
			return -EPROTO;
		o->claimed = true;
		if (o->status < 0)
			return o->status;
		if (!!o->managed == !!o->fixture ||
		    (o->managed && o->length && !o->managed->context))
			return -EPROTO;
		return bk_context_bound(o);
	case 1:
		if (!o->claimed || o->status < 0 || o->returned || o->releases ||
		    call->reply != bk_context_reply(BK_OP_ACQUIRE, bk_context_bound(o)) ||
		    !bk_match(req, BK_CTX_RELEASE, BK_CTX_ROLE, 2, req->arg) ||
		    req->arg > BK_CTX_LIMIT)
			return -EPROTO;
		bk_context_drop(o);
		if (o->releases != 1)
			return -EPROTO;
		o->returned = true;
		o->summary = req->arg;
		return o->summary;
	case 2:
		if (!o->returned || o->releases != 1 ||
		    call->reply != bk_context_reply(BK_CTX_RELEASE, o->summary) ||
		    !bk_match(req, BK_OP_FINISH, 0, 0, o->summary))
			return -EPROTO;
		return 0;
	default:
		return -EPROTO;
	}
}

bool bk_binder_echo(int result, u64 word)
{
	struct bk_request req;

	if (result > 0 || result < -MAX_ERRNO || bk_decode(word, &req))
		return false;
	if (result)
		return bk_match(&req, BK_OP_FAIL, 0, 0, -result);
	return bk_match(&req, BK_OP_FINISH, 0, 0, 0);
}
