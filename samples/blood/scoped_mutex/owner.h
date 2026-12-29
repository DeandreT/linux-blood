/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_SAMPLE_SCOPED_MUTEX_H
#define BLOOD_SAMPLE_SCOPED_MUTEX_H

#include <linux/blood/abi.h>
#include <linux/blood/tcg_guest.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/sched.h>

#define CELL_SCOPE	0xca
#define CELL_ROLE	74
#define CELL_LOCK	0xf0
#define CELL_TRY	0xf1
#define CELL_READ	0xf2
#define CELL_WRITE	0xf3

struct counter_cell {
	struct mutex lock;
	u8 count;
};

/* Only scalar observations survive the synchronous call. */
struct cell_stats {
	u8 mode, acquired, reads, writes, released;
};

struct cell_run {
	struct counter_cell *cell;
	struct bk_call expected;
	struct cell_stats stats;
	bool writable, held;
};

static bool cell_context(void)
{
	return in_task() && !in_atomic() && !irqs_disabled() &&
	       (current->flags & PF_KTHREAD) && !current->mm && bk_tcg_guest();
}

static int cell_dispatch(struct cell_run *r, const struct bk_call *call,
			 const struct bk_request *req)
{
	struct counter_cell *cell = r->cell;
	int result;

	if (bk_event(call) != bk_event(&r->expected) || call->reply != r->expected.reply)
		return -EPROTO;
	if (!call->pc) {
		if (r->held || (req->op != CELL_LOCK && req->op != CELL_TRY) ||
		    !bk_match(req, req->op, CELL_ROLE, 1, 0))
			return -EPROTO;
		if (!cell_context())
			return -EPERM;
		r->stats.mode = req->op;
		if (req->op == CELL_LOCK) {
			mutex_lock(&cell->lock);
			r->held = true;
		} else {
			r->held = mutex_trylock(&cell->lock);
		}
		r->stats.acquired = r->held;
		result = r->held;
	} else if (!r->held) {
		/* A miss grants no access, including to the protected byte. */
		return call->pc == 1 && r->stats.mode == CELL_TRY &&
		       bk_match(req, BK_OP_FINISH, 0, 0, 256) ? 0 : -EPROTO;
	} else {
		lockdep_assert_held(&cell->lock);
		if (call->pc == 1 && bk_match(req, CELL_READ, CELL_ROLE, 2, 0)) {
			r->stats.reads++;
			result = cell->count;
		} else if (call->pc == 2 && req->arg <= 255 &&
			   bk_match(req, CELL_WRITE, CELL_ROLE, 3, req->arg)) {
			if (!r->writable)
				return -EACCES;
			/* Stage in the checked reply until Finish echoes the value. */
			result = req->arg;
		} else if ((call->pc == 2 || call->pc == 3) &&
			   bk_match(req, BK_OP_FINISH, 0, 0, (u32)call->reply)) {
			if (call->pc == 3) {
				cell->count = req->arg;
				r->stats.writes++;
			}
			return 0;
		} else {
			return -EPROTO;
		}
	}
	bk_resume(&r->expected, req, result);
	return result;
}

static void cell_end(struct cell_run *r)
{
	if (r->held) {
		mutex_unlock(&r->cell->lock);
		r->held = false;
		r->stats.released++;
	}
}

/* Each named runner owns its stack grant through every pump exit. */
#define CELL_RUNNER(name, leaf, can_edit)					\
	BK_DEFINE_RUNNER(name##_pump, leaf, cell_dispatch, struct cell_run)	\
	static int name(struct counter_cell *cell, bool writable,		\
			struct cell_stats *stats, s32 *out)			\
	{									\
		struct cell_run r = {						\
			.cell = cell, .writable = writable && (can_edit),	\
			.expected = { .entry = CELL_SCOPE, .bus = CELL_SCOPE },	\
		};								\
		int ret = name##_pump(&r, CELL_SCOPE, CELL_SCOPE, 0, out);	\
										\
		cell_end(&r);							\
		*stats = r.stats;						\
		return ret;							\
	}

#endif
