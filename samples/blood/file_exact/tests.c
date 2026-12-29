// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/files.h>
#include <linux/blood/tcg_guest.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>

BK_DEFINE_MISC_EXACT(token, bk_opaque_step_v1)
BK_DEFINE_MISC(prefix, bk_opaque_step_v1)
BK_DEFINE_MISC_CHECKED(checked_prefix, bk_opaque_step_v1, bk_set_bounded)

struct token_fixture {
	struct bk_misc *dev;
	struct file first;
	struct file peer;
};

static void token_drop(void *data)
{
	struct token_fixture *f = data;

	bk_file_release(NULL, &f->first);
	bk_file_release(NULL, &f->peer);
	kref_put(&f->dev->refs, bk_misc_free);
}

static int token_init(struct kunit *test)
{
	struct token_fixture *f;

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
	return kunit_add_action_or_reset(test, token_drop, f);
}

/* Private shells only. Generated open clears private_data before failure. */
#define OPEN_PAIR(tag) do {							\
	struct file *files[] = { &f->first, &f->peer };				\
	unsigned int i;								\
										\
	(void)tag##_register;							\
	f->dev->misc.fops = &tag##_fops;						\
	for (i = 0; i < ARRAY_SIZE(files); i++) {				\
		files[i]->f_mode = FMODE_READ | FMODE_WRITE;			\
		files[i]->f_op = &tag##_fops;					\
		files[i]->private_data = &f->dev->misc;				\
		KUNIT_ASSERT_EQ(test, tag##_open(NULL, files[i]), 0);		\
	}									\
	KUNIT_ASSERT_EQ(test, kref_read(&f->dev->refs), 3U);			\
} while (0)

static ssize_t store_token(struct file *file, const char *bytes)
{
	struct kvec vec = { (void *)bytes, 6 };
	struct iov_iter it;
	struct kiocb io;

	init_sync_kiocb(&io, file);
	iov_iter_kvec(&it, ITER_SOURCE, &vec, 1, 6);
	return token_write(&io, &it);
}

/* No other submitters. Check the native record independently of ki_pos. */
static void expect_token(struct kunit *test, struct file *file, const char *bytes, size_t n)
{
	struct bk_file *s = file->private_data;

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_EXPECT_EQ(test, s->length, n);
	KUNIT_EXPECT_MEMEQ(test, s->bytes, bytes, n);
}

static void expect_cursor(struct kunit *test, const struct iov_iter *it,
			  const struct iov_iter *before)
{
	KUNIT_EXPECT_PTR_EQ(test, it->kvec, before->kvec);
	KUNIT_EXPECT_EQ(test, it->nr_segs, before->nr_segs);
	KUNIT_EXPECT_EQ(test, it->iov_offset, before->iov_offset);
	KUNIT_EXPECT_EQ(test, iov_iter_count(it), iov_iter_count(before));
}

static void exact_segmented(struct kunit *test)
{
	struct token_fixture *f = test->priv;
	char data[] = "xA\0CDEF";
	char output[7] = {};
	struct kvec parts[] = { { data, 3 }, { data + 3, 4 } };
	struct kvec dest = { output, sizeof(output) };
	struct iov_iter it;
	struct kiocb io;

	OPEN_PAIR(token);
	KUNIT_ASSERT_EQ(test, store_token(&f->peer, "peer!!"), 6);
	init_sync_kiocb(&io, &f->first);
	io.ki_pos = 11;
	iov_iter_kvec(&it, ITER_SOURCE, parts, 2, 7);
	iov_iter_advance(&it, 1);
	KUNIT_ASSERT_EQ(test, token_write(&io, &it), 6);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 0U);
	KUNIT_EXPECT_EQ(test, it.nr_segs, 0UL);
	KUNIT_EXPECT_EQ(test, it.iov_offset, 0U);
	KUNIT_EXPECT_PTR_EQ(test, it.kvec, parts + 2);
	expect_token(test, &f->first, data + 1, 6);
	expect_token(test, &f->peer, "peer!!", 6);
	iov_iter_kvec(&it, ITER_DEST, &dest, 1, sizeof(output));
	KUNIT_EXPECT_EQ(test, token_read(&io, &it), 4);
	KUNIT_EXPECT_EQ(test, token_read(&io, &it), 2);
	KUNIT_EXPECT_EQ(test, token_read(&io, &it), 0);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 6);
	KUNIT_EXPECT_MEMEQ(test, output, data + 1, 6);
}

static void exact_shortage(struct kunit *test)
{
	struct token_fixture *f = test->priv;
	char data[] = "xABCDEF";
	struct kvec parts[] = { { data, 3 }, { data + 3, 4 } };
	struct iov_iter it, saved, control;
	char probe[6] = {};
	struct kiocb io;
	u16 size;

	OPEN_PAIR(token);
	KUNIT_ASSERT_EQ(test, store_token(&f->first, "oldold"), 6);
	KUNIT_ASSERT_EQ(test, store_token(&f->first, "latest"), 6);
	KUNIT_ASSERT_EQ(test, store_token(&f->peer, "other!"), 6);
	init_sync_kiocb(&io, &f->first);
	io.ki_pos = 4;
	iov_iter_kvec(&it, ITER_SOURCE, parts, 2, 7);
	iov_iter_advance(&it, 1);
	saved = it;

	/* Independent RAM control: truncating this cursor delivers AB then C.
	 * This is a simulated accessible extent, not a userspace fault.
	 */
	control = it;
	iov_iter_truncate(&control, 3);
	KUNIT_ASSERT_EQ(test, copy_from_iter(probe, sizeof(probe), &control), 3U);
	KUNIT_EXPECT_MEMEQ(test, probe, "ABC", 3);
	KUNIT_EXPECT_PTR_EQ(test, control.kvec, parts + 1);
	KUNIT_EXPECT_EQ(test, control.iov_offset, 1U);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&control), 0U);

	KUNIT_ASSERT_EQ(test, bk_file_admit(&f->first, FMODE_WRITE), 0);
	KUNIT_ASSERT_EQ(test, token_grant(BK_FILE_WRITE, &size), 0);
	KUNIT_ASSERT_EQ(test, size, 6);
	KUNIT_EXPECT_EQ(test, bk_file_write_exact(&io, &it, size, 3), -EFAULT);
	expect_cursor(test, &it, &saved);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 4);
	expect_token(test, &f->first, "latest", 6);
	KUNIT_EXPECT_EQ(test, bk_file_write_exact(&io, &it, size, 0), -EFAULT);
	expect_cursor(test, &it, &saved);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 4);
	expect_token(test, &f->first, "latest", 6);
	KUNIT_ASSERT_EQ(test, token_write(&io, &it), 6);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 0U);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 0);
	expect_token(test, &f->first, "ABCDEF", 6);
	expect_token(test, &f->peer, "other!", 6);
}

static void exact_lengths(struct kunit *test)
{
	struct token_fixture *f = test->priv;
	char bytes[] = "1234567";
	struct kvec vec = { bytes, 7 };
	static const size_t counts[] = { 0, 5, 7 };
	struct iov_iter it, saved;
	struct kiocb io;
	unsigned int i;

	OPEN_PAIR(token);
	KUNIT_ASSERT_EQ(test, store_token(&f->first, "retain"), 6);
	init_sync_kiocb(&io, &f->first);
	io.ki_pos = 2;
	for (i = 0; i < ARRAY_SIZE(counts); i++) {
		iov_iter_kvec(&it, ITER_SOURCE, &vec, 1, counts[i]);
		saved = it;
		KUNIT_EXPECT_EQ(test, token_write(&io, &it), counts[i] ? -EMSGSIZE : 0);
		expect_cursor(test, &it, &saved);
		KUNIT_EXPECT_EQ(test, io.ki_pos, 2);
		expect_token(test, &f->first, "retain", 6);
	}
}

static void exact_refusals(struct kunit *test)
{
	struct token_fixture *f = test->priv;
	char bytes[] = "123456";
	struct kvec vec = { bytes, 6 };
	struct iov_iter it, saved;
	struct kiocb io;

	OPEN_PAIR(token);
	KUNIT_ASSERT_EQ(test, store_token(&f->first, "retain"), 6);
	init_sync_kiocb(&io, &f->first);
	io.ki_pos = 3;
	iov_iter_kvec(&it, ITER_DEST, &vec, 1, 6);
	saved = it;
	KUNIT_EXPECT_EQ(test, token_write(&io, &it), -EINVAL);
	expect_cursor(test, &it, &saved);
	iov_iter_kvec(&it, ITER_SOURCE, &vec, 1, 6);
	saved = it;
	io.ki_pos = -1;
	KUNIT_EXPECT_EQ(test, token_write(&io, &it), -EINVAL);
	KUNIT_EXPECT_EQ(test, io.ki_pos, -1);
	io.ki_pos = 3;
	io.ki_flags |= IOCB_NOWAIT;
	KUNIT_EXPECT_EQ(test, token_write(&io, &it), -EAGAIN);
	io.ki_flags &= ~IOCB_NOWAIT;
	f->first.f_mode &= ~FMODE_WRITE;
	KUNIT_EXPECT_EQ(test, token_write(&io, &it), -EBADF);
	f->first.f_mode |= FMODE_WRITE;
	WRITE_ONCE(f->dev->revoked, true);
	KUNIT_EXPECT_EQ(test, token_write(&io, &it), -ENODEV);
	expect_cursor(test, &it, &saved);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 3);
	expect_token(test, &f->first, "retain", 6);
}

static void exact_grants(struct kunit *test)
{
	struct bk_file_grant g = { .action = BK_FILE_WRITE };
	struct bk_call c = { .entry = BK_FILE_ENTRY, .bus = BK_FILE_BUS, .channel = BK_FILE_WRITE };
	struct bk_request r;
	u16 arg = 77;

	KUNIT_EXPECT_EQ(test, token_grant(BK_FILE_SET_VALUE, &arg), -EACCES);
	KUNIT_EXPECT_EQ(test, arg, 77);
	KUNIT_ASSERT_EQ(test, bk_decode(bk_opaque_step_v1(bk_event(&c), 0), &r), 0);
	KUNIT_ASSERT_TRUE(test, bk_match(&r, 0xf3, BK_ROLE_FILE, 1, 6));
	r.arg = 0;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), -ERANGE);
	r.arg = 129;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), -ERANGE);
	r.arg = 1;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), 0);
	r.arg = 128;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), 0);
	r.role++;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), -EPROTO);
	r.role = BK_ROLE_FILE;
	r.arg = 6;
	bk_resume(&c, &r, 0);
	KUNIT_ASSERT_EQ(test, bk_decode(bk_opaque_step_v1(bk_event(&c), c.reply), &r), 0);
	KUNIT_ASSERT_TRUE(test, bk_match(&r, BK_OP_FINISH, 0, 0, 0));
	r.arg = 1;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), -EPROTO);
}

static void exact_release(struct kunit *test)
{
	struct token_fixture *f = test->priv;

	OPEN_PAIR(token);
	KUNIT_ASSERT_EQ(test, store_token(&f->first, "before"), 6);
	bk_file_release(NULL, &f->first);
	bk_file_release(NULL, &f->first);
	KUNIT_EXPECT_NULL(test, f->first.private_data);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 2U);
	KUNIT_EXPECT_EQ(test, store_token(&f->first, "closed"), -ENODEV);
	KUNIT_ASSERT_EQ(test, store_token(&f->peer, "active"), 6);
	expect_token(test, &f->peer, "active", 6);
	bk_file_release(NULL, &f->peer);
	KUNIT_EXPECT_NULL(test, f->peer.private_data);
	KUNIT_EXPECT_EQ(test, kref_read(&f->dev->refs), 1U);
}

#define CHECK_PREFIX(tag) do {							\
	char data[] = "abcdefg";						\
	struct kvec vec = { data, 7 };						\
	struct iov_iter it;							\
	struct kiocb io;							\
										\
	OPEN_PAIR(tag);								\
	init_sync_kiocb(&io, &f->first);						\
	io.ki_pos = 3;								\
	iov_iter_kvec(&it, ITER_SOURCE, &vec, 1, 7);				\
	KUNIT_ASSERT_EQ(test, tag##_write(&io, &it), 6);				\
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 1U);				\
	KUNIT_EXPECT_EQ(test, io.ki_pos, 0);					\
	expect_token(test, &f->first, "abcdef", 6);				\
	KUNIT_ASSERT_EQ(test, tag##_write(&io, &it), 1);				\
	expect_token(test, &f->first, "g", 1);					\
} while (0)

static void exact_legacy_prefix(struct kunit *test)
{
	struct token_fixture *f = test->priv;

	CHECK_PREFIX(prefix);
}

static void exact_checked_prefix(struct kunit *test)
{
	struct token_fixture *f = test->priv;

	CHECK_PREFIX(checked_prefix);
}

static struct kunit_case token_cases[] = {
	KUNIT_CASE(exact_segmented),
	KUNIT_CASE(exact_shortage),
	KUNIT_CASE(exact_lengths),
	KUNIT_CASE(exact_refusals),
	KUNIT_CASE(exact_grants),
	KUNIT_CASE(exact_release),
	KUNIT_CASE(exact_legacy_prefix),
	KUNIT_CASE(exact_checked_prefix),
	{}
};

static struct kunit_suite token_suite = {
	.name = "blood-file-exact",
	.init = token_init,
	.test_cases = token_cases,
};
kunit_test_suite(token_suite);
MODULE_LICENSE("GPL");
