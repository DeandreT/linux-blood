// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/tcg_guest.h>
#include <linux/blood/timing.h>
#include <linux/irqflags.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/preempt.h>

extern u64 bk_tick_sample_v1(u64 event, u64 reply);
extern u32 bk_tick_decision(u32 ticks, u32 attempt);
BK_DEFINE_TIMING_RUNNER(sample_run, bk_tick_sample_v1)

#define START_BITS (BK_TM_RIGHT(BK_TM_AFTER) | BK_TM_RIGHT(BK_TM_DELAYED))
#define JOB_BITS (BK_TM_RIGHT(BK_TM_JIFFIES) | BK_TM_RIGHT(BK_TM_CANCEL))

enum sample_verdict {
	SAMPLE_ACCEPT = 1,
	SAMPLE_AGAIN,
	SAMPLE_EXHAUSTED,
};

/* Private, single sleepable owner. No callback reads the test controls
 * or waits for an owner gate. All observations below are post-join.
 */
struct sample_owner {
	struct bk_timing timing;
	unsigned int starts, joins, decisions, publications;
	u32 observed[2];
	bool verified;
};

enum sample_fault {
	NO_FAULT,
	DENY_START,
	DENY_CANCEL,
	ABORT_WAIT,
	WAIT_TIMEOUT,
	FAIL_PUBLISH,
	BAD_VERDICT,
};

struct sample_vector {
	u32 ticks[2];
	enum sample_fault fault;
	unsigned int at;
};

static void sample_destroy(void *data)
{
	struct sample_owner *o = data;

	bk_timing_destroy(&o->timing, o);
}

static int sample_init(struct kunit *test)
{
	struct sample_owner *o;
	int ret;

	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	if (!o)
		return -ENOMEM;
	ret = sample_run_init(&o->timing, o);
	if (ret)
		return ret;
	test->priv = o;
	return kunit_add_action_or_reset(test, sample_destroy, o);
}

/* A successful worker requests async stop to close the observation.
 * Only its owner joins. Even a late success cannot undo an aborted wait.
 */
static int collect(struct sample_owner *o, unsigned int attempt, enum sample_fault fault)
{
	struct bk_timing *t = &o->timing;
	struct bk_work_result *job = &t->results[1];
	u16 start = START_BITS, worker = JOB_BITS;
	s32 out = -1;
	int ret, drain;

	if (attempt > 1 || t->state != BK_TM_IDLE)
		return -EPROTO;
	if (fault == DENY_START)
		start &= ~BK_TM_RIGHT(BK_TM_DELAYED);
	if (fault == DENY_CANCEL)
		worker &= ~BK_TM_RIGHT(BK_TM_CANCEL);
	o->starts++;
	ret = sample_run(t, o, attempt + 1, start, worker, &out);
	if (ret)
		return ret; /* No publication, or the service already rolled back. */

	if (out)
		ret = -EPROTO;
	else if (fault == ABORT_WAIT)
		ret = -ECANCELED;
	else if (fault == WAIT_TIMEOUT ||
		 !wait_for_completion_timeout(&job->done, msecs_to_jiffies(3000)))
		ret = -ETIMEDOUT;
	else {
		/* Successful completion must itself have closed timer admission.
		 * Do not let the owner's drain manufacture that observation.
		 */
		guard(spinlock_bh)(&t->lock);
		if (!job->error && t->state != BK_TM_STOPPING)
			ret = -EPROTO;
	}

	drain = bk_timing_drain(t, o);
	if (drain)
		return drain;
	o->joins++;
	if (ret)
		return ret;
	if (job->error)
		return job->error;
	if (job->value || t->state != BK_TM_IDLE || t->ticks > 1 || t->forwards)
		return -EPROTO;
	o->observed[attempt] = t->ticks;
	return 0;
}

/* Validate the input domain and the authority of each verdict. */
static int decode_decision(u32 ticks, u32 attempt, u32 verdict)
{
	if (ticks > 1 || attempt > 1)
		return -EPROTO;
	switch (verdict) {
	case SAMPLE_ACCEPT:
		return ticks ? -EPROTO : 0;
	case SAMPLE_AGAIN:
		return ticks && !attempt ? -EAGAIN : -EPROTO;
	case SAMPLE_EXHAUSTED:
		return ticks && attempt ? -ETIME : -EPROTO;
	default:
		return -EPROTO;
	}
}

/* NULL uses the actual callback order. Vectors replace only the input
 * to the scalar decision after a real successful job and drain. They
 * never change live service state or turn a failed attempt into success.
 */
static int check_intervals(struct sample_owner *o, const struct sample_vector *v)
{
	unsigned int attempt;

	if (o->starts || (v && (v->at > 1 || v->ticks[0] > 1 || v->ticks[1] > 1 ||
			       (unsigned int)v->fault > BAD_VERDICT)))
		return -EINVAL;
	for (attempt = 0; attempt < 2; attempt++) {
		enum sample_fault fault = v && v->at == attempt ? v->fault : NO_FAULT;
		u32 ticks, verdict;
		int ret;

		ret = collect(o, attempt, fault);
		if (ret)
			return ret;
		ticks = v ? v->ticks[attempt] : o->observed[attempt];
		verdict = bk_tick_decision(ticks, attempt);
		o->decisions++;
		if (fault == BAD_VERDICT)
			verdict = U32_MAX;
		ret = decode_decision(ticks, attempt, verdict);
		if (ret == -EAGAIN)
			continue;
		if (ret)
			return ret;
		if (fault == FAIL_PUBLISH)
			return -EIO;
		o->verified = true;
		o->publications++;
		return 0;
	}
	return -EPROTO;
}

static void expect_joined(struct kunit *test, unsigned int starts, unsigned int joins,
			  unsigned int decisions, unsigned int publications)
{
	struct sample_owner *o = test->priv;
	struct bk_timing *t = &o->timing;

	KUNIT_EXPECT_EQ(test, o->starts, starts);
	KUNIT_EXPECT_EQ(test, o->joins, joins);
	KUNIT_EXPECT_EQ(test, o->decisions, decisions);
	KUNIT_EXPECT_EQ(test, o->publications, publications);
	KUNIT_EXPECT_EQ(test, o->verified, !!publications);
	KUNIT_EXPECT_EQ(test, t->state, BK_TM_IDLE);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&t->timer));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->delayed));
	KUNIT_EXPECT_EQ(test, t->forwards, 0);
	KUNIT_EXPECT_LE(test, t->ticks, 1);
	kunit_release_action(test, sample_destroy, o);
	KUNIT_EXPECT_EQ(test, t->state, BK_TM_DEAD);
}

static void retry_vectors(struct kunit *test)
{
	static const struct {
		u32 ticks, attempt, verdict;
		int status;
	} cases[] = {
		{ 0, 0, 1, 0 }, { 0, 1, 1, 0 },
		{ 1, 0, 2, -EAGAIN }, { 1, 1, 3, -ETIME },
		{ 2, 0, 0, -EPROTO }, { 0, 2, 0, -EPROTO },
		{ U32_MAX, 1, 0, -EPROTO }, { 1, U32_MAX, 0, -EPROTO },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		u32 verdict = bk_tick_decision(cases[i].ticks, cases[i].attempt);

		KUNIT_EXPECT_EQ(test, verdict, cases[i].verdict);
		KUNIT_EXPECT_EQ(test, decode_decision(cases[i].ticks, cases[i].attempt,
						      verdict), cases[i].status);
	}
	KUNIT_EXPECT_EQ(test, decode_decision(1, 1, SAMPLE_AGAIN), -EPROTO);
	KUNIT_EXPECT_EQ(test, decode_decision(0, 0, SAMPLE_AGAIN), -EPROTO);
	KUNIT_EXPECT_EQ(test, decode_decision(1, 0, SAMPLE_ACCEPT), -EPROTO);
	KUNIT_EXPECT_EQ(test, decode_decision(0, 0, U32_MAX), -EPROTO);
	expect_joined(test, 0, 0, 0, 0);
}

static void retry_wire(struct kunit *test)
{
	struct bk_call c = {
		.entry = BK_TIMING_ENTRY, .bus = BK_TIMING_BUS, .channel = BK_TIMING_LATER,
	};
	struct bk_request req;
	u64 event;

	KUNIT_EXPECT_EQ(test, bk_tick_sample_v1(bk_event(&c), 1), 0ULL);
	KUNIT_ASSERT_EQ(test, bk_decode(bk_tick_sample_v1(bk_event(&c), 0), &req), 0);
	KUNIT_ASSERT_TRUE(test, bk_match(&req, BK_TM_JIFFIES, BK_TIMING_ROLE, 1, 1));
	bk_resume(&c, &req, 1);
	event = bk_event(&c);
	KUNIT_EXPECT_EQ(test, bk_tick_sample_v1(event | 1, c.reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_tick_sample_v1(event, c.reply ^ BIT_ULL(56)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_tick_sample_v1(event, c.reply ^ BIT_ULL(48)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_tick_sample_v1(event, c.reply | BIT_ULL(32)), 0ULL);
	KUNIT_ASSERT_EQ(test, bk_decode(bk_tick_sample_v1(event, c.reply + 1), &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FAIL, 0, 0, ERANGE));
	KUNIT_ASSERT_EQ(test, bk_decode(bk_tick_sample_v1(event, c.reply), &req), 0);
	KUNIT_ASSERT_TRUE(test, bk_match(&req, BK_TM_JIFFIES, BK_TIMING_ROLE, 2, 500));
	bk_resume(&c, &req, 1);
	KUNIT_ASSERT_EQ(test, bk_decode(bk_tick_sample_v1(bk_event(&c), c.reply), &req), 0);
	KUNIT_ASSERT_TRUE(test, bk_match(&req, BK_TM_CANCEL, BK_TIMING_ROLE, 3, 0));
	bk_resume(&c, &req, 0);
	KUNIT_EXPECT_EQ(test, bk_tick_sample_v1(bk_event(&c), c.reply | 1), 0ULL);
	KUNIT_ASSERT_EQ(test, bk_decode(bk_tick_sample_v1(bk_event(&c), c.reply), &req), 0);
	KUNIT_EXPECT_TRUE(test, bk_match(&req, BK_OP_FINISH, 0, 0, 0));
	expect_joined(test, 0, 0, 0, 0);
}

static void retry_observed(struct kunit *test)
{
	struct sample_owner *o = test->priv;
	int ret = check_intervals(o, NULL);
	unsigned int attempts = 1 + o->observed[0];
	bool exhausted = o->observed[0] && o->observed[1];

	KUNIT_EXPECT_EQ(test, ret, exhausted ? -ETIME : 0);
	expect_joined(test, attempts, attempts, attempts, !exhausted);
}

static void retry_fresh(struct kunit *test)
{
	struct sample_owner *o = test->priv;
	const struct sample_vector v = { .ticks = { 1, 0 } };

	KUNIT_EXPECT_EQ(test, check_intervals(o, &v), 0);
	KUNIT_EXPECT_EQ(test, o->timing.interval, (ktime_t)20000 * NSEC_PER_USEC);
	KUNIT_EXPECT_EQ(test, check_intervals(o, &v), -EINVAL);
	expect_joined(test, 2, 2, 2, 1);
}

static void retry_ceiling(struct kunit *test)
{
	const struct sample_vector v = { .ticks = { 1, 1 } };

	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -ETIME);
	expect_joined(test, 2, 2, 2, 0);
}

static void retry_invalid(struct kunit *test)
{
	struct sample_vector v = { .ticks = { U32_MAX, 0 } };

	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -EINVAL);
	v.ticks[0] = 1;
	v.fault = BAD_VERDICT;
	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -EPROTO);
	expect_joined(test, 1, 1, 1, 0);
}

static void retry_start_denied(struct kunit *test)
{
	const struct sample_vector v = { .ticks = { 1, 0 }, .fault = DENY_START };

	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -EACCES);
	expect_joined(test, 1, 0, 0, 0);
}

static void retry_worker_denied(struct kunit *test)
{
	const struct sample_vector v = { .ticks = { 1, 0 }, .fault = DENY_CANCEL };

	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -EACCES);
	expect_joined(test, 1, 1, 0, 0);
}

static void retry_cancelled(struct kunit *test)
{
	const struct sample_vector v = { .ticks = { 1, 0 }, .fault = ABORT_WAIT };

	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -ECANCELED);
	expect_joined(test, 1, 1, 0, 0);
}

static void retry_timeout(struct kunit *test)
{
	const struct sample_vector v = { .ticks = { 1, 0 }, .fault = WAIT_TIMEOUT };

	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -ETIMEDOUT);
	expect_joined(test, 1, 1, 0, 0);
}

static void retry_publish_failed(struct kunit *test)
{
	const struct sample_vector v = { .fault = FAIL_PUBLISH };

	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -EIO);
	expect_joined(test, 1, 1, 1, 0);
}

static void retry_second_failed(struct kunit *test)
{
	const struct sample_vector v = { .ticks = { 1, 0 }, .fault = DENY_CANCEL, .at = 1 };

	KUNIT_EXPECT_EQ(test, check_intervals(test->priv, &v), -EACCES);
	expect_joined(test, 2, 2, 1, 0);
}

static struct kunit_case retry_cases[] = {
	KUNIT_CASE(retry_vectors),
	KUNIT_CASE(retry_wire),
	KUNIT_CASE(retry_observed),
	KUNIT_CASE(retry_fresh),
	KUNIT_CASE(retry_ceiling),
	KUNIT_CASE(retry_invalid),
	KUNIT_CASE(retry_start_denied),
	KUNIT_CASE(retry_worker_denied),
	KUNIT_CASE(retry_cancelled),
	KUNIT_CASE(retry_timeout),
	KUNIT_CASE(retry_publish_failed),
	KUNIT_CASE(retry_second_failed),
	{}
};

static struct kunit_suite retry_suite = {
	.name = "blood-timing-retry",
	.init = sample_init,
	.test_cases = retry_cases,
};
kunit_test_suite(retry_suite);
MODULE_LICENSE("GPL");
