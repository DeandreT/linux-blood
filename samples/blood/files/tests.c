// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/anon_inodes.h>
#include <linux/blood/files.h>
#include <linux/file.h>

BK_DEFINE_MISC(bk_record, bk_record_step_v1)
BK_DEFINE_MISC(bk_window, bk_window_step_v1)

struct file_fixture {
	struct bk_misc *record;
	struct bk_misc *window;
};

static void fixture_stop(void *data)
{
	struct file_fixture *fixture = data;

	bk_misc_unregister(&fixture->window);
	bk_misc_unregister(&fixture->record);
}

static int fixture_start(struct file_fixture *fixture, bool stop_after_first)
{
	struct bk_misc *dev;
	int ret;

	dev = bk_record_register();
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	fixture->record = dev;
	if (stop_after_first) {
		ret = -ECANCELED;
		goto rollback;
	}
	dev = bk_window_register();
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto rollback;
	}
	fixture->window = dev;
	return 0;
rollback:
	fixture_stop(fixture);
	return ret;
}

static int bk_files_kunit_init(struct kunit *test)
{
	struct file_fixture *fixture;

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	if (!fixture)
		return -ENOMEM;
	test->priv = fixture;
	return kunit_add_action_or_reset(test, fixture_stop, fixture);
}

static void put_test_file(void *data)
{
	__fput_sync(data);
}

/* Mimic misc_open's private_data handoff without a pathname or installed fd. */
static struct file *fixture_open(struct kunit *test, struct bk_misc *dev, int flags)
{
	struct file *file;
	int ret;

	file = anon_inode_getfile(dev->misc.name, dev->misc.fops, &dev->misc, flags);
	if (IS_ERR(file))
		return file;
	ret = file->f_op->open(file_inode(file), file);
	if (ret) {
		__fput_sync(file);
		return ERR_PTR(ret);
	}
	ret = kunit_add_action_or_reset(test, put_test_file, file);
	return ret ? ERR_PTR(ret) : file;
}

static void files_registration_test(struct kunit *test)
{
	struct file_fixture *fixture = test->priv;
	struct file *a, *b;
	struct bk_file *first, *second;
	u32 value = 0;

	KUNIT_ASSERT_EQ(test, fixture_start(fixture, false), 0);
	KUNIT_EXPECT_NE(test, fixture->record->misc.minor, fixture->window->misc.minor);
	KUNIT_EXPECT_EQ(test, fixture->record->misc.mode, 0600);
	a = fixture_open(test, fixture->record, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	b = fixture_open(test, fixture->record, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	first = a->private_data;
	second = b->private_data;
	KUNIT_EXPECT_PTR_NE(test, first, second);
	KUNIT_EXPECT_TRUE(test, a->f_mode & FMODE_ATOMIC_POS);
	KUNIT_EXPECT_FALSE(test, a->f_mode & (FMODE_PREAD | FMODE_PWRITE | FMODE_LSEEK));
	KUNIT_EXPECT_EQ(test, bk_file_scalar(first, BK_FILE_SET_VALUE, &value), 0);
	KUNIT_EXPECT_EQ(test, bk_file_scalar(second, BK_FILE_GET_VALUE, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 17U);
	KUNIT_EXPECT_EQ(test, kref_read(&fixture->record->refs), 3U);
	kunit_release_action(test, put_test_file, a);
	KUNIT_EXPECT_EQ(test, kref_read(&fixture->record->refs), 2U);
}

static void files_iter_test(struct kunit *test)
{
	struct file_fixture *fixture = test->priv;
	char payload[] = "abcdefg";
	char data[8] = {};
	struct kvec in[] = { { payload, 3 }, { payload + 3, 4 } };
	struct kvec out[] = { { data, 1 }, { data + 1, 7 } };
	struct iov_iter iter;
	struct kiocb io;
	struct file *file;

	KUNIT_ASSERT_EQ(test, fixture_start(fixture, false), 0);
	file = fixture_open(test, fixture->window, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	init_sync_kiocb(&io, file);
	io.ki_pos = 9;
	iov_iter_kvec(&iter, ITER_SOURCE, in, 2, 7);
	KUNIT_ASSERT_EQ(test, file->f_op->write_iter(&io, &iter), 5);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 0);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 2);
	iov_iter_kvec(&iter, ITER_DEST, out, 2, sizeof(data));
	KUNIT_EXPECT_EQ(test, file->f_op->read_iter(&io, &iter), 2);
	KUNIT_EXPECT_EQ(test, file->f_op->read_iter(&io, &iter), 2);
	KUNIT_EXPECT_EQ(test, file->f_op->read_iter(&io, &iter), 1);
	KUNIT_EXPECT_EQ(test, file->f_op->read_iter(&io, &iter), 0);
	KUNIT_EXPECT_MEMEQ(test, data, "abcde", 5);
	KUNIT_EXPECT_EQ(test, data[5], 0);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 5);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 3);
	io.ki_pos = -1;
	KUNIT_EXPECT_EQ(test, file->f_op->read_iter(&io, &iter), -EINVAL);
	io.ki_pos = 0;
	KUNIT_EXPECT_EQ(test, file->f_op->write_iter(&io, &iter), -EINVAL);
	io.ki_flags |= IOCB_NOWAIT;
	KUNIT_EXPECT_EQ(test, file->f_op->read_iter(&io, &iter), -EAGAIN);
}

static void files_copy_test(struct kunit *test)
{
	struct file_fixture *fixture = test->priv;
	char data[] = "abcd";
	struct kvec vec = { data, 4 };
	struct iov_iter iter;
	struct kiocb io;
	struct file *file;

	KUNIT_ASSERT_EQ(test, fixture_start(fixture, false), 0);
	file = fixture_open(test, fixture->record, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	init_sync_kiocb(&io, file);
	iov_iter_kvec(&iter, ITER_SOURCE, &vec, 1, 4);
	/* Limit real kvec copies to simulate the accessible prefix. */
	KUNIT_ASSERT_EQ(test, bk_file_transfer(&io, &iter, true, 4, 3), 3);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 1);
	io.ki_pos = 1;
	KUNIT_EXPECT_EQ(test, bk_file_transfer(&io, &iter, true, 4, 0), -EFAULT);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 1);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 1);
	iov_iter_kvec(&iter, ITER_SOURCE, &vec, 1, 0);
	KUNIT_EXPECT_EQ(test, file->f_op->write_iter(&io, &iter), 0);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 1);
	memset(data, 0, sizeof(data));
	iov_iter_kvec(&iter, ITER_DEST, &vec, 1, 4);
	KUNIT_EXPECT_EQ(test, bk_file_transfer(&io, &iter, false, 4, 0), -EFAULT);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 1);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 4);
	KUNIT_EXPECT_EQ(test, bk_file_transfer(&io, &iter, false, 4, 1), 1);
	KUNIT_EXPECT_EQ(test, io.ki_pos, 2);
	KUNIT_EXPECT_EQ(test, file->f_op->read_iter(&io, &iter), 1);
	KUNIT_EXPECT_MEMEQ(test, data, "bc", 2);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 2);
}

static void files_ioctl_test(struct kunit *test)
{
	struct file_fixture *fixture = test->priv;
	unsigned int direction = _IOW('B', 0x21, __u32);
	unsigned int size = _IOR('B', 0x21, __u16);
	struct file *file, *window;
	u32 value = U32_MAX;
	u16 unused;

	KUNIT_ASSERT_EQ(test, fixture_start(fixture, false), 0);
	file = fixture_open(test, fixture->record, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	window = fixture_open(test, fixture->window, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, window);
	KUNIT_EXPECT_EQ(test, file->f_op->unlocked_ioctl(file, BK_FILE_HELLO, 0), 0);
	KUNIT_EXPECT_EQ(test, file->f_op->unlocked_ioctl(file, direction, 0), -ENOTTY);
	KUNIT_EXPECT_EQ(test, file->f_op->unlocked_ioctl(file, size, 0), -ENOTTY);
	KUNIT_EXPECT_EQ(test, window->f_op->unlocked_ioctl(window, BK_FILE_SET, 0), -EACCES);
	KUNIT_EXPECT_EQ(test, window->f_op->unlocked_ioctl(window, BK_FILE_HELLO, 0), -ENOTTY);
	KUNIT_EXPECT_EQ(test, bk_file_command(BK_FILE_SET), BK_FILE_SET_VALUE);
	KUNIT_EXPECT_EQ(test, bk_file_command(BK_FILE_GET), BK_FILE_GET_VALUE);
	KUNIT_ASSERT_EQ(test, bk_record_grant(BK_FILE_SET_VALUE, &unused), 0);
	KUNIT_EXPECT_EQ(test, bk_file_scalar(file->private_data, BK_FILE_SET_VALUE, &value), 0);
	value = 0;
	KUNIT_ASSERT_EQ(test, bk_record_grant(BK_FILE_GET_VALUE, &unused), 0);
	KUNIT_EXPECT_EQ(test, bk_file_scalar(file->private_data, BK_FILE_GET_VALUE, &value), 0);
	KUNIT_EXPECT_EQ(test, value, U32_MAX);
#ifdef CONFIG_COMPAT
	KUNIT_EXPECT_EQ(test, file->f_op->compat_ioctl(file, BK_FILE_HELLO, 0), 0);
	KUNIT_EXPECT_EQ(test, file->f_op->compat_ioctl(file, direction, 0), -ENOTTY);
	KUNIT_EXPECT_EQ(test, file->f_op->compat_ioctl(file, size, 0), -ENOTTY);
#endif
}

static void files_access_test(struct kunit *test)
{
	struct file_fixture *fixture = test->priv;
	struct iov_iter iter;
	struct kiocb io;
	struct file *ro, *wo;
	char byte = 0;
	struct kvec vec = { &byte, 1 };

	KUNIT_ASSERT_EQ(test, fixture_start(fixture, false), 0);
	ro = fixture_open(test, fixture->record, O_RDONLY);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ro);
	wo = fixture_open(test, fixture->record, O_WRONLY);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, wo);
	KUNIT_EXPECT_EQ(test, ro->f_op->unlocked_ioctl(ro, BK_FILE_SET, 0), -EBADF);
	KUNIT_EXPECT_EQ(test, wo->f_op->unlocked_ioctl(wo, BK_FILE_GET, 0), -EBADF);
	init_sync_kiocb(&io, ro);
	iov_iter_kvec(&iter, ITER_SOURCE, &vec, 1, 1);
	KUNIT_EXPECT_EQ(test, ro->f_op->write_iter(&io, &iter), -EBADF);
	init_sync_kiocb(&io, wo);
	iov_iter_kvec(&iter, ITER_DEST, &vec, 1, 1);
	KUNIT_EXPECT_EQ(test, wo->f_op->read_iter(&io, &iter), -EBADF);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 1);
}

static void files_revoke_test(struct kunit *test)
{
	struct file_fixture *fixture = test->priv;
	struct bk_misc *dev;
	struct file *file, *refused;
	struct iov_iter iter;
	struct kiocb io;
	char byte = 0;
	struct kvec vec = { &byte, 1 };

	KUNIT_ASSERT_EQ(test, fixture_start(fixture, false), 0);
	dev = fixture->record;
	file = fixture_open(test, dev, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	bk_misc_unregister(&fixture->record);
	bk_misc_unregister(&fixture->record);
	KUNIT_EXPECT_PTR_EQ(test, fixture->record, NULL);
	KUNIT_EXPECT_EQ(test, kref_read(&dev->refs), 1U);
	refused = fixture_open(test, dev, O_RDWR);
	KUNIT_EXPECT_TRUE(test, IS_ERR(refused));
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(refused), -ENODEV);
	KUNIT_EXPECT_EQ(test, file->f_op->unlocked_ioctl(file, BK_FILE_HELLO, 0), -ENODEV);
	init_sync_kiocb(&io, file);
	iov_iter_kvec(&iter, ITER_SOURCE, &vec, 1, 1);
	KUNIT_EXPECT_EQ(test, file->f_op->write_iter(&io, &iter), -ENODEV);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), 1);
	kunit_release_action(test, put_test_file, file);
}

static void files_rollback_test(struct kunit *test)
{
	struct file_fixture *fixture = test->priv;
	struct bk_file_grant grant = { .action = BK_FILE_WRITE };
	struct bk_call call = {
		.entry = BK_FILE_ENTRY, .bus = BK_FILE_BUS, .channel = BK_FILE_WRITE,
	};
	struct bk_request req = {
		.op = BK_FILE_BASE + BK_FILE_WRITE, .role = BK_ROLE_FILE,
		.resume = 1, .arg = BK_FILE_MAX + 1,
	};

	KUNIT_EXPECT_EQ(test, fixture_start(fixture, true), -ECANCELED);
	KUNIT_EXPECT_PTR_EQ(test, fixture->record, NULL);
	KUNIT_ASSERT_EQ(test, fixture_start(fixture, false), 0);
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&grant, &call, &req), -ERANGE);
	req.arg = 1;
	req.role--;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&grant, &call, &req), -EPROTO);
	req.role = BK_ROLE_FILE;
	req.op--;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&grant, &call, &req), -EPROTO);
	req.op++;
	req.saved = 1;
	KUNIT_EXPECT_EQ(test, bk_file_dispatch(&grant, &call, &req), -EPROTO);
	KUNIT_EXPECT_EQ(test, grant.arg, 0);
}

static struct kunit_case files_cases[] = {
	KUNIT_CASE(files_registration_test),
	KUNIT_CASE(files_iter_test),
	KUNIT_CASE(files_copy_test),
	KUNIT_CASE(files_ioctl_test),
	KUNIT_CASE(files_access_test),
	KUNIT_CASE(files_revoke_test),
	KUNIT_CASE(files_rollback_test),
	{}
};

static struct kunit_suite files_suite = {
	.name = "blood-files",
	.init = bk_files_kunit_init,
	.test_cases = files_cases,
};
kunit_test_suite(files_suite);

MODULE_LICENSE("GPL");
