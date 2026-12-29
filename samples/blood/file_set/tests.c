// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/files.h>
#include <linux/blood/tcg_guest.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>

BK_DEFINE_MISC_CHECKED(level, bk_record_step_v1, bk_set_bounded)
BK_DEFINE_MISC_CHECKED(pairs, bk_record_step_v1, bk_set_even)
BK_DEFINE_MISC_CHECKED(denied, bk_window_step_v1, bk_set_even)

/* Two private file shells. No VFS installation or registration reference. */
struct set_fixture {
	struct bk_misc *dev;
	struct file first;
	struct file peer;
};

static void set_drop(void *data)
{
	struct set_fixture *f = data;

	bk_file_release(NULL, &f->first);
	bk_file_release(NULL, &f->peer);
	kref_put(&f->dev->refs, bk_misc_free);
}

static int set_init(struct kunit *test)
{
	struct set_fixture *f;

	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->dev = kzalloc(sizeof(*f->dev), GFP_KERNEL);
	if (!f->dev)
		return -ENOMEM;
	kref_init(&f->dev->refs);
	test->priv = f;
	return kunit_add_action_or_reset(test, set_drop, f);
}

/* Each generated open clears private_data before any failure. */
#define OPEN_BOTH(tag) do {							\
	struct file *files[] = { &f->first, &f->peer };				\
	unsigned int i;								\
										\
	(void)tag##_register;							\
	f->dev->misc.fops = &tag##_fops;						\
	for (i = 0; i < ARRAY_SIZE(files); i++) {				\
		files[i]->f_op = &tag##_fops;					\
		files[i]->f_mode = FMODE_READ | FMODE_WRITE;			\
		files[i]->private_data = &f->dev->misc;				\
		KUNIT_ASSERT_EQ(test, tag##_open(NULL, files[i]), 0);		\
	}									\
	KUNIT_ASSERT_EQ(test, kref_read(&f->dev->refs), 3U);			\
} while (0)

struct attempt {
	u32 input;
	size_t missing;
	unsigned int copies, validations, commits;
	u32 seen;
};

static size_t ram_copy(u32 *out, struct attempt *a, size_t size)
{
	a->copies++;
	memcpy(out, &a->input, size - a->missing);
	return a->missing;
}

/* Use the generated admission and the same checked SET expression. Count
 * only in this translation unit. No __user cast, indirect call or test
 * parameter in the production binding.
 */
#define COUNT_COMMIT(state, action, value) \
	(a->commits++, bk_file_scalar(state, action, value))
#define COUNT_LEVEL(value, reserved) \
	(a->validations++, a->seen = (value), bk_set_bounded(value, reserved))
#define COUNT_PAIRS(value, reserved) \
	(a->validations++, a->seen = (value), bk_set_even(value, reserved))

#define RAM_SET(tag, name, copy_fn, check_fn)					\
static int name(struct file *file, unsigned int cmd, struct attempt *a)		\
{										\
	int action = tag##_authorize(file, cmd);					\
										\
	if (action != BK_FILE_SET_VALUE)						\
		return action < 0 ? action : -ENOTTY;				\
	return __BK_FILE_CHECKED_SET(file->private_data, a, copy_fn,		\
				     check_fn, COUNT_COMMIT);			\
}

RAM_SET(level, try_level, ram_copy, COUNT_LEVEL)
RAM_SET(pairs, try_pairs, ram_copy, COUNT_PAIRS)
RAM_SET(denied, try_denied, ram_copy, COUNT_PAIRS)

/* Invalid verdicts exercise the decoder, independent of either policy. */
#define BAD_VERDICT(value, reserved) (a->validations++, a->input)
RAM_SET(level, try_bad, ram_copy, BAD_VERDICT)

/* A second admitted SET completes while the first copy is pending. */
static size_t interleave(struct file *file, u32 *out, struct attempt *a, size_t size)
{
	struct attempt later = { .input = 321 };

	if (try_level(file, BK_FILE_SET, &later) || later.commits != 1)
		return size;
	return ram_copy(out, a, size);
}

#define COPY_DURING_SET(out, src, size) interleave(file, out, src, size)
RAM_SET(level, try_overlap, COPY_DURING_SET, COUNT_LEVEL)

static void expect_values(struct kunit *test, u32 first, u32 peer)
{
	struct set_fixture *f = test->priv;
	u32 value;

	KUNIT_ASSERT_EQ(test, bk_file_scalar(f->first.private_data, BK_FILE_GET_VALUE, &value), 0);
	KUNIT_EXPECT_EQ(test, value, first);
	KUNIT_ASSERT_EQ(test, bk_file_scalar(f->peer.private_data, BK_FILE_GET_VALUE, &value), 0);
	KUNIT_EXPECT_EQ(test, value, peer);
}

#define DECIDE(fn, word, status, expected) do {					\
	struct attempt a = { .input = (word) };					\
										\
	KUNIT_EXPECT_EQ(test, fn(&f->first, BK_FILE_SET, &a), status);		\
	KUNIT_EXPECT_EQ(test, a.copies, 1U);					\
	KUNIT_EXPECT_EQ(test, a.validations, 1U);					\
	KUNIT_EXPECT_EQ(test, a.seen, (u32)(word));				\
	KUNIT_EXPECT_EQ(test, a.commits, (unsigned int)((status) == 0));		\
	expect_values(test, expected, 17);					\
} while (0)

static void set_levels(struct kunit *test)
{
	struct set_fixture *f = test->priv;

	OPEN_BOTH(level);
	DECIDE(try_level, 0, 0, 0);
	DECIDE(try_level, 4095, 0, 4095);
	DECIDE(try_level, 4096, -ERANGE, 4095);
	DECIDE(try_level, 0x01000001U, -ERANGE, 4095);
	DECIDE(try_level, U32_MAX, -ERANGE, 4095);
	DECIDE(try_overlap, 4096, -ERANGE, 321);
	KUNIT_EXPECT_EQ(test, bk_set_bounded(1, 1), 0U);
}

static void set_pairs(struct kunit *test)
{
	struct set_fixture *f = test->priv;

	OPEN_BOTH(pairs);
	DECIDE(try_pairs, 0, -ERANGE, 17);
	DECIDE(try_pairs, 2, 0, 2);
	DECIDE(try_pairs, 3, -ERANGE, 2);
	DECIDE(try_pairs, 0x01000000U, 0, 0x01000000U);
	DECIDE(try_pairs, 0x80000000U, 0, 0x80000000U);
	DECIDE(try_pairs, 0xfffffffeU, 0, 0xfffffffeU);
	DECIDE(try_pairs, U32_MAX, -ERANGE, 0xfffffffeU);
	KUNIT_EXPECT_EQ(test, bk_set_even(2, 1), 0U);
}

static void set_faults(struct kunit *test)
{
	struct set_fixture *f = test->priv;
	static const u32 invalid[] = { 2, 0x80000001U, U32_MAX };
	unsigned int i;

	OPEN_BOTH(level);
	DECIDE(try_level, 39, 0, 39);
	for (i = 1; i <= sizeof(u32); i++) {
		struct attempt a = { .input = 1, .missing = i };

		KUNIT_EXPECT_EQ(test, try_level(&f->first, BK_FILE_SET, &a), -EFAULT);
		KUNIT_EXPECT_EQ(test, a.copies, 1U);
		KUNIT_EXPECT_EQ(test, a.validations, 0U);
		KUNIT_EXPECT_EQ(test, a.commits, 0U);
		expect_values(test, 39, 17);
	}
	for (i = 0; i < ARRAY_SIZE(invalid); i++) {
		struct attempt a = { .input = invalid[i] };

		KUNIT_EXPECT_EQ(test, try_bad(&f->first, BK_FILE_SET, &a), -EPROTO);
		KUNIT_EXPECT_EQ(test, a.copies, 1U);
		KUNIT_EXPECT_EQ(test, a.validations, 1U);
		KUNIT_EXPECT_EQ(test, a.commits, 0U);
		expect_values(test, 39, 17);
	}
}

static void set_admission(struct kunit *test)
{
	struct set_fixture *f = test->priv;
	struct attempt a = { .input = 2 };

	OPEN_BOTH(level);
	f->first.f_mode = FMODE_READ;
	KUNIT_EXPECT_EQ(test, try_level(&f->first, _IOW('B', 0x22, __u64), &a), -ENOTTY);
	KUNIT_EXPECT_EQ(test, try_level(&f->first, _IOR('B', 0x22, __u32), &a), -ENOTTY);
	KUNIT_EXPECT_EQ(test, try_level(&f->first, BK_FILE_SET, &a), -EBADF);
	KUNIT_EXPECT_EQ(test, level_authorize(&f->first, BK_FILE_GET), BK_FILE_GET_VALUE);
	f->first.f_mode = FMODE_WRITE;
	KUNIT_EXPECT_EQ(test, level_authorize(&f->first, BK_FILE_GET), -EBADF);
	WRITE_ONCE(f->dev->revoked, true);
	KUNIT_EXPECT_EQ(test, try_level(&f->first, BK_FILE_SET, &a), -ENODEV);
	KUNIT_EXPECT_EQ(test, a.copies + a.validations + a.commits, 0U);
	expect_values(test, 17, 17);
}

static void set_window_denied(struct kunit *test)
{
	struct set_fixture *f = test->priv;
	struct attempt a = { .input = 2 };

	OPEN_BOTH(denied);
	KUNIT_EXPECT_EQ(test, try_denied(&f->first, BK_FILE_SET, &a), -EACCES);
	KUNIT_EXPECT_EQ(test, a.copies + a.validations + a.commits, 0U);
	expect_values(test, 42, 42);
}

static void set_release(struct kunit *test)
{
	struct set_fixture *f = test->priv;
	struct attempt a = { .input = 8 };

	OPEN_BOTH(level);
	DECIDE(try_level, 7, 0, 7);
	bk_file_release(NULL, &f->first);
	bk_file_release(NULL, &f->first);
	KUNIT_EXPECT_NULL(test, f->first.private_data);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 2U);
	KUNIT_EXPECT_EQ(test, try_level(&f->first, BK_FILE_SET, &a), -ENODEV);
	KUNIT_EXPECT_EQ(test, a.copies, 0U);
	KUNIT_EXPECT_EQ(test, try_level(&f->peer, BK_FILE_SET, &a), 0);
	KUNIT_EXPECT_EQ(test, a.commits, 1U);
	bk_file_release(NULL, &f->peer);
	KUNIT_EXPECT_NULL(test, f->peer.private_data);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 1U);
}

static struct kunit_case set_cases[] = {
	KUNIT_CASE(set_levels),
	KUNIT_CASE(set_pairs),
	KUNIT_CASE(set_faults),
	KUNIT_CASE(set_admission),
	KUNIT_CASE(set_window_denied),
	KUNIT_CASE(set_release),
	{}
};

static struct kunit_suite set_suite = {
	.name = "blood-file-set",
	.init = set_init,
	.test_cases = set_cases,
};
kunit_test_suite(set_suite);
MODULE_LICENSE("GPL");
