// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/tcg_guest.h>
#include "owner.h"

/* Literal bytes only, including binary length fields; exclude the C NUL. */
#define PART(text) { .iov_base = (text), .iov_len = sizeof(text) - 1 }

static void source_init(struct iov_iter *iter, const struct kvec *parts, size_t nr)
{
	size_t i, size = 0;

	for (i = 0; i < nr; i++)
		size += parts[i].iov_len;
	iov_iter_kvec(iter, ITER_SOURCE, parts, nr, size);
}

static void same_cursor(struct kunit *test, const struct iov_iter *a, const struct iov_iter *b)
{
	KUNIT_EXPECT_PTR_EQ(test, a->kvec, b->kvec);
	KUNIT_EXPECT_EQ(test, a->nr_segs, b->nr_segs);
	KUNIT_EXPECT_EQ(test, a->iov_offset, b->iov_offset);
	KUNIT_EXPECT_EQ(test, iov_iter_count(a), iov_iter_count(b));
}

static void expect_tail(struct kunit *test, struct iov_iter iter, const char *tail, size_t n)
{
	u8 bytes[8];

	KUNIT_ASSERT_LE(test, n, sizeof(bytes));
	KUNIT_ASSERT_EQ(test, iov_iter_count(&iter), n);
	KUNIT_ASSERT_EQ(test, copy_from_iter(bytes, n, &iter), n);
	KUNIT_EXPECT_MEMEQ(test, bytes, tail, n);
}

static void expect_choice(struct kunit *test, struct iov_iter *iter, bool framed,
			  int expected, unsigned int copied)
{
	struct iov_iter before = *iter;
	struct prefix_progress progress = {};
	size_t keep = expected < 0 ? 0 : expected;
	s32 accepted = -1;

	KUNIT_EXPECT_EQ(test, select_prefix(iter, framed, &accepted, &progress),
			expected < 0 ? expected : 0);
	KUNIT_EXPECT_EQ(test, accepted, expected < 0 ? -1 : expected);
	KUNIT_EXPECT_EQ(test, progress.copied, copied);
	KUNIT_EXPECT_EQ(test, progress.reverted, copied - keep);
	KUNIT_EXPECT_EQ(test, progress.remaining, iov_iter_count(&before) - keep);
	KUNIT_EXPECT_EQ(test, iov_iter_count(iter), progress.remaining);
	if (expected < 0)
		same_cursor(test, iter, &before);
}

static void split_separator(struct kunit *test)
{
	const struct kvec parts[] = { PART("A"), PART("B|C"), PART("D") };
	struct iov_iter iter;

	source_init(&iter, parts, ARRAY_SIZE(parts));
	expect_choice(test, &iter, false, 3, 5);
	KUNIT_EXPECT_PTR_EQ(test, iter.kvec, &parts[1]);
	KUNIT_EXPECT_EQ(test, iter.iov_offset, 2U);
	expect_tail(test, iter, "CD", 2);
}

static void two_records(struct kunit *test)
{
	const struct kvec parts[] = { PART("\002A"), PART("B\002"), PART("CD") };
	struct iov_iter iter;

	source_init(&iter, parts, ARRAY_SIZE(parts));
	expect_choice(test, &iter, true, 3, 6);
	expect_tail(test, iter, "\002CD", 3);
	expect_choice(test, &iter, true, 3, 3);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 0U);
}

static void missing_separator(struct kunit *test)
{
	const struct kvec parts[] = { PART("xA"), PART("B"), PART("C") };
	struct iov_iter iter;

	source_init(&iter, parts, ARRAY_SIZE(parts));
	iov_iter_advance(&iter, 1);
	expect_choice(test, &iter, false, -ENOMSG, 3);
	expect_tail(test, iter, "ABC", 3);
}

static void incomplete_record(struct kunit *test)
{
	const struct kvec parts[] = { PART("\004"), PART("ab"), PART("c") };
	struct iov_iter iter;

	source_init(&iter, parts, ARRAY_SIZE(parts));
	expect_choice(test, &iter, true, -EAGAIN, 4);
	expect_tail(test, iter, "\004abc", 4);
}

static void empty_and_short(struct kunit *test)
{
	const struct kvec parts[] = { PART("\001"), PART("|") };
	struct iov_iter iter;

	source_init(&iter, parts, 0);
	expect_choice(test, &iter, false, -ENODATA, 0);
	expect_choice(test, &iter, true, -ENODATA, 0);
	source_init(&iter, parts, 1);
	expect_choice(test, &iter, true, -EAGAIN, 1);
	source_init(&iter, parts + 1, 1);
	expect_choice(test, &iter, false, 1, 1);
}

static void truncated_view(struct kunit *test)
{
	const struct kvec late[] = { PART("ABC"), PART("DEF|") };
	const struct kvec early[] = { PART("A|B"), PART("CDEF") };
	struct iov_iter iter;

	source_init(&iter, late, ARRAY_SIZE(late));
	expect_choice(test, &iter, false, -EMSGSIZE, 6);
	expect_tail(test, iter, "ABCDEF|", 7);
	source_init(&iter, early, ARRAY_SIZE(early));
	expect_choice(test, &iter, false, 2, 6);
	expect_tail(test, iter, "BCDEF", 5);
}

static void exact_window(struct kunit *test)
{
	const struct kvec last[] = { PART("AB"), PART("CDE|") };
	const struct kvec full[] = { PART("\005AB"), PART("CDE") };
	struct iov_iter iter;

	source_init(&iter, last, ARRAY_SIZE(last));
	expect_choice(test, &iter, false, 6, 6);
	source_init(&iter, full, ARRAY_SIZE(full));
	expect_choice(test, &iter, true, 6, 6);
}

static void invalid_length(struct kunit *test)
{
	const struct kvec zero[] = { PART("\000"), PART("AB") };
	const struct kvec large[] = { PART("\006"), PART("ABCDEF") };
	struct iov_iter iter;

	source_init(&iter, zero, ARRAY_SIZE(zero));
	expect_choice(test, &iter, true, -EINVAL, 3);
	source_init(&iter, large, ARRAY_SIZE(large));
	expect_choice(test, &iter, true, -EMSGSIZE, 6);
}

/* Exercise the native checks independently of the two well-formed authors. */
static void refused_wire(struct kunit *test, struct bk_request bad, int expected)
{
	const struct kvec parts[] = { PART("A"), PART("|B") };
	struct prefix_tx tx = {};
	struct prefix_progress progress = {};
	struct bk_request read = { .op = PREFIX_READ, .role = PREFIX_ROLE, .resume = 1 };
	struct iov_iter iter, before;
	struct bk_call call;
	s32 accepted = -1;
	int ret;

	source_init(&iter, parts, ARRAY_SIZE(parts));
	before = iter;
	KUNIT_ASSERT_EQ(test, prefix_begin(&tx, &iter), 0);
	call = tx.expected;
	ret = prefix_dispatch(&tx, &call, &read);
	KUNIT_EXPECT_EQ(test, ret, (3 << 8) | 'A');
	bk_resume(&call, &read, ret);
	ret = prefix_dispatch(&tx, &call, &bad);
	KUNIT_EXPECT_EQ(test, ret, expected);
	KUNIT_EXPECT_EQ(test, prefix_end(&tx, ret, &accepted, &progress), expected);
	KUNIT_EXPECT_EQ(test, accepted, -1);
	KUNIT_EXPECT_EQ(test, progress.copied, 3U);
	KUNIT_EXPECT_EQ(test, progress.reverted, 3U);
	KUNIT_EXPECT_EQ(test, progress.remaining, 3U);
	KUNIT_EXPECT_PTR_EQ(test, tx.source, NULL);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(tx.bytes, 0, sizeof(tx.bytes)), NULL);
	same_cursor(test, &iter, &before);
}

static void acceptance_bounds(struct kunit *test)
{
	struct bk_request req = { .op = PREFIX_ACCEPT, .role = PREFIX_ROLE, .resume = 7 };

	refused_wire(test, req, -ERANGE);
	req.arg = 4;
	refused_wire(test, req, -ERANGE);
	req.arg = 0xffffff;
	refused_wire(test, req, -ERANGE);
}

static void malformed_requests(struct kunit *test)
{
	struct bk_request req = { .op = PREFIX_ACCEPT, .role = PREFIX_ROLE, .resume = 7,
				  .arg = 2 };

	req.saved = 1;
	refused_wire(test, req, -EPROTO);
	req.saved = 0;
	req.role++;
	refused_wire(test, req, -EPROTO);
	req.role = PREFIX_ROLE;
	req.resume = 2;
	refused_wire(test, req, -EPROTO);
	req.op = PREFIX_READ; /* Skip index one. */
	refused_wire(test, req, -EPROTO);
	req = (struct bk_request) { .op = BK_OP_FINISH, .arg = 2 };
	refused_wire(test, req, -EPROTO);
}

enum pending_action { REPEAT_ACCEPT, WRONG_ECHO, COMMIT_ONCE };

static void pending_choice(struct kunit *test, enum pending_action action)
{
	const struct kvec parts[] = { PART("|A"), PART("B") };
	struct prefix_tx tx = {};
	struct prefix_progress progress = {};
	struct bk_request read = { .op = PREFIX_READ, .role = PREFIX_ROLE, .resume = 1 };
	struct bk_request accept = { .op = PREFIX_ACCEPT, .role = PREFIX_ROLE, .resume = 7,
				     .arg = 1 };
	struct bk_request finish = { .op = BK_OP_FINISH, .arg = 1 };
	struct iov_iter iter, before;
	struct bk_call call;
	bool commit = action == COMMIT_ONCE;
	s32 accepted = -1;
	int ret;

	source_init(&iter, parts, ARRAY_SIZE(parts));
	before = iter;
	KUNIT_ASSERT_EQ(test, prefix_begin(&tx, &iter), 0);
	KUNIT_EXPECT_EQ(test, prefix_begin(&tx, &iter), -EBUSY);
	call = tx.expected;
	ret = prefix_dispatch(&tx, &call, &read);
	KUNIT_EXPECT_EQ(test, ret, (3 << 8) | '|');
	bk_resume(&call, &read, ret);
	KUNIT_EXPECT_EQ(test, prefix_dispatch(&tx, &call, &accept), 1);
	bk_resume(&call, &accept, 1);
	same_cursor(test, &iter, &before);
	if (commit) {
		ret = prefix_dispatch(&tx, &call, &finish);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_EQ(test, prefix_dispatch(&tx, &call, &finish), -EALREADY);
	} else if (action == WRONG_ECHO) {
		finish.arg = 2;
		ret = prefix_dispatch(&tx, &call, &finish);
		KUNIT_EXPECT_EQ(test, ret, -EPROTO);
	} else {
		ret = prefix_dispatch(&tx, &call, &accept);
		KUNIT_EXPECT_EQ(test, ret, -EALREADY);
	}
	KUNIT_EXPECT_EQ(test, prefix_end(&tx, ret, &accepted, &progress), ret);
	KUNIT_EXPECT_EQ(test, progress.reverted, commit ? 2U : 3U);
	KUNIT_EXPECT_EQ(test, accepted, commit ? 1 : -1);
	KUNIT_EXPECT_EQ(test, prefix_dispatch(&tx, &call, &finish), -ESTALE);
	KUNIT_EXPECT_EQ(test, prefix_end(&tx, 0, &accepted, &progress), -ESTALE);
	KUNIT_EXPECT_EQ(test, accepted, commit ? 1 : -1);
	if (commit)
		expect_tail(test, iter, "AB", 2);
	else
		same_cursor(test, &iter, &before);
}

static void duplicate_accept(struct kunit *test)
{
	pending_choice(test, REPEAT_ACCEPT);
}

static void mismatched_finish(struct kunit *test)
{
	pending_choice(test, WRONG_ECHO);
}

static void stale_commit(struct kunit *test)
{
	pending_choice(test, COMMIT_ONCE);
}

static void wrong_direction(struct kunit *test)
{
	const struct kvec parts[] = { PART("A"), PART("|") };
	struct iov_iter iter, before;
	struct prefix_progress progress = {};
	s32 accepted = -1;

	iov_iter_kvec(&iter, ITER_DEST, parts, ARRAY_SIZE(parts), 2);
	before = iter;
	KUNIT_EXPECT_EQ(test, select_prefix(&iter, false, &accepted, &progress), -EINVAL);
	KUNIT_EXPECT_EQ(test, accepted, -1);
	KUNIT_EXPECT_EQ(test, progress.copied, 0U);
	same_cursor(test, &iter, &before);
}

static int prefix_init(struct kunit *test)
{
	return bk_tcg_guest() ? 0 : -EOPNOTSUPP;
}

static struct kunit_case prefix_cases[] = {
	KUNIT_CASE(split_separator),
	KUNIT_CASE(two_records),
	KUNIT_CASE(missing_separator),
	KUNIT_CASE(incomplete_record),
	KUNIT_CASE(empty_and_short),
	KUNIT_CASE(truncated_view),
	KUNIT_CASE(exact_window),
	KUNIT_CASE(invalid_length),
	KUNIT_CASE(acceptance_bounds),
	KUNIT_CASE(malformed_requests),
	KUNIT_CASE(duplicate_accept),
	KUNIT_CASE(mismatched_finish),
	KUNIT_CASE(stale_commit),
	KUNIT_CASE(wrong_direction),
	{}
};

static struct kunit_suite prefix_suite = {
	.name = "blood-iter-prefix",
	.init = prefix_init,
	.test_cases = prefix_cases,
};
kunit_test_suite(prefix_suite);
