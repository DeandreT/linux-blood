/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_FENCE_H
#define _LINUX_BLOOD_FENCE_H

#include <linux/blood/abi.h>
#include <linux/blood/tcg_guest.h>

#define BK_FENCE_ID 0xad
#define BK_FENCE_ROLE 45

/* Keep the dependency on DMA_SHARED_BUFFER one-way in Kconfig. */
static inline bool bk_fence_guest(void)
{
	return IS_ENABLED(CONFIG_BLOOD_GUEST_FENCE) && bk_tcg_guest() &&
	       !IS_ENABLED(CONFIG_DEBUG_FS) && !IS_ENABLED(CONFIG_NET) &&
	       !IS_ENABLED(CONFIG_DRM) && !IS_ENABLED(CONFIG_SYNC_FILE) &&
	       !IS_ENABLED(CONFIG_SW_SYNC) && !IS_ENABLED(CONFIG_UDMABUF) &&
	       !IS_ENABLED(CONFIG_DMABUF_HEAPS);
}

enum bk_fence_op {
	BK_FENCE_READ = 0xb0, BK_FENCE_WRITE, BK_FENCE_WATCH,
	BK_FENCE_FIRST, BK_FENCE_DECIDE, BK_FENCE_LAST, BK_FENCE_AUDIT,
};

enum bk_fence_fault {
	BK_FENCE_OK, BK_FENCE_NO_SECOND, BK_FENCE_RESERVED,
	BK_FENCE_ONE_WATCH, BK_FENCE_QUEUED, BK_FENCE_AFTER_JOIN,
};

struct bk_fence_report {
	unsigned int created, added, armed, removed, queued, joined;
	unsigned int calls[2], signalled, cancelled, puts, released;
	int observed[2], status[2];
	u8 ready[4], first, decision;
	bool distinct, finalized, audited, finished;
};

/* Single task, one fresh zero-initialized scope. Never copy a live scope. */
struct bk_fence_state;
struct bk_fence_scope {
	struct bk_fence_state *state;
};

int bk_fence_begin(struct bk_fence_scope *scope, u8 channel, enum bk_fence_fault fault);
int bk_fence_dispatch(struct bk_fence_scope *scope, const struct bk_call *call,
		      const struct bk_request *req);
int bk_fence_end(struct bk_fence_scope *scope, int status, struct bk_fence_report *report);

#define BK_DEFINE_FENCE(name, policy)						\
	BK_DEFINE_RUNNER(name##_steps, policy, bk_fence_dispatch, struct bk_fence_scope) \
	static int name(u8 channel, enum bk_fence_fault fault,			\
			struct bk_fence_report *report, s32 *out)		\
	{									\
		struct bk_fence_scope scope = {};				\
		s32 result = 0;							\
		int ret;							\
		if (!report || !out)						\
			return -EINVAL;						\
		ret = bk_fence_begin(&scope, channel, fault);			\
		if (ret)							\
			return ret;						\
		ret = name##_steps(&scope, BK_FENCE_ID, BK_FENCE_ID, channel, &result); \
		ret = bk_fence_end(&scope, ret, report);				\
		if (!ret)							\
			*out = result;						\
		return ret;							\
	}
#endif
