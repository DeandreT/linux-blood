// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/collections.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>

#define SPAN(first, len) (((first) << 8) | (len))
#define RUN_ARG(first, len) (SPAN(first, len) << 8)

extern u64 bk_slots_step_v1(u64 event, u64 reply);
extern u64 bk_bitmap_release_v1(u64 event, u64 reply);
BK_DEFINE_COLLECTION_RUNNER(take_slots, bk_slots_step_v1)
BK_DEFINE_RUNNER(return_slots, bk_bitmap_release_v1, bk_collection_dispatch, struct bk_collection)

/* One private caller serializes all access and keeps one live allocation. */
struct slot_user {
	struct bk_collection *ids;
	s32 saved;
};

static int take_run(struct slot_user *user)
{
	s32 span;
	int ret;

	if (user->saved)
		return -EBUSY;
	ret = take_slots(user->ids, 5, BK_COLLECTION_BITMAP_RUN, false, &span);
	if (!ret)
		user->saved = span;
	return ret;
}

static int give_back_eight(struct slot_user *user, s32 *out)
{
	s32 span = user->saved, result;
	int ret;

	if (!out || (span & 255) != 8 || span < 8 || span > SPAN(247, 8))
		return -EINVAL;
	ret = bk_bitmap_release_begin(user->ids, span >> 8, 8);
	if (ret)
		return ret;
	ret = return_slots(user->ids, BK_COLLECTION_ENTRY, BK_COLLECTION_BUS,
			   span >> 8, &result);
	bk_collection_end(user->ids, ret);
	if (!ret) {
		user->saved = 0;
		*out = result;
	}
	return ret;
}

static int release_init(struct kunit *test)
{
	struct slot_user *user;

	if (!bk_tcg_guest())
		return -EPERM;
	user = kunit_kzalloc(test, sizeof(*user), GFP_KERNEL);
	if (!user)
		return -ENOMEM;
	user->ids = bk_collection_create(BK_BITMAP, 255);
	if (IS_ERR(user->ids))
		return PTR_ERR(user->ids);
	test->priv = user;
	return 0;
}

static void release_exit(struct kunit *test)
{
	struct slot_user *user = test->priv;

	if (!user)
		return;
	bk_collection_close(user->ids);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(user->ids), 0U);
	bk_collection_destroy(user->ids);
}

/* Ordinary setup and reads never receive a range grant. */
static int ordinary(struct slot_user *user, u32 rights, u16 cmd, u32 arg)
{
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request req = {
		.op = BK_BITMAP, .role = BK_COLLECTION_ROLE, .resume = 1, .saved = cmd, .arg = arg,
	};
	int ret, result;

	ret = bk_collection_begin(user->ids, 0, rights, false);
	if (ret)
		return ret;
	result = bk_collection_dispatch(user->ids, &call, &req);
	ret = result;
	if (result >= 0) {
		bk_resume(&call, &req, result);
		req = (struct bk_request) { .op = BK_OP_FINISH };
		ret = bk_collection_dispatch(user->ids, &call, &req);
	}
	bk_collection_end(user->ids, ret);
	return ret ?: result;
}

static int bit_op(struct slot_user *user, u16 cmd, u8 key)
{
	return ordinary(user, BIT(cmd), cmd, key << 16);
}

static void check_span(struct kunit *test, int first, int hole, int count)
{
	struct slot_user *user = test->priv;
	int i;

	for (i = first; i < first + 8; i++)
		KUNIT_EXPECT_EQ(test, bit_op(user, BK_LOOKUP, i), (int)(i != hole));
	KUNIT_EXPECT_EQ(test, bit_op(user, BK_COUNT, 0), count);
	KUNIT_EXPECT_EQ(test, bk_collection_allocated(user->ids), 1U);
}

static void round_trip(struct kunit *test, int first)
{
	struct slot_user *user = test->priv;
	int suffix = first + 8 < 255;
	s32 out = -1;
	int i;

	if (first)
		KUNIT_ASSERT_EQ(test, ordinary(user, BK_COLLECTION_BITMAP_RUN,
					      BK_BITMAP_TRY_ACQUIRE_RUN, RUN_ARG(0, first)), 0);
	if (suffix)
		KUNIT_ASSERT_EQ(test, bit_op(user, BK_INSERT, first + 8), first + 8);
	KUNIT_ASSERT_EQ(test, take_run(user), 0);
	KUNIT_ASSERT_EQ(test, user->saved, SPAN(first, 8));
	check_span(test, first, -1, first + 8 + suffix);
	KUNIT_ASSERT_EQ(test, give_back_eight(user, &out), 0);
	KUNIT_EXPECT_EQ(test, out, SPAN(first, 8));
	KUNIT_EXPECT_EQ(test, user->saved, 0);
	KUNIT_EXPECT_EQ(test, give_back_eight(user, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, bit_op(user, BK_COUNT, 0), first + suffix);
	for (i = 0; i < 255; i++)
		KUNIT_EXPECT_EQ(test, bit_op(user, BK_LOOKUP, i),
				(int)(i < first || i == first + 8));
	KUNIT_EXPECT_EQ(test, bit_op(user, BK_NEXT, 0), -ESTALE);
	KUNIT_ASSERT_EQ(test, take_run(user), 0);
	KUNIT_EXPECT_EQ(test, user->saved, SPAN(first, 8));
	check_span(test, first, -1, first + 8 + suffix);
}

static void release_neighbors(struct kunit *test)
{
	round_trip(test, 8);
}

static void release_word(struct kunit *test)
{
	round_trip(test, 60);
}

static void release_tail(struct kunit *test)
{
	round_trip(test, 247);
}

static void release_hole(struct kunit *test)
{
	struct slot_user *user = test->priv;
	s32 out = -17;

	KUNIT_ASSERT_EQ(test, take_run(user), 0);
	/* Deliberately damage the saved allocation without reusing that bit. */
	KUNIT_ASSERT_EQ(test, bit_op(user, BK_ERASE, 4), 4);
	KUNIT_EXPECT_EQ(test, give_back_eight(user, &out), -ENOENT);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, user->saved, 8);
	check_span(test, 0, 4, 7);
}

enum release_fault { BAD_RESULT, BAD_REPLY, BAD_SAVED, BAD_PC, BAD_CHANNEL, REPEAT, DECLINE };

/* Exercise rejected edges on a real clone. No assertions under the lock. */
static int reject(struct slot_user *user, u16 cmd, u32 arg, enum release_fault fault)
{
	struct bk_call call = {
		.entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS,
		.channel = user->saved >> 8,
	};
	struct bk_request req = {
		.op = BK_BITMAP, .role = BK_COLLECTION_ROLE, .resume = 1, .saved = cmd, .arg = arg,
	};
	int ret;

	ret = bk_bitmap_release_begin(user->ids, call.channel, user->saved & 255);
	if (ret)
		return ret;
	ret = bk_collection_dispatch(user->ids, &call, &req);
	if (ret < 0)
		goto end;
	if (ret != user->saved) {
		ret = -EIO;
		goto end;
	}
	bk_resume(&call, &req, ret);
	req = (struct bk_request) { .op = BK_OP_FINISH, .arg = ret };
	switch (fault) {
	case BAD_RESULT:
		req.arg ^= 1;
		break;
	case BAD_REPLY:
		call.reply ^= 1;
		req.arg ^= 1;
		break;
	case BAD_SAVED:
		call.saved = BK_BITMAP_TRY_ACQUIRE_RUN;
		break;
	case BAD_PC:
		call.pc++;
		break;
	case BAD_CHANNEL:
		call.channel++;
		break;
	case REPEAT:
		req = (struct bk_request) {
			.op = BK_BITMAP, .role = BK_COLLECTION_ROLE, .resume = 2,
			.saved = cmd, .arg = arg,
		};
		break;
	case DECLINE:
		ret = -ECANCELED;
		goto end;
	}
	ret = bk_collection_dispatch(user->ids, &call, &req);
end:
	bk_collection_end(user->ids, ret);
	return ret;
}

static void release_rollback(struct kunit *test)
{
	struct slot_user *user = test->priv;
	s32 out = -17;
	int i;

	KUNIT_ASSERT_EQ(test, take_run(user), 0);
	for (i = BAD_RESULT; i <= DECLINE; i++) {
		KUNIT_EXPECT_EQ(test, reject(user, BK_BITMAP_RELEASE_RUN, RUN_ARG(0, 8), i),
				i == DECLINE ? -ECANCELED : -EPROTO);
		check_span(test, 0, -1, 8);
	}
	bk_collection_fail_after(user->ids, 0);
	KUNIT_EXPECT_EQ(test, give_back_eight(user, &out), -ENOMEM);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, user->saved, 8);
	check_span(test, 0, -1, 8);
	KUNIT_ASSERT_EQ(test, give_back_eight(user, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 8);
	KUNIT_EXPECT_EQ(test, bit_op(user, BK_COUNT, 0), 0);
}

static void release_grants(struct kunit *test)
{
	struct slot_user *user = test->priv;
	const u32 right = BK_COLLECTION_BITMAP_RELEASE;
	const u16 cmd = BK_BITMAP_RELEASE_RUN;
	const u32 arg = RUN_ARG(0, 8);
	struct bk_collection *other;
	int ret;

	KUNIT_ASSERT_EQ(test, take_run(user), 0);
	KUNIT_ASSERT_EQ(test, bit_op(user, BK_INSERT, 8), 8);
	KUNIT_EXPECT_EQ(test, ordinary(user, right, cmd, arg), -EINVAL);
	KUNIT_EXPECT_EQ(test, ordinary(user, right | BIT(BK_ERASE), cmd, arg), -EINVAL);
	KUNIT_EXPECT_EQ(test, ordinary(user, BK_COLLECTION_ALL, cmd, arg), -EACCES);
	KUNIT_EXPECT_EQ(test, ordinary(user, BK_COLLECTION_READ, cmd, arg), -EACCES);
	KUNIT_EXPECT_EQ(test, ordinary(user, BK_COLLECTION_BITMAP_RUN, cmd, arg), -EACCES);
	KUNIT_EXPECT_EQ(test, reject(user, BK_ERASE, 0, DECLINE), -EACCES);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, RUN_ARG(1, 8), DECLINE), -EACCES);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, RUN_ARG(0, 7), DECLINE), -EACCES);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, RUN_ARG(0, 9), DECLINE), -EACCES);
	other = bk_collection_create(BK_LIST, 2);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other);
	ret = bk_bitmap_release_begin(other, 0, 1);
	if (!ret)
		bk_collection_end(other, -ECANCELED);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	bk_collection_destroy(other);
	check_span(test, 0, -1, 9);
	KUNIT_EXPECT_EQ(test, bit_op(user, BK_LOOKUP, 8), 1);
}

static int try_span(struct slot_user *user, u8 first, u8 length)
{
	int ret = bk_bitmap_release_begin(user->ids, first, length);

	if (!ret)
		bk_collection_end(user->ids, -ECANCELED);
	return ret;
}

static void release_bad_args(struct kunit *test)
{
	struct slot_user *user = test->priv;
	const u16 cmd = BK_BITMAP_RELEASE_RUN;

	KUNIT_ASSERT_EQ(test, take_run(user), 0);
	KUNIT_EXPECT_EQ(test, try_span(user, 0, 0), -ERANGE);
	KUNIT_EXPECT_EQ(test, try_span(user, 248, 8), -ERANGE);
	KUNIT_EXPECT_EQ(test, try_span(user, 255, 255), -ERANGE);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, 0, DECLINE), -ERANGE);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, RUN_ARG(248, 8), DECLINE), -ERANGE);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, RUN_ARG(255, 255), DECLINE), -ERANGE);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, RUN_ARG(0, 8) | 1, DECLINE), -EPROTO);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, 0x1000800, DECLINE), -EPROTO);
	KUNIT_ASSERT_EQ(test, bit_op(user, BK_RESIZE, 8), 0);
	KUNIT_EXPECT_EQ(test, try_span(user, 1, 8), -ERANGE);
	KUNIT_EXPECT_EQ(test, reject(user, cmd, RUN_ARG(1, 8), DECLINE), -ERANGE);
	check_span(test, 0, -1, 8);
}

static void release_fallback(struct kunit *test)
{
	struct slot_user *user = test->priv;
	s32 out = -17;

	KUNIT_ASSERT_EQ(test, ordinary(user, BK_COLLECTION_BITMAP_RUN,
				      BK_BITMAP_TRY_ACQUIRE_RUN, RUN_ARG(1, 254)), 1);
	KUNIT_ASSERT_EQ(test, take_run(user), 0);
	KUNIT_ASSERT_EQ(test, user->saved, 1);
	KUNIT_EXPECT_EQ(test, give_back_eight(user, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, reject(user, BK_BITMAP_RELEASE_RUN, RUN_ARG(0, 8), DECLINE),
			-EACCES);
	check_span(test, 0, -1, 255);
	KUNIT_ASSERT_EQ(test, bit_op(user, BK_ERASE, 0), 0);
	user->saved = 0;
	KUNIT_EXPECT_EQ(test, bit_op(user, BK_COUNT, 0), 254);
}

static struct kunit_case release_cases[] = {
	KUNIT_CASE(release_neighbors),
	KUNIT_CASE(release_word),
	KUNIT_CASE(release_tail),
	KUNIT_CASE(release_hole),
	KUNIT_CASE(release_rollback),
	KUNIT_CASE(release_grants),
	KUNIT_CASE(release_bad_args),
	KUNIT_CASE(release_fallback),
	{}
};

static struct kunit_suite release_suite = {
	.name = "blood-bitmap-release",
	.init = release_init,
	.exit = release_exit,
	.test_cases = release_cases,
};
kunit_test_suite(release_suite);

MODULE_LICENSE("GPL");
