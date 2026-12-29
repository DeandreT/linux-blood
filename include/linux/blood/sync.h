/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_SYNC_H
#define _LINUX_BLOOD_SYNC_H

#include <linux/atomic.h>
#include <linux/blood/abi.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/wait.h>

#define BK_SYNC_BUS		0x8e
#define BK_SYNC_ENTRY		0x8e
#define BK_SYNC_ROLE		14
#define BK_SYNC_LOAD		0xd0
#define BK_SYNC_CMPXCHG		0xd1
#define BK_SYNC_COUNTER		0xd2
#define BK_SYNC_ADD		0xd3
#define BK_SYNC_SUB		0xd4
#define BK_SYNC_TASK		0xd5
#define BK_SYNC_PUBLISH		0xd6
#define BK_SYNC_WAIT		0xd7
#define BK_SYNC_CANCEL		0xd8
#define BK_SYNC_TAKE		0xd9
#define BK_SYNC_RIGHT(op)	BIT((op) - BK_SYNC_LOAD)
/* Keep legacy aggregate grants unchanged. TAKE requires an explicit grant. */
#define BK_SYNC_RIGHTS		GENMASK(8, 0)
#define BK_SYNC_MAX_MS		2000
#define BK_SYNC_MAX_ACTIVE	16

struct bk_sync {
	const void *owner;
	struct mutex lock;
	wait_queue_head_t queue;
#ifdef CONFIG_BLOOD_SYNC_CREDIT
	wait_queue_head_t credits;
#endif
	struct completion drained;
	atomic_t cell;
	u64 generation;
	unsigned int active;
	u16 counter;
	u16 snapshot;
	bool live;
	bool ready;
	bool cancelled;
#ifdef CONFIG_BLOOD_SYNC_KUNIT_TEST
	struct completion first_queued;
	struct completion pair_queued;
	unsigned int queued;
#endif
};

struct bk_sync_ticket {
	struct bk_sync *service;
	u64 generation;
};

struct bk_sync_call {
	struct bk_sync *service;
	u16 rights;
	u16 last;
	u8 channel;
	u8 pc;
	bool waited;
};

void bk_sync_init(struct bk_sync *service, const void *owner);
int bk_sync_open(struct bk_sync *service, const void *owner, struct bk_sync_ticket *ticket);
int bk_sync_revoke(struct bk_sync *service, const void *owner);
int bk_sync_drain(struct bk_sync *service, const void *owner);
int bk_sync_begin(struct bk_sync_call *ctx, struct bk_sync *service, const void *owner,
		  const struct bk_sync_ticket *ticket, u8 channel, u16 rights);
int bk_sync_dispatch(struct bk_sync_call *ctx, const struct bk_call *call,
		     const struct bk_request *req);
void bk_sync_end(struct bk_sync_call *ctx);

#define BK_DEFINE_SYNC_RUNNER(name, policy)					\
	BK_DEFINE_RUNNER(name##_pump, policy, bk_sync_dispatch, struct bk_sync_call) \
	static int name(struct bk_sync *service, const void *owner,		\
			const struct bk_sync_ticket *ticket, u8 channel,		\
			u16 rights, s32 *out)					\
	{									\
		struct bk_sync_call ctx;					\
		int ret;							\
										\
		if (!out)							\
			return -EINVAL;						\
		ret = bk_sync_begin(&ctx, service, owner, ticket, channel, rights); \
		if (ret)							\
			return ret;						\
		ret = name##_pump(&ctx, BK_SYNC_ENTRY, BK_SYNC_BUS, channel, out); \
		bk_sync_end(&ctx);						\
		return ret;							\
	}

#endif /* _LINUX_BLOOD_SYNC_H */
