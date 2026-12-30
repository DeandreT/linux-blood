/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_POLL_MAILBOX_PROMOTE_H
#define BLOOD_POLL_MAILBOX_PROMOTE_H

#include <linux/blood/abi.h>

#define MAIL_SCOPE	0xe9
#define MAIL_CLASSES	0xf0
#define MAIL_ROLE	1

static int mail_dispatch(u16 *classes, const struct bk_call *call,
			 const struct bk_request *req)
{
	if (!call->pc && bk_match(req, MAIL_CLASSES, MAIL_ROLE, 1, 0))
		return *classes;
	if (call->pc == 1 && req->op == BK_OP_FINISH && req->arg <= 1)
		return 0;
	return -EPROTO;
}

extern u64 bk_mail_promote_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(mail_decide, bk_mail_promote_v1, mail_dispatch, u16)

/* The caller holds the same full slot from classification through wake. */
static int mail_commit_locked(struct bk_mailbox *box, u32 word, s32 decision,
			      u32 *displaced)
{
	struct bk_mail_slot *slot = box->slot;
	__poll_t mask;

	lockdep_assert_held(&box->lock);
	if (!decision)
		return -ENOSPC;
	if (decision != 1 || bk_mail_ready(BK_MAIL_FULL, slot->word) != 1)
		return -EPROTO;
	mask = bk_mail_decode(BK_MAIL_FULL, bk_mail_ready(BK_MAIL_FULL, word));
	if (!(mask & EPOLLPRI))
		return -EPROTO;

	*displaced = slot->word;
	slot->word = word;
	wake_up_interruptible_poll(&slot->wait, mask);
	return 0;
}

/* Separate from inbox_put: never insert into an empty slot or lose a word. */
static int inbox_promote(struct bk_mailbox *box, u32 word, u32 *displaced)
{
	u16 classes;
	s32 decision;
	int ret;

	guard(mutex)(&box->lock);
	if (!box->slot)
		return -ENODEV;
	if (!box->slot->full)
		return -EAGAIN;
	classes = ((box->slot->word >> 24) << 8) | (word >> 24);
	ret = mail_decide(&classes, MAIL_SCOPE, MAIL_SCOPE, 0, &decision);
	if (ret)
		return ret;
	return mail_commit_locked(box, word, decision, displaced);
}
#endif
