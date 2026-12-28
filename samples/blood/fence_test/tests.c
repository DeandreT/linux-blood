// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/fence.h>
#include <linux/module.h>

extern u64 bk_fence_reader_v1(u64 event, u64 reply);
extern u64 bk_fence_writer_v1(u64 event, u64 reply);
BK_DEFINE_FENCE(run_reader, bk_fence_reader_v1)
BK_DEFINE_FENCE(run_writer, bk_fence_writer_v1)

static void balanced(struct kunit *test, const struct bk_fence_report *r)
{
	KUNIT_EXPECT_TRUE(test, r->finalized);
	KUNIT_EXPECT_EQ(test, r->created, r->puts);
	KUNIT_EXPECT_EQ(test, r->created, r->released);
	KUNIT_EXPECT_EQ(test, r->created, r->signalled);
	KUNIT_EXPECT_EQ(test, r->queued, r->joined);
	KUNIT_EXPECT_EQ(test, r->armed, r->removed + r->calls[0] + r->calls[1]);
}

static void completed(struct kunit *test, const struct bk_fence_report *r,
		      unsigned int first, unsigned int watched, int last_status)
{
	balanced(test, r);
	KUNIT_EXPECT_TRUE(test, r->distinct);
	KUNIT_EXPECT_TRUE(test, r->audited);
	KUNIT_EXPECT_TRUE(test, r->finished);
	KUNIT_EXPECT_EQ(test, r->created, 2U);
	KUNIT_EXPECT_EQ(test, r->added, 2U);
	KUNIT_EXPECT_EQ(test, r->armed, 2U);
	KUNIT_EXPECT_EQ(test, r->removed, 1U);
	KUNIT_EXPECT_EQ(test, r->queued, 1U);
	KUNIT_EXPECT_EQ(test, r->cancelled, 0U);
	KUNIT_EXPECT_EQ(test, r->first, first);
	KUNIT_EXPECT_EQ(test, r->ready[0], 1);
	KUNIT_EXPECT_EQ(test, r->ready[1], 0);
	KUNIT_EXPECT_EQ(test, r->ready[2], first ? 1 : 0);
	KUNIT_EXPECT_EQ(test, r->ready[3], 3);
	KUNIT_EXPECT_EQ(test, r->status[first], 1);
	KUNIT_EXPECT_EQ(test, r->status[first ^ 1], last_status);
	KUNIT_EXPECT_EQ(test, r->calls[watched], 1U);
	KUNIT_EXPECT_EQ(test, r->observed[watched], r->status[watched]);
	KUNIT_EXPECT_EQ(test, r->calls[watched ^ 1], 0U);
	KUNIT_EXPECT_EQ(test, r->observed[watched ^ 1], 0);
}

static void fence_reader(struct kunit *test)
{
	struct bk_fence_report r = {};
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, run_reader(0, BK_FENCE_OK, &r, &out), 0);
	completed(test, &r, 1, 1, 1);
	KUNIT_EXPECT_EQ(test, r.decision, 1);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, run_reader(1, BK_FENCE_OK, &r, &out), 0);
	completed(test, &r, 0, 1, -EIO);
	KUNIT_EXPECT_EQ(test, r.decision, 0);
	KUNIT_EXPECT_EQ(test, out, 4);
}

static void fence_writer(struct kunit *test)
{
	struct bk_fence_report r = {};
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, run_writer(0, BK_FENCE_OK, &r, &out), 0);
	completed(test, &r, 0, 0, 1);
	KUNIT_EXPECT_EQ(test, r.decision, 2);
	KUNIT_EXPECT_EQ(test, out, 2);
	KUNIT_ASSERT_EQ(test, run_writer(1, BK_FENCE_OK, &r, &out), 0);
	completed(test, &r, 1, 0, -EIO);
	KUNIT_EXPECT_EQ(test, r.decision, 2);
	KUNIT_EXPECT_EQ(test, out, 6);
}

static void fence_wire(struct kunit *test)
{
	struct bk_fence_report r = {};
	s32 out = 91;
	u64 start = 0x01adad0000000000ULL;
	u64 decide = start | (4ULL << 24);
	u64 reply = 0xb32d000000000001ULL;

	KUNIT_EXPECT_EQ(test, run_reader(2, BK_FENCE_OK, &r, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, run_writer(0, BK_FENCE_AFTER_JOIN + 1, &r, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, run_writer(0, BK_FENCE_OK, &r, NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, out, 91);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(start, 0), 0xb02d010000000000ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_writer_v1(start | 1, 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(start ^ BIT_ULL(56), 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(start ^ BIT_ULL(48), 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_writer_v1(start ^ BIT_ULL(40), 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(start | BIT_ULL(8), 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(start | (8ULL << 24), 0), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_writer_v1(start, 1), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(decide, reply), 0xb42d050000000001ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_writer_v1(decide, reply), 0xb42d050000000002ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(decide, reply | BIT_ULL(32)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_writer_v1(decide, reply ^ BIT_ULL(48)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(decide, reply ^ BIT_ULL(56)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_writer_v1(decide, reply | 2), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_fence_reader_v1(decide, 0xb32d0000fffffffbULL),
			0x0200000000000005ULL);
}

static void fence_partial(struct kunit *test)
{
	struct bk_fence_report r = {};
	s32 out = 91;

	KUNIT_ASSERT_EQ(test, run_reader(0, BK_FENCE_NO_SECOND, &r, &out), -ENOMEM);
	balanced(test, &r);
	KUNIT_EXPECT_EQ(test, r.created, 1U);
	KUNIT_EXPECT_EQ(test, r.added, 1U);
	KUNIT_EXPECT_EQ(test, r.status[0], -ECANCELED);
	KUNIT_EXPECT_EQ(test, r.status[1], 0);
	KUNIT_ASSERT_EQ(test, run_writer(1, BK_FENCE_RESERVED, &r, &out), -ECANCELED);
	balanced(test, &r);
	KUNIT_EXPECT_EQ(test, r.created, 2U);
	KUNIT_EXPECT_EQ(test, r.added, 1U);
	KUNIT_EXPECT_EQ(test, r.cancelled, 2U);
	KUNIT_EXPECT_EQ(test, r.armed, 0U);
	KUNIT_EXPECT_EQ(test, out, 91);
}

static void fence_unwatch(struct kunit *test)
{
	struct bk_fence_report r = {};
	s32 out = 91;

	KUNIT_ASSERT_EQ(test, run_reader(0, BK_FENCE_ONE_WATCH, &r, &out), -ECANCELED);
	balanced(test, &r);
	KUNIT_EXPECT_EQ(test, r.added, 2U);
	KUNIT_EXPECT_EQ(test, r.armed, 1U);
	KUNIT_EXPECT_EQ(test, r.removed, 1U);
	KUNIT_EXPECT_EQ(test, r.queued, 0U);
	KUNIT_EXPECT_EQ(test, r.cancelled, 2U);
	KUNIT_EXPECT_EQ(test, r.calls[0], 0U);
	KUNIT_EXPECT_EQ(test, out, 91);
}

static void fence_quiesce(struct kunit *test)
{
	struct bk_fence_report r = {};
	s32 out = 91;

	/* The queued worker owns the watched writer until flush_work returns. */
	KUNIT_ASSERT_EQ(test, run_reader(0, BK_FENCE_QUEUED, &r, &out), -ECANCELED);
	balanced(test, &r);
	KUNIT_EXPECT_EQ(test, r.joined, 1U);
	KUNIT_EXPECT_EQ(test, r.calls[1], 1U);
	KUNIT_EXPECT_EQ(test, r.observed[1], 1);
	KUNIT_EXPECT_EQ(test, r.status[0], -ECANCELED);
	KUNIT_EXPECT_EQ(test, r.cancelled, 1U);
	KUNIT_EXPECT_FALSE(test, r.audited);
	KUNIT_EXPECT_EQ(test, out, 91);
	/* This time the still-pending reader owns the remaining callback. */
	KUNIT_ASSERT_EQ(test, run_writer(1, BK_FENCE_AFTER_JOIN, &r, &out), -ECANCELED);
	balanced(test, &r);
	KUNIT_EXPECT_EQ(test, r.joined, 1U);
	KUNIT_EXPECT_EQ(test, r.removed, 2U);
	KUNIT_EXPECT_EQ(test, r.calls[0], 0U);
	KUNIT_EXPECT_EQ(test, r.status[1], 1);
	KUNIT_EXPECT_EQ(test, r.status[0], -ECANCELED);
	KUNIT_EXPECT_EQ(test, out, 91);
	KUNIT_ASSERT_EQ(test, run_reader(0, BK_FENCE_OK, &r, &out), 0);
	completed(test, &r, 1, 1, 1);
}

/* Raw negative probes never assert fatally between admission and teardown. */
static int edge(struct bk_fence_scope *scope, struct bk_call *c, u32 arg)
{
	struct bk_request req = {
		.op = BK_FENCE_READ + c->pc, .role = BK_FENCE_ROLE,
		.resume = c->pc + 1, .arg = arg,
	};
	int ret = bk_fence_dispatch(scope, c, &req);

	if (ret >= 0)
		bk_resume(c, &req, ret);
	return ret;
}

static void fence_replay(struct kunit *test)
{
	struct bk_fence_scope scope = {};
	struct bk_call c = { .entry = BK_FENCE_ID, .bus = BK_FENCE_ID };
	struct bk_call stale = c;
	struct bk_fence_report r = {};

	KUNIT_ASSERT_EQ(test, bk_fence_begin(&scope, 0, BK_FENCE_OK), 0);
	KUNIT_EXPECT_EQ(test, bk_fence_begin(&scope, 0, BK_FENCE_OK), -EBUSY);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 1);
	KUNIT_EXPECT_EQ(test, edge(&scope, &stale, 0), -EPROTO);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_fence_end(&scope, -EIO, &r), -EPROTO);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_fence_end(&scope, 0, &r), -ESTALE);
	balanced(test, &r);
	KUNIT_EXPECT_EQ(test, r.created, 1U);
	KUNIT_EXPECT_EQ(test, r.cancelled, 1U);
}

static void fence_bounds(struct kunit *test)
{
	struct bk_fence_scope scope = {};
	struct bk_call c = { .entry = BK_FENCE_ID, .bus = BK_FENCE_ID };
	struct bk_fence_report r = {};

	KUNIT_ASSERT_EQ(test, bk_fence_begin(&scope, 0, BK_FENCE_OK), 0);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 1);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 0);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 2), -ERANGE);
	KUNIT_EXPECT_EQ(test, bk_fence_end(&scope, 0, &r), -ERANGE);
	balanced(test, &r);
	KUNIT_EXPECT_EQ(test, r.armed, 0U);
	KUNIT_EXPECT_EQ(test, r.cancelled, 2U);

	c = (struct bk_call){ .entry = BK_FENCE_ID, .bus = BK_FENCE_ID };
	KUNIT_ASSERT_EQ(test, bk_fence_begin(&scope, 0, BK_FENCE_OK), 0);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 1);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 0);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 0);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 1), 1);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 3), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_fence_end(&scope, 0, &r), -EPROTO);
	balanced(test, &r);
	KUNIT_EXPECT_EQ(test, r.status[0], -ECANCELED);
	KUNIT_EXPECT_FALSE(test, r.finished);
}

static void fence_finish(struct kunit *test)
{
	struct bk_fence_scope scope = {};
	struct bk_call c = { .entry = BK_FENCE_ID, .bus = BK_FENCE_ID };
	struct bk_request finish = { .op = BK_OP_FINISH, .arg = 2 };
	struct bk_fence_report r = {};

	KUNIT_ASSERT_EQ(test, bk_fence_begin(&scope, 0, BK_FENCE_OK), 0);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 1);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 0);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 0);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 1), 1);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 1), 1);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 3);
	KUNIT_EXPECT_EQ(test, edge(&scope, &c, 0), 1);
	KUNIT_EXPECT_EQ(test, bk_fence_dispatch(&scope, &c, &finish), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_fence_end(&scope, 0, &r), -EPROTO);
	balanced(test, &r);
	KUNIT_EXPECT_TRUE(test, r.audited);
	KUNIT_EXPECT_FALSE(test, r.finished);
	KUNIT_EXPECT_EQ(test, r.cancelled, 0U);
}

static int guest_only(struct kunit *test)
{
	if (bk_fence_guest())
		return 0;
	kunit_err(test, "requires isolated opted-in software TCG");
	return -EOPNOTSUPP;
}

static struct kunit_case fence_cases[] = {
	KUNIT_CASE(fence_reader),
	KUNIT_CASE(fence_writer),
	KUNIT_CASE(fence_wire),
	KUNIT_CASE(fence_partial),
	KUNIT_CASE(fence_unwatch),
	KUNIT_CASE(fence_quiesce),
	KUNIT_CASE(fence_replay),
	KUNIT_CASE(fence_bounds),
	KUNIT_CASE(fence_finish),
	{}
};

static struct kunit_suite fence_suite = {
	.name = "blood-fence",
	.init = guest_only,
	.test_cases = fence_cases,
};
kunit_test_suite(fence_suite);
MODULE_LICENSE("GPL");
