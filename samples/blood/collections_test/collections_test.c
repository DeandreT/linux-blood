// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/blood/collections.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/workqueue.h>

extern u64 bk_slots_step_v1(u64 event, u64 reply);
extern u64 bk_index_step_v1(u64 event, u64 reply);

BK_DEFINE_COLLECTION_RUNNER(bk_slots, bk_slots_step_v1)
BK_DEFINE_COLLECTION_RUNNER(bk_index, bk_index_step_v1)

KUNIT_DEFINE_ACTION_WRAPPER(bk_drop_collection, bk_collection_destroy, struct bk_collection *)

static struct bk_collection *bk_new(struct kunit *test, enum bk_collection_kind kind,
				    unsigned int limit)
{
	struct bk_collection *owner = bk_collection_create(kind, limit);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, owner);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, bk_drop_collection, owner), 0);
	return owner;
}

/* Supplement the two real policies with controlled sequences and bad requests. */
struct bk_action {
	u16 cmd;
	u8 key, last, value;
};

static int bk_steps(struct bk_collection *owner, enum bk_collection_kind kind, u32 rights,
		    const struct bk_action *steps, unsigned int nr)
{
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request req;
	unsigned int i;
	int ret, value = 0;

	if (!nr || nr >= BK_MAX_STEPS)
		return -EINVAL;
	ret = bk_collection_begin(owner, 0, rights, true);
	if (ret)
		return ret;
	for (i = 0; i < nr; i++) {
		req = (struct bk_request) {
			.op = kind, .role = BK_COLLECTION_ROLE,
			.resume = i + 1, .saved = steps[i].cmd,
			.arg = steps[i].key << 16 | steps[i].last << 8 | steps[i].value,
		};
		ret = bk_collection_dispatch(owner, &call, &req);
		if (ret < 0)
			goto out;
		value = ret;
		bk_resume(&call, &req, ret);
	}
	req = (struct bk_request) { .op = BK_OP_FINISH };
	ret = bk_collection_dispatch(owner, &call, &req);
out:
	bk_collection_end(owner, ret);
	return ret ?: value;
}

#define BK_STEPS(owner, kind, ...) ({					\
	const struct bk_action steps[] = { __VA_ARGS__ };		\
	bk_steps(owner, kind, BK_COLLECTION_ALL, steps, ARRAY_SIZE(steps)); \
})

static void bk_bitmap_test(struct kunit *test)
{
	struct bk_collection *ids = bk_new(test, BK_BITMAP, 130);
	s32 value;

	KUNIT_ASSERT_EQ(test, bk_slots(ids, 0, BK_COLLECTION_ALL, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 1);
	KUNIT_ASSERT_EQ(test, bk_slots(ids, 0, BK_COLLECTION_ALL, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 2);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_INSERT, 129 }), 129);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_RESIZE, 3 }), -EBUSY);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_SEEK, 3 }), 129);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_ERASE, 129 }, { BK_RESIZE, 3 }), 0);
	value = -1;
	KUNIT_EXPECT_EQ(test, bk_slots(ids, 0, BK_COLLECTION_ALL, false, &value), -ENOSPC);
	KUNIT_EXPECT_EQ(test, value, -1);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_LOOKUP, 3 }), -ERANGE);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_RESIZE, 130 }, { BK_LOOKUP, 2 }), 1);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_LOOKUP, 129 }), 0);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_INSERT, 2 }), -EEXIST);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_SEEK }, { BK_NEXT }), 1);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_COUNT }), 3);
}

static void bk_list_test(struct kunit *test)
{
	struct bk_collection *list = bk_new(test, BK_LIST, 4);
	s32 value;

	KUNIT_ASSERT_EQ(test, bk_slots(list, 1, BK_COLLECTION_ALL, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 40);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(list), 2U);
	KUNIT_EXPECT_EQ(test, BK_STEPS(list, BK_LIST, { BK_STAGE, 2 }), -EEXIST);
	KUNIT_EXPECT_EQ(test, BK_STEPS(list, BK_LIST, { BK_STAGE, 7 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, BK_STEPS(list, BK_LIST, { BK_STAGE, 7 }, { BK_INSERT, 7 }), -EEXIST);
	KUNIT_EXPECT_EQ(test, BK_STEPS(list, BK_LIST, { BK_SEEK }, { BK_UNLINK },
				      { BK_NEXT }), -ESTALE);
	KUNIT_EXPECT_EQ(test, BK_STEPS(list, BK_LIST, { BK_NEXT }), -ESTALE);
	KUNIT_ASSERT_EQ(test, bk_slots(list, 2, BK_COLLECTION_READ, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 2);
	KUNIT_EXPECT_EQ(test, BK_STEPS(list, BK_LIST, { BK_SEEK }), 0x080850);
	KUNIT_EXPECT_EQ(test, BK_STEPS(list, BK_LIST, { BK_ERASE, 8 }), 0x080850);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(list), 1U);
}

static void bk_rbtree_test(struct kunit *test)
{
	struct bk_collection *rb = bk_new(test, BK_RBTREE, 3);
	s32 value;

	KUNIT_ASSERT_EQ(test, bk_index(rb, 0, BK_COLLECTION_ALL, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 120);
	KUNIT_EXPECT_EQ(test, BK_STEPS(rb, BK_RBTREE, { BK_INSERT, 4 }), -ENOSPC);
	KUNIT_EXPECT_EQ(test, BK_STEPS(rb, BK_RBTREE, { BK_LOOKUP, 8 }), 0x080851);
	KUNIT_EXPECT_EQ(test, BK_STEPS(rb, BK_RBTREE, { BK_SEEK, 12 }, { BK_NEXT }),
			BK_COLLECTION_END);
	KUNIT_EXPECT_EQ(test, BK_STEPS(rb, BK_RBTREE, { BK_ERASE, 8 }), 0x080851);
	KUNIT_EXPECT_EQ(test, BK_STEPS(rb, BK_RBTREE, { BK_REPLACE, 8 }), -ENOENT);
	KUNIT_EXPECT_EQ(test, BK_STEPS(rb, BK_RBTREE, { BK_INSERT, 3 }), -EEXIST);
	KUNIT_EXPECT_EQ(test, BK_STEPS(rb, BK_RBTREE, { BK_SEEK, 4 }), 0x0c0c78);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(rb), 2U);
}

static void bk_maple_test(struct kunit *test)
{
	struct bk_collection *mt = bk_new(test, BK_MAPLE, 5);
	s32 value;

	KUNIT_ASSERT_EQ(test, bk_index(mt, 1, BK_COLLECTION_ALL, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 20);
	KUNIT_EXPECT_EQ(test, BK_STEPS(mt, BK_MAPLE, { BK_INSERT, 1, 4, 5 },
				      { BK_INSERT, 15, 16, 6 }), -EEXIST);
	KUNIT_EXPECT_EQ(test, BK_STEPS(mt, BK_MAPLE, { BK_LOOKUP, 2 }), -ENOENT);
	KUNIT_EXPECT_EQ(test, BK_STEPS(mt, BK_MAPLE, { BK_INSERT, 9, 7, 1 }), -ERANGE);
	KUNIT_EXPECT_EQ(test, BK_STEPS(mt, BK_MAPLE, { BK_LOOKUP, 15 }), 0x0a0f07);
	KUNIT_EXPECT_EQ(test, BK_STEPS(mt, BK_MAPLE, { BK_ERASE, 13 }), 0x0a0f07);
	KUNIT_EXPECT_EQ(test, BK_STEPS(mt, BK_MAPLE, { BK_LOOKUP, 10 }), -ENOENT);
	KUNIT_EXPECT_EQ(test, BK_STEPS(mt, BK_MAPLE, { BK_INSERT, 250, 255, 0 },
				      { BK_SEEK, 255 }, { BK_NEXT }), BK_COLLECTION_END);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(mt), 2U);
}

static void bk_xarray_test(struct kunit *test)
{
	struct bk_collection *xa = bk_new(test, BK_XARRAY, 3);
	struct bk_collection *other = bk_new(test, BK_XARRAY, 3);
	s32 value;

	KUNIT_ASSERT_EQ(test, bk_slots(xa, 3, BK_COLLECTION_ALL, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 23);
	KUNIT_EXPECT_EQ(test, bk_index(other, 3, BK_COLLECTION_READ, true, &value), -ENOENT);
	KUNIT_EXPECT_EQ(test, bk_slots(xa, 3, BK_COLLECTION_ALL, false, &value), -EEXIST);
	KUNIT_ASSERT_EQ(test, bk_index(xa, 2, BIT(BK_REPLACE), true, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 23);
	KUNIT_ASSERT_EQ(test, bk_index(xa, 3, BK_COLLECTION_READ, true, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 42);
	KUNIT_EXPECT_EQ(test, BK_STEPS(xa, BK_XARRAY, { BK_INSERT, 255, 0, 255 },
				      { BK_SEEK }, { BK_NEXT }), 0xffffff);
	KUNIT_EXPECT_EQ(test, BK_STEPS(xa, BK_XARRAY, { BK_ERASE, 9 }), 0x09092a);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(xa), 1U);
}

static void bk_rollback_test(struct kunit *test)
{
	struct bk_collection *rb = bk_new(test, BK_RBTREE, 4);
	struct bk_collection *xa = bk_new(test, BK_XARRAY, 4);
	struct bk_collection *ids = bk_new(test, BK_BITMAP, 8);
	s32 value = -1;

	/* Fail the second insertion, after the policy has changed its copy. */
	bk_collection_fail_after(rb, 1);
	KUNIT_EXPECT_EQ(test, bk_index(rb, 0, BK_COLLECTION_ALL, false, &value), -ENOMEM);
	KUNIT_EXPECT_EQ(test, value, -1);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(rb), 0U);
	KUNIT_EXPECT_EQ(test, BK_STEPS(rb, BK_RBTREE, { BK_COUNT }), 0);
	KUNIT_ASSERT_EQ(test, bk_slots(xa, 3, BK_COLLECTION_ALL, false, &value), 0);
	/* First fail the snapshot allocation, then fail its replacement node. */
	bk_collection_fail_after(xa, 0);
	KUNIT_EXPECT_EQ(test, bk_index(xa, 2, BK_COLLECTION_ALL, false, &value), -ENOMEM);
	bk_collection_fail_after(xa, 1);
	KUNIT_EXPECT_EQ(test, bk_index(xa, 2, BK_COLLECTION_ALL, false, &value), -ENOMEM);
	KUNIT_ASSERT_EQ(test, bk_index(xa, 3, BK_COLLECTION_READ, false, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 23);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(xa), 1U);
	bk_collection_fail_after(ids, 1);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_RESIZE, 3 }), -ENOMEM);
	KUNIT_EXPECT_EQ(test, BK_STEPS(ids, BK_BITMAP, { BK_LOOKUP, 7 }), 0);
}

static void bk_clone_test(struct kunit *test)
{
	struct bk_collection *xa = bk_new(test, BK_XARRAY, 2);
	const struct bk_action first = { BK_LOOKUP, 9 }, second = { BK_LOOKUP, 255 };
	s32 result = -1;

	KUNIT_ASSERT_EQ(test, BK_STEPS(xa, BK_XARRAY, { BK_INSERT, 9, 0, 23 },
				      { BK_INSERT, 255, 0, 71 }), 0);
	bk_collection_fail_after(xa, 1);
	KUNIT_EXPECT_EQ(test, bk_index(xa, 2, BIT(BK_REPLACE), true, &result), -ENOMEM);
	KUNIT_EXPECT_EQ(test, result, -1);
	/* Both reads borrow the original store and must reacquire the mutex. */
	KUNIT_ASSERT_EQ(test, bk_steps(xa, BK_XARRAY, BK_COLLECTION_READ, &first, 1), 0x090917);
	KUNIT_ASSERT_EQ(test, bk_steps(xa, BK_XARRAY, BK_COLLECTION_READ, &second, 1), 0xffff47);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(xa), 2U);
	KUNIT_ASSERT_EQ(test, bk_index(xa, 2, BIT(BK_REPLACE), true, &result), 0);
	KUNIT_EXPECT_EQ(test, result, 23);
}

static void bk_grant_test(struct kunit *test)
{
	struct bk_collection *xa = bk_new(test, BK_XARRAY, 2);
	s32 value = -1;

	KUNIT_EXPECT_EQ(test, bk_slots(xa, 0, BK_COLLECTION_ALL, false, &value), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_slots(xa, 3, BK_COLLECTION_READ, false, &value), -EACCES);
	KUNIT_EXPECT_EQ(test, bk_slots(xa, 3, BIT(BK_INSERT), false, &value), -EACCES);
	KUNIT_EXPECT_EQ(test, value, -1);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(xa), 0U);
	KUNIT_EXPECT_EQ(test, BK_STEPS(xa, BK_XARRAY, { BK_STAGE, 4 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, BK_STEPS(xa, BK_XARRAY, { BK_INSERT, 7, 1 }), -EPROTO);
	KUNIT_EXPECT_EQ(test, BK_STEPS(xa, BK_XARRAY, { 0xffff }), -EPROTO);
}

struct bk_drain {
	struct work_struct reader, closer;
	struct completion held, resume, closed;
	struct bk_collection *xa;
	int observed;
};

static void bk_hold_grant(struct work_struct *work)
{
	struct bk_drain *d = container_of(work, struct bk_drain, reader);
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request req = {
		.op = BK_XARRAY, .role = BK_COLLECTION_ROLE, .saved = BK_LOOKUP,
		.resume = 1, .arg = 9 << 16,
	};

	d->observed = bk_collection_begin(d->xa, 0, BK_COLLECTION_READ, false);
	if (d->observed)
		return;
	complete(&d->held);
	if (wait_for_completion_timeout(&d->resume, 6 * HZ))
		d->observed = bk_collection_dispatch(d->xa, &call, &req);
	else
		d->observed = -ETIMEDOUT;
	bk_collection_end(d->xa, -ECANCELED);
}

static void bk_close_grant(struct work_struct *work)
{
	struct bk_drain *d = container_of(work, struct bk_drain, closer);

	bk_collection_close(d->xa);
	complete(&d->closed);
}

static void bk_close_pending_test(struct kunit *test)
{
	struct bk_drain d = { .xa = bk_new(test, BK_XARRAY, 2) };
	bool revoked = false, premature = false;
	int busy = 0, denied = 0;
	s32 result = -1;

	KUNIT_ASSERT_EQ(test, BK_STEPS(d.xa, BK_XARRAY, { BK_INSERT, 9, 0, 23 }), 0);
	init_completion(&d.held);
	init_completion(&d.resume);
	init_completion(&d.closed);
	INIT_WORK_ONSTACK(&d.reader, bk_hold_grant);
	INIT_WORK_ONSTACK(&d.closer, bk_close_grant);
	if (schedule_work(&d.reader) && wait_for_completion_timeout(&d.held, 2 * HZ)) {
		busy = bk_index(d.xa, 3, BK_COLLECTION_READ, true, &result);
		revoked = schedule_work(&d.closer) && bk_collection_wait_revoked(d.xa);
		if (revoked) {
			denied = bk_index(d.xa, 2, BK_COLLECTION_READ, true, &result);
			premature = completion_done(&d.closed);
		}
	}
	complete_all(&d.resume);
	flush_work(&d.reader);
	flush_work(&d.closer);
	destroy_work_on_stack(&d.reader);
	destroy_work_on_stack(&d.closer);
	KUNIT_ASSERT_TRUE(test, revoked);
	KUNIT_EXPECT_EQ(test, busy, -EBUSY);
	KUNIT_EXPECT_EQ(test, denied, -ENODEV);
	KUNIT_EXPECT_FALSE(test, premature);
	KUNIT_EXPECT_TRUE(test, completion_done(&d.closed));
	KUNIT_EXPECT_EQ(test, d.observed, 0x090917);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(d.xa), 0U);
	KUNIT_EXPECT_EQ(test, bk_index(d.xa, 3, BK_COLLECTION_READ, true, &result), -ENODEV);
	KUNIT_EXPECT_EQ(test, result, -1);
}

static void bk_release_test(struct kunit *test)
{
	enum bk_collection_kind kind;

	for (kind = BK_BITMAP; kind <= BK_XARRAY; kind++) {
		struct bk_collection *owner = bk_new(test, kind, 2);
		s32 value = -1;

		KUNIT_ASSERT_EQ(test, BK_STEPS(owner, kind, { BK_INSERT }), 0);
		KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), 1U);
		bk_collection_close(owner);
		bk_collection_close(owner);
		KUNIT_EXPECT_EQ(test, bk_collection_allocated(owner), 0U);
		KUNIT_EXPECT_EQ(test, bk_slots(owner, 0, BK_COLLECTION_ALL, false, &value),
				-ENODEV);
		KUNIT_EXPECT_EQ(test, value, -1);
	}
}

static void bk_continuation_test(struct kunit *test)
{
	struct bk_collection *list = bk_new(test, BK_LIST, 3);
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request req = {
		.op = BK_LIST, .role = BK_COLLECTION_ROLE, .saved = BK_INSERT,
		.arg = 0x070009, .resume = 1,
	};
	int inserted, replay, forged, skipped;

	KUNIT_ASSERT_EQ(test, bk_collection_begin(list, 0, BK_COLLECTION_ALL, false), 0);
	inserted = bk_collection_dispatch(list, &call, &req);
	replay = bk_collection_dispatch(list, &call, &req);
	bk_resume(&call, &req, inserted);
	req = (struct bk_request) {
		.op = BK_LIST, .role = BK_COLLECTION_ROLE, .saved = BK_SEEK, .resume = 2,
	};
	call.reply ^= 1;
	forged = bk_collection_dispatch(list, &call, &req);
	call.reply ^= 1;
	req.resume = 3;
	skipped = bk_collection_dispatch(list, &call, &req);
	bk_collection_end(list, -EPROTO);
	KUNIT_EXPECT_EQ(test, inserted, 0);
	KUNIT_EXPECT_EQ(test, replay, -EPROTO);
	KUNIT_EXPECT_EQ(test, forged, -EPROTO);
	KUNIT_EXPECT_EQ(test, skipped, -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(list), 0U);
}

static struct kunit_case bk_collection_cases[] = {
	KUNIT_CASE(bk_bitmap_test),
	KUNIT_CASE(bk_list_test),
	KUNIT_CASE(bk_rbtree_test),
	KUNIT_CASE(bk_maple_test),
	KUNIT_CASE(bk_xarray_test),
	KUNIT_CASE(bk_rollback_test),
	KUNIT_CASE(bk_clone_test),
	KUNIT_CASE(bk_grant_test),
	KUNIT_CASE(bk_close_pending_test),
	KUNIT_CASE(bk_continuation_test),
	KUNIT_CASE(bk_release_test),
	{}
};

static struct kunit_suite bk_collection_suite = {
	.name = "blood-collections",
	.test_cases = bk_collection_cases,
};
kunit_test_suite(bk_collection_suite);

MODULE_DESCRIPTION("Private kernel collections for Blood policy tests");
MODULE_LICENSE("GPL");
