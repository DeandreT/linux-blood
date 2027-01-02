// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/files.h>
#include <linux/blood/tcg_guest.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>

BK_DEFINE_MISC(record, bk_record_step_v1)
BK_DEFINE_MISC(receipt, bk_receipt_step_v1)

/* Private, serialized file shells. No registration or descriptor table. */
struct get_fixture {
	struct bk_misc *dev;
	struct file first;
	struct file peer;
};

static void get_drop(void *data)
{
	struct get_fixture *f = data;

	bk_file_release(NULL, &f->first);
	bk_file_release(NULL, &f->peer);
	kref_put(&f->dev->refs, bk_misc_free);
}

static int get_init(struct kunit *test)
{
	struct get_fixture *f;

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
	return kunit_add_action_or_reset(test, get_drop, f);
}

#define OPEN_PRIVATE(tag, filep, mode) do {					\
	struct file *opened = (filep);						\
										\
	(void)tag##_register;							\
	f->dev->misc.fops = &tag##_fops;						\
	opened->f_op = &tag##_fops;						\
	opened->f_mode = (mode);						\
	opened->private_data = &f->dev->misc;					\
	KUNIT_ASSERT_EQ(test, tag##_open(NULL, opened), 0);			\
} while (0)

static int set_record(struct file *file, u32 value)
{
	int action = record_authorize(file, BK_FILE_SET);

	if (action < 0)
		return action;
	return bk_file_scalar(file->private_data, action, &value);
}

struct destination {
	struct file *file;
	u32 word;
	size_t room;
	unsigned int calls;
	bool locked;
	bool interleave;
	u32 next;
	int set_status;
};

static size_t ram_out(struct destination *dst, const u32 *snapshot, size_t size)
{
	struct bk_file *state = dst->file->private_data;
	size_t n = min(size, dst->room);

	dst->calls++;
	/* No other task touches this private lock. Avoid recursion on regression. */
	dst->locked = mutex_is_locked(&state->lock);
	if (dst->locked || size != sizeof(dst->word))
		return size;
	if (dst->interleave)
		dst->set_status = set_record(dst->file, dst->next);
	memcpy(&dst->word, snapshot, n);
	return size - n;
}

#define RAM_GET(tag)								\
static int tag##_get(struct file *file, unsigned int cmd, struct destination *dst) \
{										\
	int action = tag##_authorize(file, cmd);					\
										\
	if (action != BK_FILE_GET_VALUE)						\
		return action < 0 ? action : -ENOTTY;				\
	dst->file = file;							\
	return __BK_FILE_GET(file->private_data, dst, ram_out);			\
}

RAM_GET(record)
RAM_GET(receipt)

static void expect_record(struct kunit *test, struct file *file, u32 expected)
{
	struct destination dst = { .room = sizeof(u32) };

	KUNIT_ASSERT_EQ(test, record_get(file, BK_FILE_GET, &dst), 0);
	KUNIT_EXPECT_EQ(test, dst.calls, 1U);
	KUNIT_EXPECT_FALSE(test, dst.locked);
	KUNIT_EXPECT_EQ(test, dst.word, expected);
}

static void get_sequence(struct kunit *test)
{
	struct get_fixture *f = test->priv;
	struct file *file = &f->first;
	struct destination dst = { .room = sizeof(u32) };

	OPEN_PRIVATE(record, file, FMODE_READ | FMODE_WRITE);
	KUNIT_EXPECT_EQ(test, record_ioctl(file, BK_FILE_HELLO, 0), 0);
	KUNIT_ASSERT_EQ(test, record_get(file, BK_FILE_GET, &dst), 0);
	KUNIT_ASSERT_EQ(test, dst.word, 17U);
	KUNIT_ASSERT_EQ(test, set_record(file, dst.word + 1), 0);
	expect_record(test, file, 18);
	KUNIT_EXPECT_EQ(test, record_ioctl(file, _IO('B', 0), 0), -ENOTTY);
}

static void get_interleaved(struct kunit *test)
{
	struct get_fixture *f = test->priv;
	struct file *file = &f->first;
	struct destination dst = {
		.room = sizeof(u32), .interleave = true,
		.next = 0x10203040, .set_status = -EINPROGRESS,
	};

	OPEN_PRIVATE(record, file, FMODE_READ | FMODE_WRITE);
	KUNIT_ASSERT_EQ(test, set_record(file, 0xfedcba98), 0);
	KUNIT_ASSERT_EQ(test, record_get(file, BK_FILE_GET, &dst), 0);
	KUNIT_EXPECT_EQ(test, dst.calls, 1U);
	KUNIT_EXPECT_FALSE(test, dst.locked);
	KUNIT_EXPECT_EQ(test, dst.set_status, 0);
	KUNIT_EXPECT_EQ(test, dst.word, 0xfedcba98U);
	expect_record(test, file, dst.next);

	/* A short copy must not roll back the intervening SET either. */
	dst = (struct destination) {
		.word = 0xcccccccc, .room = 3, .interleave = true,
		.next = 0x89abcdef, .set_status = -EINPROGRESS,
	};
	KUNIT_EXPECT_EQ(test, record_get(file, BK_FILE_GET, &dst), -EFAULT);
	KUNIT_EXPECT_EQ(test, dst.calls, 1U);
	KUNIT_EXPECT_FALSE(test, dst.locked);
	KUNIT_EXPECT_EQ(test, dst.set_status, 0);
	KUNIT_EXPECT_EQ(test, dst.word, 0xcc203040U); /* x86 little endian */
	expect_record(test, file, dst.next);
}

static void get_prefix(struct kunit *test)
{
	struct get_fixture *f = test->priv;
	struct file *file = &f->first;
	u32 value = 0x87654321;
	size_t n;

	OPEN_PRIVATE(record, file, FMODE_READ | FMODE_WRITE);
	KUNIT_ASSERT_EQ(test, set_record(file, value), 0);
	for (n = 0; n <= sizeof(value); n++) {
		struct destination dst = { .word = 0xcccccccc, .room = n };
		u32 expected = dst.word;
		int ret = record_get(file, BK_FILE_GET, &dst);

		KUNIT_EXPECT_EQ(test, ret, n == sizeof(value) ? 0 : -EFAULT);
		KUNIT_EXPECT_EQ(test, dst.calls, 1U);
		KUNIT_EXPECT_FALSE(test, dst.locked);
		memcpy(&expected, &value, n);
		KUNIT_EXPECT_EQ(test, dst.word, expected);
		expect_record(test, file, value);
	}
}

static void get_denied(struct kunit *test)
{
	struct get_fixture *f = test->priv;
	struct destination dst = { .room = sizeof(u32), .word = U32_MAX };

	OPEN_PRIVATE(receipt, &f->first, FMODE_READ);
	KUNIT_EXPECT_EQ(test, receipt_get(&f->first, BK_FILE_GET, &dst), -EACCES);
	KUNIT_EXPECT_EQ(test, dst.calls, 0U);
	KUNIT_EXPECT_EQ(test, dst.word, U32_MAX);
}

static void get_admission(struct kunit *test)
{
	struct get_fixture *f = test->priv;
	struct destination dst = { .room = sizeof(u32), .word = U32_MAX };

	OPEN_PRIVATE(record, &f->first, FMODE_WRITE);
	OPEN_PRIVATE(record, &f->peer, FMODE_READ);
	KUNIT_EXPECT_EQ(test, record_get(&f->first, BK_FILE_GET, &dst), -EBADF);
	KUNIT_EXPECT_EQ(test, record_get(&f->peer, _IOR('B', 0x21, __u16), &dst), -ENOTTY);
	KUNIT_EXPECT_EQ(test, record_get(&f->peer, _IOW('B', 0x21, __u32), &dst), -ENOTTY);
	expect_record(test, &f->peer, 17);
	WRITE_ONCE(f->dev->revoked, true);
	KUNIT_EXPECT_EQ(test, record_get(&f->peer, BK_FILE_GET, &dst), -ENODEV);
	KUNIT_EXPECT_EQ(test, dst.calls, 0U);
	KUNIT_EXPECT_EQ(test, dst.word, U32_MAX);
}

static void get_release(struct kunit *test)
{
	struct get_fixture *f = test->priv;

	OPEN_PRIVATE(record, &f->first, FMODE_READ | FMODE_WRITE);
	OPEN_PRIVATE(record, &f->peer, FMODE_READ | FMODE_WRITE);
	KUNIT_ASSERT_EQ(test, kref_read(&f->dev->refs), 3U);
	KUNIT_ASSERT_EQ(test, set_record(&f->first, U32_MAX), 0);
	expect_record(test, &f->first, U32_MAX);
	expect_record(test, &f->peer, 17);
	KUNIT_ASSERT_EQ(test, bk_file_release(NULL, &f->first), 0);
	KUNIT_EXPECT_PTR_EQ(test, f->first.private_data, NULL);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 2U);
	KUNIT_ASSERT_EQ(test, set_record(&f->peer, 0), 0);
	expect_record(test, &f->peer, 0);
	KUNIT_ASSERT_EQ(test, bk_file_release(NULL, &f->peer), 0);
	KUNIT_EXPECT_PTR_EQ(test, f->peer.private_data, NULL);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 1U);
}

static struct kunit_case get_cases[] = {
	KUNIT_CASE(get_sequence),
	KUNIT_CASE(get_interleaved),
	KUNIT_CASE(get_prefix),
	KUNIT_CASE(get_denied),
	KUNIT_CASE(get_admission),
	KUNIT_CASE(get_release),
	{}
};

static struct kunit_suite get_suite = {
	.name = "blood-file-get",
	.init = get_init,
	.test_cases = get_cases,
};
kunit_test_suite(get_suite);
