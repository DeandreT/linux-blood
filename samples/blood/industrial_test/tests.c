// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/industrial.h>
#include <linux/blood/tcg_guest.h>
#include <linux/iio/types.h>
#include <linux/module.h>

extern u64 bk_ind_data_v1(u64 event, u64 reply);
extern u64 bk_ind_calibration_v1(u64 event, u64 reply);
BK_DEFINE_INDUSTRIAL(data_run, bk_ind_data_v1)
BK_DEFINE_INDUSTRIAL(cal_run, bk_ind_calibration_v1)

KUNIT_DEFINE_ACTION_WRAPPER(drop_sensor, bk_ind_destroy, struct bk_ind_owner *)

static struct bk_ind_owner *sensor(struct kunit *test, enum bk_ind_profile profile)
{
	struct bk_ind_owner *o = bk_ind_create(test, profile);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, o);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, drop_sensor, o), 0);
	return o;
}

static void drained(struct kunit *test, struct bk_ind_owner *o, u64 count, u64 published)
{
	struct bk_ind_stats s;

	KUNIT_EXPECT_EQ(test, bk_ind_close(o, test), 0);
	KUNIT_EXPECT_EQ(test, bk_ind_close(o, test), 0);
	bk_ind_stats(o, &s);
	KUNIT_EXPECT_TRUE(test, s.closed);
	KUNIT_EXPECT_TRUE(test, s.hidden_at_free);
	KUNIT_EXPECT_TRUE(test, s.drained);
	KUNIT_EXPECT_EQ(test, s.frees, 1U);
	KUNIT_EXPECT_EQ(test, s.borrows, count);
	KUNIT_EXPECT_EQ(test, s.returns, count);
	KUNIT_EXPECT_EQ(test, s.generation, count);
	KUNIT_EXPECT_EQ(test, s.published, published);
}

static void ind_config(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, IS_BUILTIN(CONFIG_IIO));
	KUNIT_EXPECT_TRUE(test, IS_BUILTIN(CONFIG_BLOOD_TCG_FIXTURES));
	KUNIT_EXPECT_TRUE(test, IS_ENABLED(CONFIG_OBJTOOL_WERROR));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_IIO_BUFFER));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_IIO_TRIGGER));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_IIO_CONFIGFS));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_IIO_BACKEND));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_NET));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_DEBUG_FS));
	KUNIT_EXPECT_FALSE(test, IS_ENABLED(CONFIG_MODULES));
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(bk_ind_create(NULL, BK_IND_NORMAL)), -EINVAL);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(bk_ind_create(test, BK_IND_BAD_FORMAT + 1)),
			-EINVAL);
}

static void ind_data(struct kunit *test)
{
	struct bk_ind_owner *o = sensor(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, data_run(o, test, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 21);
	bk_ind_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.processed, 1ULL);
	KUNIT_EXPECT_EQ(test, s.conversions, 0ULL);
	KUNIT_EXPECT_EQ(test, s.status, 0);
	KUNIT_EXPECT_EQ(test, s.raw_calls, 1ULL);
	KUNIT_EXPECT_EQ(test, s.offset_calls, 2ULL);
	KUNIT_EXPECT_EQ(test, s.scale_calls, 2ULL);
	drained(test, o, 1, 1);
}

static void ind_calibration(struct kunit *test)
{
	struct bk_ind_owner *o = sensor(test, BK_IND_NORMAL);
	struct bk_ind_stats s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, cal_run(o, test, 1, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 21);
	bk_ind_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.raw_format, IIO_VAL_INT);
	KUNIT_EXPECT_EQ(test, s.raw, 12);
	KUNIT_EXPECT_EQ(test, s.offset_format, IIO_VAL_INT);
	KUNIT_EXPECT_EQ(test, s.offset, 2);
	KUNIT_EXPECT_EQ(test, s.scale_format, IIO_VAL_FRACTIONAL);
	KUNIT_EXPECT_EQ(test, s.numerator, 3);
	KUNIT_EXPECT_EQ(test, s.denominator, 2);
	KUNIT_EXPECT_EQ(test, s.status, 0);
	KUNIT_EXPECT_EQ(test, s.value, 21);
	KUNIT_EXPECT_EQ(test, s.raw_calls, 1ULL);
	KUNIT_EXPECT_EQ(test, s.offset_calls, 2ULL);
	KUNIT_EXPECT_EQ(test, s.scale_calls, 2ULL);
	KUNIT_EXPECT_EQ(test, s.conversions, 1ULL);
	KUNIT_EXPECT_EQ(test, s.processed, 0ULL);
	drained(test, o, 1, 1);
}

static void ind_policies(struct kunit *test)
{
	struct bk_ind_owner *low = sensor(test, BK_IND_LOW);
	struct bk_ind_owner *gain = sensor(test, BK_IND_ALT_GAIN);
	struct bk_ind_stats s;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, data_run(low, test, 1, &out), -EAGAIN);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, cal_run(low, test, 2, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 18);
	KUNIT_EXPECT_EQ(test, cal_run(gain, test, 1, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, out, 18);
	bk_ind_stats(gain, &s);
	KUNIT_EXPECT_EQ(test, s.scale_format, IIO_VAL_FRACTIONAL);
	KUNIT_EXPECT_EQ(test, s.conversions, 0ULL);
	KUNIT_EXPECT_EQ(test, data_run(gain, test, 2, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 28);
	drained(test, low, 2, 1);
	drained(test, gain, 2, 1);
}

static void ind_missing_scale(struct kunit *test)
{
	struct bk_ind_owner *o = sensor(test, BK_IND_NO_SCALE);
	struct bk_ind_stats s;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, data_run(o, test, 1, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, cal_run(o, test, 2, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, out, -1);
	bk_ind_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.scale_format, -EINVAL);
	KUNIT_EXPECT_EQ(test, s.scale_calls, 0ULL);
	KUNIT_EXPECT_EQ(test, s.offset_calls, 2ULL);
	KUNIT_EXPECT_EQ(test, s.raw_calls, 1ULL);
	KUNIT_EXPECT_EQ(test, s.processed, 0ULL);
	KUNIT_EXPECT_EQ(test, s.conversions, 0ULL);
	drained(test, o, 2, 0);
}

static void ind_attributes(struct kunit *test)
{
	struct bk_ind_owner *raw = sensor(test, BK_IND_NO_RAW);
	struct bk_ind_owner *off = sensor(test, BK_IND_NO_OFFSET);
	struct bk_ind_owner *fmt = sensor(test, BK_IND_BAD_FORMAT);
	struct bk_ind_stats s;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, cal_run(raw, test, 1, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, data_run(raw, test, 2, &out), -EINVAL);
	bk_ind_stats(raw, &s);
	KUNIT_EXPECT_EQ(test, s.raw_calls, 0ULL);
	KUNIT_EXPECT_EQ(test, s.status, -EINVAL);
	KUNIT_EXPECT_EQ(test, data_run(off, test, 1, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, cal_run(off, test, 2, &out), -EINVAL);
	bk_ind_stats(off, &s);
	KUNIT_EXPECT_EQ(test, s.offset_format, -EINVAL);
	KUNIT_EXPECT_EQ(test, s.offset_calls, 0ULL);
	KUNIT_EXPECT_EQ(test, s.scale_calls, 0ULL);
	KUNIT_EXPECT_EQ(test, cal_run(fmt, test, 1, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, data_run(fmt, test, 2, &out), -ERANGE);
	bk_ind_stats(fmt, &s);
	KUNIT_EXPECT_EQ(test, s.scale_format, IIO_VAL_INT);
	KUNIT_EXPECT_EQ(test, s.processed + s.conversions, 0ULL);
	KUNIT_EXPECT_EQ(test, out, -1);
	drained(test, raw, 2, 0);
	drained(test, off, 2, 0);
	drained(test, fmt, 2, 0);
}

static void ind_provider_errors(struct kunit *test)
{
	struct bk_ind_owner *raw = sensor(test, BK_IND_RAW_ERROR);
	struct bk_ind_owner *scale = sensor(test, BK_IND_SCALE_ERROR);
	struct bk_ind_stats s;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, cal_run(raw, test, 1, &out), -EIO);
	KUNIT_EXPECT_EQ(test, data_run(raw, test, 2, &out), -EIO);
	bk_ind_stats(raw, &s);
	KUNIT_EXPECT_EQ(test, s.raw_calls, 2ULL);
	KUNIT_EXPECT_EQ(test, s.raw_format, -EIO);
	KUNIT_EXPECT_EQ(test, s.status, -EIO);
	KUNIT_EXPECT_EQ(test, cal_run(scale, test, 1, &out), -EIO);
	KUNIT_EXPECT_EQ(test, data_run(scale, test, 2, &out), -EIO);
	bk_ind_stats(scale, &s);
	KUNIT_EXPECT_EQ(test, s.scale_calls, 4ULL);
	KUNIT_EXPECT_EQ(test, s.scale_format, IIO_VAL_FRACTIONAL);
	/* Linux reports success after a failed second SCALE. Reject its fallback. */
	KUNIT_EXPECT_EQ(test, s.status, 0);
	KUNIT_EXPECT_EQ(test, s.conversions, 1ULL);
	KUNIT_EXPECT_EQ(test, s.processed, 1ULL);
	KUNIT_EXPECT_EQ(test, out, -1);
	drained(test, raw, 2, 0);
	drained(test, scale, 2, 0);
}

static void ind_wire(struct kunit *test)
{
	struct bk_ind_owner *o = sensor(test, BK_IND_NORMAL);
	struct bk_call c = { .entry = BK_IND_SCOPE, .bus = BK_IND_SCOPE };
	struct bk_request r = { .op = BK_IND_CONVERT, .role = BK_IND_ROLE, .resume = 1 };
	struct bk_ind_stats s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_ind_begin(o, test, 1), 0);
	KUNIT_EXPECT_EQ(test, bk_ind_dispatch(o, &c, &r), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_ind_end(o, 0, 0, &out), -EPROTO);
	r.op = BK_IND_RAW;
	r.role++;
	KUNIT_ASSERT_EQ(test, bk_ind_begin(o, test, 2), 0);
	KUNIT_EXPECT_EQ(test, bk_ind_dispatch(o, &c, &r), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_ind_end(o, 0, 0, &out), -EPROTO);
	r.role = BK_IND_ROLE;
	KUNIT_ASSERT_EQ(test, bk_ind_begin(o, test, 3), 0);
	KUNIT_EXPECT_EQ(test, bk_ind_dispatch(o, &c, &r), 12);
	KUNIT_EXPECT_EQ(test, bk_ind_dispatch(o, &c, &r), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_ind_end(o, 0, 12, &out), -EPROTO);
	r.op = BK_IND_PROCESSED;
	KUNIT_ASSERT_EQ(test, bk_ind_begin(o, test, 4), 0);
	KUNIT_EXPECT_EQ(test, bk_ind_dispatch(o, &c, &r), 21);
	bk_resume(&c, &r, 21);
	r = (struct bk_request){ .op = BK_OP_FINISH, .arg = 22 };
	KUNIT_EXPECT_EQ(test, bk_ind_dispatch(o, &c, &r), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_ind_end(o, 0, 22, &out), -EPROTO);
	KUNIT_EXPECT_EQ(test, out, -1);
	bk_ind_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.raw_calls, 2ULL);
	KUNIT_EXPECT_EQ(test, s.conversions, 0ULL);
	drained(test, o, 4, 0);
}

static void ind_lifetime(struct kunit *test)
{
	struct bk_ind_owner *o = sensor(test, BK_IND_LOW);
	struct bk_ind_stats s;
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, data_run(o, &s, 1, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, data_run(o, test, 0, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, data_run(o, test, 2, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, data_run(o, test, 1, NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, data_run(o, test, 1, &out), -EAGAIN);
	KUNIT_EXPECT_EQ(test, cal_run(o, test, 1, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, bk_ind_close(o, &s), -EACCES);
	KUNIT_EXPECT_EQ(test, cal_run(o, test, 2, &out), 0);
	KUNIT_EXPECT_EQ(test, data_run(o, test, 2, &out), -ESTALE);
	drained(test, o, 2, 1);
	KUNIT_EXPECT_EQ(test, cal_run(o, test, 3, &out), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, out, 18);
	bk_ind_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.raw_calls, 2ULL);
	KUNIT_EXPECT_EQ(test, s.borrows, 2ULL);
	KUNIT_EXPECT_EQ(test, s.frees, 1U);
}

static int guest_only(struct kunit *test)
{
	return bk_tcg_guest() ? 0 : -EPERM;
}

static struct kunit_case ind_cases[] = {
	KUNIT_CASE(ind_config),
	KUNIT_CASE(ind_data),
	KUNIT_CASE(ind_calibration),
	KUNIT_CASE(ind_policies),
	KUNIT_CASE(ind_missing_scale),
	KUNIT_CASE(ind_attributes),
	KUNIT_CASE(ind_provider_errors),
	KUNIT_CASE(ind_wire),
	KUNIT_CASE(ind_lifetime),
	{}
};

static struct kunit_suite ind_suite = {
	.name = "blood-industrial",
	.init = guest_only,
	.test_cases = ind_cases,
};
kunit_test_suite(ind_suite);
MODULE_LICENSE("GPL");
