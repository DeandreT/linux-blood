/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_LOGGING_LIFE_SAMPLES_H
#define BLOOD_LOGGING_LIFE_SAMPLES_H

#include <linux/blood/life_log.h>
#include <linux/blood/tcg_guest.h>
#include <blood-life-sites.h>

/* The existing logging fixture owns the listener and the initial log ref. */
struct sample_lives {
	struct bk_life series, palette;
};

static int sample_init(struct kunit *test)
{
	if (!bk_tcg_guest())
		return -EPERM;
	return logging_init(test);
}

static void sample_retire(struct bk_life *s, const struct bk_life_api *api)
{
	if (s->state == BKL_LIVE)
		api->stop(s);
	else if (s->state == BKL_NEW)
		xa_destroy(&s->registry);
	/* The boundary already destroyed the registry on rollback or stop. */
	mutex_destroy(&s->vector.lock);
}

static void sample_release(void *data)
{
	struct sample_lives *p = data;

	sample_retire(&p->palette, &bk_palette_step_v1_api);
	sample_retire(&p->series, &bk_series_step_v1_api);
}

static struct sample_lives *sample_prepare(struct kunit *test)
{
	struct sample_lives *p = kunit_kzalloc(test, sizeof(*p), GFP_KERNEL);

	if (!p)
		return NULL;
	bk_life_prepare(&p->series);
	bk_life_prepare(&p->palette);
	if (kunit_add_action_or_reset(test, sample_release, p))
		return NULL;
	return p;
}

static void sample_check(struct kunit *test, const struct bk_log_site *site,
			 const struct bk_log_result *r, const char *text, u32 id,
			 u32 line, s32 value, u32 seq)
{
	KUNIT_EXPECT_EQ(test, site->channel, BK_LOG_SAMPLE);
	KUNIT_EXPECT_EQ(test, site->id, id);
	KUNIT_EXPECT_EQ(test, site->line, line);
	KUNIT_EXPECT_STREQ(test, r->text, text);
	KUNIT_EXPECT_EQ(test, r->op, BK_LOG_NOTICE);
	KUNIT_EXPECT_EQ(test, r->value, value);
	KUNIT_EXPECT_EQ(test, r->seq, seq);
	KUNIT_EXPECT_TRUE(test, r->printed && r->traced);
	KUNIT_EXPECT_FALSE(test, r->would_warn);
	expect_event(test, site, BK_LOG_NOTICE, value, seq, seq);
}

static void sample_values(struct kunit *test)
{
	struct owner *o = test->priv;
	struct sample_lives *p = sample_prepare(test);
	struct bk_log_result r;
	s32 raw;
	u64 serial;

	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_EQ(test, bk_series_step_v1_api.activate(&p->series, false, &raw), 0);
	KUNIT_EXPECT_EQ(test, raw, 55);
	KUNIT_ASSERT_EQ(test, bk_palette_step_v1_api.activate(&p->palette, false, &raw), 0);
	KUNIT_EXPECT_EQ(test, raw, 128);

	serial = p->series.vector.sequence;
	KUNIT_ASSERT_EQ(test, sample_status_series_default(&p->series, o->log, BOTH, &r), 0);
	sample_check(test, &status_series_default, &r,
		     "status.series_default:2 site=201 value=7 seq=1", 201, 2, 7, 1);
	KUNIT_ASSERT_EQ(test, sample_status_series_other(&p->series, o->log, BOTH, &r), 0);
	sample_check(test, &status_series_other, &r,
		     "status.series_other:3 site=202 value=5 seq=2", 202, 3, 5, 2);
	KUNIT_EXPECT_EQ(test, p->series.vector.sequence, serial + 2);
	KUNIT_EXPECT_EQ(test, bk_series_step_v1_api.read(&p->series, BKL_OTHER, &raw), 0);
	KUNIT_EXPECT_EQ(test, raw, 21);

	serial = p->palette.vector.sequence;
	KUNIT_ASSERT_EQ(test, sample_offset_palette_default(&p->palette, o->log, BOTH, &r), 0);
	sample_check(test, &offset_palette_default, &r,
		     "offset.palette_default:4 site=203 value=128 seq=3", 203, 4, 128, 3);
	KUNIT_ASSERT_EQ(test, sample_offset_palette_other(&p->palette, o->log, BOTH, &r), 0);
	sample_check(test, &offset_palette_other, &r,
		     "offset.palette_other:5 site=204 value=240 seq=4", 204, 5, 240, 4);
	KUNIT_EXPECT_EQ(test, p->palette.vector.sequence, serial + 3);
	KUNIT_EXPECT_EQ(test, bk_palette_step_v1_api.read(&p->palette, BKL_OTHER, &raw), 0);
	KUNIT_EXPECT_EQ(test, raw, 240);
	KUNIT_EXPECT_EQ(test, o->log->seq, 4U);
	KUNIT_EXPECT_EQ(test, bk_series_step_v1_api.stop(&p->series), 0);
	KUNIT_EXPECT_EQ(test, bk_palette_step_v1_api.stop(&p->palette), 0);
	KUNIT_EXPECT_EQ(test, p->series.revokes, 1U);
	KUNIT_EXPECT_EQ(test, p->palette.revokes, 1U);
	KUNIT_EXPECT_EQ(test, p->series.vector.releases, 1U);
	KUNIT_EXPECT_EQ(test, p->palette.vector.releases, 1U);
	KUNIT_EXPECT_EQ(test, p->palette.clears, 2U);
	KUNIT_EXPECT_EQ(test, p->series.fallbacks + p->palette.fallbacks, 0U);
}

static void sample_silent(struct kunit *test, const struct bk_log_result *r)
{
	struct owner *o = test->priv;

	KUNIT_EXPECT_FALSE(test, r->printed || r->traced || r->would_warn || r->seq);
	KUNIT_EXPECT_STREQ(test, r->text, "");
	KUNIT_EXPECT_EQ(test, o->log->seq, 0U);
	KUNIT_EXPECT_EQ(test, o->seen.count, 0U);
}

static void sample_refusals(struct kunit *test)
{
	struct owner *o = test->priv;
	struct sample_lives *p = sample_prepare(test);
	struct bk_log_result r;
	s32 raw = -1;
	u16 input = 19;

	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, sample_status_series_default(&p->series, o->log, BOTH, &r),
			-ESHUTDOWN);
	sample_silent(test, &r);
	KUNIT_ASSERT_EQ(test, bk_series_step_v1_api.activate(&p->series, false, &raw), 0);
	KUNIT_EXPECT_EQ(test, sample_offset_palette_default(&p->series, o->log, BOTH, &r),
			-EXDEV);
	sample_silent(test, &r);
	raw = -1;
	KUNIT_EXPECT_EQ(test, bk_series_step_v1_api.read(&p->series, BKL_EXIT, &raw), -EINVAL);
	KUNIT_EXPECT_EQ(test, bk_series_step_v1_api.read(&p->series, BKL_INVALID, &raw), -EINVAL);
	KUNIT_EXPECT_EQ(test, raw, -1);
	KUNIT_EXPECT_EQ(test, bk_life_log_scalar(-1, &input), -ERANGE);
	KUNIT_EXPECT_EQ(test, bk_life_log_scalar(65536, &input), -ERANGE);
	KUNIT_EXPECT_EQ(test, input, 19);
	KUNIT_EXPECT_EQ(test, bk_life_log_scalar(65535, &input), 0);
	KUNIT_EXPECT_EQ(test, input, U16_MAX);
	sample_silent(test, &r);

	/* A fresh guarded read must see this fault, even after activation. */
	p->series.fault = BKL_GET;
	KUNIT_EXPECT_EQ(test, sample_status_series_other(&p->series, o->log, BOTH, &r), -EIO);
	KUNIT_EXPECT_EQ(test, p->series.fault, 0);
	sample_silent(test, &r);
	KUNIT_ASSERT_EQ(test, bk_series_step_v1_api.stop(&p->series), 0);
	KUNIT_EXPECT_EQ(test, sample_status_series_other(&p->series, o->log, BOTH, &r),
			-ESHUTDOWN);
	sample_silent(test, &r);

	/* Fail the first read after publication. Rollback must revoke the export. */
	p->palette.fault = BKL_GET;
	KUNIT_EXPECT_EQ(test, bk_palette_step_v1_api.activate(&p->palette, false, &raw), -EIO);
	KUNIT_EXPECT_EQ(test, p->palette.rollback, BKL_PUBLISHED);
	KUNIT_EXPECT_EQ(test, p->palette.revokes, 1U);
	KUNIT_EXPECT_EQ(test, p->palette.drops, 1U);
	KUNIT_EXPECT_EQ(test, p->palette.fallbacks, 0U);
	KUNIT_EXPECT_EQ(test, sample_offset_palette_other(&p->palette, o->log, BOTH, &r),
			-ESHUTDOWN);
	sample_silent(test, &r);
}

static void sample_sinks(struct kunit *test)
{
	struct owner *o = test->priv;
	struct sample_lives *p = sample_prepare(test);
	struct bk_log_result r;
	s32 raw;

	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_EQ(test, bk_series_step_v1_api.activate(&p->series, false, &raw), 0);
	KUNIT_ASSERT_EQ(test, sample_status_series_default(&p->series, o->log, 0, &r), 0);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_NOTICE);
	KUNIT_EXPECT_EQ(test, r.value, 7);
	sample_silent(test, &r);
	KUNIT_EXPECT_EQ(test, sample_status_series_other(&p->series, o->log, BIT(2), &r),
			-EINVAL);
	sample_silent(test, &r);
	KUNIT_ASSERT_EQ(test, sample_status_series_other(&p->series, o->log, BK_LOG_TRACE, &r), 0);
	KUNIT_EXPECT_TRUE(test, r.traced && !r.printed);
	KUNIT_EXPECT_STREQ(test, r.text, "");
	expect_event(test, &status_series_other, BK_LOG_NOTICE, 5, 1, 1);
	KUNIT_ASSERT_EQ(test, sample_status_series_default(&p->series, o->log, BK_LOG_PRINT, &r), 0);
	KUNIT_EXPECT_TRUE(test, r.printed && !r.traced);
	KUNIT_EXPECT_STREQ(test, r.text, "status.series_default:2 site=201 value=7 seq=2");
	KUNIT_EXPECT_EQ(test, o->seen.count, 1U);
	KUNIT_ASSERT_EQ(test, detach(o), 0);
	KUNIT_EXPECT_EQ(test, sample_status_series_other(&p->series, o->log, BK_LOG_TRACE, &r), 0);
	KUNIT_EXPECT_FALSE(test, r.traced || r.printed || r.seq);
	KUNIT_EXPECT_EQ(test, o->log->seq, 2U);
	KUNIT_EXPECT_EQ(test, o->seen.count, 1U);
}

static void sample_lifetime(struct kunit *test)
{
	struct owner *o = test->priv;
	struct sample_lives *p = sample_prepare(test);
	struct bk_log_result r;
	struct bk_log *alias;
	s32 raw;

	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_ASSERT_EQ(test, bk_palette_step_v1_api.activate(&p->palette, false, &raw), 0);
	alias = bk_log_get(o->log);
	/* No fatal assertions between get and put. Close silently and drain. */
	KUNIT_EXPECT_EQ(test, kref_read(&alias->refs), 2U);
	KUNIT_EXPECT_EQ(test, sample_offset_palette_other(&p->palette, alias, BOTH, &r), 0);
	expect_event(test, &offset_palette_other, BK_LOG_NOTICE, 240, 1, 1);
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &offset_stop, 0, 0, &r), 0);
	KUNIT_EXPECT_TRUE(test, alias->closed);
	KUNIT_EXPECT_EQ(test, detach(o), 0);
	KUNIT_EXPECT_FALSE(test, o->listening);
	KUNIT_EXPECT_EQ(test, bk_log_put(o->log), 0);
	o->log = NULL;
	KUNIT_EXPECT_EQ(test, kref_read(&alias->refs), 1U);
	KUNIT_EXPECT_EQ(test, sample_offset_palette_default(&p->palette, alias, BOTH, &r),
			-ESHUTDOWN);
	KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
	KUNIT_EXPECT_EQ(test, alias->seq, 1U);
	KUNIT_EXPECT_EQ(test, o->seen.count, 1U);
	KUNIT_EXPECT_EQ(test, bk_palette_step_v1_api.stop(&p->palette), 0);
	KUNIT_EXPECT_EQ(test, bk_log_put(alias), 1);
}

static struct kunit_case sample_cases[] = {
	KUNIT_CASE(sample_values),
	KUNIT_CASE(sample_refusals),
	KUNIT_CASE(sample_sinks),
	KUNIT_CASE(sample_lifetime),
	{}
};

static struct kunit_suite sample_suite = {
	.name = "blood-life-log",
	.init = sample_init,
	.test_cases = sample_cases,
};
kunit_test_suite(sample_suite);
#endif
