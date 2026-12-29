// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/lifecycle.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>

extern const struct bk_life_api bk_series_step_v1_api;
extern const struct bk_life_api bk_palette_step_v1_api;

/* This is a test oracle only. Neither boundary includes it. */
struct expected {
	const struct bk_life_api *api;
	s32 first, other;
	int invalid, rejected;
	unsigned int clears;
};

static const struct expected examples[] = {
	{ &bk_series_step_v1_api, 55, 21, -EINVAL, -EINVAL, 0 },
	{ &bk_palette_step_v1_api, 128, 240, -ERANGE, -ERANGE, 2 },
};

static void expect_dead(struct kunit *test, struct bk_life *s,
			const struct bk_life_api *api)
{
	s32 out = -9;

	KUNIT_EXPECT_EQ(test, s->state, BKL_DEAD);
	KUNIT_EXPECT_TRUE(test, s->vector.closed);
	KUNIT_EXPECT_NULL(test, s->binding);
	KUNIT_EXPECT_NULL(test, s->vector.data);
	KUNIT_EXPECT_NULL(test, s->vector.current_grant);
	KUNIT_EXPECT_EQ(test, s->vector.active, 0ULL);
	KUNIT_EXPECT_EQ(test, s->vector.length, 0);
	KUNIT_EXPECT_EQ(test, s->vector.capacity, 0);
	KUNIT_EXPECT_FALSE(test, s->vector.fail_alloc);
	KUNIT_EXPECT_EQ(test, s->vector.releases, s->rollback == BKL_EMPTY ? 0U : 1U);
	KUNIT_EXPECT_TRUE(test, xa_empty(&s->registry));
	KUNIT_EXPECT_EQ(test, api->read(s, BKL_DEFAULT, &out), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, api->stop(s), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, api->activate(s, false, &out), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, out, -9);
}

static void life_both(struct kunit *test)
{
	struct bk_life owners[ARRAY_SIZE(examples)];
	s32 out = -9;
	int i;

	for (i = 0; i < ARRAY_SIZE(examples); i++) {
		const struct expected *e = &examples[i];
		struct bk_life *s = &owners[i];

		bk_life_prepare(s);
		KUNIT_EXPECT_EQ(test, e->api->read(s, BKL_DEFAULT, &out), -ESHUTDOWN);
		KUNIT_EXPECT_EQ(test, e->api->activate(s, false, &out), 0);
		KUNIT_EXPECT_EQ(test, out, e->first);
		KUNIT_EXPECT_TRUE(test, bk_life_registered(s));
		KUNIT_EXPECT_EQ(test, e->api->activate(s, false, &out), -EBUSY);
	}
	for (i = 0; i < ARRAY_SIZE(examples); i++) {
		const struct expected *e = &examples[i];
		const struct bk_life_api *foreign = examples[1 - i].api;
		struct bk_life *s = &owners[i];

		out = -9;
		KUNIT_EXPECT_EQ(test, foreign->read(s, BKL_OTHER, &out), -EXDEV);
		KUNIT_EXPECT_EQ(test, foreign->stop(s), -EXDEV);
		KUNIT_EXPECT_EQ(test, e->api->read(s, BKL_EXIT, &out), -EINVAL);
		KUNIT_EXPECT_EQ(test, e->api->read(s, BKL_INVALID, &out), e->invalid);
		KUNIT_EXPECT_EQ(test, out, -9);
		KUNIT_EXPECT_EQ(test, e->api->read(s, BKL_OTHER, &out), 0);
		KUNIT_EXPECT_EQ(test, out, e->other);
		KUNIT_EXPECT_EQ(test, e->api->read(s, BKL_DEFAULT, &out), 0);
		KUNIT_EXPECT_EQ(test, out, e->first);
		KUNIT_EXPECT_EQ(test, e->api->stop(s), 0);
		expect_dead(test, s, e->api);
		KUNIT_EXPECT_EQ(test, s->publishes, 1U);
		KUNIT_EXPECT_EQ(test, s->revokes, 1U);
		KUNIT_EXPECT_EQ(test, s->drops, 1U);
		KUNIT_EXPECT_EQ(test, s->clears, e->clears);
		KUNIT_EXPECT_EQ(test, s->fallbacks, 0U);
		KUNIT_EXPECT_EQ(test, s->rollback, 0);
	}
}

static void rejected(struct kunit *test, const struct expected *e,
		     enum bk_life_op fault, int error, u8 phase)
{
	struct bk_life s;
	s32 out = -9;
	int ret;

	bk_life_prepare(&s);
	s.fault = fault;
	ret = e->api->activate(&s, !fault, &out);
	KUNIT_EXPECT_EQ(test, ret, error);
	if (!ret)
		e->api->stop(&s);
	KUNIT_EXPECT_EQ(test, out, -9);
	KUNIT_EXPECT_EQ(test, s.fault, 0);
	KUNIT_EXPECT_EQ(test, s.rollback, phase);
	KUNIT_EXPECT_EQ(test, s.cleanup, 0);
	KUNIT_EXPECT_EQ(test, s.fallbacks, 0U);
	KUNIT_EXPECT_EQ(test, s.publishes, phase == BKL_PUBLISHED ? 1U : 0U);
	KUNIT_EXPECT_EQ(test, s.revokes, s.publishes);
	KUNIT_EXPECT_EQ(test, s.drops, phase == BKL_EMPTY ? 0U : 1U);
	KUNIT_EXPECT_EQ(test, s.clears, phase == BKL_PUBLISHED ? e->clears : 0U);
	expect_dead(test, &s, e->api);
}

static void life_author_rejection(struct kunit *test)
{
	rejected(test, &examples[0], 0, examples[0].rejected, BKL_EMPTY);
	rejected(test, &examples[1], 0, examples[1].rejected, BKL_PRIVATE);
}

static void life_alloc_failure(struct kunit *test)
{
	rejected(test, &examples[0], BKL_VECTOR, -ENOMEM, BKL_EMPTY);
	rejected(test, &examples[1], BKL_VECTOR, -ENOMEM, BKL_EMPTY);
	rejected(test, &examples[0], BKL_RESERVE, -ENOMEM, BKL_PRIVATE);
}

static void life_publication_failure(struct kunit *test)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(examples); i++)
		rejected(test, &examples[i], BKL_PUBLISH, -EIO, BKL_PRIVATE);
}

static void life_accessor_failure(struct kunit *test)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(examples); i++)
		rejected(test, &examples[i], BKL_GET, -EIO, BKL_PUBLISHED);
}

static void life_exit_failure(struct kunit *test)
{
	struct bk_life s;
	s32 out;
	int i;

	for (i = 0; i < ARRAY_SIZE(examples); i++) {
		const struct bk_life_api *api = examples[i].api;

		bk_life_prepare(&s);
		KUNIT_EXPECT_EQ(test, api->activate(&s, false, &out), 0);
		s.fault = i ? BKL_RELEASE : BKL_UNPUBLISH;
		KUNIT_EXPECT_EQ(test, api->stop(&s), -EIO);
		KUNIT_EXPECT_EQ(test, s.fault, 0);
		KUNIT_EXPECT_EQ(test, s.fallbacks, 1U);
		KUNIT_EXPECT_EQ(test, s.drops, 0U);
		KUNIT_EXPECT_EQ(test, s.revokes, i ? 1U : 0U);
		expect_dead(test, &s, api);
	}
}

static void life_denied(struct kunit *test)
{
	const struct bk_life_api *api = examples[0].api;
	struct bk_call c = { .entry = BK_LIFE_ID, .bus = BK_LIFE_ID, .channel = BKL_DEFAULT };
	struct bk_request r = { .op = BKL_RELEASE, .role = BK_LIFE_ROLE, .resume = 1 };
	struct bk_life s;
	s32 out;

	bk_life_prepare(&s);
	KUNIT_EXPECT_EQ(test, api->activate(&s, false, &out), 0);
	mutex_lock(&s.vector.lock);
	KUNIT_EXPECT_EQ(test, bk_life_dispatch(&s, &c, &r), -EACCES);
	r.op = BKL_GET;
	r.role--;
	KUNIT_EXPECT_EQ(test, bk_life_dispatch(&s, &c, &r), -EPROTO);
	r.role++;
	r.resume++;
	KUNIT_EXPECT_EQ(test, bk_life_dispatch(&s, &c, &r), -EPROTO);
	r.resume--;
	r.saved = 1;
	KUNIT_EXPECT_EQ(test, bk_life_dispatch(&s, &c, &r), -EPROTO);
	r.saved = 0;
	c.channel = BKL_EXIT;
	r.op = BKL_RELEASE;
	KUNIT_EXPECT_EQ(test, bk_life_dispatch(&s, &c, &r), -EACCES);
	mutex_unlock(&s.vector.lock);
	KUNIT_EXPECT_EQ(test, api->read(&s, BKL_DEFAULT, &out), 0);
	KUNIT_EXPECT_EQ(test, out, examples[0].first);
	KUNIT_EXPECT_EQ(test, api->stop(&s), 0);
	expect_dead(test, &s, api);
}

static struct kunit_case life_cases[] = {
	KUNIT_CASE(life_both),
	KUNIT_CASE(life_author_rejection),
	KUNIT_CASE(life_alloc_failure),
	KUNIT_CASE(life_publication_failure),
	KUNIT_CASE(life_accessor_failure),
	KUNIT_CASE(life_exit_failure),
	KUNIT_CASE(life_denied),
	{}
};

static int life_guest(struct kunit *test)
{
	return bk_tcg_guest() ? 0 : -EOPNOTSUPP;
}

static struct kunit_suite life_suite = {
	.init = life_guest,
	.name = "blood-lifecycle",
	.test_cases = life_cases,
};
kunit_test_suite(life_suite);
MODULE_LICENSE("GPL");
