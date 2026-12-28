/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_RCU_VIEW_H
#define _LINUX_BLOOD_RCU_VIEW_H

#include <linux/atomic.h>
#include <linux/blood/abi.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/srcu.h>

enum bk_view_kind { BK_VIEW_RCU = 0xf0, BK_VIEW_SRCU = 0xf1 };

/* One zeroed, stable owner; one publication; serialized management.
 * Published data and kind are immutable. Only the updater touches queued.
 */
struct bk_rcu_view {
	struct srcu_struct srcu;
	u16 __rcu *visible;
	u16 *retired;
	struct rcu_head head;
	struct completion dropped;
	atomic_t drops;
	enum bk_view_kind kind;
	bool queued;
	bool live;
};

static inline int bk_view_open(struct bk_rcu_view *v, enum bk_view_kind kind,
			       u16 value)
{
	u16 *p;
	int ret;

	if (v->kind || (kind != BK_VIEW_RCU && kind != BK_VIEW_SRCU))
		return -EINVAL;
	p = kmalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	if (kind == BK_VIEW_SRCU) {
		ret = init_srcu_struct(&v->srcu);
		if (ret) {
			kfree(p);
			return ret;
		}
	}
	init_completion(&v->dropped);
	atomic_set(&v->drops, 0);
	v->kind = kind;
	v->live = true;
	*p = value;
	rcu_assign_pointer(v->visible, p);
	return 0;
}

static void bk_view_drop(struct rcu_head *head)
{
	struct bk_rcu_view *v = container_of(head, struct bk_rcu_view, head);

	kfree(v->retired);
	atomic_inc(&v->drops);
	complete(&v->dropped); /* Last owner access by built-in callback. */
}

static inline int bk_view_revoke(struct bk_rcu_view *v)
{
	if (!v->live)
		return -ESHUTDOWN;
	if (v->queued)
		return -EALREADY;
	v->retired = rcu_replace_pointer(v->visible, NULL, 1);
	v->queued = true;
	if (v->kind == BK_VIEW_SRCU)
		call_srcu(&v->srcu, &v->head, bk_view_drop);
	else
		call_rcu(&v->head, bk_view_drop);
	return 0;
}

/* Stop admission and join every caller first. Never abandon a queued head. */
static inline void bk_view_close(struct bk_rcu_view *v)
{
	if (!v->live)
		return;
	if (!v->queued)
		bk_view_revoke(v);
	if (v->kind == BK_VIEW_SRCU) {
		synchronize_srcu_expedited(&v->srcu);
		srcu_barrier(&v->srcu);
		cleanup_srcu_struct(&v->srcu);
	} else {
		synchronize_rcu();
	}
	wait_for_completion(&v->dropped);
	v->retired = NULL;
	v->live = false;
}

/* Optional test rendezvous, per invocation and only after SRCU lookup. */
struct bk_view_pause {
	struct completion entered;
	struct completion resume;
	bool cancel;
};

static inline int bk_view_pause_srcu(struct bk_view_pause *pause)
{
	complete(&pause->entered);
	if (!wait_for_completion_timeout(&pause->resume, 5 * HZ))
		return -ETIMEDOUT;
	return pause->cancel ? -ECANCELED : 0;
}

static inline int bk_view_result(u64 word)
{
	struct bk_request end;

	if (bk_decode(word, &end))
		return -EPROTO;
	if (end.op == BK_OP_FAIL)
		return -(int)end.arg;
	if (end.op != BK_OP_FINISH || end.arg > 255)
		return -EPROTO;
	return end.arg;
}

/* A domain mismatch is refused before touching either read primitive.
 * Both calls are direct. Only a nonnegative copied decision escapes.
 */
#define BK_VIEW_BIND(tag, policy, domain)					\
extern u64 policy(u64 event, u64 reply);					\
static int tag(struct bk_rcu_view *v, u8 input, struct bk_view_pause *pause)	\
{										\
	struct bk_call c = { .entry = 0xc5, .bus = 0xc5, .channel = input };	\
	struct bk_request req;							\
	const u16 *p;								\
	int idx = 0, ret;							\
	u64 word;								\
										\
	if (!v->live)								\
		return -ESHUTDOWN;						\
	if (v->kind != (domain) || (pause && (domain) != BK_VIEW_SRCU))		\
		return -EINVAL;							\
	if (bk_decode(policy(bk_event(&c), 0), &req) ||				\
	    !bk_match(&req, domain, 69, 1, 0))					\
		return -EPROTO;							\
	if ((domain) == BK_VIEW_SRCU) {						\
		idx = srcu_read_lock(&v->srcu);					\
		p = srcu_dereference(v->visible, &v->srcu);			\
		if (p && pause) {						\
			ret = bk_view_pause_srcu(pause);				\
			if (ret)						\
				goto out;					\
		}								\
	} else {								\
		rcu_read_lock();						\
		p = rcu_dereference(v->visible);					\
	}									\
	bk_resume(&c, &req, p ? (int)READ_ONCE(*p) : -ENOENT);			\
	word = policy(bk_event(&c), c.reply);					\
	ret = p ? bk_view_result(word) : -ENOENT;				\
out:										\
	if ((domain) == BK_VIEW_SRCU)						\
		srcu_read_unlock(&v->srcu, idx);					\
	else									\
		rcu_read_unlock();						\
	return ret;								\
}
#endif
