// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/module.h>

#include "scan.h"

#define SHORT_RECORD	(2 * PAGE_SIZE + 17)

extern u64 bk_virtual_blank_v1(u64 event, u64 reply);
extern u64 bk_virtual_count_v1(u64 event, u64 reply);

DEFINE_SCAN(run_blank, bk_virtual_blank_v1)
DEFINE_SCAN(run_count, bk_virtual_count_v1)

static int scan_init(struct kunit *test)
{
	if (!in_task() || irqs_disabled() || in_atomic() || !bk_tcg_guest())
		return -EOPNOTSUPP;
	return 0;
}

static void balanced(struct kunit *test, struct scan *s, unsigned int allocations,
		     unsigned int borrows)
{
	KUNIT_EXPECT_TRUE(test, s->closed);
	KUNIT_EXPECT_NULL(test, s->data);
	KUNIT_EXPECT_EQ(test, s->allocations, allocations);
	KUNIT_EXPECT_EQ(test, s->frees, allocations);
	KUNIT_EXPECT_EQ(test, s->borrows, borrows);
	KUNIT_EXPECT_EQ(test, s->returns, borrows);
	scan_close(s);
	KUNIT_EXPECT_EQ(test, s->frees, allocations);
}

static void expect_walk(struct kunit *test, struct scan *s, unsigned int visits,
			unsigned int first, unsigned int second, unsigned int last)
{
	balanced(test, s, 1, visits);
	KUNIT_EXPECT_EQ(test, s->offset, s->length);
	KUNIT_EXPECT_EQ(test, s->visits, visits);
	KUNIT_EXPECT_EQ(test, s->expected.pc, 4);
	KUNIT_EXPECT_EQ(test, s->bytes[0], PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, s->bytes[1], PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, s->bytes[2], visits == 3 ? 17U : 0U);
	KUNIT_EXPECT_EQ(test, s->used[0], first);
	KUNIT_EXPECT_EQ(test, s->used[1], second);
	KUNIT_EXPECT_EQ(test, s->used[2], last);
}

static void check_record(struct kunit *test, enum scan_image image, size_t length,
			 int blank, int count, unsigned int first, unsigned int second,
			 unsigned int last)
{
	struct scan a = { .owner = current, .length = length, .image = image };
	struct scan b = { .owner = current, .length = length, .image = image };
	unsigned int visits = length == SHORT_RECORD ? 3 : 2;
	s32 skip = -1, occupied = -1;

	KUNIT_ASSERT_EQ(test, run_blank(&a, &skip), 0);
	KUNIT_EXPECT_EQ(test, skip, blank);
	expect_walk(test, &a, visits, first, second, last);
	KUNIT_ASSERT_EQ(test, run_count(&b, &occupied), 0);
	KUNIT_EXPECT_EQ(test, occupied, count);
	expect_walk(test, &b, visits, first, second, last);
}

static void scan_blank(struct kunit *test)
{
	check_record(test, EMPTY_RECORD, SHORT_RECORD, 1, 0, 0, 0, 0);
}

static void scan_occupied(struct kunit *test)
{
	/* Zero final fragment: both policies must remember earlier input. */
	check_record(test, SPARSE_RECORD, SHORT_RECORD, 0, 3, 1, 2, 0);
	check_record(test, FULL_RECORD, SHORT_RECORD, 0, SHORT_RECORD, PAGE_SIZE, PAGE_SIZE, 17);
}

static void scan_final_only(struct kunit *test)
{
	check_record(test, LAST_BYTE, SHORT_RECORD, 0, 1, 0, 0, 1);
}

static void scan_exact_end(struct kunit *test)
{
	check_record(test, LAST_BYTE, 2 * PAGE_SIZE, 0, 1, 0, 1, 0);
}

static void scan_allocation_failure(struct kunit *test)
{
	struct scan s = { .owner = current, .length = SHORT_RECORD, .fault = FAIL_ALLOC };
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, run_blank(&s, &out), -ENOMEM);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, s.injected, 1U);
	KUNIT_EXPECT_EQ(test, s.visits, 0U);
	balanced(test, &s, 0, 0);
}

static void scan_partial_failure(struct kunit *test)
{
	struct scan s = { .owner = current, .length = SHORT_RECORD,
			  .image = SPARSE_RECORD, .fault = FAIL_SECOND };
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, run_count(&s, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, s.injected, 1U);
	KUNIT_EXPECT_EQ(test, s.offset, PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, s.visits, 1U);
	KUNIT_EXPECT_EQ(test, s.used[0], 1U);
	KUNIT_EXPECT_EQ(test, s.bytes[1], 0U);
	balanced(test, &s, 1, 2);
}

static void scan_stale(struct kunit *test)
{
	struct scan s = { .owner = current, .length = SHORT_RECORD };
	struct bk_request next = { .op = SCAN_NEXT, .role = SCAN_ROLE, .resume = 2 };
	struct bk_call c;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, run_count(&s, &out), 0);
	c = s.expected;
	c.entry = c.bus = SCAN_SCOPE;
	KUNIT_EXPECT_EQ(test, scan_dispatch(&s, &c, &next), -ESTALE);
	out = -1;
	KUNIT_EXPECT_EQ(test, run_blank(&s, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, out, -1);
	balanced(test, &s, 1, 3);
}

/* Direct controls use the same authorizer. No fatal exits with live data. */
static void scan_denied(struct kunit *test)
{
	struct scan s = { .owner = current, .length = SHORT_RECORD };
	struct bk_call c = { .entry = SCAN_SCOPE, .bus = SCAN_SCOPE };
	struct bk_request r = { .op = SCAN_BEGIN, .role = SCAN_ROLE, .resume = 1 };
	int ret;

	ret = scan_dispatch(&s, &c, &r);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret)
		goto out;
	bk_resume(&c, &r, ret);
	r = (struct bk_request){ .op = BK_OP_FINISH };
	KUNIT_EXPECT_EQ(test, scan_dispatch(&s, &c, &r), -EPROTO);
	r = (struct bk_request){ .op = SCAN_RELEASE, .role = SCAN_ROLE, .resume = 3 };
	KUNIT_EXPECT_EQ(test, scan_dispatch(&s, &c, &r), -EPROTO);
	r.op = SCAN_NEXT;
	r.resume = 2;
	r.arg = 1;
	KUNIT_EXPECT_EQ(test, scan_dispatch(&s, &c, &r), -EPROTO);
	r.arg = 0;
	r.role--;
	KUNIT_EXPECT_EQ(test, scan_dispatch(&s, &c, &r), -EPROTO);
	r.role = SCAN_ROLE;
	r.resume = 3;
	KUNIT_EXPECT_EQ(test, scan_dispatch(&s, &c, &r), -EPROTO);
	r.resume = 2;
	r.saved = 1;
	KUNIT_EXPECT_EQ(test, scan_dispatch(&s, &c, &r), -EPROTO);
	r.saved = 0;
	c.reply ^= 1;
	KUNIT_EXPECT_EQ(test, scan_dispatch(&s, &c, &r), -ESTALE);
	KUNIT_EXPECT_EQ(test, s.offset, 0U);
	KUNIT_EXPECT_EQ(test, s.visits, 0U);
out:
	scan_close(&s);
	balanced(test, &s, 1, 0);
}

static struct kunit_case scan_cases[] = {
	KUNIT_CASE(scan_blank),
	KUNIT_CASE(scan_occupied),
	KUNIT_CASE(scan_final_only),
	KUNIT_CASE(scan_exact_end),
	KUNIT_CASE(scan_allocation_failure),
	KUNIT_CASE(scan_partial_failure),
	KUNIT_CASE(scan_stale),
	KUNIT_CASE(scan_denied),
	{}
};

static struct kunit_suite scan_suite = {
	.name = "blood-virtual-scan",
	.init = scan_init,
	.test_cases = scan_cases,
};
kunit_test_suite(scan_suite);
MODULE_LICENSE("GPL");
