// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/context_owner.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>
#include <linux/slab.h>

extern u64 bk_context_size_v1(u64 event, u64 reply);
extern u64 bk_context_presence_v1(u64 event, u64 reply);

BK_DEFINE_CONTEXT_OBSERVER(measure, bk_context_size_v1)
BK_DEFINE_CONTEXT_OBSERVER(presence, bk_context_presence_v1)

static int guest_only(struct kunit *test)
{
	if (bk_tcg_guest())
		return 0;
	kunit_err(test, "requires isolated opted-in QEMU TCG");
	return -EOPNOTSUPP;
}

/*
 * Private synthetic storage. It is never an LSM object. All callers use
 * fixed lengths, including one byte past the disclosure limit.
 */
static int sample(struct bk_context_owner *o, unsigned int length)
{
	if (length > BK_CTX_LIMIT + 1)
		return -EINVAL;
	*o = (struct bk_context_owner) {
		.status = length,
		.length = length,
		.fixture = kzalloc(length + 1, GFP_KERNEL),
	};
	return o->fixture ? 0 : -ENOMEM;
}

static void released_once(struct kunit *test, struct bk_context_owner *o)
{
	KUNIT_EXPECT_PTR_EQ(test, o->fixture, NULL);
	KUNIT_EXPECT_PTR_EQ(test, o->managed, NULL);
	KUNIT_EXPECT_EQ(test, o->releases, 1U);
	bk_context_drop(o);
	KUNIT_EXPECT_EQ(test, o->releases, 1U);
}

static void bounded_test(struct kunit *test)
{
	static const unsigned int sizes[] = { 0, 7, BK_CTX_LIMIT };
	struct bk_context_owner o;
	unsigned int i;
	s32 value;

	for (i = 0; i < ARRAY_SIZE(sizes); i++) {
		KUNIT_ASSERT_EQ(test, sample(&o, sizes[i]), 0);
		value = -1;
		KUNIT_EXPECT_EQ(test, measure_observe(&o, &value), 0);
		KUNIT_EXPECT_EQ(test, value, (s32)sizes[i]);
		KUNIT_EXPECT_TRUE(test, o.returned);
		released_once(test, &o);

		KUNIT_ASSERT_EQ(test, sample(&o, sizes[i]), 0);
		value = -1;
		KUNIT_EXPECT_EQ(test, presence_observe(&o, &value), 0);
		KUNIT_EXPECT_EQ(test, value, (s32)!!sizes[i]);
		KUNIT_EXPECT_TRUE(test, o.returned);
		released_once(test, &o);
	}
}

static void partial_owner_test(struct kunit *test)
{
	struct bk_context_owner o;
	s32 value = -1;

	KUNIT_ASSERT_EQ(test, sample(&o, 65), 0);
	KUNIT_EXPECT_EQ(test, measure_observe(&o, &value), -EOVERFLOW);
	KUNIT_EXPECT_TRUE(test, o.claimed);
	KUNIT_EXPECT_FALSE(test, o.returned);
	KUNIT_EXPECT_EQ(test, value, -1);
	released_once(test, &o);

	KUNIT_ASSERT_EQ(test, sample(&o, 65), 0);
	KUNIT_EXPECT_EQ(test, presence_observe(&o, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 1);
	KUNIT_EXPECT_TRUE(test, o.returned);
	released_once(test, &o);

	KUNIT_ASSERT_EQ(test, sample(&o, 3), 0);
	KUNIT_EXPECT_EQ(test, measure_observe(&o, NULL), -EINVAL);
	KUNIT_EXPECT_FALSE(test, o.claimed);
	released_once(test, &o);
}

static void acquisition_error_test(struct kunit *test)
{
	static const int errors[] = { -EOPNOTSUPP, -ENOMEM, -EINVAL };
	const struct bk_request get = {
		.op = BK_OP_ACQUIRE, .role = BK_CTX_ROLE, .resume = 1,
	};
	struct bk_call call = { .entry = BK_CTX_ID, .bus = BK_CTX_ID };
	unsigned int i;
	s32 value = -1;

	for (i = 0; i < ARRAY_SIZE(errors); i++) {
		struct bk_context_owner o = { .status = errors[i] };
		u64 expected = (u64)BK_OP_FAIL << 56 | (u32)-errors[i];

		KUNIT_EXPECT_EQ(test, measure_observe(&o, &value), errors[i]);
		KUNIT_EXPECT_TRUE(test, o.claimed);
		KUNIT_EXPECT_EQ(test, o.releases, 0U);
		KUNIT_EXPECT_EQ(test, presence_take(errors[i], NULL, &value), errors[i]);
		KUNIT_EXPECT_EQ(test, value, -1);
		/* The base runner ignores final notification returns. Check both. */
		bk_resume(&call, &get, errors[i]);
		KUNIT_EXPECT_EQ(test, bk_context_size_v1(bk_event(&call), call.reply),
				expected);
		KUNIT_EXPECT_EQ(test, bk_context_presence_v1(bk_event(&call), call.reply),
				expected);
	}
}

static void provider_boundary_test(struct kunit *test)
{
	s32 value = -1;

	/* No fixture-owned provider identifier exists. Use a result stub only. */
	KUNIT_EXPECT_EQ(test, measure_take(-EOPNOTSUPP, NULL, &value), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, measure_take(0, NULL, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, value, -1);
}

static void ownership_order_test(struct kunit *test)
{
	struct bk_context_owner o;
	struct bk_call call = { .entry = BK_CTX_ID, .bus = BK_CTX_ID };
	const struct bk_request get = {
		.op = BK_OP_ACQUIRE, .role = BK_CTX_ROLE, .resume = 1,
	};
	struct bk_request put = {
		.op = BK_CTX_RELEASE, .role = BK_CTX_ROLE, .resume = 2,
		.arg = 65,
	};
	struct bk_request finish = { .op = BK_OP_FINISH, .arg = 2 };

	KUNIT_ASSERT_EQ(test, sample(&o, 7), 0);
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &put), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &get), 7);
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &get), -EPROTO);
	bk_resume(&call, &get, 7);
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &finish), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &put), -EPROTO);
	KUNIT_EXPECT_EQ(test, o.releases, 0U);
	put.arg = 1;
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &put), 1);
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &put), -EPROTO);
	bk_resume(&call, &put, 1);
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &finish), -EPROTO);
	finish.arg = 1;
	KUNIT_EXPECT_EQ(test, bk_context_dispatch(&o, &call, &finish), 0);
	released_once(test, &o);
}

static void completed_results_test(struct kunit *test)
{
	/* Literal completed results, no Binder objects, hooks or decisions. */
	static const int results[] = { 0, -EACCES, -EPERM, -ENOMEM };
	unsigned int kind, i;
	bool ack;

	for (kind = BK_BINDER_MANAGER; kind <= BK_BINDER_FILE; kind++) {
		for (i = 0; i < ARRAY_SIZE(results); i++) {
			int rc = results[i];

			ack = false;
			KUNIT_EXPECT_EQ(test, measure_binder(kind, rc, &ack), rc);
			KUNIT_EXPECT_TRUE(test, ack);
			ack = false;
			KUNIT_EXPECT_EQ(test, presence_binder(kind, rc, &ack), rc);
			KUNIT_EXPECT_TRUE(test, ack);
		}
	}
}

static void result_integrity_test(struct kunit *test)
{
	bool ack = true;

	KUNIT_EXPECT_FALSE(test, bk_binder_echo(-EACCES, (u64)BK_OP_FINISH << 56));
	KUNIT_EXPECT_FALSE(test, bk_binder_echo(-EACCES, (u64)BK_OP_FAIL << 56 | EPERM));
	KUNIT_EXPECT_EQ(test, measure_binder(0, -EACCES, &ack), -EACCES);
	KUNIT_EXPECT_FALSE(test, ack);
	KUNIT_EXPECT_EQ(test, presence_binder(BK_BINDER_FILE, -EPERM, NULL), -EPERM);
}

static struct kunit_case context_cases[] = {
	KUNIT_CASE(bounded_test),
	KUNIT_CASE(partial_owner_test),
	KUNIT_CASE(acquisition_error_test),
	KUNIT_CASE(provider_boundary_test),
	KUNIT_CASE(ownership_order_test),
	KUNIT_CASE(completed_results_test),
	KUNIT_CASE(result_integrity_test),
	{}
};

static struct kunit_suite context_suite = {
	.name = "blood-context-owner",
	.init = guest_only,
	.test_cases = context_cases,
};
kunit_test_suite(context_suite);

MODULE_LICENSE("GPL");
