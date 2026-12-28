/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BLOOD_RECORDS_H
#define _BLOOD_RECORDS_H

#include <linux/blood/abi.h>
#include <linux/kref.h>
#include <linux/mutex.h>

#define RV_ID 0xaa
#define RV_ROLE 42
#define RV_LIMIT 16
#define RV_IDS 64
#define RV_RIGHT(op) BIT((op) - RV_RESERVE)

enum rv_op {
	RV_RESERVE = 0xf0, RV_OFFER, RV_PUSH, RV_INSERT, RV_REMOVE, RV_DISCARD,
	RV_RETAIN, RV_DRAIN, RV_TRUNCATE, RV_SLICE, RV_GET, RV_END,
	RV_EDIT, RV_PIN, RV_UNPIN, RV_PEEK,
};

struct rv_record {
	struct kref ref;
	struct rv_owner *owner;
	u16 value;
	u8 tag, id;
};

struct rv_owner {
	struct mutex lock;
	struct rv_record **items;
	struct rv_record *offer, *pin;
	struct rv_scope *borrower;
	u16 generation;
	u8 len, capacity;
	bool closed;
	/* Private fixture diagnostics and one-shot pre-allocation controls. */
	bool deny_array, deny_record;
	unsigned int created, finals, drops[RV_IDS], refused, accepted;
};

struct rv_range {
	struct rv_owner *owner;
	u16 generation;
	u8 start, count;
};

struct rv_scope {
	struct rv_owner *owner;
	struct rv_range slice;
	u16 rights;
	u8 channel;
	bool issued;
};

int rv_init(struct rv_owner *v);
int rv_close(struct rv_owner *v);
int rv_validate(struct rv_owner *v, const struct rv_range *range);
void rv_expire(struct rv_scope *scope);
int rv_dispatch(struct rv_scope *scope, const struct bk_call *call,
		const struct bk_request *r);

/* Bind by direct symbol so the normal caller/leaf check stays applicable. */
#define RV_BIND(name, leaf)							\
extern u64 leaf(u64 event, u64 reply);						\
BK_DEFINE_RUNNER(name##_run, leaf, rv_dispatch, struct rv_scope)			\
static int name(struct rv_owner *v, u8 channel, u16 rights, s32 *out)		\
{										\
	struct rv_scope scope = { .owner = v, .channel = channel, .rights = rights }; \
	int ret;								\
										\
	guard(mutex)(&v->lock);							\
	if (v->closed)								\
		return -ESHUTDOWN;						\
	ret = name##_run(&scope, RV_ID, RV_ID, channel, out);			\
	rv_expire(&scope);							\
	return ret;								\
}
#endif
