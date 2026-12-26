/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SAMPLES_BLOOD_CONTROL_TEST_H
#define _SAMPLES_BLOOD_CONTROL_TEST_H

#include <kunit/test.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/workqueue.h>

struct control_files {
	struct vfsmount *mnt;
	struct file *files[3];
	struct bk_control_gate gate;
	struct work_struct read;
	struct work_struct remove;
	struct completion removed;
	ssize_t result;
};

static void control_read_work(struct work_struct *work)
{
	struct control_files *io = container_of(work, struct control_files, read);
	loff_t pos = 0;
	char buf[16];

	io->result = kernel_read(io->files[0], buf, sizeof(buf), &pos);
}

static void control_files_init(struct control_files *io, work_func_t remove)
{
	init_completion(&io->gate.reading);
	init_completion(&io->gate.resume);
	init_completion(&io->gate.closed);
	init_completion(&io->removed);
	INIT_WORK(&io->read, control_read_work);
	INIT_WORK(&io->remove, remove);
}

/* Only a detached kernel mount of the instance's existing superblock. */
static int control_open(struct control_files *io, struct dentry *dir,
			unsigned int slot, const char *name, int flags)
{
	struct path path;
	struct file *file;

	if (slot >= ARRAY_SIZE(io->files) || io->files[slot])
		return -EINVAL;
	if (!io->mnt)
		io->mnt = kern_mount(dir->d_sb->s_type);
	if (IS_ERR(io->mnt))
		return PTR_ERR(io->mnt);
	if (io->mnt->mnt_sb != dir->d_sb)
		return -EXDEV;
	path.mnt = io->mnt;
	path.dentry = lookup_one_positive_unlocked(mnt_idmap(io->mnt), &QSTR(name), dir);
	if (IS_ERR(path.dentry))
		return PTR_ERR(path.dentry);
	file = dentry_open(&path, flags, current_cred());
	dput(path.dentry);
	if (IS_ERR(file))
		return PTR_ERR(file);
	io->files[slot] = file;
	return 0;
}

static ssize_t control_write(struct file *file, const void *buf, size_t count)
{
	loff_t pos = 0;

	return kernel_write(file, buf, count, &pos);
}

static void control_expect(struct kunit *test, struct file *file, const char *text)
{
	char buf[48] = {};
	loff_t pos = 0;

	KUNIT_EXPECT_EQ(test, kernel_read(file, buf, sizeof(buf) - 1, &pos), (ssize_t)strlen(text));
	KUNIT_EXPECT_STREQ(test, buf, text);
}

static void control_join(struct control_files *io)
{
	complete_all(&io->gate.resume);
	flush_work(&io->read);
	flush_work(&io->remove);
}

/* The suite exit repeats the join on assertion failure, before releasing files. */
static void control_race(struct kunit *test, struct control_files *io, struct bk_control *c)
{
	unsigned long timeout = msecs_to_jiffies(1000);

	c->gate = &io->gate;
	KUNIT_ASSERT_TRUE(test, queue_work(system_dfl_wq, &io->read));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&io->gate.reading, timeout), 0UL);
	KUNIT_ASSERT_TRUE(test, queue_work(system_dfl_wq, &io->remove));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&io->gate.closed, timeout), 0UL);
	KUNIT_EXPECT_FALSE(test, completion_done(&io->removed));
	control_join(io);
	KUNIT_EXPECT_TRUE(test, completion_done(&io->removed));
	KUNIT_EXPECT_EQ(test, io->result, -ENODEV);
}

static void control_files_exit(struct control_files *io)
{
	int i;

	control_join(io);
	for (i = 0; i < ARRAY_SIZE(io->files); i++)
		if (io->files[i])
			__fput_sync(io->files[i]);
	if (!IS_ERR_OR_NULL(io->mnt))
		kern_unmount(io->mnt);
}

#endif /* _SAMPLES_BLOOD_CONTROL_TEST_H */
