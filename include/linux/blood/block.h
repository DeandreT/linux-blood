/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_BLOCK_H
#define _LINUX_BLOOD_BLOCK_H

#include <linux/blk-mq.h>
#include <linux/blood/abi.h>

#define BK_BLOCK_ENTRY	0x9d
#define BK_BLOCK_BUS	0x9d
#define BK_BLOCK_ROLE	29
#define BK_BLOCK_INFO	0xf0
#define BK_BLOCK_READ	0xf1
#define BK_BLOCK_WRITE	0xf2
#define BK_BLOCK_DENY	0xf3
#define BK_BLOCK_COMMIT	0xf4
#define BK_BLOCK_END	0xf5
#define BK_BLOCK_BATCH	2

struct bk_block;

struct bk_block_io {
	unsigned int sector, count;
	bool write;
	u8 pattern;
};

struct bk_block_result {
	blk_status_t status;
	u8 first, last;
	unsigned int ends;
};

struct bk_block_stats {
	unsigned int queues, starts, rejected, last_commits, fallback_commits;
	unsigned int polls, completed, aborted, ends, removed;
	unsigned int drain_nr, drain_ends[BK_BLOCK_BATCH];
#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST
	unsigned int copy_checks, copy_denials;
#endif
};

enum bk_block_fault {
	BK_BLOCK_NORMAL, BK_BLOCK_AFTER_TAGS, BK_BLOCK_AFTER_DISK, BK_BLOCK_AFTER_ADD,
};

struct bk_block_setup {
	unsigned int tags, disks, added, deleted, puts, freed;
};

/* The caller owns a fixed-size batch until reap or close. */
int bk_block_submit(struct bk_block *b, const struct bk_block_io *io, unsigned int nr);
/* Sleepable. True on the first stop; the admitted batch can still poll and reap. */
bool bk_block_stop_admission(struct bk_block *b);
int bk_block_poll(struct bk_block *b);
int bk_block_reap(struct bk_block *b, struct bk_block_result *out, unsigned int nr);
void bk_block_close(struct bk_block *b);
void bk_block_destroy(struct bk_block *b);
void bk_block_stats(struct bk_block *b, struct bk_block_stats *stats);
bool bk_block_hidden(struct bk_block *b);

/* Internal glue for direct, non-sleeping policy calls from blk-mq. */
struct bk_block_call {
	struct bk_call expected;
	u32 info;
	u8 decision;
};

struct bk_block *bk_block_create(const struct blk_mq_ops *ops, unsigned int sectors,
				 unsigned int depth, enum bk_block_fault fault,
				 struct bk_block_setup *setup);
int bk_block_dispatch(struct bk_block_call *ctx, const struct bk_call *call,
		      const struct bk_request *req);
int bk_block_prepare(struct blk_mq_hw_ctx *hctx, struct request *rq,
		     struct bk_block_call *ctx);
blk_status_t bk_block_queue(struct blk_mq_hw_ctx *hctx, struct request *rq,
			    int status, u8 decision);
void bk_block_commit(struct blk_mq_hw_ctx *hctx, bool fallback, int status);
int bk_block_complete(struct blk_mq_hw_ctx *hctx, int status);
#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST
struct bk_block *bk_block_create_restricted(const struct blk_mq_ops *ops,
					    unsigned int sectors, unsigned int depth);
bool bk_block_ram_matches(struct bk_block *b, const u8 *expected, size_t bytes);
#endif
void bk_block_map_queues(struct blk_mq_tag_set *set);

#define BK_DEFINE_BLOCK_SERVICE(name, policy)					\
	BK_DEFINE_RUNNER(name##_run, policy, bk_block_dispatch, struct bk_block_call) \
	static int name##_step(struct bk_block_call *ctx, u8 channel)		\
	{									\
		s32 value;							\
		ctx->expected = (struct bk_call) { .entry = BK_BLOCK_ENTRY,	\
			.bus = BK_BLOCK_BUS, .channel = channel };		\
		return name##_run(ctx, BK_BLOCK_ENTRY, BK_BLOCK_BUS, channel, &value); \
	}									\
	static void name##_flush(struct blk_mq_hw_ctx *hctx, bool fallback)	\
	{									\
		struct bk_block_call ctx = {};					\
		bk_block_commit(hctx, fallback, name##_step(&ctx, 2));		\
	}									\
	static void name##_commit(struct blk_mq_hw_ctx *hctx)			\
	{									\
		name##_flush(hctx, true);					\
	}									\
	static int name##_poll(struct blk_mq_hw_ctx *hctx, struct io_comp_batch *iob) \
	{									\
		struct bk_block_call ctx = {};					\
		return bk_block_complete(hctx, name##_step(&ctx, 3));		\
	}									\
	static blk_status_t name##_queue(struct blk_mq_hw_ctx *hctx,		\
					  const struct blk_mq_queue_data *bd)	\
	{									\
		struct bk_block_call ctx = {};					\
		int ret = bk_block_prepare(hctx, bd->rq, &ctx);			\
		blk_status_t status;						\
		if (ret < 0)							\
			return BLK_STS_IOERR;					\
		ret = name##_step(&ctx, ret);					\
		status = bk_block_queue(hctx, bd->rq, ret, ctx.decision);	\
		if (status == BLK_STS_OK && bd->last)				\
			name##_flush(hctx, false);				\
		return status;							\
	}									\
	static const struct blk_mq_ops name##_ops = {				\
		.queue_rq = name##_queue, .commit_rqs = name##_commit,		\
		.poll = name##_poll, .map_queues = bk_block_map_queues,		\
	}
#endif
