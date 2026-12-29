/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_RECORD_POLICY_H
#define _LINUX_BLOOD_RECORD_POLICY_H

#include <linux/blood/foundations.h>
#include <linux/blood/tcg_guest.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>

/* A named role-22 policy, never an indirect dispatch. The trusted caller
 * serializes one zeroed owner, supplies a bounded string and releases with
 * bk_f_release(). Declaration defaults and actual parameters are distinct.
 */
#define BK_DEFINE_RECORD_POLICY(tag, symbol, initial, slots, base)		\
static_assert((initial) >= 0 && (initial) <= U16_MAX);			\
static_assert((slots) >= 1 && (slots) <= 32);				\
static_assert((base) == 10 || (base) == 16);				\
extern u64 symbol(u64 event, u64 reply);					\
BK_DEFINE_RUNNER(tag##_steps, symbol, bk_f_dispatch, struct bk_f_init)	\
static int tag(struct bk_f_owner *owner, struct bk_f_params params,	\
	       enum bk_f_fault fault)						\
{										\
	struct bk_f_init tx = {							\
		.owner = owner, .params = params, .fault = fault, .radix = (base), \
		.declaration = (initial) | ((slots) << 16) |			\
			       ((base) == 16 ? BIT(22) : 0),			\
	};									\
	s32 result;								\
	int ret;								\
										\
	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())			\
		return -EPERM;							\
	if (!owner || !params.amount || !params.extent ||			\
	    (unsigned int)fault > BK_F_COMMIT)					\
		return -EINVAL;							\
	if (owner->state)							\
		return -EBUSY;							\
	ret = tag##_steps(&tx, BK_F_SCOPE, BK_F_SCOPE, 0, &result);		\
	if (!ret) {								\
		owner->state = tx.pending;					\
		tx.pending = NULL;						\
		owner->counts.transfers++;					\
	}									\
	bk_f_drop(&tx.pending, &owner->counts);					\
	return ret;								\
}
#endif
