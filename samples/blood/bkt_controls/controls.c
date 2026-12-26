// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/kunit.h>
#include <linux/module.h>
#include <linux/sched.h>

extern u64 bkt_fixture_v1(u64 event, u64 reply);

#define FIXTURE_LOCATION "bkt_controls.test_offset (bkt_controls/fixture.blood:5)"
static const struct bkt_case fixture = {
	.location = FIXTURE_LOCATION,
	.step = bkt_fixture_v1, .channel = 1, .input = 7,
};

struct trial {
	struct kunit child;
	struct bkt_trace trace;
};

static void start_trial(struct trial *trial, const struct bkt_case *spec)
{
	kunit_init_test(&trial->child, spec->location, NULL);
	bkt_run(&trial->child, spec, &trial->trace);
}

static void end_trial(struct trial *trial)
{
	struct kunit *outer = current->kunit_test;

	kunit_cleanup(&trial->child);
	/* v7.3.11 clears the current task's test in kunit_cleanup(). */
	current->kunit_test = outer;
}

static void assertion_isolation(struct kunit *test)
{
	struct bkt_case wrong = fixture;
	struct trial *a = kunit_kzalloc(test, sizeof(*a), GFP_KERNEL);
	struct trial *b = kunit_kzalloc(test, sizeof(*b), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_NOT_NULL(test, b);
	wrong.input = 8;
	start_trial(a, &wrong);
	start_trial(b, &fixture);
	KUNIT_EXPECT_EQ(test, a->child.status, KUNIT_FAILURE);
	KUNIT_EXPECT_EQ(test, a->trace.calls, 1U);
	KUNIT_EXPECT_STREQ(test, a->trace.message,
			   FIXTURE_LOCATION ": assert_eq: got -2, expected -3");
	KUNIT_EXPECT_EQ(test, a->trace.released, 0U);
	end_trial(a);
	KUNIT_EXPECT_EQ(test, a->trace.released, 1U);
	KUNIT_EXPECT_EQ(test, b->trace.released, 0U);
	KUNIT_EXPECT_EQ(test, b->child.status, KUNIT_SUCCESS);
	KUNIT_EXPECT_EQ(test, b->trace.calls, 2U);
	KUNIT_EXPECT_STREQ(test, b->trace.message, "");
	end_trial(b);
	KUNIT_EXPECT_EQ(test, b->trace.released, 1U);
}

static u64 premature_finish(u64 event, u64 reply)
{
	return (u64)BK_OP_FINISH << 56;
}

static u64 corrupt_finish(u64 event, u64 reply)
{
	if (reply)
		return ((u64)BK_OP_FINISH << 56) | 1;
	return bkt_fixture_v1(event, reply);
}

static void expect_failure(struct kunit *test, struct bkt_case spec,
			   unsigned int calls, const char *reason)
{
	struct trial trial = {};

	start_trial(&trial, &spec);
	end_trial(&trial);
	KUNIT_EXPECT_EQ(test, trial.child.status, KUNIT_FAILURE);
	KUNIT_EXPECT_EQ(test, trial.trace.calls, calls);
	KUNIT_EXPECT_EQ(test, trial.trace.released, 1U);
	KUNIT_EXPECT_STREQ(test, trial.trace.message, reason);
}

static void invalid_return_cleanup(struct kunit *test)
{
	struct bkt_case spec = fixture;

	spec.step = premature_finish;
	expect_failure(test, spec, 1, FIXTURE_LOCATION ": invalid return pc=0 word=0x100000000000000");
	spec.step = corrupt_finish;
	expect_failure(test, spec, 2, FIXTURE_LOCATION ": invalid return pc=1 word=0x100000000000001");
	spec.step = fixture.step;
	spec.channel = 8; /* The fixed fixture accepts only channel 1. */
	expect_failure(test, spec, 1, FIXTURE_LOCATION ": invalid return pc=0 word=0x0");
}

static void init_failure_cleanup(struct kunit *test)
{
	struct bkt_case spec = fixture;

	spec.channel = 0;
	expect_failure(test, spec, 0, FIXTURE_LOCATION ": fixture initialization failed");
}

static struct kunit_case controls[] = {
	KUNIT_CASE(assertion_isolation),
	KUNIT_CASE(invalid_return_cleanup),
	KUNIT_CASE(init_failure_cleanup),
	{}
};

static struct kunit_suite control_suite = {
	.name = "blood-kunit-controls",
	.test_cases = controls,
};
kunit_test_suite(control_suite);
MODULE_LICENSE("GPL");
