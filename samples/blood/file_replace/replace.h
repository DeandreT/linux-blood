/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_SAMPLE_REPLACE_H
#define BLOOD_SAMPLE_REPLACE_H

#include <linux/blood/abi.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uio.h>

#define REPLACE_MAX	256

/* The private caller serializes open/close and pins both the shell and
 * nonaliasing KVEC storage until the synchronous operation returns.
 */
struct replace_open {
	struct file file;
	struct mutex lock;
	u8 *bytes;
	size_t len, capacity;
	unsigned int allocations, frees;
};

struct replace_grant {
	u16 limit;
};

static int replace_dispatch(struct replace_grant *g, const struct bk_call *c,
			    const struct bk_request *r)
{
	if (c->entry != 0x91 || c->bus != 0x91 || c->channel != 9 || c->saved)
		return -EPROTO;
	if (c->pc == 1)
		return g->limit && c->reply == 0xf911000000000000ULL &&
		       bk_match(r, BK_OP_FINISH, 0, 0, 0) ? 0 : -EPROTO;
	if (c->pc || c->reply || !bk_match(r, 0xf9, 17, 1, r->arg))
		return -EPROTO;
	if (!r->arg || r->arg > REPLACE_MAX)
		return -ERANGE;
	g->limit = r->arg;
	return 0;
}

BK_DEFINE_RUNNER(replace_run, replace_step, replace_dispatch, struct replace_grant)

static void replace_init_open(struct replace_open *o)
{
	mutex_init(&o->lock);
	o->file.f_mode = FMODE_READ | FMODE_WRITE;
	o->file.private_data = o;
}

static void replace_free(struct replace_open *o)
{
	if (o->bytes) {
		kfree_sensitive(o->bytes);
		o->bytes = NULL;
		o->frees++;
	}
	o->capacity = 0;
}

static void replace_close(struct replace_open *o)
{
	o->file.private_data = NULL;
	o->len = 0;
	replace_free(o);
}

static int replace_check(struct replace_open *o, struct kiocb *io,
			 struct iov_iter *it, int direction)
{
	if (io->ki_filp != &o->file || o->file.private_data != o)
		return -EBADF;
	if (!(o->file.f_mode & (direction == WRITE ? FMODE_WRITE : FMODE_READ)))
		return -EBADF;
	if (io->ki_flags & IOCB_NOWAIT)
		return -EAGAIN;
	if (!iov_iter_is_kvec(it) || iov_iter_rw(it) != direction || io->ki_pos < 0)
		return -EINVAL;
	return 0;
}

/* available and refuse_growth are native fixture controls only. Reserve
 * against the full request even when little or no input is accessible.
 */
static ssize_t replace_write(struct replace_open *o, struct kiocb *io,
			     struct iov_iter *from, size_t available, bool refuse_growth)
{
	struct replace_grant g = {};
	size_t count = iov_iter_count(from);
	s32 value;
	int ret;

	ret = replace_check(o, io, from, WRITE);
	if (ret)
		return ret;
	ret = replace_run(&g, 0x91, 0x91, 9, &value);
	if (ret)
		return ret;
	if (count > g.limit)
		return -EMSGSIZE;

	guard(mutex)(&o->lock);
	o->len = 0;
	if (count > o->capacity) {
		/* A growing request has capacity < count <= 256. Like KVVec
		 * after clear, reserve up to 510 bytes without widening I/O.
		 */
		size_t capacity = max(o->capacity * 2, count);
		u8 *next = refuse_growth ? NULL : kmalloc(capacity, GFP_KERNEL);

		if (!next)
			return -ENOMEM;
		replace_free(o);
		o->bytes = next;
		o->capacity = capacity;
		o->allocations++;
	}
	if (count)
		o->len = copy_from_iter(o->bytes, min(count, available), from);
	io->ki_pos = 0;
	return o->len;
}

/* Owner-local readback. Never return the unused part of a reservation. */
static ssize_t replace_read(struct replace_open *o, struct kiocb *io, struct iov_iter *to)
{
	size_t copied;
	int ret;

	ret = replace_check(o, io, to, READ);
	if (ret)
		return ret;
	guard(mutex)(&o->lock);
	if (io->ki_pos >= o->len || !iov_iter_count(to))
		return 0;
	copied = copy_to_iter(o->bytes + io->ki_pos, o->len - io->ki_pos, to);
	io->ki_pos += copied;
	return copied;
}

#endif /* BLOOD_SAMPLE_REPLACE_H */
