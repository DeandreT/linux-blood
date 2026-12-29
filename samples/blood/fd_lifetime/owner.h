/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_SAMPLE_FD_LIFETIME_H
#define BLOOD_SAMPLE_FD_LIFETIME_H

#include <linux/anon_inodes.h>
#include <linux/bitmap.h>
#include <linux/blood/abi.h>
#include <linux/blood/tcg_guest.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/init_task.h>
#include <linux/sched.h>
#include <linux/uio.h>

#define OFFER_SCOPE	0xc9
#define OFFER_ROLE	73
#define OFFER_RESERVE	0xf0
#define OFFER_INSTALL	0xf1
#define OFFER_READ	0xf2
#define OFFER_CLOSE	0xf3
#define OFFER_DISCARD	0xf4

/* open_fds covers both occupied slots and unpublished reservations.
 * Inspect only table metadata; never acquire or inspect an inherited file.
 */
static bool offer_empty(struct files_struct *table, bool shared)
{
	struct fdtable *fdt;
	bool ok;
	int refs;

	if (!table || table != current->files || (table == &init_files) != shared)
		return false;
	spin_lock(&table->file_lock);
	refs = atomic_read(&table->count);
	fdt = files_fdtable(table);
	ok = (shared ? refs > 1 : refs == 1) && !table->resize_in_progress &&
	     fdt == &table->fdtab && fdt->max_fds == NR_OPEN_DEFAULT &&
	     bitmap_empty(fdt->open_fds, fdt->max_fds);
	spin_unlock(&table->file_lock);
	return ok;
}

/* Only the ephemeral case worker calls this, once, before any fd action. */
static int offer_isolate(void)
{
	int ret;

	if (!(current->flags & PF_KTHREAD) || current->mm || in_atomic() ||
	    irqs_disabled() || !bk_tcg_guest() || !offer_empty(current->files, true))
		return -EPERM;
	ret = unshare_files();
	if (ret)
		return ret;
	return offer_empty(current->files, false) ? 0 : -EPERM;
}

struct offer {
	struct task_struct *worker;
	struct files_struct *table;
	struct file *pin;
	int slot;
	bool installed, ended, release_order_ok;
	u8 tag, payload, observed, phase;
	u64 reply;
	unsigned int reservations, abandons, creates, installs, lookups;
	unsigned int reads, closes, releases;
};

static ssize_t offer_read_iter(struct kiocb *io, struct iov_iter *to)
{
	struct offer *o = io->ki_filp->private_data;

	if (current != o->worker || io->ki_filp != o->pin || !o->installed ||
	    o->phase != 2 || o->reads || io->ki_pos || !iov_iter_is_kvec(to) ||
	    iov_iter_rw(to) != READ || iov_iter_count(to) != 1)
		return -EPROTO;
	if (copy_to_iter(&o->payload, 1, to) != 1)
		return -EIO;
	io->ki_pos++;
	o->reads++;
	return 1;
}

static int offer_release(struct inode *inode, struct file *file)
{
	struct offer *o = file->private_data;

	o->release_order_ok = current == o->worker && current->files == o->table &&
			      o->ended && o->slot == -1 && !o->installed && file == o->pin;
	o->releases++;
	return 0;
}

static const struct file_operations offer_ops = {
	.read_iter = offer_read_iter,
	.release = offer_release,
};

static int offer_begin(struct offer *o)
{
	struct file *file;
	int slot;

	/* Exclusive upper bound one; no table expansion or limit changes. */
	slot = __get_unused_fd_flags(0, 1);
	if (slot < 0)
		return slot;
	o->slot = slot;
	o->reservations++;
	file = anon_inode_getfile("[blood-offer]", &offer_ops, o, O_RDONLY);
	if (IS_ERR(file))
		return PTR_ERR(file);
	o->pin = file;
	o->creates++;
	return o->tag;
}

static int offer_read_byte(struct offer *o)
{
	struct file *file = fget(o->slot);
	loff_t pos = 0;
	ssize_t n;
	u8 byte = 0;

	if (!file)
		return -EBADF;
	o->lookups++;
	n = file == o->pin ? kernel_read(file, &byte, 1, &pos) : -ESTALE;
	fput(file);
	if (n < 0)
		return n;
	if (n != 1 || pos != 1)
		return -EIO;
	o->observed = byte;
	return byte;
}

/* No other publisher, task or file consumer. Close consumes the installed
 * reference even on flush failure. The original pin always drops last.
 */
static int offer_end(struct offer *o)
{
	int ret = 0;

	if (o->ended)
		return 0;
	o->ended = true;
	if (o->installed) {
		ret = close_fd(o->slot);
		o->closes++;
		o->installed = false;
	} else if (o->slot >= 0) {
		put_unused_fd(o->slot);
		o->abandons++;
	}
	o->slot = -1;
	if (o->pin) {
		__fput_sync(o->pin);
		o->pin = NULL;
	}
	return ret;
}

static int offer_dispatch(struct offer *o, const struct bk_call *c,
			  const struct bk_request *r)
{
	int ret;

	if (current != o->worker || current->files != o->table ||
	    atomic_read(&o->table->count) != 1 || in_atomic() || irqs_disabled())
		return -EPERM;
	if (c->entry != OFFER_SCOPE || c->bus != OFFER_SCOPE || c->channel ||
	    c->saved || c->pc != o->phase || c->reply != o->reply)
		return -EPROTO;
	if (o->ended)
		return o->phase == 4 && bk_match(r, BK_OP_FINISH, 0, 0, o->observed) ?
			0 : -ESTALE;

	switch (o->phase) {
	case 0:
		if (!bk_match(r, OFFER_RESERVE, OFFER_ROLE, 1, 0))
			return -EPROTO;
		ret = offer_begin(o);
		break;
	case 1:
		if (bk_match(r, OFFER_DISCARD, OFFER_ROLE, 5, 0)) {
			ret = offer_end(o);
			break;
		}
		if (!bk_match(r, OFFER_INSTALL, OFFER_ROLE, 2, 0))
			return -EPROTO;
		fd_install(o->slot, get_file(o->pin));
		o->installed = true;
		o->installs++;
		ret = 0;
		break;
	case 2:
		if (!bk_match(r, OFFER_READ, OFFER_ROLE, 3, 0))
			return -EPROTO;
		ret = offer_read_byte(o);
		break;
	case 3:
		if (!bk_match(r, OFFER_CLOSE, OFFER_ROLE, 4, 0))
			return -EPROTO;
		ret = offer_end(o);
		if (!ret)
			ret = o->observed;
		break;
	default:
		return -EPROTO;
	}
	if (ret >= 0) {
		o->phase = r->resume;
		o->reply = (u64)r->op << 56 | (u64)r->role << 48 | (u32)ret;
	}
	return ret;
}

extern u64 bk_fd_parity_v1(u64 event, u64 reply);
extern u64 bk_fd_floor_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(offer_parity, bk_fd_parity_v1, offer_dispatch, struct offer)
BK_DEFINE_RUNNER(offer_floor, bk_fd_floor_v1, offer_dispatch, struct offer)

static int offer_start(struct offer *o, u8 tag, u8 payload)
{
	if (!offer_empty(current->files, false))
		return -EPERM;
	*o = (struct offer) {
		.worker = current, .table = current->files, .slot = -1,
		.tag = tag, .payload = payload,
	};
	return 0;
}

static int offer_run(struct offer *o, bool parity, u8 tag, u8 payload, s32 *out)
{
	s32 answer;
	int ret, cleanup;

	ret = offer_start(o, tag, payload);
	if (ret)
		return ret;
	if (parity)
		ret = offer_parity(o, OFFER_SCOPE, OFFER_SCOPE, 0, &answer);
	else
		ret = offer_floor(o, OFFER_SCOPE, OFFER_SCOPE, 0, &answer);
	cleanup = offer_end(o);
	if (cleanup || o->creates != o->releases || (o->creates && !o->release_order_ok) ||
	    !offer_empty(o->table, false))
		return cleanup ?: -EIO;
	if (!ret)
		*out = answer;
	return ret;
}
#endif
