/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_SPIN_CELL_H
#define _LINUX_BLOOD_SPIN_CELL_H

#include <linux/blood/abi.h>
#include <linux/limits.h>
#include <linux/spinlock.h>

struct bk_spin_cell {
	raw_spinlock_t lock;
	u16 value;
	bool masked; /* last successful acquisition, protected by lock */
};

enum bk_cell_access { BK_CELL_WAIT, BK_CELL_TRY };

static inline int bk_cell_commit(struct bk_spin_cell *cell, u64 word)
{
	struct bk_request end;

	lockdep_assert_held(&cell->lock);
	if (bk_decode(word, &end))
		return -EPROTO;
	if (end.op == BK_OP_FAIL)
		return -(int)end.arg;
	if (end.op != BK_OP_FINISH || end.arg > U16_MAX)
		return -EPROTO;
	cell->value = end.arg;
	return 0;
}

/* Bind one immutable exclusion discipline and one direct symbol per type.
 * Separate init sites give ordinary and IRQ users distinct lockdep classes.
 */
#define BK_SPIN_CELL_BIND(tag, policy, irq)					\
extern u64 policy(u64 event, u64 reply);					\
struct tag { struct bk_spin_cell cell; };					\
static void tag##_init(struct tag *obj, u16 initial)				\
{										\
	raw_spin_lock_init(&obj->cell.lock);					\
	obj->cell.value = initial;						\
	obj->cell.masked = false;						\
}										\
static int tag##_apply(struct tag *obj, enum bk_cell_access access, u8 input)	\
{										\
	struct bk_call call = { .entry = 0xc4, .bus = 0xc4 };			\
	struct bk_spin_cell *cell = &obj->cell;					\
	struct bk_request req;							\
	unsigned long flags = 0;						\
	int ret;								\
										\
	if ((unsigned int)access > BK_CELL_TRY || input > 127)			\
		return -EINVAL;							\
	call.channel = input | (access << 7);					\
	if (bk_decode(policy(bk_event(&call), 0), &req) ||			\
	    !bk_match(&req, ((irq) ? 0xf2 : 0xf0) + access, 68, 1, 0))		\
		return -EPROTO;							\
	if (access == BK_CELL_TRY) {						\
		if (irq) {							\
			if (!raw_spin_trylock_irqsave(&cell->lock, flags))	\
				goto busy;					\
		} else if (!raw_spin_trylock(&cell->lock)) {			\
			goto busy;						\
		}								\
	} else if (irq) {							\
		raw_spin_lock_irqsave(&cell->lock, flags);			\
	} else {								\
		raw_spin_lock(&cell->lock);					\
	}									\
	if (irq)								\
		lockdep_assert_irqs_disabled();					\
	cell->masked = irqs_disabled();						\
	bk_resume(&call, &req, cell->value);					\
	ret = bk_cell_commit(cell, policy(bk_event(&call), call.reply));		\
	if (irq)								\
		raw_spin_unlock_irqrestore(&cell->lock, flags);			\
	else									\
		raw_spin_unlock(&cell->lock);					\
	return ret;								\
busy:										\
	bk_resume(&call, &req, -EBUSY);						\
	(void)policy(bk_event(&call), call.reply);				\
	return -EBUSY;								\
}
#endif
