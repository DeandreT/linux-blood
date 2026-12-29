/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_LIFECYCLE_H
#define _LINUX_BLOOD_LIFECYCLE_H

#include <linux/blood/owned.h>
#include <linux/xarray.h>

#define BK_LIFE_ID 0xa8
#define BK_LIFE_ROLE 40

enum bk_life_phase {
	BKL_INIT, BKL_DEFAULT, BKL_OTHER, BKL_INVALID, BKL_EXIT,
	BKL_EMPTY, BKL_PRIVATE, BKL_PUBLISHED, BKL_ALTERNATE_INIT,
};

enum bk_life_op {
	BKL_VECTOR = 0xf0, BKL_RESERVE, BKL_PUSH, BKL_REPLACE, BKL_PUBLISH,
	BKL_GET, BKL_LEN, BKL_UNPUBLISH, BKL_RELEASE,
};

enum bk_life_state { BKL_NEW, BKL_LIVE, BKL_DEAD };

/* Stable from prepare through return of the last caller. No external entry. */
struct bk_life {
	struct bk_owned vector;
	struct xarray registry;
	enum bk_life_state state;
	const void *binding;
#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
	enum bk_life_op fault;
	unsigned int publishes, revokes, drops, clears, fallbacks;
	u8 rollback;
	int cleanup;
#endif
};

static inline void bk_life_prepare(struct bk_life *s)
{
	*s = (struct bk_life){};
	bk_owned_init(&s->vector);
	xa_init(&s->registry);
}

static inline bool bk_life_registered(struct bk_life *s)
{
	return xa_load(&s->registry, 0) == &s->vector;
}

/* No grant survives an operation. Completed operations belong to the
 * enclosing lifecycle, even if a later operation fails. This leaves the
 * partially built vector available to the separate author rollback call.
 */
static inline int bk_life_apply(struct bk_life *s, u8 op, u32 arg)
{
	struct bk_request req = {
		.op = op, .role = BK_ROLE_OWNED, .resume = 1, .arg = arg,
	};
	struct bk_grant grant;
	int ret, end;

	ret = bk_owned_begin(&s->vector, &grant, BK_OWN_ALLOW(op));
	if (ret)
		return ret;
#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
	if ((op == BK_OWN_VECTOR && s->fault == BKL_VECTOR) ||
	    (op == BK_OWN_RESERVE && s->fault == BKL_RESERVE)) {
		s->fault = 0;
		s->vector.fail_alloc = true;
	}
#endif
	ret = bk_owned_apply(&s->vector, &grant, &req);
#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
	s->vector.fail_alloc = false;
#endif
	end = bk_owned_end(&s->vector, &grant, ret < 0 ? ret : 0);
	return end ?: ret;
}

static inline int bk_life_dispatch(struct bk_life *s, const struct bk_call *call,
				   const struct bk_request *r)
{
	struct bk_owned *v = &s->vector;
	u8 phase = call->channel;
	bool build = phase == BKL_INIT || phase == BKL_ALTERNATE_INIT;
	bool view = phase >= BKL_DEFAULT && phase <= BKL_INVALID;
	bool closing = phase >= BKL_EXIT && phase <= BKL_PUBLISHED;
	bool registered;
	int ret;

	lockdep_assert_held(&v->lock);
	if (call->entry != BK_LIFE_ID || call->bus != BK_LIFE_ID || call->saved ||
	    call->pc >= BK_MAX_STEPS || (!build && !view && !closing))
		return -EPROTO;
	if (v->closed || (build && s->state != BKL_NEW) ||
	    (view && s->state != BKL_LIVE) ||
	    (phase == BKL_EXIT && s->state != BKL_LIVE) ||
	    (phase >= BKL_EMPTY && phase <= BKL_PUBLISHED && s->state != BKL_NEW))
		return -ESHUTDOWN;
	registered = bk_life_registered(s);
	if (r->op == BK_OP_FINISH) {
		if (view)
			return registered && call->pc ? 0 : -EPROTO;
		if (r->arg)
			return -EPROTO;
		if (build)
			return registered && v->length ? 0 : -EPROTO;
		return !registered && !v->data ? 0 : -EPROTO;
	}
	if (r->role != BK_LIFE_ROLE || r->saved || r->resume != call->pc + 1 ||
	    r->resume >= BK_MAX_STEPS || r->arg > 0xffffff)
		return -EPROTO;
	if (build && (registered || r->op < BKL_VECTOR || r->op > BKL_PUBLISH))
		return -EACCES;
	if (view && (!registered || (r->op != BKL_GET && r->op != BKL_LEN)))
		return -EACCES;
	if (closing) {
		if (registered) {
			if (r->op != BKL_UNPUBLISH && !(phase == BKL_EXIT && r->op == BKL_GET))
				return -EACCES;
		} else if (r->op != BKL_RELEASE &&
			   !(r->op == BKL_REPLACE && !(r->arg & 0xffff))) {
			return -EACCES;
		}
	}
#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
	if (s->fault == r->op && r->op != BKL_VECTOR && r->op != BKL_RESERVE) {
		s->fault = 0;
		return -EIO;
	}
#endif
	switch (r->op) {
	case BKL_VECTOR:
		return bk_life_apply(s, BK_OWN_VECTOR, r->arg);
	case BKL_RESERVE:
		return bk_life_apply(s, BK_OWN_RESERVE, r->arg);
	case BKL_PUSH:
		return bk_life_apply(s, BK_OWN_APPEND, r->arg);
	case BKL_REPLACE:
		ret = bk_life_apply(s, BK_OWN_WRITE, r->arg);
#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
		if (!ret && closing)
			s->clears++;
#endif
		return ret;
	case BKL_PUBLISH:
		if (r->arg || !v->length)
			return -EINVAL;
		ret = xa_insert(&s->registry, 0, v, GFP_KERNEL);
#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
		if (!ret)
			s->publishes++;
#endif
		return ret;
	case BKL_GET:
		return bk_life_apply(s, BK_OWN_READ, r->arg);
	case BKL_LEN:
		return bk_life_apply(s, BK_OWN_LENGTH, r->arg);
	case BKL_UNPUBLISH:
		if (r->arg || xa_erase(&s->registry, 0) != v)
			return -EPROTO;
#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
		s->revokes++;
#endif
		return 0;
	case BKL_RELEASE:
		ret = bk_life_apply(s, BK_OWN_RELEASE, r->arg);
#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
		if (!ret)
			s->drops++;
#endif
		return ret;
	default:
		return -EPROTO;
	}
}

#ifdef CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST
struct bk_life_api {
	int (*activate)(struct bk_life *, bool, s32 *);
	int (*read)(struct bk_life *, u8, s32 *);
	int (*stop)(struct bk_life *);
};
#endif
#endif
