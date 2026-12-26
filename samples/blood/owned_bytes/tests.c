// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/owned.h>
#include <linux/module.h>

#define BYTE_BUS	0xc1
#define BYTE_OPEN	0xc0
#define BYTE_APPEND	0xc1
#define BYTE_READ	0xc2
#define BYTE_PATCH	0xc3
#define BYTE_CLOSE	0xc4

extern u64 bk_bytes_step_v1(u64 event, u64 reply);

struct byte_call {
	struct bk_owned *owner;
	struct bk_grant grant;
	u8 op;
	u8 arg;
};

static int byte_dispatch(struct byte_call *ctx, const struct bk_call *call,
			 const struct bk_request *req)
{
	if (call->bus != BYTE_BUS || call->saved)
		return -EPROTO;
	if (call->pc == 1)
		return req->op == BK_OP_FINISH && req->arg == (u32)call->reply ?
			0 : -EPROTO;
	if (call->pc || call->reply ||
	    !bk_match(req, ctx->op, BK_ROLE_OWNED, 1, ctx->arg))
		return -EPROTO;
	return bk_owned_apply(ctx->owner, &ctx->grant, req);
}

BK_DEFINE_RUNNER(byte_run, bk_bytes_step_v1, byte_dispatch, struct byte_call)

static int byte_call(struct bk_owned *owner, u8 entry, u8 byte, s32 *out)
{
	struct byte_call ctx = { .owner = owner, .arg = byte };
	int ret;

	switch (entry) {
	case BYTE_OPEN:
		ctx.op = BK_OWN_BYTES;
		ctx.arg = 2;
		break;
	case BYTE_APPEND:
		ctx.op = BK_OWN_APPEND;
		break;
	case BYTE_READ:
		ctx.op = BK_OWN_READ;
		break;
	case BYTE_PATCH:
		ctx.op = BK_OWN_WRITE;
		break;
	case BYTE_CLOSE:
		ctx.op = BK_OWN_RELEASE;
		ctx.arg = 0;
		break;
	default:
		return -EINVAL;
	}
	guard(mutex)(&owner->lock);
	ret = bk_owned_begin(owner, &ctx.grant, BK_OWN_ALLOW(ctx.op));
	if (ret)
		return ret;
	ret = byte_run(&ctx, entry, BYTE_BUS, byte, out);
	return bk_owned_end(owner, &ctx.grant, ret);
}

static int owned_init(struct kunit *test)
{
	struct bk_owned *owner;

	owner = kunit_kzalloc(test, sizeof(*owner), GFP_KERNEL);
	if (!owner)
		return -ENOMEM;
	bk_owned_init(owner);
	test->priv = owner;
	return 0;
}

static void owned_exit(struct kunit *test)
{
	if (test->priv)
		bk_owned_close(test->priv);
}

static int apply(struct bk_owned *owner, struct bk_grant *grant, u8 op, u32 arg)
{
	struct bk_request req = {
		.op = op, .role = BK_ROLE_OWNED, .resume = 1, .arg = arg,
	};

	return bk_owned_apply(owner, grant, &req);
}

static void owned_bytes_test(struct kunit *test)
{
	struct bk_owned *owner = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, byte_call(owner, BYTE_OPEN, 0, &out), 0);
	out = -1;
	KUNIT_EXPECT_EQ(test, byte_call(owner, BYTE_READ, 0, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, byte_call(owner, BYTE_PATCH, 42, &out), -ERANGE);
	KUNIT_ASSERT_EQ(test, byte_call(owner, BYTE_APPEND, 0, &out), 0);
	KUNIT_ASSERT_EQ(test, byte_call(owner, BYTE_APPEND, 255, &out), 0);
	KUNIT_EXPECT_EQ(test, byte_call(owner, BYTE_APPEND, 1, &out), -ENOSPC);
	KUNIT_ASSERT_EQ(test, byte_call(owner, BYTE_PATCH, 42, &out), 0);
	KUNIT_ASSERT_EQ(test, byte_call(owner, BYTE_READ, 0, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 42);
	KUNIT_ASSERT_EQ(test, byte_call(owner, BYTE_READ, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 255);
	KUNIT_EXPECT_EQ(test, byte_call(owner, BYTE_READ, 2, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, out, 255);
	KUNIT_EXPECT_EQ(test, byte_call(owner, BYTE_CLOSE, 0, &out), 0);
	KUNIT_EXPECT_EQ(test, byte_call(owner, BYTE_CLOSE, 0, &out), -ENOENT);
	KUNIT_EXPECT_EQ(test, owner->releases, 1U);
}

/* A fatal KUnit assertion skips scope cleanup. Use expectations under lock. */
static void owned_box_test(struct kunit *test)
{
	struct bk_owned *owner = test->priv;
	struct bk_grant grant;

	guard(mutex)(&owner->lock);
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &grant, ~0UL), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BOX, U16_MAX), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 0), 65535);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 1), -ERANGE);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_WRITE, 37), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 0), 37);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_RESERVE, 2), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_APPEND, 0), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BOX, 0), -EEXIST);
	KUNIT_EXPECT_EQ(test, bk_owned_end(owner, &grant, -ECANCELED), -ECANCELED);
	KUNIT_EXPECT_PTR_EQ(test, owner->data, NULL);
	KUNIT_EXPECT_EQ(test, owner->releases, 1U);
}

static void owned_oom_test(struct kunit *test)
{
	struct bk_owned *owner = test->priv;
	struct bk_grant grant;
	void *before;
	s32 out = -1;

	owner->fail_alloc = true;
	KUNIT_EXPECT_EQ(test, byte_call(owner, BYTE_OPEN, 0, &out), -ENOMEM);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_PTR_EQ(test, owner->data, NULL);
	owner->fail_alloc = false;
	guard(mutex)(&owner->lock);
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &grant, ~0UL), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_VECTOR, 1), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_APPEND, 200), 0);
	KUNIT_EXPECT_EQ(test, bk_owned_end(owner, &grant, 0), 0);
	before = owner->data;
	owner->fail_alloc = true;
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &grant, ~0UL), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_RESERVE, 256), -ENOMEM);
	KUNIT_EXPECT_EQ(test, bk_owned_end(owner, &grant, -ENOMEM), -ENOMEM);
	KUNIT_EXPECT_PTR_EQ(test, owner->data, before);
	owner->fail_alloc = false;
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &grant, ~0UL), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_CAPACITY, 0), 1);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_LENGTH, 0), 1);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 0), 200);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_RESERVE, 256), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 0), 200);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 1), -ERANGE);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_CAPACITY, 0), 256);
	KUNIT_EXPECT_EQ(test, bk_owned_end(owner, &grant, 0), 0);
}

static void owned_bounds_test(struct kunit *test)
{
	struct bk_owned *owner = test->priv;
	struct bk_grant grant;
	unsigned int i;

	guard(mutex)(&owner->lock);
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &grant, ~0UL), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BYTES, 0), -ERANGE);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BYTES, 257), -ERANGE);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BOX, 65536), -ERANGE);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BYTES, 256), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_APPEND, 256), -ERANGE);
	for (i = 0; i < 256; i++)
		KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_APPEND, i), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_APPEND, 0), -ENOSPC);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_WRITE, 0xff0100), -ERANGE);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 255), 255);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_WRITE, 0xff0003), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 255), 3);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 256), -ERANGE);
	KUNIT_EXPECT_EQ(test, bk_owned_end(owner, &grant, 0), 0);
}

static void owned_grant_test(struct kunit *test)
{
	struct bk_owned *owner = test->priv;
	struct bk_grant grant = {}, stale;
	struct bk_request req = {
		.op = BK_OWN_READ, .role = BK_ROLE_OWNED, .resume = 1, .saved = 1,
	};

	guard(mutex)(&owner->lock);
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &grant, ~0UL), 0);
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &stale, ~0UL), -EBUSY);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BOX, 7), 0);
	stale = grant;
	KUNIT_EXPECT_EQ(test, apply(owner, &stale, BK_OWN_READ, 0), -ESTALE);
	grant.sequence--;
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 0), -ESTALE);
	grant.sequence++;
	grant.owner = NULL;
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 0), -ESTALE);
	grant.owner = owner;
	KUNIT_EXPECT_EQ(test, bk_owned_apply(owner, &grant, &req), -EPROTO);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_RELEASE, 0), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_RELEASE, 0), -ESTALE);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BOX, 8), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_owned_end(owner, &grant, 0), 0);
	KUNIT_EXPECT_EQ(test, bk_owned_end(owner, &grant, 0), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &grant, BK_OWN_ALLOW(BK_OWN_BOX)), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_BOX, 9), 0);
	KUNIT_EXPECT_EQ(test, apply(owner, &stale, BK_OWN_READ, 0), -ESTALE);
	KUNIT_EXPECT_EQ(test, apply(owner, &grant, BK_OWN_READ, 0), -EACCES);
	KUNIT_EXPECT_EQ(test, bk_owned_end(owner, &grant, 0), 0);
	owner->sequence = U64_MAX;
	KUNIT_EXPECT_EQ(test, bk_owned_begin(owner, &grant, ~0UL), -EOVERFLOW);
}

static void owned_close_test(struct kunit *test)
{
	struct bk_owned *owner = test->priv;
	s32 out;

	/* Exercise teardown after fixture allocation failed. */
	test->priv = NULL;
	owned_exit(test);
	test->priv = owner;

	KUNIT_ASSERT_EQ(test, byte_call(owner, BYTE_OPEN, 0, &out), 0);
	bk_owned_close(owner);
	bk_owned_close(owner);
	KUNIT_EXPECT_PTR_EQ(test, owner->data, NULL);
	KUNIT_EXPECT_EQ(test, owner->releases, 1U);
	KUNIT_EXPECT_EQ(test, byte_call(owner, BYTE_OPEN, 0, &out), -ESHUTDOWN);
}

static struct kunit_case owned_cases[] = {
	KUNIT_CASE(owned_bytes_test),
	KUNIT_CASE(owned_box_test),
	KUNIT_CASE(owned_oom_test),
	KUNIT_CASE(owned_bounds_test),
	KUNIT_CASE(owned_grant_test),
	KUNIT_CASE(owned_close_test),
	{}
};

static struct kunit_suite owned_suite = {
	.name = "blood-owned",
	.init = owned_init,
	.exit = owned_exit,
	.test_cases = owned_cases,
};
kunit_test_suite(owned_suite);

MODULE_LICENSE("GPL");
