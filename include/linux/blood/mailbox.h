/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_MAILBOX_H
#define _LINUX_BLOOD_MAILBOX_H

#include <linux/anon_inodes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>

/* Single private file. The sleepable owner outlives synchronous final put.
 * Only use with POLLFREE-aware tables; never install a descriptor. Table
 * callbacks must not reacquire the owner mutex. No producer in IRQ context.
 */
struct bk_mail_slot {
	wait_queue_head_t wait;
	u32 word;
	bool full;
};

struct bk_mailbox {
	struct mutex lock;
	struct bk_mail_slot *slot;
	unsigned int reclaimed;
	unsigned int released;
};

enum bk_mail_state { BK_MAIL_EMPTY, BK_MAIL_FULL, BK_MAIL_GONE };

static inline __poll_t bk_mail_decode(enum bk_mail_state state, u32 verdict)
{
	if (state == BK_MAIL_EMPTY && !verdict)
		return 0;
	if (state == BK_MAIL_FULL && (verdict == 1 || verdict == 2))
		return EPOLLIN | EPOLLRDNORM | (verdict == 2 ? EPOLLPRI : 0);
	if (state == BK_MAIL_GONE && verdict == 3)
		return EPOLLHUP;
	return EPOLLERR;
}

/* Called once before exposing the owner, with cleanup already armed. */
static inline int bk_mail_prepare(struct bk_mailbox *box)
{
	struct bk_mail_slot *slot = kzalloc(sizeof(*slot), GFP_KERNEL);

	if (!slot)
		return -ENOMEM;
	init_waitqueue_head(&slot->wait);
	box->slot = slot;
	return 0;
}

static inline int bk_mail_take(struct bk_mailbox *box, u32 *word)
{
	guard(mutex)(&box->lock);
	if (!box->slot)
		return -ENODEV;
	if (!box->slot->full)
		return -EAGAIN;
	*word = box->slot->word;
	box->slot->word = 0;
	box->slot->full = false;
	return 0;
}

/* Serial owner teardown. Unpublish under the registration lock, then
 * detach synchronously and let prior RCU readers leave before reclaim.
 */
static inline void bk_mail_revoke(struct bk_mailbox *box)
{
	struct bk_mail_slot *slot;

	scoped_guard(mutex, &box->lock) {
		slot = box->slot;
		box->slot = NULL;
	}
	if (!slot)
		return;
	wake_up_pollfree(&slot->wait);
	synchronize_rcu();
	kfree(slot);
	box->reclaimed++;
}

static inline int bk_mail_release(struct inode *inode, struct file *file)
{
	struct bk_mailbox *box = file->private_data;

	bk_mail_revoke(box);
	file->private_data = NULL;
	box->released++;
	return 0;
}

/* Both readiness and wake selection call the same named scalar export.
 * No poll table, wait entry or native mask crosses this boundary.
 */
#define BK_DEFINE_MAILBOX(tag, policy)						\
extern u32 policy(u32 state, u32 word);						\
static __poll_t tag##_poll(struct file *file, poll_table *pt)			\
{										\
	struct bk_mailbox *box = file->private_data;				\
	struct bk_mail_slot *slot;						\
	enum bk_mail_state state;						\
										\
	guard(mutex)(&box->lock);						\
	slot = box->slot;							\
	if (!slot)								\
		return bk_mail_decode(BK_MAIL_GONE, policy(BK_MAIL_GONE, 0));	\
	poll_wait(file, &slot->wait, pt);					\
	state = slot->full ? BK_MAIL_FULL : BK_MAIL_EMPTY;			\
	return bk_mail_decode(state, policy(state, slot->word));			\
}										\
static int tag##_put_locked(struct bk_mailbox *box, u32 word)			\
{										\
	struct bk_mail_slot *slot = box->slot;					\
	__poll_t mask;								\
										\
	lockdep_assert_held(&box->lock);					\
	if (!slot)								\
		return -ENODEV;							\
	if (slot->full)								\
		return -ENOSPC;							\
	mask = bk_mail_decode(BK_MAIL_FULL, policy(BK_MAIL_FULL, word));		\
	if (mask == EPOLLERR)							\
		return -EPROTO;							\
	slot->word = word;							\
	slot->full = true;							\
	wake_up_interruptible_poll(&slot->wait, mask);				\
	return 0;								\
}										\
static int tag##_put(struct bk_mailbox *box, u32 word)				\
{										\
	guard(mutex)(&box->lock);						\
	return tag##_put_locked(box, word);					\
}										\
static const struct file_operations tag##_fops = {				\
	.owner = THIS_MODULE,							\
	.poll = tag##_poll,							\
	.release = bk_mail_release,						\
}

#endif /* _LINUX_BLOOD_MAILBOX_H */
