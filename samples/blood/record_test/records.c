// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/tcg_guest.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include "records.h"
#ifdef CONFIG_SAMPLE_BLOOD_RECORD_PENDING_KUNIT_TEST
#include "pending.h"
#endif

int rv_init(struct rv_owner *v)
{
	if (!bk_tcg_guest())
		return -EPERM;
	*v = (struct rv_owner){ .generation = 1 };
	mutex_init(&v->lock);
	return 0;
}

static void rv_final(struct kref *ref)
{
	struct rv_record *p = container_of(ref, struct rv_record, ref);
	struct rv_owner *v = p->owner;

	lockdep_assert_held(&v->lock);
	v->drops[p->id]++;
	v->finals++;
	kfree(p);
}

static void rv_put(struct rv_record *p)
{
	kref_put(&p->ref, rv_final);
}

int rv_close(struct rv_owner *v)
{
	guard(mutex)(&v->lock);
	if (v->closed)
		return 0;
	if (v->borrower)
		return -EBUSY;
	v->closed = true;
	while (v->len)
		rv_put(v->items[--v->len]);
	if (v->offer)
		rv_put(v->offer);
	if (v->pin)
		rv_put(v->pin);
	v->offer = v->pin = NULL;
	kvfree(v->items);
	v->items = NULL;
	v->capacity = 0;
	return 0;
}

/* Grow only. A successful insert that grows commits one generation total. */
static int rv_grow(struct rv_owner *v, size_t count)
{
	struct rv_record **next;
	size_t bytes;

	if (check_mul_overflow(count, sizeof(*next), &bytes))
		return -EOVERFLOW;
	if (!count || count > RV_LIMIT)
		return -ERANGE;
	if (count <= v->capacity)
		return 0;
	if (v->deny_array) {
		v->deny_array = false;
		return -ENOMEM;
	}
	if (v->items)
		next = kvrealloc(v->items, bytes, GFP_KERNEL);
	else
		next = kvmalloc_array(count, sizeof(*next), GFP_KERNEL);
	if (!next)
		return -ENOMEM;
	v->items = next;
	v->capacity = count;
	return 0;
}

static int rv_offer(struct rv_owner *v, u32 arg)
{
	struct rv_record *p;

	if (v->offer)
		return -EBUSY;
	if (v->created >= RV_IDS)
		return -ENOSPC;
	if (v->deny_record) {
		v->deny_record = false;
		return -ENOMEM;
	}
	p = kmalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	kref_init(&p->ref);
	p->owner = v;
	p->id = v->created++;
	p->tag = arg >> 16;
	p->value = (u16)arg;
	v->offer = p;
	return 0;
}

static int rv_insert(struct rv_owner *v, u32 at, bool grow)
{
	int ret;

	if (!v->offer)
		return -ENOENT;
	if (at > v->len)
		return -ERANGE;
	if (v->len == v->capacity) {
		if (!grow || v->capacity == RV_LIMIT) {
			v->refused++;
			return 1; /* Producer still owns the exact same reference. */
		}
		ret = rv_grow(v, v->len + 1);
		if (ret)
			return ret;
	}
	memmove(v->items + at + 1, v->items + at, (v->len - at) * sizeof(*v->items));
	v->items[at] = v->offer;
	v->offer = NULL;
	v->len++;
	v->generation++;
	v->accepted++;
	return 0;
}

/* Transfer one item or consume a prefix of a checked drain range. */
static int rv_cut(struct rv_owner *v, u32 start, u32 count, u32 take, bool transfer)
{
	unsigned int i;

	if (start > v->len || count > v->len - start || take > count)
		return -ERANGE;
	if (!take)
		return 0;
	if (transfer) {
		if (v->offer)
			return -EBUSY;
		v->offer = v->items[start];
	} else {
		for (i = 0; i < take; i++)
			rv_put(v->items[start + i]);
	}
	memmove(v->items + start, v->items + start + take,
		(v->len - start - take) * sizeof(*v->items));
	v->len -= take;
	memset(v->items + v->len, 0, take * sizeof(*v->items));
	v->generation++;
	return take;
}

static int rv_retain(struct rv_owner *v, u8 minimum)
{
	unsigned int i, kept = 0, removed;

	for (i = 0; i < v->len; i++) {
		struct rv_record *p = v->items[i];

		if (p->tag >= minimum)
			v->items[kept++] = p;
		else
			rv_put(p);
	}
	removed = v->len - kept;
	if (removed) {
		memset(v->items + kept, 0, removed * sizeof(*v->items));
		v->len = kept;
		v->generation++;
	}
	return removed;
}

int rv_validate(struct rv_owner *v, const struct rv_range *range)
{
	lockdep_assert_held(&v->lock);
	if (v->closed)
		return -ESHUTDOWN;
	if (range->owner != v || range->generation != v->generation)
		return -ESTALE;
	if (!range->count || range->start > v->len || range->count > v->len - range->start)
		return -ERANGE;
	return 0;
}

void rv_expire(struct rv_scope *scope)
{
	struct rv_owner *v = scope->owner;

	lockdep_assert_held(&v->lock);
	if (v->borrower == scope)
		v->borrower = NULL;
	scope->slice = (struct rv_range){};
}

static int rv_borrow(struct rv_scope *scope, u32 arg)
{
	struct rv_owner *v = scope->owner;
	struct rv_range range = {
		.owner = v, .generation = v->generation,
		.start = arg >> 8, .count = (u8)arg,
	};
	int ret = rv_validate(v, &range);

	if (ret)
		return ret;
	/* An ended handle cannot be rebound to a different range in this call. */
	if (scope->issued)
		return -ESTALE;
	scope->issued = true;
	scope->slice = range;
	v->borrower = scope;
	return (arg << 16) | range.generation;
}

static int rv_word(const struct rv_record *p)
{
	return (p->tag << 16) | p->value;
}

static int rv_apply(struct rv_scope *scope, u8 op, u32 arg)
{
	struct rv_owner *v = scope->owner;
	struct rv_record *p;
	u32 index = arg >> 16;
	int ret;

	if (op == RV_GET || op == RV_END) {
		if (v->borrower != scope || (u16)arg != scope->slice.generation)
			return -ESTALE;
		ret = rv_validate(v, &scope->slice);
		if (ret)
			return ret;
		if (op == RV_END) {
			if (index)
				return -EPROTO;
			rv_expire(scope);
			return 0;
		}
		if (index >= scope->slice.count)
			return -ERANGE;
		return rv_word(v->items[scope->slice.start + index]);
	}
	if (v->borrower)
		return -EBUSY;
	switch (op) {
	case RV_SLICE:
		return index ? -EPROTO : rv_borrow(scope, arg);
	case RV_OFFER:
		return rv_offer(v, arg);
	case RV_PEEK:
		if (arg)
			return -EPROTO;
		return v->offer ? rv_word(v->offer) : -ENOENT;
	case RV_DISCARD:
		if (arg)
			return -EPROTO;
		if (!v->offer)
			return -ENOENT;
		rv_put(v->offer);
		v->offer = NULL;
		return 0;
	case RV_PIN:
		if (arg >= v->len)
			return -ERANGE;
		if (v->pin)
			return -EBUSY;
		v->pin = v->items[arg];
		kref_get(&v->pin->ref);
		return 0;
	case RV_UNPIN:
		if (arg)
			return -EPROTO;
		if (!v->pin)
			return -ENOENT;
		rv_put(v->pin);
		v->pin = NULL;
		return 0;
	}
	/* No edit may wrap, including an implicit grow during push. */
	if (v->generation == U16_MAX)
		return -EOVERFLOW;
	switch (op) {
	case RV_RESERVE:
		/* 0x00nn is absolute; 0x01nn requests nn free slots. */
		if (arg > U8_MAX) {
			u8 n = arg & U8_MAX;

			if ((arg >> 8) != 1)
				return -EPROTO;
			if (n > RV_LIMIT - v->len)
				return -ERANGE;
			if (!n)
				return 0;
			arg = v->len + n;
		}
		if (arg && arg <= v->capacity)
			return 0;
		ret = rv_grow(v, arg);
		if (!ret)
			v->generation++;
		return ret;
	case RV_PUSH:
		return arg > 1 ? -EPROTO : rv_insert(v, v->len, arg);
	case RV_INSERT:
		return rv_insert(v, arg, false);
	case RV_REMOVE:
		return rv_cut(v, arg, 1, 1, true);
	case RV_RETAIN:
		return arg > U8_MAX ? -ERANGE : rv_retain(v, arg);
	case RV_DRAIN:
		return rv_cut(v, index, (arg >> 8) & 255, arg & 255, false);
	case RV_TRUNCATE:
		if (arg > v->len)
			return -ERANGE;
		return rv_cut(v, arg, v->len - arg, v->len - arg, false);
	case RV_EDIT:
		if (index >= v->len)
			return -ERANGE;
		p = v->items[index];
		/* All get/put paths hold this same lock; no external references. */
		if (kref_read(&p->ref) != 1)
			return -EBUSY;
		p->value = (u16)arg;
		v->generation++;
		return 0;
	default:
		return -EPROTO;
	}
}

int rv_dispatch(struct rv_scope *scope, const struct bk_call *call,
		const struct bk_request *r)
{
	struct rv_owner *v = scope->owner;

	lockdep_assert_held(&v->lock);
	if (v->closed)
		return -ESHUTDOWN;
	if (call->bus != RV_ID || call->entry != RV_ID || call->channel != scope->channel ||
	    call->saved || call->pc >= BK_MAX_STEPS)
		return -EPROTO;
	if (r->op == BK_OP_FINISH)
		return 0;
	if (r->op < RV_RESERVE || r->role != RV_ROLE || r->saved ||
	    r->resume != call->pc + 1 || r->resume >= BK_MAX_STEPS || r->arg > 0xffffff)
		return -EPROTO;
	if (!(scope->rights & RV_RIGHT(r->op)))
		return -EACCES;
	if (r->op == RV_PUSH && r->arg == 1 && !(scope->rights & RV_RIGHT(RV_RESERVE)))
		return -EACCES;
	return rv_apply(scope, r->op, r->arg);
}

#ifdef CONFIG_SAMPLE_BLOOD_RECORD_PENDING_KUNIT_TEST
/* Only a validated terminal edge can grow the vector or move the offer. */
int rvp_dispatch(struct rvp_call *tx, const struct bk_call *call,
		 const struct bk_request *req)
{
	const struct rvp_grant *g = &tx->grant;
	struct rv_owner *v = tx->owner;
	u8 phase = tx->phase;
	int word;

	lockdep_assert_held(&v->lock);
	tx->phase = 2;
	if (v->closed)
		return -ESHUTDOWN;
	if (g->owner != v || g->rights != RVP_RIGHTS)
		return -EACCES;
	if (v->borrower)
		return -EBUSY;
	if (v->generation != g->generation)
		return -ESTALE;
	if (!v->offer)
		return -ENOENT;
	if (v->offer->id != g->id)
		return -ESTALE;
	if (v->generation == U16_MAX)
		return -EOVERFLOW;
	if (v->len != 2 || v->capacity != 2)
		return -ERANGE;
	if (call->entry != RV_ID || call->bus != RV_ID || call->channel != RVP_CHANNEL ||
	    call->saved || call->pc != phase)
		return -EPROTO;
	word = rv_word(v->offer);
	if (!phase) {
		if (call->reply || !bk_match(req, RV_PEEK, RV_ROLE, 1, 0))
			return -EPROTO;
		tx->phase = 1;
		return word;
	}
	if (phase != 1 || call->reply != ((u64)RV_PEEK << 56 | (u64)RV_ROLE << 48 | word) ||
	    !bk_match(req, BK_OP_FINISH, 0, 0, 1))
		return -EPROTO;
	if (word != 0x04003c)
		return -ESTALE;
	return rv_insert(v, 1, true);
}
#endif
