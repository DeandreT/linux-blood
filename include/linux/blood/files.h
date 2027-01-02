/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_FILES_H
#define _LINUX_BLOOD_FILES_H

#include <linux/blood/abi.h>
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/uio.h>

#define BK_FILE_BUS	0x91
#define BK_FILE_ENTRY	0x91
#define BK_ROLE_FILE	17
#define BK_FILE_BASE	0xf0
#define BK_FILE_MAX	128

/* Private fixture commands. Fixed-width payloads also fit the compat ABI. */
#define BK_FILE_HELLO	_IO('B', 0x20)
#define BK_FILE_GET	_IOR('B', 0x21, __u32)
#define BK_FILE_SET	_IOW('B', 0x22, __u32)

enum bk_file_action {
	BK_FILE_REGISTER,
	BK_FILE_OPEN,
	BK_FILE_READ,
	BK_FILE_WRITE,
	BK_FILE_GET_VALUE,
	BK_FILE_SET_VALUE,
	BK_FILE_GREET,
#ifdef CONFIG_SAMPLE_BLOOD_FILE_SNAPSHOT_KUNIT_TEST
	BK_FILE_SNAPSHOT,
#endif
#ifdef CONFIG_SAMPLE_BLOOD_FILE_OFFSET_KUNIT_TEST
	BK_FILE_OFFSET_WRITE = 8,
#endif
};

struct bk_file_grant {
	enum bk_file_action action;
	u16 arg;
};

struct bk_misc {
	struct miscdevice misc;
	struct kref refs;
	bool revoked;
};

struct bk_file {
	struct bk_misc *device;
	struct mutex lock;
	u32 value;
	size_t length;
	u8 bytes[BK_FILE_MAX];
};

static inline int bk_file_dispatch(struct bk_file_grant *grant, const struct bk_call *call,
				   const struct bk_request *req)
{
	if (call->bus != BK_FILE_BUS || call->entry != BK_FILE_ENTRY ||
	    call->channel != grant->action || call->saved)
		return -EPROTO;
	if (call->pc == 1)
		return req->op == BK_OP_FINISH && !req->arg ? 0 : -EPROTO;
	if (call->pc || call->reply ||
	    !bk_match(req, BK_FILE_BASE + grant->action, BK_ROLE_FILE, 1, req->arg))
		return -EPROTO;
	switch (grant->action) {
	case BK_FILE_OPEN:
		if (req->arg > U16_MAX)
			return -ERANGE;
		break;
	case BK_FILE_READ:
	case BK_FILE_WRITE:
#ifdef CONFIG_SAMPLE_BLOOD_FILE_SNAPSHOT_KUNIT_TEST
	case BK_FILE_SNAPSHOT:
#endif
#ifdef CONFIG_SAMPLE_BLOOD_FILE_OFFSET_KUNIT_TEST
	case BK_FILE_OFFSET_WRITE:
#endif
		if (!req->arg || req->arg > BK_FILE_MAX)
			return -ERANGE;
		break;
	case BK_FILE_REGISTER:
	case BK_FILE_GET_VALUE:
	case BK_FILE_SET_VALUE:
	case BK_FILE_GREET:
		if (req->arg)
			return -EPROTO;
		break;
	default:
		return -EPROTO;
	}
	grant->arg = req->arg;
	return 0;
}

static inline void bk_misc_free(struct kref *ref)
{
	struct bk_misc *dev = container_of(ref, struct bk_misc, refs);

	kfree(dev->misc.name);
	kfree(dev);
}

/* The caller owns the registration reference and serializes its removal. */
static inline struct bk_misc *bk_misc_publish(const char *name,
					      const struct file_operations *fops)
{
	struct bk_misc *dev;
	int ret;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return ERR_PTR(-ENOMEM);
	kref_init(&dev->refs);
	dev->misc.name = kstrdup(name, GFP_KERNEL);
	if (!dev->misc.name) {
		ret = -ENOMEM;
		goto fail;
	}
	dev->misc.mode = 0600;
	dev->misc.fops = fops;
	dev->misc.minor = MISC_DYNAMIC_MINOR;
	ret = misc_register(&dev->misc);
	if (!ret)
		return dev;
fail:
	kref_put(&dev->refs, bk_misc_free);
	return ERR_PTR(ret);
}

/* An admitted operation can finish using its file reference after revoke. */
static inline void bk_misc_unregister(struct bk_misc **slot)
{
	struct bk_misc *dev = *slot;

	if (!dev)
		return;
	*slot = NULL;
	WRITE_ONCE(dev->revoked, true);
	misc_deregister(&dev->misc);
	kref_put(&dev->refs, bk_misc_free);
}

/* misc_open holds misc_mtx until this returns, excluding deregistration. */
static inline int bk_file_attach(struct inode *inode, struct file *file,
				 struct miscdevice *misc, u16 initial)
{
	struct bk_misc *dev = container_of(misc, struct bk_misc, misc);
	struct bk_file *state;
	int ret;

	if (READ_ONCE(dev->revoked))
		return -ENODEV;
	if (!(file->f_mode & (FMODE_READ | FMODE_WRITE)))
		return -EBADF;
	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	ret = nonseekable_open(inode, file);
	if (ret) {
		kfree(state);
		return ret;
	}
	file->f_mode |= FMODE_ATOMIC_POS;
	kref_get(&dev->refs);
	state->device = dev;
	state->value = initial;
	mutex_init(&state->lock);
	file->private_data = state;
	return 0;
}

static inline int bk_file_release(struct inode *inode, struct file *file)
{
	struct bk_file *state = file->private_data;

	if (state) {
		file->private_data = NULL;
		kref_put(&state->device->refs, bk_misc_free);
		kfree(state);
	}
	return 0;
}

static inline int bk_file_admit(struct file *file, fmode_t mode)
{
	struct bk_file *state = file->private_data;

	if (!state || READ_ONCE(state->device->revoked))
		return -ENODEV;
	if (mode && !(file->f_mode & mode))
		return -EBADF;
	return 0;
}

/* A short write replaces the record with exactly the copied prefix. */
static inline ssize_t bk_file_transfer(struct kiocb *iocb, struct iov_iter *iter,
				       bool writing, size_t limit, size_t budget)
{
	struct bk_file *state = iocb->ki_filp->private_data;
	u8 scratch[BK_FILE_MAX];
	loff_t pos = iocb->ki_pos;
	size_t count, copied;

	if (pos < 0 || !limit || limit > sizeof(scratch))
		return -EINVAL;
	if (iov_iter_rw(iter) != (writing ? WRITE : READ))
		return -EINVAL;
	count = min(limit, iov_iter_count(iter));
	if (!count)
		return 0;
	if (writing) {
		copied = copy_from_iter(scratch, min(count, budget), iter);
		if (!copied)
			return -EFAULT;
		guard(mutex)(&state->lock);
		memcpy(state->bytes, scratch, copied);
		state->length = copied;
		iocb->ki_pos = 0;
		return copied;
	}

	scoped_guard(mutex, &state->lock) {
		if (pos >= state->length)
			return 0;
		count = min(count, state->length - (size_t)pos);
		memcpy(scratch, state->bytes + pos, count);
	}
	copied = copy_to_iter(scratch, min(count, budget), iter);
	if (!copied)
		return -EFAULT;
	iocb->ki_pos += copied;
	return copied;
}

/* Only after a successful write grant. Bound the private cursor, never
 * the size of the requested record. The caller owns the iterator.
 */
static inline ssize_t bk_file_write_exact(struct kiocb *iocb, struct iov_iter *from,
					  size_t size, size_t available)
{
	struct bk_file *state = iocb->ki_filp->private_data;
	struct iov_iter cursor = *from;
	u8 scratch[BK_FILE_MAX];

	if (iocb->ki_pos < 0 || !size || size > sizeof(scratch) || iov_iter_rw(from) != WRITE)
		return -EINVAL;
	if (!iov_iter_count(from))
		return 0;
	if (iov_iter_count(from) != size)
		return -EMSGSIZE;
	iov_iter_truncate(&cursor, available);
	if (copy_from_iter(scratch, size, &cursor) != size)
		return -EFAULT;

	guard(mutex)(&state->lock);
	memcpy(state->bytes, scratch, size);
	state->length = size;
	iov_iter_advance(from, size);
	iocb->ki_pos = 0;
	return size;
}

#ifdef CONFIG_SAMPLE_BLOOD_FILE_OFFSET_KUNIT_TEST
/* Private KVEC only. The caller pins the open and owns the source cursor.
 * Keep the length check and update together. A short staged copy changes
 * neither cursor; available is a native test ceiling, never a grant.
 */
static inline ssize_t bk_file_update_kvec(struct kiocb *io, struct iov_iter *from,
					   size_t limit, size_t available)
{
	struct bk_file *s = io->ki_filp->private_data;
	struct iov_iter cursor = *from;
	loff_t pos = io->ki_pos;
	u8 bytes[BK_FILE_MAX];
	size_t n;

	if (pos < 0 || !limit || limit > sizeof(bytes) ||
	    !iov_iter_is_kvec(from) || iov_iter_rw(from) != ITER_SOURCE)
		return -EINVAL;
	guard(mutex)(&s->lock);
	if (pos >= s->length || !iov_iter_count(from))
		return 0;
	n = min3(limit, iov_iter_count(from), s->length - (size_t)pos);
	iov_iter_truncate(&cursor, available);
	if (copy_from_iter(bytes, n, &cursor) != n)
		return -EFAULT;
	memcpy(s->bytes + pos, bytes, n);
	iov_iter_advance(from, n);
	io->ki_pos += n;
	return n;
}

/* Instantiate after BK_DEFINE_MISC. Leave the ordinary write_iter intact. */
#define BK_DEFINE_FILE_OFFSET(tag)						\
static ssize_t tag##_update(struct kiocb *io, struct iov_iter *from, size_t available) \
{										\
	struct file *file = io->ki_filp;					\
	u16 write_limit, edit_limit;						\
	int ret;								\
										\
	if (file->f_op != &tag##_fops)						\
		return -EXDEV;							\
	if (io->ki_flags & IOCB_NOWAIT)						\
		return -EAGAIN;							\
	ret = bk_file_admit(file, FMODE_WRITE);					\
	if (ret)								\
		return ret;							\
	ret = tag##_grant(BK_FILE_WRITE, &write_limit);				\
	if (ret)								\
		return ret;							\
	ret = tag##_grant(BK_FILE_OFFSET_WRITE, &edit_limit);			\
	if (ret)								\
		return ret;							\
	return bk_file_update_kvec(io, from, min(write_limit, edit_limit), available); \
}
#endif

/* Match the complete encoding, including type, direction and size. */
static inline int bk_file_command(unsigned int cmd)
{
	switch (cmd) {
	case BK_FILE_HELLO:
		return BK_FILE_GREET;
	case BK_FILE_GET:
		return BK_FILE_GET_VALUE;
	case BK_FILE_SET:
		return BK_FILE_SET_VALUE;
	default:
		return -ENOTTY;
	}
}

static inline int bk_file_scalar(struct bk_file *state, int action, u32 *value)
{
	guard(mutex)(&state->lock);
	if (action == BK_FILE_SET_VALUE)
		state->value = *value;
	else if (action == BK_FILE_GET_VALUE)
		*value = state->value;
	else
		return -ENOTTY;
	return 0;
}

/* After GET authorization, snapshot under the scalar lock. The destination
 * sees only a local word, after unlock. Bind a direct copy at each use.
 */
#define __BK_FILE_GET(state, dst, copy_out) ({					\
	u32 __bk_snapshot;							\
	int __bk_ret = bk_file_scalar(state, BK_FILE_GET_VALUE, &__bk_snapshot);	\
										\
	if (!__bk_ret && copy_out(dst, &__bk_snapshot, sizeof(__bk_snapshot)))	\
		__bk_ret = -EFAULT;						\
	__bk_ret;								\
})

static inline long bk_file_user_ioctl(struct bk_file *state, int action, void __user *arg)
{
	u32 value = 0;

	if (action == BK_FILE_GREET)
		return 0;
	if (action == BK_FILE_GET_VALUE)
		return __BK_FILE_GET(state, arg, copy_to_user);
	if (action == BK_FILE_SET_VALUE && copy_from_user(&value, arg, sizeof(value)))
		return -EFAULT;
	return bk_file_scalar(state, action, &value);
}

#ifdef CONFIG_COMPAT
#define BK_FILE_COMPAT .compat_ioctl = compat_ptr_ioctl,
#else
#define BK_FILE_COMPAT
#endif

/* Only a complete, private snapshot can reach the scalar validator.
 * The second input is reserved. The result is a verdict, never data.
 */
#define __BK_FILE_CHECKED_SET(state, src, copy_in, validate, commit)		\
({										\
	u32 __snapshot = 0;							\
	int __ret = -EFAULT;							\
										\
	if (!copy_in(&__snapshot, src, sizeof(__snapshot))) {			\
		u32 __decision = validate(__snapshot, 0U);			\
										\
		if (__decision == 1)						\
			__ret = commit(state, BK_FILE_SET_VALUE, &__snapshot);	\
		else								\
			__ret = __decision ? -EPROTO : -ERANGE;			\
	}									\
	__ret;									\
})

#define BK_DEFINE_MISC(tag, policy) __BK_DEFINE_MISC(tag, policy, bk_file_user_ioctl, false)
#define BK_DEFINE_MISC_EXACT(tag, policy) __BK_DEFINE_MISC(tag, policy, bk_file_user_ioctl, true)

#define BK_DEFINE_MISC_CHECKED(tag, policy, validator)				\
extern u32 validator(u32 value, u32 reserved);					\
static long tag##_checked(struct bk_file *state, int action, void __user *arg)	\
{										\
	if (action != BK_FILE_SET_VALUE)					\
		return bk_file_user_ioctl(state, action, arg);			\
	return __BK_FILE_CHECKED_SET(state, arg, copy_from_user, validator,	\
				     bk_file_scalar);				\
}										\
__BK_DEFINE_MISC(tag, policy, tag##_checked, false)

/* Instantiate direct calls to one policy and a fixed native fops table. */
#define __BK_DEFINE_MISC(tag, policy, handle, exact)					\
extern u64 policy(u64 event, u64 reply);						\
BK_DEFINE_RUNNER(tag##_run, policy, bk_file_dispatch, struct bk_file_grant)		\
static int tag##_grant(enum bk_file_action action, u16 *arg)				\
{											\
	struct bk_file_grant grant = { .action = action };				\
	s32 value;									\
	int ret;									\
											\
	ret = tag##_run(&grant, BK_FILE_ENTRY, BK_FILE_BUS, action, &value);		\
	if (!ret)									\
		*arg = grant.arg;							\
	return ret;									\
}											\
static int tag##_open(struct inode *inode, struct file *file)				\
{											\
	struct miscdevice *misc = file->private_data;					\
	u16 initial;									\
	int ret;									\
											\
	file->private_data = NULL;							\
	if (!misc || misc->fops != file->f_op)						\
		return -ENODEV;								\
	ret = tag##_grant(BK_FILE_OPEN, &initial);					\
	return ret ?: bk_file_attach(inode, file, misc, initial);			\
}											\
static ssize_t tag##_io(struct kiocb *iocb, struct iov_iter *iter, bool writing)	\
{											\
	u16 limit;									\
	int ret;									\
											\
	if (iocb->ki_flags & IOCB_NOWAIT)						\
		return -EAGAIN;								\
	ret = bk_file_admit(iocb->ki_filp, writing ? FMODE_WRITE : FMODE_READ);		\
	if (ret)									\
		return ret;								\
	ret = tag##_grant(writing ? BK_FILE_WRITE : BK_FILE_READ, &limit);		\
	if (ret)									\
		return ret;								\
	if (writing && (exact))								\
		return bk_file_write_exact(iocb, iter, limit, SIZE_MAX);			\
	return bk_file_transfer(iocb, iter, writing, limit, SIZE_MAX);			\
}											\
static ssize_t tag##_read(struct kiocb *iocb, struct iov_iter *iter)			\
{											\
	return tag##_io(iocb, iter, false);						\
}											\
static ssize_t tag##_write(struct kiocb *iocb, struct iov_iter *iter)			\
{											\
	return tag##_io(iocb, iter, true);						\
}											\
static int tag##_authorize(struct file *file, unsigned int cmd)				\
{											\
	int action = bk_file_command(cmd);						\
	fmode_t mode = 0;								\
	u16 unused;									\
	int ret;									\
											\
	if (action < 0)									\
		return action;								\
	if (action == BK_FILE_GET_VALUE)							\
		mode = FMODE_READ;							\
	if (action == BK_FILE_SET_VALUE)							\
		mode = FMODE_WRITE;							\
	ret = bk_file_admit(file, mode);						\
	if (ret)									\
		return ret;								\
	ret = tag##_grant(action, &unused);						\
	return ret ?: action;								\
}											\
static long tag##_ioctl(struct file *file, unsigned int cmd, unsigned long arg)		\
{											\
	int action = tag##_authorize(file, cmd);						\
											\
	if (action < 0)									\
		return action;								\
	return handle(file->private_data, action, (void __user *)arg);			\
}											\
static const struct file_operations tag##_fops = {					\
	.owner = THIS_MODULE,								\
	.open = tag##_open,								\
	.release = bk_file_release,							\
	.read_iter = tag##_read,							\
	.write_iter = tag##_write,							\
	.unlocked_ioctl = tag##_ioctl,							\
	BK_FILE_COMPAT									\
};											\
static struct bk_misc *tag##_register(void)						\
{											\
	u16 unused;									\
	int ret = tag##_grant(BK_FILE_REGISTER, &unused);				\
											\
	return ret ? ERR_PTR(ret) : bk_misc_publish(#tag, &tag##_fops);			\
}

#endif /* _LINUX_BLOOD_FILES_H */
