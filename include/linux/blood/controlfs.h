/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_CONTROLFS_H
#define _LINUX_BLOOD_CONTROLFS_H

#include <linux/blood/abi.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#ifdef BK_CONTROL_TEST
#include <linux/completion.h>
#include <linux/jiffies.h>

/* Optional per-instance rendezvous inside a filesystem-protected read. */
struct bk_control_gate {
	struct completion reading;
	struct completion resume;
	struct completion closed;
};
#endif

#define BK_CONTROL_ID	0x94
#define BK_CONTROL_ROLE	20
#define BK_CONTROL_BASE	0xf0

enum bk_control_channel {
	BK_DEBUG_OPEN,
	BK_TEXT_READ,
	BK_TEXT_INPUT,
	BK_BINARY_READ,
	BK_BINARY_INPUT,
	BK_SUMMARY,
	BK_CHILD,
	BK_ATTR_READ,
	BK_ATTR_INPUT,
};

struct bk_control {
	struct mutex lock;
	bool live;
	bool revoked;
	u16 value;
#ifdef BK_CONTROL_TEST
	struct bk_control_gate *gate;
#endif
};

struct bk_transaction {
	struct bk_control *control;
	enum bk_control_channel channel;
	u16 source;
};

/* Only synthetic kernel callers may operate these demonstration nodes. */
static inline bool bk_control_caller(void)
{
	return (current->flags & PF_KTHREAD) && !current->mm;
}

/* One to five digits and at most one trailing newline; never parse a prefix. */
static inline int bk_control_parse(const char *buf, size_t count, u16 *value)
{
	unsigned int n = 0;
	size_t i;

	if (!count || count > 6)
		return -EINVAL;
	if (buf[count - 1] == '\n')
		count--;
	if (!count || count > 5)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		if (buf[i] < '0' || buf[i] > '9')
			return -EINVAL;
		n = n * 10 + buf[i] - '0';
	}
	if (n > 65535)
		return -ERANGE;
	*value = n;
	return 0;
}

static inline int bk_control_dispatch(struct bk_transaction *tx, const struct bk_call *call,
				      const struct bk_request *req)
{
	u8 op = BK_CONTROL_BASE + tx->channel;
	u64 tag = (u64)op << 56 | (u64)BK_CONTROL_ROLE << 48;
	s32 value = bk_value(req);

	lockdep_assert_held(&tx->control->lock);
	if (tx->control->revoked)
		return -ENODEV;
	if (call->bus != BK_CONTROL_ID || call->entry != BK_CONTROL_ID ||
	    call->channel != tx->channel || call->saved)
		return -EPROTO;
	if (!call->pc && !call->reply && bk_match(req, op, BK_CONTROL_ROLE, 1, 0))
		return tx->source;
	if (call->pc != 1 || call->reply != (tag | tx->source) ||
	    req->op != BK_OP_FINISH || value < 0)
		return -EPROTO;
	if (tx->channel <= BK_SUMMARY) {
		if (value > 4095)
			return -EPROTO;
	} else if (value < 2 || value > 60000) {
		return -EPROTO;
	}
	if (tx->channel != BK_DEBUG_OPEN && tx->channel != BK_CHILD && value != tx->source)
		return -EPROTO;
	return 0;
}

/* One direct policy call site per consumer. No operation address on the wire. */
extern u64 BK_CONTROL_POLICY(u64 event, u64 reply);
BK_DEFINE_RUNNER(bk_control_run, BK_CONTROL_POLICY, bk_control_dispatch, struct bk_transaction)

static inline int bk_control_apply(struct bk_control *c, enum bk_control_channel channel,
				   u16 input)
{
	struct bk_transaction tx = { .control = c, .channel = channel };
	bool opening = channel == BK_DEBUG_OPEN || channel == BK_CHILD;
	bool writing = channel == BK_TEXT_INPUT || channel == BK_BINARY_INPUT ||
		       channel == BK_ATTR_INPUT;
	s32 value;
	int ret;

	if ((unsigned int)channel > BK_ATTR_INPUT ||
	    (channel <= BK_SUMMARY) != BK_CONTROL_DEBUG || (opening && input > 1))
		return -EPROTO;
#ifdef BK_CONTROL_TEST
	if (c->gate && !opening && !writing) {
		complete(&c->gate->reading);
		if (!wait_for_completion_timeout(&c->gate->resume, msecs_to_jiffies(3000)))
			return -ETIMEDOUT;
	}
#endif
	guard(mutex)(&c->lock);
	if (c->revoked)
		return -ENODEV;
	if (opening == c->live)
		return opening ? -EALREADY : -ENODEV;
	tx.source = opening || writing ? input : c->value;
	ret = bk_control_run(&tx, BK_CONTROL_ID, BK_CONTROL_ID, channel, &value);
	if (ret)
		return ret;
	/* Only a validated terminal result can publish or replace state. */
	if (opening || writing)
		c->value = value;
	c->live = true;
	return value;
}

static inline int bk_control_init(struct bk_control *c, u16 kind)
{
	mutex_init(&c->lock);
	c->live = false;
	c->revoked = false;
#ifdef BK_CONTROL_TEST
	c->gate = NULL;
#endif
	return bk_control_apply(c, BK_CONTROL_DEBUG ? BK_DEBUG_OPEN : BK_CHILD, kind);
}

static inline void bk_control_close(struct bk_control *c)
{
	guard(mutex)(&c->lock);
	c->revoked = true;
	c->live = false;
#ifdef BK_CONTROL_TEST
	if (c->gate)
		complete(&c->gate->closed);
#endif
}

#endif /* _LINUX_BLOOD_CONTROLFS_H */
