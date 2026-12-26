/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_REGISTRATION_H
#define _LINUX_BLOOD_REGISTRATION_H

#include <linux/blood/abi.h>
#include <linux/mutex.h>

#define BK_OP_STORE_STATE	0x90
#define BK_OP_LOAD_STATE	0x91
#define BK_ROLE_STATE		10

enum bk_phase {
	BK_PROBING,
	BK_LIVE,
	BK_REVOKED,
};

/* Embedded in stable per-device storage until all callback sources drain. */
struct bk_binding {
	struct mutex lock;
	enum bk_phase phase;
	u16 state;
	bool initialized;
};

static inline void bk_binding_init(struct bk_binding *b)
{
	mutex_init(&b->lock);
	b->phase = BK_PROBING;
	b->initialized = false;
	b->state = 0;
}

static inline int bk_binding_commit_locked(struct bk_binding *b)
{
	lockdep_assert_held(&b->lock);
	if (b->phase != BK_PROBING || !b->initialized)
		return -EPROTO;
	b->phase = BK_LIVE;
	return 0;
}

static inline int bk_binding_commit(struct bk_binding *b)
{
	guard(mutex)(&b->lock);
	return bk_binding_commit_locked(b);
}

/* Only the winner may drain sources and undo acquired resources. */
static inline bool bk_binding_revoke(struct bk_binding *b)
{
	guard(mutex)(&b->lock);
	if (b->phase == BK_REVOKED)
		return false;
	b->phase = BK_REVOKED;
	b->initialized = false;
	b->state = 0;
	return true;
}

/* The bus dispatcher first checks the device and its permitted callback. */
static inline int bk_binding_dispatch(struct bk_binding *b,
				      const struct bk_call *call,
				      const struct bk_request *req)
{
	lockdep_assert_held(&b->lock);
	if (b->phase == BK_REVOKED)
		return -ENODEV;
	if (call->pc || call->reply || call->saved || call->channel)
		return -EPROTO;

	if (call->entry == BK_ENTRY_PROBE) {
		if ((call->bus != BK_BUS_I2C && call->bus != BK_BUS_PLATFORM) ||
		    b->phase != BK_PROBING || b->initialized ||
		    !bk_match(req, BK_OP_STORE_STATE, BK_ROLE_STATE, 1,
			      (u16)req->arg))
			return -EPROTO;
		b->state = req->arg;
		b->initialized = true;
		return 0;
	}

	if (b->phase != BK_LIVE || !b->initialized)
		return -ENODEV;
	if (!((call->entry == BK_ENTRY_WORK && call->bus == BK_BUS_PLATFORM) ||
	      (call->entry == BK_ENTRY_READ_TEMP && call->bus == BK_BUS_I2C)) ||
	    !bk_match(req, BK_OP_LOAD_STATE, BK_ROLE_STATE, 1, 0))
		return -EPROTO;
	return b->state;
}

#endif /* _LINUX_BLOOD_REGISTRATION_H */
