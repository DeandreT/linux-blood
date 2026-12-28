// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/industrial.h>
#include <linux/blood/regmap_test.h>
#include <linux/blood/tcg_guest.h>
#include <linux/iio/types.h>
#include <linux/module.h>
#include <linux/preempt.h>

extern u64 bk_ind_data_v1(u64 event, u64 reply);
extern u64 bk_ind_calibration_v1(u64 event, u64 reply);
extern u64 bk_rm_gain_v1(u64 event, u64 reply);
extern u64 bk_rm_alarm_v1(u64 event, u64 reply);

BK_DEFINE_INDUSTRIAL(data_run, bk_ind_data_v1)
BK_DEFINE_INDUSTRIAL(cal_run, bk_ind_calibration_v1)
BK_DEFINE_REGMAP(gain_run, bk_rm_gain_v1,
		 BK_RM_RIGHT(BK_RM_RAW) | BK_RM_RIGHT(BK_RM_GAIN_WRITE) |
		 BK_RM_RIGHT(BK_RM_GAIN_READ))
BK_DEFINE_REGMAP(alarm_run, bk_rm_alarm_v1,
		 BK_RM_RIGHT(BK_RM_ALARM_READ) | BK_RM_RIGHT(BK_RM_ALARM_UPDATE) |
		 BK_RM_RIGHT(BK_RM_CACHE_ONLY) | BK_RM_RIGHT(BK_RM_SYNC))

struct chain {
	struct bk_rm *map;
	struct bk_ind_owner *sensor;
};

static void release_chain(void *data)
{
	struct chain *c = data;

	if (!IS_ERR_OR_NULL(c->sensor))
		bk_ind_destroy(c->sensor);
	if (!IS_ERR_OR_NULL(c->map))
		bk_rm_destroy(c->map);
}

static struct chain *fixture(struct kunit *test, enum bk_ind_profile profile)
{
	struct chain *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, release_chain, c), 0);
	c->map = bk_rm_create(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->map);
	KUNIT_ASSERT_EQ(test, bk_rm_test_input(c->map, 12), 0);
	c->sensor = bk_ind_from_map(test, c->map, profile);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->sensor);
	return c;
}

static void tuple(struct kunit *test, struct bk_rm_sample v, u8 raw, u8 gain, u8 alarm)
{
	KUNIT_EXPECT_EQ(test, v.raw, raw);
	KUNIT_EXPECT_EQ(test, v.gain, gain);
	KUNIT_EXPECT_EQ(test, v.alarm_mask, alarm);
}

static void refused(struct kunit *test, struct chain *c, const void *key, int error)
{
	struct bk_rm_sample v = { .raw = 201, .gain = 202, .alarm_mask = 203 };

	KUNIT_EXPECT_EQ(test, bk_rm_sample(c->map, key, &v), error);
	tuple(test, v, 201, 202, 203);
}

static void callbacks(struct kunit *test, const struct bk_ind_stats *s,
		      u64 raw, u64 offset, u64 scale)
{
	KUNIT_EXPECT_EQ(test, s->raw_calls, raw);
	KUNIT_EXPECT_EQ(test, s->offset_calls, offset);
	KUNIT_EXPECT_EQ(test, s->scale_calls, scale);
}

static void balanced(struct kunit *test, struct chain *c, u64 count, u64 published)
{
	struct bk_ind_stats s;

	bk_ind_stats(c->sensor, &s);
	KUNIT_EXPECT_EQ(test, s.generation, count);
	KUNIT_EXPECT_EQ(test, s.borrows, count);
	KUNIT_EXPECT_EQ(test, s.returns, count);
	KUNIT_EXPECT_EQ(test, s.published, published);
}

static int guest_only(struct kunit *test)
{
	return bk_tcg_guest() ? 0 : -EOPNOTSUPP;
}

static void chain_config(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_rm_stats r;
	s32 out = -9;
	int ret;

	KUNIT_EXPECT_TRUE(test, IS_BUILTIN(CONFIG_REGMAP));
	KUNIT_EXPECT_TRUE(test, IS_BUILTIN(CONFIG_IIO));
	KUNIT_EXPECT_TRUE(test, IS_BUILTIN(CONFIG_BLOOD_TCG_FIXTURES));
	KUNIT_EXPECT_TRUE(test, IS_BUILTIN(CONFIG_OBJTOOL_WERROR));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_KUNIT_AUTORUN_ENABLED));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_ACPI));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_PCI));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_DEBUG_FS));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_NET));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_IIO_BUFFER));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_IIO_TRIGGER));
	preempt_disable();
	ret = data_run(c->sensor, test, 1, &out);
	preempt_enable();
	KUNIT_EXPECT_EQ(test, ret, -EPERM);
	refused(test, c, c, -EACCES);
	KUNIT_EXPECT_EQ(test, data_run(c->sensor, c, 1, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, cal_run(c->sensor, test, 2, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, out, -9);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_TRUE(test, r.configured);
	KUNIT_EXPECT_EQ(test, r.reads, 0U);
	balanced(test, c, 0, 0);
}

/* Hold the real IIO borrow across an independent, completed role-43 update.
 * No fatal assertion or early exit between begin and end.
 */
static void frozen_conversion(struct kunit *test, bool calibration)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	struct bk_rm_stats r;
	s32 value = 0, out = -9, field = -1;
	int ret;

	KUNIT_ASSERT_EQ(test, bk_ind_begin(c->sensor, test, 1), 0);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.reads, 1U);
	KUNIT_EXPECT_EQ(test, bk_rm_test_input(c->map, 10), 0);
	KUNIT_EXPECT_EQ(test, gain_run(c->map, test, &field), 0);
	KUNIT_EXPECT_EQ(test, field, 5);
	KUNIT_EXPECT_EQ(test, alarm_run(c->map, test, &field), 0);
	KUNIT_EXPECT_EQ(test, field, 5);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.reads, 2U); /* snapshot plus gain policy input */
	KUNIT_EXPECT_EQ(test, r.staged, 1U);
	KUNIT_EXPECT_EQ(test, r.writes_at_stage, 1U);
	KUNIT_EXPECT_EQ(test, r.ram_at_stage, 0xad);
	KUNIT_EXPECT_EQ(test, r.cache_at_stage, 0xdd);
	KUNIT_EXPECT_EQ(test, r.syncs, 1U);
	KUNIT_EXPECT_EQ(test, r.stored, 2U);
	if (calibration)
		ret = cal_run_steps(c->sensor, BK_IND_SCOPE, BK_IND_SCOPE, 0, &value);
	else
		ret = data_run_steps(c->sensor, BK_IND_SCOPE, BK_IND_SCOPE, 0, &value);
	ret = bk_ind_end(c->sensor, ret, value, &out);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, out, 21);
	bk_ind_stats(c->sensor, &s);
	tuple(test, s.frozen, 12, 1, 2);
	callbacks(test, &s, 1, 2, 2);
	KUNIT_EXPECT_EQ(test, s.status, 0);
	KUNIT_EXPECT_EQ(test, s.processed, calibration ? 0ULL : 1ULL);
	KUNIT_EXPECT_EQ(test, s.conversions, calibration ? 1ULL : 0ULL);
	KUNIT_EXPECT_EQ(test, s.offset_format, IIO_VAL_INT);
	KUNIT_EXPECT_EQ(test, s.scale_format, IIO_VAL_FRACTIONAL);
	KUNIT_EXPECT_EQ(test, s.numerator, 3);
	KUNIT_EXPECT_EQ(test, s.denominator, 2);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.reads, 2U);

	KUNIT_ASSERT_EQ(test, data_run(c->sensor, test, 2, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 42);
	bk_ind_stats(c->sensor, &s);
	tuple(test, s.frozen, 10, 5, 5);
	KUNIT_EXPECT_EQ(test, s.numerator, 7);
	KUNIT_EXPECT_EQ(test, cal_run(c->sensor, test, 3, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, out, 42);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 3, 5, 5);
	KUNIT_EXPECT_EQ(test, s.conversions, calibration ? 1ULL : 0ULL);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.reads, 4U);
	balanced(test, c, 3, 2);
}

static void chain_processed(struct kunit *test)
{
	frozen_conversion(test, false);
}

static void chain_explicit(struct kunit *test)
{
	frozen_conversion(test, true);
}

static void chain_read_error(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	struct bk_rm_stats r;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(c->map, false), 0);
	refused(test, c, test, -EIO);
	KUNIT_ASSERT_EQ(test, data_run(c->sensor, test, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 21);
	KUNIT_ASSERT_EQ(test, bk_rm_test_input(c->map, 10), 0);
	KUNIT_ASSERT_EQ(test, gain_run(c->map, test, &out), 0);
	KUNIT_ASSERT_EQ(test, alarm_run(c->map, test, &out), 0);
	out = -9;
	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(c->map, false), 0);
	KUNIT_EXPECT_EQ(test, cal_run(c->sensor, test, 2, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -9);
	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(c->map, false), 0);
	KUNIT_EXPECT_EQ(test, data_run(c->sensor, test, 2, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -9);
	bk_ind_stats(c->sensor, &s);
	tuple(test, s.frozen, 12, 1, 2);
	callbacks(test, &s, 1, 2, 2);
	balanced(test, c, 1, 1);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.errors, 3U);
	KUNIT_EXPECT_EQ(test, r.reads, 5U);
	KUNIT_ASSERT_EQ(test, data_run(c->sensor, test, 2, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 42);
	balanced(test, c, 2, 2);
}

static void chain_sync(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_rm_stats r;
	struct bk_ind_stats s;
	unsigned int cached, ram;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, gain_run(c->map, test, &out), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_reset(c->map, test), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_test_views(c->map, &cached, &ram), 0);
	KUNIT_EXPECT_EQ(test, cached, 0xadU);
	KUNIT_EXPECT_EQ(test, ram, 0xa9U);
	out = -9;
	KUNIT_EXPECT_EQ(test, data_run(c->sensor, test, 1, &out), -EAGAIN);
	refused(test, c, test, -EAGAIN);
	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(c->map, true), 0);
	KUNIT_EXPECT_EQ(test, bk_rm_sync(c->map, test), -EIO);
	KUNIT_EXPECT_EQ(test, cal_run(c->sensor, test, 1, &out), -EAGAIN);
	KUNIT_EXPECT_EQ(test, out, -9);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 0, 0, 0);
	balanced(test, c, 0, 0);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_TRUE(test, r.pending);
	KUNIT_EXPECT_EQ(test, r.reads, 2U);
	KUNIT_EXPECT_EQ(test, r.errors, 1U);
	KUNIT_ASSERT_EQ(test, bk_rm_test_views(c->map, &cached, &ram), 0);
	KUNIT_EXPECT_EQ(test, cached, 0xadU);
	KUNIT_EXPECT_EQ(test, ram, 0xa9U);
	KUNIT_ASSERT_EQ(test, bk_rm_sync(c->map, test), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_test_views(c->map, &cached, &ram), 0);
	KUNIT_EXPECT_EQ(test, cached, 0xadU);
	KUNIT_EXPECT_EQ(test, ram, 0xadU);
	KUNIT_ASSERT_EQ(test, data_run(c->sensor, test, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 49);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_FALSE(test, r.pending);
	KUNIT_EXPECT_EQ(test, r.syncs, 2U);
	KUNIT_EXPECT_EQ(test, r.writes, 3U);
	KUNIT_EXPECT_EQ(test, r.stored, 2U);
	balanced(test, c, 1, 1);
}

static void chain_policy(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, bk_rm_test_input(c->map, 10), 0);
	KUNIT_EXPECT_EQ(test, data_run(c->sensor, test, 1, &out), -EAGAIN);
	KUNIT_EXPECT_EQ(test, out, -9);
	KUNIT_EXPECT_EQ(test, cal_run(c->sensor, test, 1, &out), -ESTALE);
	KUNIT_ASSERT_EQ(test, cal_run(c->sensor, test, 2, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 18);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 2, 4, 4);
	KUNIT_EXPECT_EQ(test, s.raw_format, IIO_VAL_INT);
	KUNIT_EXPECT_EQ(test, s.raw, 10);
	KUNIT_EXPECT_EQ(test, s.offset, 2);
	balanced(test, c, 2, 1);
}

static void chain_scale_error(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_SCALE_ERROR);
	struct bk_ind_stats s;
	s32 out = -9;

	KUNIT_EXPECT_EQ(test, data_run(c->sensor, test, 1, &out), -EIO);
	bk_ind_stats(c->sensor, &s);
	KUNIT_EXPECT_EQ(test, s.processed, 1ULL);
	KUNIT_EXPECT_EQ(test, s.status, 0);
	KUNIT_EXPECT_EQ(test, out, -9);
	KUNIT_EXPECT_EQ(test, cal_run(c->sensor, test, 2, &out), -EIO);
	bk_ind_stats(c->sensor, &s);
	KUNIT_EXPECT_EQ(test, s.conversions, 1ULL);
	KUNIT_EXPECT_EQ(test, s.status, 0);
	KUNIT_EXPECT_EQ(test, out, -9);
	callbacks(test, &s, 2, 4, 4);
	balanced(test, c, 2, 0);
}

static void chain_close(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_rm_sample v;
	struct bk_ind_stats s;
	struct bk_rm_stats r;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, cal_run(c->sensor, test, 1, &out), 0);
	bk_ind_stats(c->sensor, &s);
	v = s.frozen;
	KUNIT_ASSERT_EQ(test, bk_rm_test_input(c->map, 99), 0);
	bk_rm_stop(c->map);
	refused(test, c, test, -ENODEV);
	KUNIT_EXPECT_EQ(test, data_run(c->sensor, test, 2, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, bk_ind_close(c->sensor, c), -EACCES);
	KUNIT_ASSERT_EQ(test, bk_ind_close(c->sensor, test), 0);
	KUNIT_EXPECT_EQ(test, bk_ind_close(c->sensor, test), 0);
	KUNIT_EXPECT_EQ(test, data_run(c->sensor, test, 2, &out), -ESHUTDOWN);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 1, 2, 2);
	bk_rm_close(c->map);
	bk_rm_close(c->map);
	refused(test, c, test, -ENODEV);
	out = -9;
	KUNIT_EXPECT_EQ(test, data_run(c->sensor, test, 2, &out), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, cal_run(c->sensor, test, 2, &out), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, out, -9);
	KUNIT_EXPECT_EQ(test, bk_rm_sample(c->map, test, &v), -ENODEV);
	tuple(test, v, 12, 1, 2);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 1, 2, 2);
	KUNIT_EXPECT_TRUE(test, s.closed && s.drained && s.hidden_at_free);
	KUNIT_EXPECT_EQ(test, s.frees, 1U);
	balanced(test, c, 1, 1);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_TRUE(test, r.closed);
	KUNIT_EXPECT_EQ(test, r.reads, 1U);
	KUNIT_EXPECT_EQ(test, r.writes, 0U);
	KUNIT_EXPECT_EQ(test, r.freed_at_exit, 2U);
	KUNIT_EXPECT_EQ(test, r.exits, 1U);
}

/* Observe success of the first processed dispatch, never infer it from errno. */
struct first_read {
	struct bk_ind_owner *sensor;
	bool measured;
	int mv;
};

static int first_dispatch(struct first_read *read, const struct bk_call *call,
			  const struct bk_request *req)
{
	int ret = bk_ind_dispatch(read->sensor, call, req);

	if (req->op == BK_IND_PROCESSED && ret >= 0) {
		read->measured = true;
		read->mv = ret;
	}
	return ret;
}

BK_DEFINE_RUNNER(first_steps, bk_ind_data_v1, first_dispatch, struct first_read)

/* Fresh, exclusively held chain. Blood decides admission of the value and
 * the gain setting. End the first borrow even when the policy refuses it.
 */
static int read_with_gain(struct chain *c, const void *key, s32 *out, int *quiet_mv)
{
	struct first_read read = { .sensor = c->sensor };
	s32 value = 0, field;
	int ret;

	ret = bk_ind_begin(c->sensor, key, 1);
	if (ret)
		return ret;
	ret = first_steps(&read, BK_IND_SCOPE, BK_IND_SCOPE, 0, &value);
	ret = bk_ind_end(c->sensor, ret, value, out);
	if (ret != -EAGAIN || !read.measured)
		return ret;

	/* Test observation only; never publish the rejected measurement. */
	*quiet_mv = read.mv;
	ret = gain_run(c->map, key, &field);
	if (ret)
		return ret;
	return data_run(c->sensor, key, 2, out);
}

static void chain_gain_pending(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	struct bk_rm_stats r;
	int quiet = -1;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, bk_rm_test_input(c->map, 10), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_reset(c->map, test), 0);
	KUNIT_EXPECT_EQ(test, read_with_gain(c, test, &out, &quiet), -EAGAIN);
	KUNIT_EXPECT_EQ(test, quiet, -1);
	KUNIT_EXPECT_EQ(test, out, -9);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 0, 0, 0);
	balanced(test, c, 0, 0);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_TRUE(test, r.pending);
	KUNIT_EXPECT_EQ(test, r.reads, 0U);
	KUNIT_EXPECT_EQ(test, r.writes, 0U);
	KUNIT_EXPECT_EQ(test, r.syncs, 0U);
}

static void chain_gain_provider_error(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_SCALE_ERROR);
	struct bk_ind_stats s;
	struct bk_rm_stats r;
	int quiet = -1;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, bk_rm_test_input(c->map, 10), 0);
	KUNIT_EXPECT_EQ(test, read_with_gain(c, test, &out, &quiet), -EIO);
	KUNIT_EXPECT_EQ(test, quiet, -1);
	KUNIT_EXPECT_EQ(test, out, -9);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 1, 2, 2);
	KUNIT_EXPECT_EQ(test, s.status, 0);
	balanced(test, c, 1, 0);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.reads, 1U);
	KUNIT_EXPECT_EQ(test, r.writes, 0U);
}

static void chain_gain_write_error(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	struct bk_rm_stats r;
	int quiet = -1;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, bk_rm_test_input(c->map, 10), 0);
	KUNIT_ASSERT_EQ(test, bk_rm_test_fail_next(c->map, true), 0);
	KUNIT_EXPECT_EQ(test, read_with_gain(c, test, &out, &quiet), -EIO);
	KUNIT_EXPECT_EQ(test, quiet, 18);
	KUNIT_EXPECT_EQ(test, out, -9);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 1, 2, 2);
	tuple(test, s.frozen, 10, 1, 2);
	balanced(test, c, 1, 0);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.reads, 2U);
	KUNIT_EXPECT_EQ(test, r.writes, 1U);
	KUNIT_EXPECT_EQ(test, r.errors, 1U);
	KUNIT_EXPECT_EQ(test, r.stored, 0U);
	KUNIT_EXPECT_TRUE(test, r.pending);
	KUNIT_EXPECT_EQ(test, r.syncs, 0U);
}

static void check_gain_retry(struct kunit *test, u8 raw, int first_mv, int last_mv,
			     int expected)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	struct bk_rm_stats r;
	int quiet = -1;
	s32 out = -9;

	KUNIT_ASSERT_EQ(test, bk_rm_test_input(c->map, raw), 0);
	KUNIT_EXPECT_EQ(test, read_with_gain(c, test, &out, &quiet), expected);
	KUNIT_EXPECT_EQ(test, quiet, first_mv);
	KUNIT_EXPECT_EQ(test, out, expected ? -9 : last_mv);
	bk_ind_stats(c->sensor, &s);
	tuple(test, s.frozen, raw, 5, 2);
	KUNIT_EXPECT_EQ(test, s.value, last_mv);
	KUNIT_EXPECT_EQ(test, s.processed, 2ULL);
	callbacks(test, &s, 2, 4, 4);
	balanced(test, c, 2, expected ? 0 : 1);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.reads, 3U);
	KUNIT_EXPECT_EQ(test, r.writes, 1U);
	KUNIT_EXPECT_EQ(test, r.stored, 1U);
	KUNIT_EXPECT_FALSE(test, r.pending);
	KUNIT_EXPECT_EQ(test, r.syncs, 0U);
}

static void chain_gain_recovered(struct kunit *test)
{
	check_gain_retry(test, 10, 18, 42, 0);
}

static void chain_gain_limit(struct kunit *test)
{
	check_gain_retry(test, 2, 6, 14, -EAGAIN);
}

static void chain_gain_accepted(struct kunit *test)
{
	struct chain *c = fixture(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	struct bk_rm_stats r;
	int quiet = -1;
	s32 out = -9;

	KUNIT_EXPECT_EQ(test, read_with_gain(c, test, &out, &quiet), 0);
	KUNIT_EXPECT_EQ(test, quiet, -1);
	KUNIT_EXPECT_EQ(test, out, 21);
	bk_ind_stats(c->sensor, &s);
	callbacks(test, &s, 1, 2, 2);
	balanced(test, c, 1, 1);
	bk_rm_test_stats(c->map, &r);
	KUNIT_EXPECT_EQ(test, r.reads, 1U);
	KUNIT_EXPECT_EQ(test, r.writes, 0U);
}

static struct kunit_case chain_cases[] = {
	KUNIT_CASE(chain_config),
	KUNIT_CASE(chain_processed),
	KUNIT_CASE(chain_explicit),
	KUNIT_CASE(chain_read_error),
	KUNIT_CASE(chain_sync),
	KUNIT_CASE(chain_policy),
	KUNIT_CASE(chain_scale_error),
	KUNIT_CASE(chain_close),
	KUNIT_CASE(chain_gain_pending),
	KUNIT_CASE(chain_gain_provider_error),
	KUNIT_CASE(chain_gain_write_error),
	KUNIT_CASE(chain_gain_recovered),
	KUNIT_CASE(chain_gain_limit),
	KUNIT_CASE(chain_gain_accepted),
	{}
};

static struct kunit_suite chain_suite = {
	.name = "blood-sensor-chain",
	.init = guest_only,
	.test_cases = chain_cases,
};
kunit_test_suite(chain_suite);
MODULE_LICENSE("GPL");
