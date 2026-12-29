// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/module.h>

#include "handoff.h"

static void destroy_line(void *data)
{
	handoff_destroy(data);
}

static struct handoff *open_line(struct kunit *test, enum handoff_policy policy,
				 enum handoff_pause pause)
{
	struct handoff *h = handoff_bind(policy, pause);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, h);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, destroy_line, h), 0);
	return h;
}

static void closed(struct kunit *test, struct handoff *h, int status,
		   unsigned int edges, unsigned int jobs, unsigned int sleeps,
		   unsigned int publications, unsigned int value)
{
	struct handoff_stats s;

	KUNIT_EXPECT_EQ(test, handoff_unbind(h), status);
	KUNIT_EXPECT_EQ(test, handoff_fire(h, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, handoff_unbind(h), status);
	handoff_stats(h, &s);
	KUNIT_EXPECT_EQ(test, s.acquired, 1U);
	KUNIT_EXPECT_EQ(test, s.released, 1U);
	KUNIT_EXPECT_EQ(test, s.hard, edges);
	KUNIT_EXPECT_EQ(test, s.queued, jobs);
	KUNIT_EXPECT_EQ(test, s.started, jobs);
	KUNIT_EXPECT_EQ(test, s.dropped, jobs);
	KUNIT_EXPECT_EQ(test, s.sleeps, sleeps);
	KUNIT_EXPECT_EQ(test, s.worker_error, status);
	KUNIT_EXPECT_EQ(test, s.published, publications);
	KUNIT_EXPECT_EQ(test, s.suppressed, jobs - publications);
	KUNIT_EXPECT_EQ(test, s.value, value);
	KUNIT_EXPECT_EQ(test, s.pending, 0);
}

static void publish(struct kunit *test, enum handoff_policy policy,
		    unsigned int value, unsigned int delay)
{
	struct handoff *h = open_line(test, policy, HANDOFF_RUN);
	struct handoff_stats s;

	KUNIT_EXPECT_EQ(test, handoff_fire(h, 64), -ERANGE);
	KUNIT_ASSERT_EQ(test, handoff_fire(h, 45), 0);
	KUNIT_ASSERT_EQ(test, handoff_wait(h, false), 0);
	closed(test, h, 0, 1, 1, 1, 1, value);
	handoff_stats(h, &s);
	KUNIT_EXPECT_EQ(test, s.delay_ms, delay);
}

static void lanes_publish(struct kunit *test)
{
	publish(test, HANDOFF_LANES, 5, 1);
}

static void bucket_publish(struct kunit *test)
{
	publish(test, HANDOFF_BUCKET, 11, 2);
}

static void revoke_paused(struct kunit *test)
{
	struct handoff *h = open_line(test, HANDOFF_BUCKET, HANDOFF_BEFORE_PUBLISH);
	struct handoff_stats s;

	KUNIT_ASSERT_EQ(test, handoff_fire(h, 63), 0);
	KUNIT_ASSERT_EQ(test, handoff_wait(h, true), 0);
	KUNIT_EXPECT_EQ(test, handoff_fire(h, 0), -EBUSY);
	handoff_revoke(h);
	KUNIT_EXPECT_EQ(test, handoff_fire(h, 1), -ESHUTDOWN);
	handoff_stats(h, &s);
	KUNIT_EXPECT_EQ(test, s.started, 1U);
	KUNIT_EXPECT_EQ(test, s.dropped, 0U);
	KUNIT_EXPECT_EQ(test, s.published, 0U);
	KUNIT_EXPECT_EQ(test, s.released, 0U);
	closed(test, h, 0, 3, 1, 1, 0, 0);
}

static void hard_sleep_denied(struct kunit *test)
{
	struct handoff *h = open_line(test, HANDOFF_BAD_SLEEP, HANDOFF_RUN);

	KUNIT_EXPECT_EQ(test, handoff_fire(h, 45), -EACCES);
	closed(test, h, 0, 1, 0, 0, 0, 0);
}

static void invalid_capture(struct kunit *test)
{
	struct handoff *h = open_line(test, HANDOFF_BAD_VALUE, HANDOFF_RUN);

	KUNIT_EXPECT_EQ(test, handoff_fire(h, 0), -EPROTO);
	closed(test, h, 0, 1, 0, 0, 0, 0);
}

static void invalid_finish(struct kunit *test)
{
	struct handoff *h = open_line(test, HANDOFF_BAD_FINISH, HANDOFF_RUN);

	KUNIT_EXPECT_EQ(test, handoff_fire(h, 45), -EPROTO);
	closed(test, h, 0, 1, 0, 0, 0, 0);
}

static void worker_capture_denied(struct kunit *test)
{
	struct handoff *h = open_line(test, HANDOFF_BAD_WORK, HANDOFF_RUN);

	KUNIT_ASSERT_EQ(test, handoff_fire(h, 45), 0);
	KUNIT_ASSERT_EQ(test, handoff_wait(h, false), 0);
	closed(test, h, -EACCES, 1, 1, 0, 0, 0);
}

static void revoke_before_admission(struct kunit *test)
{
	struct handoff *h = open_line(test, HANDOFF_BUCKET, HANDOFF_BEFORE_ADMISSION);
	struct handoff_stats held, done;
	int stale, waited;

	KUNIT_ASSERT_EQ(test, handoff_fire(h, 45), 0);
	KUNIT_ASSERT_EQ(test, handoff_wait(h, true), 0);
	handoff_revoke(h);
	stale = handoff_fire(h, 1);
	handoff_stats(h, &held);
	handoff_resume(h);
	waited = handoff_wait(h, false);
	handoff_stats(h, &done);

	KUNIT_EXPECT_EQ(test, stale, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, held.hard, 2U);
	KUNIT_EXPECT_EQ(test, held.queued, 1U);
	KUNIT_EXPECT_EQ(test, held.pending, 11);
	KUNIT_EXPECT_EQ(test, held.started, 0U);
	KUNIT_EXPECT_EQ(test, held.dropped, 0U);
	KUNIT_EXPECT_EQ(test, held.released, 0U);
	/* Observe the real worker result before teardown can revoke again. */
	KUNIT_EXPECT_EQ(test, waited, 0);
	KUNIT_EXPECT_EQ(test, done.worker_error, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, done.started, 1U);
	KUNIT_EXPECT_EQ(test, done.delay_ms, 0);
	KUNIT_EXPECT_EQ(test, done.suppressed, 1U);
	KUNIT_EXPECT_EQ(test, done.dropped, 1U);
	KUNIT_EXPECT_EQ(test, done.released, 0U);
	closed(test, h, -ESHUTDOWN, 2, 1, 0, 0, 0);
}

static struct kunit_case handoff_cases[] = {
	KUNIT_CASE(lanes_publish),
	KUNIT_CASE(bucket_publish),
	KUNIT_CASE(revoke_paused),
	KUNIT_CASE(hard_sleep_denied),
	KUNIT_CASE(invalid_capture),
	KUNIT_CASE(invalid_finish),
	KUNIT_CASE(worker_capture_denied),
	KUNIT_CASE(revoke_before_admission),
	{}
};

static struct kunit_suite handoff_suite = {
	.name = "blood-irq-handoff",
	.test_cases = handoff_cases,
};
kunit_test_suite(handoff_suite);
MODULE_LICENSE("GPL");
