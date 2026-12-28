// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the linked policy exclusively through the trusted C entry. */
#include <kunit/test.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/limits.h>
#include <linux/platform_device.h>
#include <linux/sched/task.h>
#include <linux/unaligned.h>

#include "resource.h"

#define UNTOUCHED	0xdeadbeefU
#define TEST_WAIT	msecs_to_jiffies(3000)

struct resource_case {
	struct platform_device *pdev;
	struct bk_resource *resource;
	struct task_struct *caller;
	struct task_struct *closer;
	struct completion returned;
	struct completion unbound;
	int status;
	u32 output;
};

static struct bk_resource_config sample_config(u32 word)
{
	struct bk_resource_config config = {
		.length = 8,
		.rights = BK_RESOURCE_SIZE | BK_RESOURCE_READ,
	};

	put_unaligned_le32(word, config.bytes + 4);
	return config;
}

static void destroy_case(void *data)
{
	struct resource_case *c = data;

	/* A fatal assertion may have interrupted either handshake. */
	complete_all(&c->resource->resume);
	if (c->closer)
		kthread_stop_put(c->closer);
	if (c->caller)
		kthread_stop_put(c->caller);
	platform_device_unregister(c->pdev);
	bk_resource_put(c->resource);
}

static struct resource_case *create_case(struct kunit *test,
					 const struct bk_resource_config *config)
{
	struct resource_case *c;
	int ret;

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);
	c->pdev = bk_resource_create(config);
	if (IS_ERR(c->pdev))
		return ERR_CAST(c->pdev);
	c->resource = bk_resource_get(c->pdev);
	if (IS_ERR(c->resource)) {
		platform_device_unregister(c->pdev);
		return ERR_CAST(c->resource);
	}
	init_completion(&c->returned);
	init_completion(&c->unbound);
	c->output = UNTOUCHED;
	ret = kunit_add_action_or_reset(test, destroy_case, c);
	if (ret)
		return ERR_PTR(ret);
	return c;
}

static void expect_call(struct kunit *test, struct bk_resource_config config,
			int expected, unsigned int sizes, unsigned int reads)
{
	struct resource_case *c = create_case(test, &config);
	struct bk_resource_trace *trace;
	int ret;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c);
	trace = &c->resource->trace;
	ret = bk_resource_invoke_v2(c->resource, &c->output);
	KUNIT_EXPECT_EQ(test, ret, expected < 0 ? expected : 0);
	KUNIT_EXPECT_EQ(test, trace->raw, (s64)expected);
	KUNIT_EXPECT_EQ(test, trace->calls, 1U);
	KUNIT_EXPECT_EQ(test, trace->sizes, sizes);
	KUNIT_EXPECT_EQ(test, trace->reads, reads);
	KUNIT_EXPECT_EQ(test, trace->revokes, 1U);
	KUNIT_EXPECT_NE(test, trace->token, 0ULL);
	KUNIT_EXPECT_EQ(test, bk_resource_check_token(c->resource, trace->token), -ESTALE);
	if (expected < 0) {
		KUNIT_EXPECT_EQ(test, c->output, UNTOUCHED);
		KUNIT_EXPECT_EQ(test, trace->accesses, 0U);
	} else {
		KUNIT_EXPECT_EQ(test, c->output, (u32)expected);
		KUNIT_EXPECT_EQ(test, trace->accesses, 1U);
		KUNIT_EXPECT_EQ(test, trace->observed, get_unaligned_le32(config.bytes + 4));
	}
}

static void direct_value(struct kunit *test)
{
	expect_call(test, sample_config(0x89abcdef), 0xcdef, 1, 1);
}

static void direct_unsigned(struct kunit *test)
{
	expect_call(test, sample_config(U32_MAX), 65535, 1, 1);
}

static void direct_short(struct kunit *test)
{
	struct bk_resource_config config = sample_config(1);

	config.length = 7;
	expect_call(test, config, -ERANGE, 1, 0);
}

static void direct_extent_overflow(struct kunit *test)
{
	struct bk_resource_config config = sample_config(1);

	config.length = U64_MAX;
	expect_call(test, config, -EOVERFLOW, 1, 0);
}

static void direct_size_failure(struct kunit *test)
{
	struct bk_resource_config config = sample_config(1);

	config.size_error = -EPROBE_DEFER;
	expect_call(test, config, -EPROBE_DEFER, 1, 0);
}

static void direct_read_failure(struct kunit *test)
{
	struct bk_resource_config config = sample_config(1);

	config.read_error = -EIO;
	expect_call(test, config, -EIO, 1, 1);
}

static void direct_rights(struct kunit *test)
{
	struct bk_resource_config config = sample_config(1);

	config.rights = BK_RESOURCE_READ;
	expect_call(test, config, -EACCES, 0, 0);
	config.rights = BK_RESOURCE_SIZE;
	expect_call(test, config, -EACCES, 1, 0);
}

static int run_call(void *data)
{
	struct resource_case *c = data;

	c->status = bk_resource_invoke_v2(c->resource, &c->output);
	complete(&c->returned);
	return 0;
}

static int run_unbind(void *data)
{
	struct resource_case *c = data;

	device_release_driver(&c->pdev->dev);
	complete(&c->unbound);
	return 0;
}

/* Pin the task before waking it, even if it can return immediately. */
static int start_task(struct resource_case *c, bool unbind)
{
	struct task_struct *task;

	task = kthread_create(unbind ? run_unbind : run_call, c,
			      "bk-direct-%s", unbind ? "close" : "call");
	if (IS_ERR(task))
		return PTR_ERR(task);
	if (unbind)
		c->closer = get_task_struct(task);
	else
		c->caller = get_task_struct(task);
	wake_up_process(task);
	return 0;
}

static void direct_exclusion(struct kunit *test)
{
	struct bk_resource_config config = sample_config(0x1234);
	struct resource_case *a, *b;
	struct bk_resource *r;
	u32 out = UNTOUCHED;
	u64 token;

	b = create_case(test, &config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	config = sample_config(0x89abcdef);
	config.pause_read = true;
	a = create_case(test, &config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	r = a->resource;
	KUNIT_ASSERT_EQ(test, start_task(a, false), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&r->reading, TEST_WAIT), 0UL);
	token = r->trace.token;
	KUNIT_EXPECT_NE(test, token, 0ULL);
	/* Exact token, different current task. Neither denial alters the owner. */
	KUNIT_EXPECT_EQ(test, bk_resource_check_token(r, token), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_resource_check_token(b->resource, token), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_resource_invoke_v2(r, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, bk_resource_invoke_v2(b->resource, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, b->resource->trace.calls, 0U);
	KUNIT_EXPECT_EQ(test, out, UNTOUCHED);
	complete(&r->resume);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&a->returned, TEST_WAIT), 0UL);
	KUNIT_EXPECT_FALSE(test, r->trace.timed_out);
	KUNIT_EXPECT_EQ(test, a->status, 0);
	KUNIT_EXPECT_EQ(test, a->output, 0xcdefU);
	KUNIT_EXPECT_EQ(test, r->trace.accesses, 1U);
	KUNIT_EXPECT_EQ(test, r->trace.revokes, 1U);
	KUNIT_EXPECT_EQ(test, bk_resource_invoke_v2(b->resource, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0x1234U);
	KUNIT_EXPECT_GT(test, b->resource->trace.token, token);
	KUNIT_EXPECT_EQ(test, bk_resource_check_token(r, token), -ESTALE);
}

static void expect_close(struct kunit *test, int read_error)
{
	struct bk_resource_config config = sample_config(0xffffffff);
	int expected = read_error ?: -ENODEV;
	struct resource_case *c;
	struct bk_resource *r;
	u32 out = UNTOUCHED;

	config.pause_read = true;
	config.read_error = read_error;
	c = create_case(test, &config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c);
	r = c->resource;
	KUNIT_ASSERT_EQ(test, start_task(c, false), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&r->reading, TEST_WAIT), 0UL);
	KUNIT_ASSERT_EQ(test, start_task(c, true), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&r->closing, TEST_WAIT), 0UL);
	KUNIT_EXPECT_FALSE(test, completion_done(&r->drained));
	KUNIT_EXPECT_FALSE(test, completion_done(&c->unbound));
	KUNIT_EXPECT_FALSE(test, completion_done(&c->returned));
	KUNIT_EXPECT_EQ(test, bk_resource_invoke_v2(r, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, UNTOUCHED);

	complete(&r->resume);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&c->returned, TEST_WAIT), 0UL);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&c->unbound, TEST_WAIT), 0UL);
	KUNIT_EXPECT_TRUE(test, completion_done(&r->drained));
	KUNIT_EXPECT_NULL(test, r->provider);
	KUNIT_EXPECT_FALSE(test, r->trace.timed_out);
	KUNIT_EXPECT_EQ(test, r->trace.calls, 1U);
	KUNIT_EXPECT_EQ(test, r->trace.sizes, 1U);
	KUNIT_EXPECT_EQ(test, r->trace.reads, 1U);
	KUNIT_EXPECT_EQ(test, r->trace.accesses, 0U);
	KUNIT_EXPECT_EQ(test, r->trace.revokes, 1U);
	KUNIT_EXPECT_EQ(test, r->trace.raw, (s64)expected);
	KUNIT_EXPECT_EQ(test, c->status, expected);
	KUNIT_EXPECT_EQ(test, c->output, UNTOUCHED);
	KUNIT_EXPECT_EQ(test, bk_resource_check_token(r, r->trace.token), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_resource_invoke_v2(r, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, UNTOUCHED);
}

static void direct_revoke(struct kunit *test)
{
	expect_close(test, 0);
}

static void direct_first_error(struct kunit *test)
{
	/* A provider error already latched when close starts must win. */
	expect_close(test, -EIO);
}

static void direct_scope_controls(struct kunit *test)
{
	struct bk_resource_config config = sample_config(0x89abcdef);
	struct bk_scope_checks checks = { };
	struct resource_case *a, *b;
	struct bk_resource *r;
	u32 out = UNTOUCHED;

	a = create_case(test, &config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	b = create_case(test, &config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	r = a->resource;
	KUNIT_ASSERT_EQ(test, bk_resource_scope_checks(r, b->resource, &checks, &out), 0);
	KUNIT_EXPECT_EQ(test, checks.premature, -EPROTO);
	KUNIT_EXPECT_EQ(test, checks.stale, -ESTALE);
	KUNIT_EXPECT_EQ(test, checks.nested, -EBUSY);
	KUNIT_EXPECT_EQ(test, checks.bad_offset, -EACCES);
	KUNIT_EXPECT_EQ(test, checks.first_read, 0x89abcdefLL);
	KUNIT_EXPECT_EQ(test, checks.duplicate, -EPROTO);
	KUNIT_EXPECT_EQ(test, checks.exhausted, -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, out, UNTOUCHED);
	KUNIT_EXPECT_EQ(test, r->trace.revokes, 3U);
	KUNIT_EXPECT_EQ(test, r->trace.sizes, 2U);
	KUNIT_EXPECT_EQ(test, r->trace.reads, 1U);
	KUNIT_EXPECT_EQ(test, r->trace.accesses, 1U);
	KUNIT_EXPECT_EQ(test, r->trace.token, 0ULL);
	KUNIT_EXPECT_EQ(test, r->trace.calls, 0U);
	KUNIT_EXPECT_EQ(test, b->resource->trace.accesses, 0U);
	/* The ordinary wrapper can still admit and complete a fresh call. */
	KUNIT_ASSERT_EQ(test, bk_resource_invoke_v2(r, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0xcdefU);
	KUNIT_EXPECT_EQ(test, r->trace.calls, 1U);
	KUNIT_EXPECT_EQ(test, r->trace.revokes, 4U);
}

static struct kunit_case direct_cases[] = {
	KUNIT_CASE(direct_value),
	KUNIT_CASE(direct_unsigned),
	KUNIT_CASE(direct_short),
	KUNIT_CASE(direct_extent_overflow),
	KUNIT_CASE(direct_size_failure),
	KUNIT_CASE(direct_read_failure),
	KUNIT_CASE(direct_rights),
	KUNIT_CASE(direct_exclusion),
	KUNIT_CASE(direct_revoke),
	KUNIT_CASE(direct_first_error),
	KUNIT_CASE(direct_scope_controls),
	{ }
};

static struct kunit_suite direct_suite = {
	.name = "blood-direct-resource",
	.test_cases = direct_cases,
};
kunit_test_suite(direct_suite);
