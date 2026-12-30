// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/blood/files.h>
#include <linux/blood/tcg_guest.h>

enum edit_control { NORMAL_EDIT, SMALL_WRITE, DENY_WRITE_END, DENY_EDIT_END };

struct edit_fixture {
	struct bk_misc *dev;
	struct file first, peer;
	enum edit_control control;
	unsigned int calls;
	u64 events[4], replies[4], words[4];
};

extern u64 bk_file_offset_v1(u64 event, u64 reply);

/* Observe the actual leaf. Synthetic controls only reduce its write limit
 * or refuse a successful Finish. No control is supplied by the caller.
 */
static u64 edit_step(u64 event, u64 reply)
{
	struct kunit *test = kunit_get_current_test();
	struct edit_fixture *f = test ? test->priv : NULL;
	u64 word = bk_file_offset_v1(event, reply);
	unsigned int i;

	if (!f)
		return word;
	i = f->calls++;
	if (i < ARRAY_SIZE(f->events)) {
		f->events[i] = event;
		f->replies[i] = reply;
		f->words[i] = word;
	}
	if (f->control == SMALL_WRITE && word == 0xf311010000000008ULL)
		return 0xf311010000000002ULL;
	if (word == 1ULL << 56 &&
	    ((f->control == DENY_WRITE_END && reply == 0xf311000000000000ULL) ||
	     (f->control == DENY_EDIT_END && reply == 0xf811000000000000ULL)))
		return (2ULL << 56) | EACCES;
	return word;
}

BK_DEFINE_MISC(edit, edit_step)
BK_DEFINE_FILE_OFFSET(edit)

static void edit_cleanup(void *data)
{
	struct edit_fixture *f = data;

	if (f->first.private_data)
		edit_fops.release(NULL, &f->first);
	if (f->peer.private_data)
		edit_fops.release(NULL, &f->peer);
	kref_put(&f->dev->refs, bk_misc_free);
}

static int edit_open_private(struct edit_fixture *f, struct file *file)
{
	file->f_op = &edit_fops;
	file->f_mode = FMODE_READ | FMODE_WRITE;
	file->private_data = &f->dev->misc;
	return edit_fops.open(NULL, file);
}

static ssize_t replace_record(struct kiocb *io, const char *text)
{
	struct kvec v = { (void *)text, strlen(text) };
	struct iov_iter it;

	iov_iter_kvec(&it, ITER_SOURCE, &v, 1, v.iov_len);
	return edit_fops.write_iter(io, &it);
}

static int edit_init(struct kunit *test)
{
	struct edit_fixture *f;
	struct kiocb io;
	int ret;

	(void)edit_register;
	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->dev = kzalloc(sizeof(*f->dev), GFP_KERNEL);
	if (!f->dev)
		return -ENOMEM;
	kref_init(&f->dev->refs);
	f->dev->misc.fops = &edit_fops;
	test->priv = f;
	ret = kunit_add_action_or_reset(test, edit_cleanup, f);
	if (ret)
		return ret;
	ret = edit_open_private(f, &f->first);
	if (ret)
		return ret;
	ret = edit_open_private(f, &f->peer);
	if (ret)
		return ret;
	init_sync_kiocb(&io, &f->first);
	if (replace_record(&io, "ABCDEFGH") != 8)
		return -EIO;
	init_sync_kiocb(&io, &f->peer);
	return replace_record(&io, "peer") == 4 ? 0 : -EIO;
}

static void check_record(struct kunit *test, struct file *file, const char *expected)
{
	struct bk_file *s = file->private_data;
	char buf[9] = {};
	struct kvec v = { buf, sizeof(buf) };
	struct iov_iter it;
	struct kiocb io;

	/* Only this task accesses the private open. Also test ordinary reads. */
	KUNIT_EXPECT_EQ(test, s->length, strlen(expected));
	init_sync_kiocb(&io, file);
	iov_iter_kvec(&it, ITER_DEST, &v, 1, sizeof(buf));
	KUNIT_ASSERT_EQ(test, edit_fops.read_iter(&io, &it), (ssize_t)strlen(expected));
	KUNIT_EXPECT_MEMEQ(test, buf, expected, strlen(expected));
	KUNIT_EXPECT_EQ(test, edit_fops.read_iter(&io, &it), 0);
}

static void check_cursor(struct kunit *test, const struct iov_iter *it,
			 const struct iov_iter *saved)
{
	KUNIT_EXPECT_EQ(test, it->iter_type, saved->iter_type);
	KUNIT_EXPECT_EQ(test, it->data_source, saved->data_source);
	KUNIT_EXPECT_EQ(test, it->nofault, saved->nofault);
	KUNIT_EXPECT_PTR_EQ(test, it->kvec, saved->kvec);
	KUNIT_EXPECT_EQ(test, it->nr_segs, saved->nr_segs);
	KUNIT_EXPECT_EQ(test, it->iov_offset, saved->iov_offset);
	KUNIT_EXPECT_EQ(test, iov_iter_count(it), iov_iter_count(saved));
}

static void offset_interval(struct kunit *test)
{
	struct edit_fixture *f = test->priv;
	char prefix[2], input[] = "xyz123";
	struct kvec dst = { prefix, 2 }, src[] = { { input, 2 }, { input + 2, 4 } };
	struct iov_iter it;
	struct kiocb io;

	init_sync_kiocb(&io, &f->first);
	iov_iter_kvec(&it, ITER_DEST, &dst, 1, 2);
	KUNIT_ASSERT_EQ(test, edit_fops.read_iter(&io, &it), 2);
	KUNIT_EXPECT_MEMEQ(test, prefix, "AB", 2);
	KUNIT_ASSERT_EQ(test, io.ki_pos, 2);
	iov_iter_kvec(&it, ITER_SOURCE, src, 2, 6);
	f->calls = 0;
	KUNIT_ASSERT_EQ(test, edit_update(&io, &it, SIZE_MAX), 3);
	KUNIT_ASSERT_EQ(test, f->calls, 4U);
	KUNIT_EXPECT_EQ(test, f->events[0], 0x0191910300000000ULL);
	KUNIT_EXPECT_EQ(test, f->events[1], 0x0191910301000000ULL);
	KUNIT_EXPECT_EQ(test, f->events[2], 0x0191910800000000ULL);
	KUNIT_EXPECT_EQ(test, f->events[3], 0x0191910801000000ULL);
	KUNIT_EXPECT_EQ(test, f->replies[0], 0ULL);
	KUNIT_EXPECT_EQ(test, f->replies[1], 0xf311000000000000ULL);
	KUNIT_EXPECT_EQ(test, f->replies[2], 0ULL);
	KUNIT_EXPECT_EQ(test, f->replies[3], 0xf811000000000000ULL);
	KUNIT_EXPECT_EQ(test, f->words[0], 0xf311010000000008ULL);
	KUNIT_EXPECT_EQ(test, f->words[1], 1ULL << 56);
	KUNIT_EXPECT_EQ(test, f->words[2], 0xf811010000000003ULL);
	KUNIT_EXPECT_EQ(test, f->words[3], 1ULL << 56);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 5);
	KUNIT_EXPECT_PTR_EQ(test, it.kvec, src + 1);
	KUNIT_EXPECT_EQ(test, it.iov_offset, 1U);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 3U);
	check_record(test, &f->first, "ABxyzFGH");
	KUNIT_ASSERT_EQ(test, edit_update(&io, &it, SIZE_MAX), 3);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 8);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 0U);
	iov_iter_kvec(&it, ITER_SOURCE, src, 2, 6);
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 6U);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 8);
	check_record(test, &f->first, "ABxyz123");
	KUNIT_ASSERT_EQ(test, replace_record(&io, "new"), 3);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 0);
	check_record(test, &f->first, "new");
	check_record(test, &f->peer, "peer");
}

static void offset_short(struct kunit *test)
{
	struct edit_fixture *f = test->priv;
	char input[] = "_xyz!";
	struct kvec v[] = { { input, 2 }, { input + 2, 3 } };
	struct iov_iter it, saved, probe;
	char buf[3] = {};
	struct kiocb io;

	init_sync_kiocb(&io, &f->first);
	io.ki_pos = 2;
	iov_iter_kvec(&it, ITER_SOURCE, v, 2, 5);
	iov_iter_advance(&it, 1);
	saved = it;
	probe = it;
	iov_iter_truncate(&probe, 2);
	KUNIT_ASSERT_EQ(test, copy_from_iter(buf, 3, &probe), 2U);
	KUNIT_EXPECT_MEMEQ(test, buf, "xy", 2);
	KUNIT_EXPECT_PTR_EQ(test, probe.kvec, v + 1);
	KUNIT_EXPECT_EQ(test, probe.iov_offset, 1U);
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, 2), -EFAULT);
	check_cursor(test, &it, &saved);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 2);
	check_record(test, &f->first, "ABCDEFGH");
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, 0), -EFAULT);
	check_cursor(test, &it, &saved);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 2);
	KUNIT_EXPECT_MEMEQ(test, input, "_xyz!", sizeof(input));
	check_record(test, &f->first, "ABCDEFGH");
	KUNIT_ASSERT_EQ(test, edit_update(&io, &it, SIZE_MAX), 3);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 5);
	KUNIT_EXPECT_PTR_EQ(test, it.kvec, v + 1);
	KUNIT_EXPECT_EQ(test, it.iov_offset, 2U);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 1U);
	check_record(test, &f->first, "ABxyzFGH");
	check_record(test, &f->peer, "peer");
}

static void offset_bounds(struct kunit *test)
{
	struct edit_fixture *f = test->priv;
	char input[] = "1234";
	struct kvec v = { input, 4 };
	struct iov_iter it, saved;
	struct kiocb io;

	init_sync_kiocb(&io, &f->first);
	iov_iter_kvec(&it, ITER_SOURCE, &v, 1, 4);
	saved = it;
	io.ki_pos = -1;
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), -EINVAL);
	KUNIT_EXPECT_EQ(test, io.ki_pos, -1);
	io.ki_pos = S64_MAX;
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), 0);
	KUNIT_EXPECT_EQ(test, io.ki_pos, S64_MAX);
	check_cursor(test, &it, &saved);
	io.ki_pos = 1;
	f->control = SMALL_WRITE;
	KUNIT_ASSERT_EQ(test, edit_update(&io, &it, SIZE_MAX), 2);
	f->control = NORMAL_EDIT;
	KUNIT_EXPECT_EQ(test, io.ki_pos, 3);
	check_record(test, &f->first, "A12DEFGH");
	io.ki_pos = 7;
	KUNIT_ASSERT_EQ(test, edit_update(&io, &it, SIZE_MAX), 1);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 8);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&it), 1U);
	io.ki_pos = 0;
	KUNIT_ASSERT_EQ(test, edit_update(&io, &it, SIZE_MAX), 1);
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), 0);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 1);
	check_record(test, &f->first, "412DEFG3");
}

static void offset_denied(struct kunit *test)
{
	struct edit_fixture *f = test->priv;
	char input[] = "wxyz";
	struct kvec v = { input, 4 };
	struct iov_iter it, saved;
	struct kiocb io;

	init_sync_kiocb(&io, &f->first);
	io.ki_pos = 2;
	iov_iter_kvec(&it, ITER_DEST, &v, 1, 4);
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), -EINVAL);
	iov_iter_kvec(&it, ITER_SOURCE, &v, 1, 4);
	saved = it;
	f->control = DENY_WRITE_END;
	f->calls = 0;
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), -EACCES);
	KUNIT_EXPECT_EQ(test, f->calls, 2U);
	check_cursor(test, &it, &saved);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 2);
	check_record(test, &f->first, "ABCDEFGH");
	f->control = DENY_EDIT_END;
	f->calls = 0;
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), -EACCES);
	KUNIT_EXPECT_EQ(test, f->calls, 4U);
	check_cursor(test, &it, &saved);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 2);
	f->control = NORMAL_EDIT;
	f->calls = 0;
	io.ki_flags |= IOCB_NOWAIT;
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), -EAGAIN);
	io.ki_flags &= ~IOCB_NOWAIT;
	f->first.f_mode &= ~FMODE_WRITE;
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), -EBADF);
	f->first.f_mode |= FMODE_WRITE;
	KUNIT_EXPECT_EQ(test, f->calls, 0U);
	check_record(test, &f->first, "ABCDEFGH");
	check_record(test, &f->peer, "peer");
	KUNIT_EXPECT_EQ(test, edit_fops.release(NULL, &f->first), 0);
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), -ENODEV);
	init_sync_kiocb(&io, &f->peer);
	io.ki_pos = 2;
	WRITE_ONCE(f->dev->revoked, true);
	KUNIT_EXPECT_EQ(test, edit_update(&io, &it, SIZE_MAX), -ENODEV);
	KUNIT_EXPECT_MEMEQ(test, ((struct bk_file *)f->peer.private_data)->bytes, "peer", 4);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 2);
	check_cursor(test, &it, &saved);
}

static void offset_wire(struct kunit *test)
{
	struct bk_file_grant g = { .action = BK_FILE_OFFSET_WRITE, .arg = 9 };
	struct bk_call c = { .entry = BK_FILE_ENTRY, .bus = BK_FILE_BUS, .channel = 8 };
	struct bk_request r = { .op = 0xf8, .role = 17, .resume = 1 };

	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), -ERANGE);
	r.arg = 129;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), -ERANGE);
	r.arg = 3;
	r.op = 0xf7;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), -EPROTO);
	r.op = 0xf8;
	c.channel = 7;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&g, &c, &r), -EPROTO);
	KUNIT_EXPECT_EQ(test, bk_file_offset_v1(bk_event(&c), 0), 0ULL);
	KUNIT_EXPECT_EQ(test, g.arg, 9);
	c.channel = 8;
	c.pc = 1;
	KUNIT_EXPECT_EQ(test, bk_file_offset_v1(bk_event(&c), 0xf711000000000000ULL), 0ULL);
}

static struct kunit_case edit_cases[] = {
	KUNIT_CASE(offset_interval),
	KUNIT_CASE(offset_short),
	KUNIT_CASE(offset_bounds),
	KUNIT_CASE(offset_denied),
	KUNIT_CASE(offset_wire),
	{}
};

static struct kunit_suite edit_suite = {
	.name = "blood-file-offset",
	.init = edit_init,
	.test_cases = edit_cases,
};
kunit_test_suite(edit_suite);
