// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/block.h>
#include <linux/blood/tcg_guest.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/workqueue.h>

extern u64 bk_scratch_v1(u64 event, u64 reply);
extern u64 bk_sealed_v1(u64 event, u64 reply);

BK_DEFINE_BLOCK_SERVICE(scratch, bk_scratch_v1);
BK_DEFINE_BLOCK_SERVICE(sealed, bk_sealed_v1);

KUNIT_DEFINE_ACTION_WRAPPER(drop_disk, bk_block_destroy, struct bk_block *)

static struct bk_block *new_disk(struct kunit *test, const struct blk_mq_ops *ops)
{
	struct bk_block *b = bk_block_create(ops, 16, 4, BK_BLOCK_NORMAL, NULL);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, drop_disk, b), 0);
	KUNIT_ASSERT_TRUE(test, bk_block_hidden(b));
	return b;
}

static void expect_setup_error(struct kunit *test, unsigned int sectors, unsigned int depth,
			       enum bk_block_fault fault, int error)
{
	struct bk_block_setup s;
	struct bk_block *b = bk_block_create(&scratch_ops, sectors, depth, fault, &s);

	if (!IS_ERR(b)) {
		bk_block_destroy(b);
		KUNIT_FAIL(test, "unexpected disk creation");
		return;
	}
	KUNIT_EXPECT_EQ(test, PTR_ERR(b), error);
	KUNIT_EXPECT_EQ(test, s.tags, (unsigned int)(fault >= BK_BLOCK_AFTER_TAGS));
	KUNIT_EXPECT_EQ(test, s.disks, (unsigned int)(fault >= BK_BLOCK_AFTER_DISK));
	KUNIT_EXPECT_EQ(test, s.added, (unsigned int)(fault == BK_BLOCK_AFTER_ADD));
	KUNIT_EXPECT_EQ(test, s.freed, s.tags);
	KUNIT_EXPECT_EQ(test, s.puts, s.disks);
	KUNIT_EXPECT_EQ(test, s.deleted, s.added);
}

static void bk_block_geometry_test(struct kunit *test)
{
	struct bk_block *b = new_disk(test, &scratch_ops);
	struct bk_block_io io[] = { { .count = 1 }, { .sector = 15, .count = 2 } };
	struct bk_block_stats s;

	expect_setup_error(test, 0, 4, BK_BLOCK_NORMAL, -EINVAL);
	expect_setup_error(test, 128, 4, BK_BLOCK_NORMAL, -EINVAL);
	expect_setup_error(test, 16, 3, BK_BLOCK_NORMAL, -EINVAL);
	expect_setup_error(test, 16, 16, BK_BLOCK_NORMAL, -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_block_submit(b, io, 3), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_block_submit(b, io, 2), -ERANGE);
	io[0].count = 9;
	KUNIT_EXPECT_EQ(test, bk_block_submit(b, io, 1), -ERANGE);
	io[0].count = 0;
	KUNIT_EXPECT_EQ(test, bk_block_submit(b, io, 1), -ERANGE);
	io[0].count = 1;
	io[0].sector = ~0U;
	KUNIT_EXPECT_EQ(test, bk_block_submit(b, io, 1), -ERANGE);
	bk_block_stats(b, &s);
	KUNIT_EXPECT_EQ(test, s.queues, 0U);
	KUNIT_EXPECT_EQ(test, s.ends, 0U);
}

static void bk_block_rollback_test(struct kunit *test)
{
	expect_setup_error(test, 16, 4, BK_BLOCK_AFTER_TAGS, -ENOMEM);
	expect_setup_error(test, 16, 4, BK_BLOCK_AFTER_DISK, -ENOMEM);
	expect_setup_error(test, 16, 4, BK_BLOCK_AFTER_ADD, -EIO);
	/* Both fixture IDs must be available after all three unwinds. */
	new_disk(test, &scratch_ops);
	new_disk(test, &sealed_ops);
}

static void bk_block_poll_test(struct kunit *test)
{
	struct bk_block *b = new_disk(test, &scratch_ops);
	struct bk_block_io io = { .sector = 2, .count = 8, .write = true, .pattern = 0xa5 };
	struct bk_block_result result;
	struct bk_block_stats s;

	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), 0);
	KUNIT_EXPECT_EQ(test, bk_block_submit(b, &io, 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, bk_block_reap(b, &result, 1), -EAGAIN);
	bk_block_stats(b, &s);
	KUNIT_EXPECT_EQ(test, s.queues, 1U);
	KUNIT_EXPECT_EQ(test, s.starts, 1U);
	KUNIT_EXPECT_EQ(test, s.last_commits, 1U);
	KUNIT_EXPECT_EQ(test, s.ends, 0U);
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 1);
	KUNIT_EXPECT_EQ(test, bk_block_poll(b), 0);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &result, 1), 0);
	KUNIT_EXPECT_EQ(test, result.status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, result.ends, 1U);
	bk_block_stats(b, &s);
	KUNIT_EXPECT_EQ(test, s.polls, 2U);
	KUNIT_EXPECT_EQ(test, s.completed, 1U);
	KUNIT_EXPECT_EQ(test, s.ends, 1U);
	io.write = false;
	io.pattern = 0;
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), 0);
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 1);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &result, 1), 0);
	KUNIT_EXPECT_EQ(test, result.status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, result.first, 0xa5);
	KUNIT_EXPECT_EQ(test, result.last, 0xa5);
}

static void bk_block_commit_test(struct kunit *test)
{
	struct bk_block *b = new_disk(test, &scratch_ops);
	struct bk_block_io io[] = {
		{ .sector = 1, .count = 1, .write = true, .pattern = 51 },
		{ .sector = 14, .count = 2, .write = true, .pattern = 99 },
	};
	struct bk_block_result r[2];
	struct bk_block_stats s;
	int ret;

	/* Observe this plug only. A schedule can split it before the rejection. */
	ret = bk_block_submit(b, io, 2);
	bk_block_stats(b, &s);
	KUNIT_ASSERT_EQ_MSG(test, ret, 0, "queues=%u starts=%u rejected=%u last=%u fallback=%u",
			    s.queues, s.starts, s.rejected, s.last_commits, s.fallback_commits);
	KUNIT_EXPECT_EQ(test, s.queues, 2U);
	KUNIT_EXPECT_EQ(test, s.starts, 1U);
	KUNIT_EXPECT_EQ(test, s.rejected, 1U);
	KUNIT_EXPECT_EQ(test, s.last_commits, 0U);
	KUNIT_EXPECT_EQ_MSG(test, s.fallback_commits, 1U,
			    "possible split plug: queues=%u starts=%u rejected=%u last=%u fallback=%u",
			    s.queues, s.starts, s.rejected, s.last_commits, s.fallback_commits);
	KUNIT_EXPECT_EQ(test, s.ends, 1U);
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 1);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, r, 2), 0);
	KUNIT_EXPECT_EQ(test, r[0].status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, r[1].status, BLK_STS_IOERR);
	KUNIT_EXPECT_EQ(test, r[0].ends, 1U);
	KUNIT_EXPECT_EQ(test, r[1].ends, 1U);
	io[0].write = io[1].write = false;
	io[0].pattern = io[1].pattern = 0;
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, io, 2), 0);
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 2);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, r, 2), 0);
	KUNIT_EXPECT_EQ(test, r[0].first, 51);
	KUNIT_EXPECT_EQ(test, r[1].first, 0);
	KUNIT_EXPECT_EQ(test, r[1].last, 0);
}

static void bk_block_policy_test(struct kunit *test)
{
	struct bk_block *a = new_disk(test, &scratch_ops);
	struct bk_block *b = new_disk(test, &sealed_ops);
	struct bk_block_io io = { .count = 1, .write = true, .pattern = 17 };
	struct bk_block_result r;
	struct bk_block_stats s;

	KUNIT_ASSERT_EQ(test, bk_block_submit(a, &io, 1), 0);
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), 0);
	KUNIT_ASSERT_EQ(test, bk_block_poll(a), 1);
	KUNIT_ASSERT_EQ(test, bk_block_reap(a, &r, 1), 0);
	KUNIT_EXPECT_EQ(test, r.status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, bk_block_poll(b), 0);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &r, 1), 0);
	KUNIT_EXPECT_EQ(test, r.status, BLK_STS_IOERR);
	KUNIT_EXPECT_EQ(test, r.ends, 1U);
	bk_block_stats(b, &s);
	KUNIT_EXPECT_EQ(test, s.starts, 0U);
	KUNIT_EXPECT_EQ(test, s.completed, 0U);
	KUNIT_EXPECT_EQ(test, s.rejected, 1U);
	bk_block_close(a);
	io.write = false;
	io.pattern = 0;
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), 0);
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 1);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &r, 1), 0);
	KUNIT_EXPECT_EQ(test, r.status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, r.first, 0);
	io.count = 2;
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), 0);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &r, 1), 0);
	KUNIT_EXPECT_EQ(test, r.status, BLK_STS_IOERR);
}

static void bk_block_denied_test(struct kunit *test)
{
	struct bk_call call = { .entry = BK_BLOCK_ENTRY, .bus = BK_BLOCK_BUS };
	struct bk_block_call ctx = { .expected = call, .info = 0x100001 };
	struct bk_request req = { .op = BK_BLOCK_INFO, .role = BK_BLOCK_ROLE, .resume = 1 };
	int info = bk_block_dispatch(&ctx, &call, &req);

	KUNIT_ASSERT_EQ(test, info, 0x100001);
	KUNIT_EXPECT_EQ(test, bk_block_dispatch(&ctx, &call, &req), -EPROTO);
	bk_resume(&call, &req, info);
	req.resume = 2;
	req.op = BK_BLOCK_WRITE;
	KUNIT_EXPECT_EQ(test, bk_block_dispatch(&ctx, &call, &req), -EACCES);
	req.op = BK_BLOCK_END;
	KUNIT_EXPECT_EQ(test, bk_block_dispatch(&ctx, &call, &req), -EACCES);
	req.op = BK_BLOCK_READ;
	req.arg = 1;
	KUNIT_EXPECT_EQ(test, bk_block_dispatch(&ctx, &call, &req), -EPROTO);
	req.arg = 0;
	call.reply ^= 1;
	KUNIT_EXPECT_EQ(test, bk_block_dispatch(&ctx, &call, &req), -EPROTO);
}

static void bk_block_drain_test(struct kunit *test)
{
	struct bk_block *b = new_disk(test, &scratch_ops);
	struct bk_block_io io[] = { { .count = 1 }, { .sector = 5, .count = 2 } };
	struct bk_block_stats s;

	KUNIT_ASSERT_EQ(test, bk_block_submit(b, io, 2), 0);
	bk_block_stats(b, &s);
	KUNIT_ASSERT_EQ(test, s.starts, 2U);
	KUNIT_ASSERT_EQ(test, s.ends, 0U);
	bk_block_close(b);
	bk_block_close(b);
	bk_block_stats(b, &s);
	KUNIT_EXPECT_EQ(test, s.aborted, 2U);
	KUNIT_EXPECT_EQ(test, s.completed, 2U);
	KUNIT_EXPECT_EQ(test, s.ends, 2U);
	KUNIT_EXPECT_EQ(test, s.drain_nr, 2U);
	KUNIT_EXPECT_EQ(test, s.drain_ends[0], 1U);
	KUNIT_EXPECT_EQ(test, s.drain_ends[1], 1U);
	KUNIT_EXPECT_EQ(test, s.polls, 0U);
	KUNIT_EXPECT_EQ(test, s.removed, 1U);
	KUNIT_EXPECT_EQ(test, bk_block_poll(b), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_block_submit(b, io, 1), -ENODEV);
}

static void bk_block_mixed_drain_test(struct kunit *test)
{
	struct bk_block *b = new_disk(test, &scratch_ops);
	struct bk_block_io io[] = {
		{ .sector = 1, .count = 1, .write = true, .pattern = 51 },
		{ .sector = 14, .count = 2, .write = true, .pattern = 99 },
	};
	struct bk_block_result r[2];
	struct bk_block_stats s;
	unsigned int i;

	/* The core ends the protected write; the other still awaits poll. */
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, io, 2), 0);
	bk_block_stats(b, &s);
	KUNIT_ASSERT_EQ(test, s.queues, 2U);
	KUNIT_ASSERT_EQ(test, s.starts, 1U);
	KUNIT_ASSERT_EQ(test, s.rejected, 1U);
	KUNIT_ASSERT_EQ(test, s.ends, 1U);
	KUNIT_ASSERT_EQ(test, s.completed, 0U);
	KUNIT_ASSERT_EQ(test, s.aborted, 0U);
	KUNIT_ASSERT_EQ(test, s.polls, 0U);

	for (i = 0; i < 2; i++) {
		bk_block_close(b);
		bk_block_stats(b, &s);
		KUNIT_EXPECT_EQ(test, s.aborted, 1U);
		KUNIT_EXPECT_EQ(test, s.completed, 1U);
		KUNIT_EXPECT_EQ(test, s.ends, 2U);
		KUNIT_EXPECT_EQ(test, s.drain_nr, 2U);
		KUNIT_EXPECT_EQ(test, s.drain_ends[0], 1U);
		KUNIT_EXPECT_EQ(test, s.drain_ends[1], 1U);
		KUNIT_EXPECT_EQ(test, s.polls, 0U);
		KUNIT_EXPECT_EQ(test, s.removed, 1U);
	}
	KUNIT_EXPECT_EQ(test, bk_block_poll(b), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_block_reap(b, r, 2), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_block_submit(b, io, 2), -ENODEV);
}

#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_ADMISSION_KUNIT_TEST
struct admission_peer {
	struct work_struct work;
	struct completion done;
	struct bk_block *disk;
	bool stopped;
};

static void stop_admission_work(struct work_struct *work)
{
	struct admission_peer *peer = container_of(work, struct admission_peer, work);

	peer->stopped = bk_block_stop_admission(peer->disk);
	complete(&peer->done);
}

static void bk_block_admission_test(struct kunit *test)
{
	struct bk_block *b = new_disk(test, &scratch_ops);
	struct bk_block_io io = { .sector = 2, .count = 1, .write = true, .pattern = 0xa5 };
	struct admission_peer peer = { .disk = b };
	struct bk_block_stats base, s;
	struct bk_block_result result;
	bool finished;
	int i;

	/* Seed RAM, then measure the read separately from this write. */
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), 0);
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 1);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &result, 1), 0);
	KUNIT_ASSERT_EQ(test, result.status, BLK_STS_OK);
	KUNIT_ASSERT_EQ(test, result.ends, 1U);
	bk_block_stats(b, &base);
	KUNIT_ASSERT_EQ(test, base.completed, 1U);
	KUNIT_ASSERT_EQ(test, base.ends, 1U);
	KUNIT_ASSERT_EQ(test, base.aborted, 0U);

	io.write = false;
	io.pattern = 0;
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), 0);
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), -EBUSY);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &result, 1), -EAGAIN);
	bk_block_stats(b, &s);
	KUNIT_ASSERT_EQ(test, s.queues, base.queues + 1);
	KUNIT_ASSERT_EQ(test, s.starts, base.starts + 1);
	KUNIT_ASSERT_EQ(test, s.last_commits + s.fallback_commits,
			base.last_commits + base.fallback_commits + 1);
	KUNIT_ASSERT_EQ(test, s.ends, base.ends);
	KUNIT_ASSERT_EQ(test, s.completed, base.completed);

	/* No gate held. Even on timeout, join before assertions or teardown. */
	init_completion(&peer.done);
	INIT_WORK_ONSTACK(&peer.work, stop_admission_work);
	finished = schedule_work(&peer.work) && wait_for_completion_timeout(&peer.done, 5 * HZ);
	flush_work(&peer.work);
	destroy_work_on_stack(&peer.work);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_ASSERT_TRUE(test, peer.stopped);
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), -ENODEV);
	KUNIT_EXPECT_FALSE(test, bk_block_stop_admission(b));
	KUNIT_ASSERT_TRUE(test, bk_block_hidden(b));
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &result, 1), -EAGAIN);
	bk_block_stats(b, &s);
	KUNIT_ASSERT_EQ(test, s.polls, base.polls);
	KUNIT_ASSERT_EQ(test, s.completed, base.completed);
	KUNIT_ASSERT_EQ(test, s.ends, base.ends);
	KUNIT_ASSERT_EQ(test, s.removed, 0U);

	result = (struct bk_block_result) { .status = BLK_STS_IOERR };
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 1);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, &result, 1), 0);
	KUNIT_EXPECT_EQ(test, result.status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, result.first, 0xa5);
	KUNIT_EXPECT_EQ(test, result.last, 0xa5);
	KUNIT_EXPECT_EQ(test, result.ends, 1U);
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &io, 1), -ENODEV);
	KUNIT_EXPECT_TRUE(test, bk_block_hidden(b));

	for (i = 0; i < 2; i++) {
		bk_block_close(b);
		bk_block_stats(b, &s);
		KUNIT_EXPECT_EQ(test, s.queues, base.queues + 1);
		KUNIT_EXPECT_EQ(test, s.starts, base.starts + 1);
		KUNIT_EXPECT_EQ(test, s.rejected, base.rejected);
		KUNIT_EXPECT_EQ(test, s.polls, base.polls + 1);
		KUNIT_EXPECT_EQ(test, s.completed, base.completed + 1);
		KUNIT_EXPECT_EQ(test, s.ends, base.ends + 1);
		KUNIT_EXPECT_EQ(test, s.aborted, 0U);
		KUNIT_EXPECT_EQ(test, s.drain_nr, 0U);
		KUNIT_EXPECT_EQ(test, s.removed, 1U);
	}
}
#endif

#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST
static void check_mixed_copy(struct kunit *test, bool stop)
{
	const struct bk_block_io seed = {
		.sector = 2, .count = 2, .write = true, .pattern = 0xa5,
	};
	const struct bk_block_io io[] = {
		{ .sector = 2, .count = 1 },
		{ .sector = 3, .count = 1, .write = true, .pattern = 0x3c },
	};
	struct bk_block_result out[2];
	struct bk_block_stats base, s;
	struct bk_block *b;
	size_t bytes = 16 * SECTOR_SIZE;
	u8 *expected;
	int i;

	expected = kunit_kzalloc(test, bytes, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, expected);
	b = bk_block_create_restricted(&scratch_ops, 16, 4);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, drop_disk, b), 0);
	KUNIT_ASSERT_TRUE(test, bk_block_hidden(b));

	/* Both source and destination start nonzero, with zero guards. */
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, &seed, 1), 0);
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 1);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, out, 1), 0);
	KUNIT_ASSERT_EQ(test, out[0].status, BLK_STS_OK);
	KUNIT_ASSERT_EQ(test, out[0].ends, 1U);
	memset(expected + 2 * SECTOR_SIZE, 0xa5, 2 * SECTOR_SIZE);
	KUNIT_ASSERT_TRUE(test, bk_block_ram_matches(b, expected, bytes));
	bk_block_stats(b, &base);
	KUNIT_ASSERT_EQ(test, base.copy_checks, 1U);
	KUNIT_ASSERT_EQ(test, base.copy_denials, 0U);

	KUNIT_ASSERT_EQ(test, bk_block_submit(b, io, 2), 0);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, out, 2), -EAGAIN);
	bk_block_stats(b, &s);
	KUNIT_ASSERT_EQ(test, s.queues, base.queues + 2);
	KUNIT_ASSERT_EQ(test, s.starts, base.starts + 2);
	KUNIT_ASSERT_EQ(test, s.rejected, 0U);
	KUNIT_ASSERT_EQ(test, s.completed, base.completed);
	KUNIT_ASSERT_EQ(test, s.ends, base.ends);
	KUNIT_ASSERT_EQ(test, s.polls, base.polls);
	KUNIT_ASSERT_EQ(test, s.copy_checks, base.copy_checks);
	KUNIT_ASSERT_GT(test, s.last_commits + s.fallback_commits,
			base.last_commits + base.fallback_commits);
	if (stop)
		KUNIT_ASSERT_TRUE(test, bk_block_stop_admission(b));
	KUNIT_ASSERT_EQ(test, bk_block_submit(b, io, 2), stop ? -ENODEV : -EBUSY);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, out, 2), -EAGAIN);
	KUNIT_ASSERT_EQ(test, bk_block_poll(b), 2);
	bk_block_stats(b, &s);
	KUNIT_EXPECT_EQ(test, s.polls, base.polls + 1);
	KUNIT_EXPECT_EQ(test, s.completed, base.completed + 2);
	KUNIT_EXPECT_EQ(test, s.ends, base.ends + 2);
	KUNIT_EXPECT_EQ(test, s.copy_checks, base.copy_checks + 2);
	KUNIT_EXPECT_EQ(test, s.copy_denials, stop ? 1U : 0U);
	KUNIT_EXPECT_EQ(test, bk_block_poll(b), 0);
	KUNIT_ASSERT_EQ(test, bk_block_reap(b, out, 2), 0);
	KUNIT_EXPECT_EQ(test, out[0].status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, out[0].first, 0xa5);
	KUNIT_EXPECT_EQ(test, out[0].last, 0xa5);
	KUNIT_EXPECT_EQ(test, out[1].status, stop ? BLK_STS_IOERR : BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, out[0].ends, 1U);
	KUNIT_EXPECT_EQ(test, out[1].ends, 1U);
	if (stop)
		KUNIT_EXPECT_EQ(test, bk_block_submit(b, io, 2), -ENODEV);
	else
		memset(expected + 3 * SECTOR_SIZE, 0x3c, SECTOR_SIZE);
	KUNIT_EXPECT_TRUE(test, bk_block_ram_matches(b, expected, bytes));

	for (i = 0; i < 2; i++) {
		bk_block_close(b);
		bk_block_stats(b, &s);
		KUNIT_EXPECT_EQ(test, s.queues, base.queues + 2);
		KUNIT_EXPECT_EQ(test, s.starts, base.starts + 2);
		KUNIT_EXPECT_EQ(test, s.rejected, 0U);
		KUNIT_EXPECT_EQ(test, s.polls, base.polls + 2);
		KUNIT_EXPECT_EQ(test, s.copy_checks, base.copy_checks + 2);
		KUNIT_EXPECT_EQ(test, s.copy_denials, stop ? 1U : 0U);
		KUNIT_EXPECT_EQ(test, s.completed, base.completed + 2);
		KUNIT_EXPECT_EQ(test, s.ends, base.ends + 2);
		KUNIT_EXPECT_EQ(test, s.aborted, 0U);
		KUNIT_EXPECT_EQ(test, s.drain_nr, 0U);
		KUNIT_EXPECT_EQ(test, s.removed, 1U);
	}
}

static void bk_block_running_copy_test(struct kunit *test)
{
	check_mixed_copy(test, false);
}

static void bk_block_stopped_copy_test(struct kunit *test)
{
	check_mixed_copy(test, true);
}
#endif

static int bk_block_guest(struct kunit *test)
{
	if (bk_tcg_guest())
		return 0;
	kunit_err(test, "expected opted-in QEMU TCG with hypervisor CPUID");
	return -EOPNOTSUPP;
}

static struct kunit_case bk_block_cases[] = {
	KUNIT_CASE(bk_block_geometry_test),
	KUNIT_CASE(bk_block_rollback_test),
	KUNIT_CASE(bk_block_poll_test),
	KUNIT_CASE(bk_block_commit_test),
	KUNIT_CASE(bk_block_policy_test),
	KUNIT_CASE(bk_block_denied_test),
	KUNIT_CASE(bk_block_drain_test),
	KUNIT_CASE(bk_block_mixed_drain_test),
#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_ADMISSION_KUNIT_TEST
	KUNIT_CASE(bk_block_admission_test),
#endif
#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST
	KUNIT_CASE(bk_block_running_copy_test),
	KUNIT_CASE(bk_block_stopped_copy_test),
#endif
	{}
};

static struct kunit_suite bk_block_suite = {
	.name = "blood-block",
	.init = bk_block_guest,
	.test_cases = bk_block_cases,
};
kunit_test_suite(bk_block_suite);

MODULE_DESCRIPTION("Blood hidden RAM disk guest fixtures");
MODULE_LICENSE("GPL");
