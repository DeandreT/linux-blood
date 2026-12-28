/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_CONTEXT_OWNER_H
#define _LINUX_BLOOD_CONTEXT_OWNER_H

#include <linux/blood/abi.h>
#include <linux/security.h>

#define BK_CTX_ID	0xb2
#define BK_CTX_ROLE	50
#define BK_CTX_LIMIT	64
#define BK_CTX_RELEASE	0xe0
#define BK_CTX_RESULT	0xe1

enum bk_binder_kind {
	BK_BINDER_MANAGER = 1,
	BK_BINDER_TRANSACTION,
	BK_BINDER_OBJECT,
	BK_BINDER_FILE,
};

/* Internal to one synchronous invocation. Never expose the native owner. */
struct bk_context_owner {
	struct lsm_context *managed;
	void *fixture;
	int status;
	u32 length;
	unsigned int releases;
	bool claimed;
	bool returned;
	s32 summary;
};

int bk_context_dispatch(struct bk_context_owner *owner, const struct bk_call *call,
			const struct bk_request *req);
void bk_context_drop(struct bk_context_owner *owner);
bool bk_binder_echo(int result, u64 word);

/*
 * take consumes the result of one completed, non-NULL-output lookup.
 * An acquired context must be surrendered even if the leaf exits early.
 * binder is a separate observer of an already completed kernel decision.
 * Its acknowledgment is diagnostic only. Always return the original result.
 */
#define BK_DEFINE_CONTEXT_OBSERVER(name, policy)					\
	BK_DEFINE_RUNNER(name##_steps, policy, bk_context_dispatch,		\
			 struct bk_context_owner)				\
	static int name##_observe(struct bk_context_owner *o, s32 *out)		\
	{									\
		int ret = name##_steps(o, BK_CTX_ID, BK_CTX_ID, 0, out);	\
										\
		bk_context_drop(o);						\
		return o->status < 0 ? o->status : ret;				\
	}									\
	static inline int name##_take(int status, struct lsm_context *ctx,	\
				      s32 *out)					\
	{									\
		struct bk_context_owner o = { .status = status };		\
										\
		if (status >= 0) {						\
			if (!ctx)						\
				return -EINVAL;					\
			o.managed = ctx;					\
			o.length = ctx->len;					\
		}								\
		return name##_observe(&o, out);					\
	}									\
	static inline int name##_binder(enum bk_binder_kind kind, int result,	\
				 bool *ack)					\
	{									\
		struct bk_call call = { .entry = BK_CTX_ID, .bus = BK_CTX_ID,	\
					.channel = kind };			\
		const struct bk_request note = { .op = BK_CTX_RESULT,		\
					.role = BK_CTX_ROLE, .resume = 1 };	\
										\
		if (!ack)							\
			return result;						\
		*ack = false;							\
		if (kind < BK_BINDER_MANAGER || kind > BK_BINDER_FILE ||	\
		    result > 0 || result < -MAX_ERRNO)				\
			return result;						\
		bk_resume(&call, &note, result);				\
		*ack = bk_binder_echo(result, policy(bk_event(&call), call.reply)); \
		return result;							\
	}

#endif /* _LINUX_BLOOD_CONTEXT_OWNER_H */
