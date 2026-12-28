/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_CPUPOLICY_H
#define _LINUX_BLOOD_CPUPOLICY_H

#include <linux/atomic.h>
#include <linux/blood/abi.h>
#include <linux/cpufreq.h>
#include <linux/irqflags.h>

#define BK_CP_SCOPE 0xa2
#define BK_CP_ROLE 34
#define BK_CP_SLOTS 5

enum bk_cp_op {
	BK_CP_ON = 0xf0, BK_CP_OFF, BK_CP_LIMITS, BK_CP_TARGET,
	BK_CP_INDEX, BK_CP_SLEEP, BK_CP_WAKE, BK_CP_FAST, BK_CP_READ,
};

#define BK_CP_RIGHT(op) BIT((op) - BK_CP_ON)
#define BK_CP_ALL GENMASK(BK_CP_READ - BK_CP_ON, 0)

struct bk_cp_state {
	u32 low, high, khz, restore;
	u8 members;
	bool asleep;
};

/* Stable address from initialization through the last caller's return. */
struct bk_cp_owner {
	atomic_t busy;
	const void *key;
	struct cpufreq_frequency_table table[BK_CP_SLOTS + 1];
	struct cpufreq_policy policy;
	struct bk_cp_state state;
	u64 epoch;
	unsigned int count;
	bool fast_capable, live;
};

struct bk_cp_call {
	struct bk_cp_owner *owner;
	struct bk_cp_state staged;
	struct bk_call expected;
	unsigned int rights;
	bool fast;
};

int bk_cp_init(struct bk_cp_owner *o, const void *key, const u32 *khz,
	       unsigned int n, bool fast);
int bk_cp_close(struct bk_cp_owner *o, const void *key);
int bk_cp_begin(struct bk_cp_call *ctx, struct bk_cp_owner *o, const void *key,
		u64 epoch, u8 channel, unsigned int rights, bool fast);
int bk_cp_dispatch(struct bk_cp_call *ctx, const struct bk_call *call,
		   const struct bk_request *req);
void bk_cp_end(struct bk_cp_call *ctx, bool commit);

/* The caller chooses the context and rights. The policy cannot upgrade them. */
#define BK_DEFINE_CP_RUNNER(name, symbol)					     \
BK_DEFINE_RUNNER(name##_steps, symbol, bk_cp_dispatch, struct bk_cp_call)	     \
static int name(struct bk_cp_owner *o, const void *key, u64 epoch, u8 channel, \
		unsigned int rights, bool fast, s32 *out)			     \
{									     \
	struct bk_cp_call ctx;						     \
	unsigned long flags = 0;					     \
	s32 value;							     \
	int ret;							     \
	if (!out)							     \
		return -EINVAL;						     \
	if (fast)							     \
		local_irq_save(flags);					     \
	ret = bk_cp_begin(&ctx, o, key, epoch, channel, rights, fast);	     \
	if (!ret) {							     \
		ret = name##_steps(&ctx, BK_CP_SCOPE, BK_CP_SCOPE, channel, &value); \
		if (!ret)						     \
			*out = value;					     \
		bk_cp_end(&ctx, !ret);					     \
	}								     \
	if (fast)							     \
		local_irq_restore(flags);				     \
	return ret;							     \
}
#endif
