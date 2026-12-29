/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_SRCU_PAIR_H
#define _LINUX_BLOOD_SRCU_PAIR_H

#include <linux/blood/rcu_view.h>

/* Zeroed stable owner. One sleepable writer serializes open, replacement,
 * revoke and close. Use bk_view_open(..., BK_VIEW_SRCU, ...) on view.
 * The embedded view keeps its one retirement slot for the final value.
 */
struct bk_srcu_pair {
	struct bk_rcu_view view;
	struct rcu_head old_head;
	u16 *old;
	atomic_t old_drops;
	bool replaced;
};

static void bk_srcu_drop_old(struct rcu_head *head)
{
	struct bk_srcu_pair *pair = container_of(head, struct bk_srcu_pair, old_head);

	kfree(pair->old);
	pair->old = NULL;
	atomic_inc(&pair->old_drops);
}

/* Offer a unique initialized kmalloc word. Success consumes it; no aliases
 * may mutate it thereafter. The single writer excludes other updates.
 */
static inline int bk_srcu_replace(struct bk_srcu_pair *pair, u16 **offer)
{
	struct bk_rcu_view *v = &pair->view;

	if (!v->live || v->queued)
		return -ESHUTDOWN;
	if (v->kind != BK_VIEW_SRCU || !*offer)
		return -EINVAL;
	if (pair->replaced)
		return -EALREADY;
	atomic_set(&pair->old_drops, 0);
	pair->old = rcu_replace_pointer(v->visible, *offer, 1);
	*offer = NULL;
	pair->replaced = true;
	call_srcu(&v->srcu, &pair->old_head, bk_srcu_drop_old);
	return 0;
}

/* After joining all users, bk_view_close(&pair->view) drains both heads
 * before destroying their shared SRCU domain. Never reuse either head.
 */
#endif /* _LINUX_BLOOD_SRCU_PAIR_H */
