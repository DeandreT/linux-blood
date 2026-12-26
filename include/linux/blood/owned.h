/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_OWNED_H
#define _LINUX_BLOOD_OWNED_H

#include <linux/blood/abi.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#define BK_ROLE_OWNED		13
#define BK_OWN_BOX		0xc0
#define BK_OWN_VECTOR		0xc1
#define BK_OWN_BYTES		0xc2
#define BK_OWN_RESERVE		0xc3
#define BK_OWN_APPEND		0xc4
#define BK_OWN_READ		0xc5
#define BK_OWN_WRITE		0xc6
#define BK_OWN_LENGTH		0xc7
#define BK_OWN_CAPACITY		0xc8
#define BK_OWN_RELEASE		0xc9
#define BK_OWN_LIMIT		256
#define BK_OWN_ALLOW(op)	BIT((op) - BK_OWN_BOX)

/* The owner stays at a stable address through the last invocation. */
struct bk_owned {
	struct mutex lock;
	void *data;
	u16 length;
	u16 capacity;
	u8 kind;
	bool closed;
	u64 sequence;
	u64 active;
	struct bk_grant *current_grant;
#ifdef CONFIG_SAMPLE_BLOOD_OWNED_KUNIT_TEST
	bool fail_alloc;
	unsigned int releases;
#endif
};

/* Stack-local, native only. The caller holds owner->lock from begin to end. */
struct bk_grant {
	struct bk_owned *owner;
	u64 sequence;
	unsigned long rights;
	bool created;
	bool released;
};

static inline void bk_owned_init(struct bk_owned *owner)
{
	*owner = (struct bk_owned){};
	mutex_init(&owner->lock);
}

static inline int bk_owned_begin(struct bk_owned *owner, struct bk_grant *grant,
				 unsigned long rights)
{
	lockdep_assert_held(&owner->lock);
	if (owner->closed)
		return -ESHUTDOWN;
	if (owner->active)
		return -EBUSY;
	if (owner->sequence == U64_MAX)
		return -EOVERFLOW;
	owner->active = ++owner->sequence;
	owner->current_grant = grant;
	*grant = (struct bk_grant) {
		.owner = owner,
		.sequence = owner->active,
		.rights = rights,
	};
	return 0;
}

static inline void bk_owned_drop(struct bk_owned *owner)
{
	lockdep_assert_held(&owner->lock);
	if (!owner->data)
		return;
	kfree(owner->data);
	owner->data = NULL;
	owner->length = 0;
	owner->capacity = 0;
	owner->kind = 0;
#ifdef CONFIG_SAMPLE_BLOOD_OWNED_KUNIT_TEST
	owner->releases++;
#endif
}

static inline int bk_owned_end(struct bk_owned *owner, struct bk_grant *grant,
			       int status)
{
	lockdep_assert_held(&owner->lock);
	if (!owner->active || owner->current_grant != grant ||
	    grant->owner != owner || grant->sequence != owner->active)
		return -ESTALE;
	if (status && grant->created)
		bk_owned_drop(owner);
	owner->active = 0;
	owner->current_grant = NULL;
	grant->owner = NULL;
	return status;
}

/* Stop new callback sources before close; drain them before freeing owner. */
static inline void bk_owned_close(struct bk_owned *owner)
{
	guard(mutex)(&owner->lock);
	owner->closed = true;
	bk_owned_drop(owner);
}

static inline int bk_owned_grow(struct bk_owned *owner, u8 kind, u32 capacity)
{
	size_t width = kind == BK_OWN_BYTES ? sizeof(u8) : sizeof(u16);
	void *data;

	if (!capacity || capacity > BK_OWN_LIMIT)
		return -ERANGE;
	if (capacity <= owner->capacity)
		return 0;
#ifdef CONFIG_SAMPLE_BLOOD_OWNED_KUNIT_TEST
	if (owner->fail_alloc)
		return -ENOMEM;
#endif
	data = krealloc_array(owner->data, capacity, width, GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	owner->data = data;
	owner->capacity = capacity;
	return 0;
}

/* The bus/entry dispatcher must first authorize the phase and continuation. */
static inline int bk_owned_apply(struct bk_owned *owner, struct bk_grant *grant,
				 const struct bk_request *req)
{
	u32 arg = req->arg;
	u32 index;
	int ret;

	lockdep_assert_held(&owner->lock);
	if (!owner->active || owner->current_grant != grant ||
	    grant->owner != owner || grant->sequence != owner->active ||
	    grant->released || owner->closed)
		return -ESTALE;
	if (req->role != BK_ROLE_OWNED || req->saved || !req->resume ||
	    req->op < BK_OWN_BOX || req->op > BK_OWN_RELEASE || arg > 0xffffff)
		return -EPROTO;
	if (!(grant->rights & BK_OWN_ALLOW(req->op)))
		return -EACCES;

	if (req->op <= BK_OWN_BYTES) {
		if (owner->data)
			return -EEXIST;
		if (req->op == BK_OWN_BOX && arg > U16_MAX)
			return -ERANGE;
		ret = bk_owned_grow(owner, req->op, req->op == BK_OWN_BOX ? 1 : arg);
		if (ret)
			return ret;
		grant->created = true;
		owner->kind = req->op;
		if (req->op == BK_OWN_BOX) {
			*(u16 *)owner->data = arg;
			owner->length = 1;
		}
		return 0;
	}
	if (!owner->data)
		return -ENOENT;

	switch (req->op) {
	case BK_OWN_RESERVE:
		if (owner->kind == BK_OWN_BOX)
			return -EOPNOTSUPP;
		return bk_owned_grow(owner, owner->kind, arg);
	case BK_OWN_APPEND:
		if (owner->kind == BK_OWN_BOX)
			return -EOPNOTSUPP;
		if (owner->length == owner->capacity)
			return -ENOSPC;
		index = owner->length;
		break;
	case BK_OWN_READ:
		if (arg >= owner->length)
			return -ERANGE;
		if (owner->kind == BK_OWN_BYTES)
			return ((u8 *)owner->data)[arg];
		return ((u16 *)owner->data)[arg];
	case BK_OWN_WRITE:
		index = arg >> 16;
		if (index >= owner->length)
			return -ERANGE;
		arg &= U16_MAX;
		break;
	case BK_OWN_LENGTH:
		return arg ? -EPROTO : owner->length;
	case BK_OWN_CAPACITY:
		return arg ? -EPROTO : owner->capacity;
	case BK_OWN_RELEASE:
		if (arg)
			return -EPROTO;
		bk_owned_drop(owner);
		grant->released = true;
		return 0;
	default:
		return -EPROTO;
	}

	if (owner->kind == BK_OWN_BYTES) {
		if (arg > U8_MAX)
			return -ERANGE;
		((u8 *)owner->data)[index] = arg;
	} else {
		if (arg > U16_MAX)
			return -ERANGE;
		((u16 *)owner->data)[index] = arg;
	}
	if (req->op == BK_OWN_APPEND)
		owner->length++;
	return 0;
}

#endif /* _LINUX_BLOOD_OWNED_H */
