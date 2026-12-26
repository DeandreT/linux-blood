/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_DEBUGFS_H
#define _LINUX_BLOOD_DEBUGFS_H

#define BK_CONTROL_DEBUG 1
#include <linux/blood/controlfs.h>
#include <linux/cleanup.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/unaligned.h>

struct bk_debug_dir {
	struct bk_control counter;
	struct dentry *dir;
#ifdef BK_CONTROL_TEST
	unsigned int fail_file;
#endif
};

/* Only single_open supplies seq->private; the iterator holds the file pin. */
static int bk_counter_show(struct seq_file *seq, void *unused)
{
	int value = bk_control_apply(seq->private, BK_TEXT_READ, 0);

	if (value < 0)
		return value;
	seq_printf(seq, "%d\n", value);
	return 0;
}

static int bk_summary_show(struct seq_file *seq, void *unused)
{
	int value = bk_control_apply(seq->private, BK_SUMMARY, 0);

	if (value < 0)
		return value;
	seq_printf(seq, "counter=%d\nremaining=%d\n", value, 4095 - value);
	return 0;
}

static int bk_text_open(struct inode *inode, struct file *file)
{
	if (!bk_control_caller())
		return -EACCES;
	return single_open(file, bk_counter_show, inode->i_private);
}

static int bk_summary_open(struct inode *inode, struct file *file)
{
	if (!bk_control_caller())
		return -EACCES;
	return single_open(file, bk_summary_show, inode->i_private);
}

static int bk_binary_open(struct inode *inode, struct file *file)
{
	if (!bk_control_caller())
		return -EACCES;
	return nonseekable_open(inode, file);
}

/*
 * The regular proxy has no iterator methods. Open is protected by debugfs.
 * Pin before every iterator access, including seq_file's buffered reads.
 * single_release frees only the per-open seq data; no seek invokes show.
 */
static ssize_t bk_seq_read(struct kiocb *iocb, struct iov_iter *to)
{
	struct dentry *dentry = file_dentry(iocb->ki_filp);
	ssize_t ret = debugfs_file_get(dentry);

	if (ret)
		return ret;
	ret = seq_read_iter(iocb, to);
	debugfs_file_put(dentry);
	return ret;
}

static ssize_t bk_binary_read(struct kiocb *iocb, struct iov_iter *to)
{
	struct dentry *dentry = file_dentry(iocb->ki_filp);
	__le16 data;
	int ret;

	ret = debugfs_file_get(dentry);
	if (ret)
		return ret;
	if (iocb->ki_pos == sizeof(data) || !iov_iter_count(to)) {
		ret = 0;
	} else if (iocb->ki_pos || iov_iter_count(to) < sizeof(data)) {
		ret = -EINVAL;
	} else {
		ret = bk_control_apply(d_inode(dentry)->i_private, BK_BINARY_READ, 0);
		if (ret >= 0) {
			data = cpu_to_le16(ret);
			ret = copy_to_iter(&data, sizeof(data), to);
			if (ret == sizeof(data))
				iocb->ki_pos += ret;
			else
				ret = -EFAULT;
		}
	}
	debugfs_file_put(dentry);
	return ret;
}

static ssize_t bk_debug_write(struct kiocb *iocb, struct iov_iter *from, bool binary)
{
	struct dentry *dentry = file_dentry(iocb->ki_filp);
	size_t n = iov_iter_count(from);
	char buf[6];
	u16 value;
	int ret;

	if (iocb->ki_pos || !n || n > sizeof(buf) || (binary && n != 2))
		return -EINVAL;
	if (!copy_from_iter_full(buf, n, from))
		return -EFAULT;
	if (binary) {
		value = get_unaligned_le16(buf);
	} else {
		ret = bk_control_parse(buf, n, &value);
		if (ret)
			return ret;
	}
	ret = debugfs_file_get(dentry);
	if (ret)
		return ret;
	ret = bk_control_apply(d_inode(dentry)->i_private,
			       binary ? BK_BINARY_INPUT : BK_TEXT_INPUT, value);
	debugfs_file_put(dentry);
	if (ret < 0)
		return ret;
	iocb->ki_pos += n;
	return n;
}

static ssize_t bk_text_write(struct kiocb *iocb, struct iov_iter *from)
{
	return bk_debug_write(iocb, from, false);
}

static ssize_t bk_binary_write(struct kiocb *iocb, struct iov_iter *from)
{
	return bk_debug_write(iocb, from, true);
}

static const struct file_operations bk_text_ops = {
	.owner = THIS_MODULE,
	.open = bk_text_open,
	.read_iter = bk_seq_read,
	.write_iter = bk_text_write,
	.release = single_release,
};

static const struct file_operations bk_binary_ops = {
	.owner = THIS_MODULE,
	.open = bk_binary_open,
	.read_iter = bk_binary_read,
	.write_iter = bk_binary_write,
};

static const struct file_operations bk_summary_ops = {
	.owner = THIS_MODULE,
	.open = bk_summary_open,
	.read_iter = bk_seq_read,
	.release = single_release,
};

/* The owner serializes setup and destruction. Never drain under counter.lock. */
static void bk_debug_close(void *data)
{
	struct bk_debug_dir *scope = data;

	if (!scope->dir)
		return;
	bk_control_close(&scope->counter);
	debugfs_remove(scope->dir);
	scope->dir = NULL;
}

static int bk_debug_publish(struct bk_debug_dir *scope, const char *name, bool owned)
{
	static const struct {
		const char *name;
		const struct file_operations *ops;
		umode_t mode;
	} files[] = {
		{ "counter", &bk_text_ops, 0600 },
		{ "counter_le", &bk_binary_ops, 0600 },
		{ "summary", &bk_summary_ops, 0400 },
	};
	struct dentry *dir, *file;
	int ret, i;

	if (scope->dir)
		return -EALREADY;
	if (!debugfs_initialized())
		return -ENODEV;
	ret = bk_control_init(&scope->counter, owned);
	if (ret < 0)
		return ret;
	dir = debugfs_create_dir(name, NULL);
	if (IS_ERR(dir)) {
		bk_control_close(&scope->counter);
		return PTR_ERR(dir);
	}
	scope->dir = dir;
	for (i = 0; i < ARRAY_SIZE(files); i++) {
#ifdef BK_CONTROL_TEST
		if (scope->fail_file == i + 1)
			file = ERR_PTR(-ENOMEM);
		else
#endif
			file = debugfs_create_file_unsafe(files[i].name, files[i].mode, dir,
							  &scope->counter, files[i].ops);
		if (IS_ERR(file)) {
			bk_debug_close(scope);
			return PTR_ERR(file);
		}
	}
	return 0;
}

static inline int bk_debug_device(struct device *dev, const char *name,
				  struct bk_debug_dir **out)
{
	struct bk_debug_dir *scope;
	int ret;

	*out = NULL;
	if (!debugfs_initialized())
		return -ENODEV;
	scope = devm_kzalloc(dev, sizeof(*scope), GFP_KERNEL);
	if (!scope)
		return -ENOMEM;
	ret = bk_debug_publish(scope, name, false);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, bk_debug_close, scope);
	if (!ret)
		*out = scope;
	return ret;
}

static inline struct bk_debug_dir *bk_debug_owned(const char *name)
{
	struct bk_debug_dir *scope;
	int ret;

	if (!debugfs_initialized())
		return ERR_PTR(-ENODEV);
	scope = kzalloc(sizeof(*scope), GFP_KERNEL);
	if (!scope)
		return ERR_PTR(-ENOMEM);
	ret = bk_debug_publish(scope, name, true);
	if (ret) {
		kfree(scope);
		return ERR_PTR(ret);
	}
	return scope;
}

static inline void bk_debug_destroy(struct bk_debug_dir *scope)
{
	if (IS_ERR_OR_NULL(scope))
		return;
	bk_debug_close(scope);
	kfree(scope);
}

DEFINE_FREE(bk_debug_owned, struct bk_debug_dir *, if (_T) bk_debug_destroy(_T))

#endif /* _LINUX_BLOOD_DEBUGFS_H */
