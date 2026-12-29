/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_VIRTUAL_SCAN_H
#define BLOOD_VIRTUAL_SCAN_H

#include <linux/blood/abi.h>
#include <linux/blood/tcg_guest.h>
#include <linux/hardirq.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/vmalloc.h>

#define SCAN_SCOPE	0xc8
#define SCAN_ROLE	72
#define SCAN_BEGIN	0xf0
#define SCAN_NEXT	0xf1
#define SCAN_RELEASE	0xf2
#define SCAN_MORE	BIT(16)
#define SCAN_LIMIT	(3 * PAGE_SIZE)

static_assert(SCAN_LIMIT <= U16_MAX);

enum scan_image { EMPTY_RECORD, SPARSE_RECORD, LAST_BYTE, FULL_RECORD };
enum scan_fault { NO_FAULT, FAIL_ALLOC, FAIL_SECOND };

/* One synchronous stack owner, never shared. No borrowed page survives next. */
struct scan {
	struct task_struct *owner;
	struct bk_call expected;
	enum scan_image image;
	enum scan_fault fault;
	u8 *data;
	size_t length, offset;
	bool closed;
	unsigned int allocations, frees, borrows, returns, visits, injected;
	unsigned int used[3], bytes[3];
};

static void scan_close(struct scan *s)
{
	s->closed = true;
	if (s->data) {
		vfree(s->data);
		s->data = NULL;
		s->frees++;
	}
}

static int scan_begin(struct scan *s)
{
	if (!s->length || s->length > SCAN_LIMIT ||
	    (s->image == SPARSE_RECORD && s->length < 2 * PAGE_SIZE))
		return -ERANGE;
	if (s->fault == FAIL_ALLOC) {
		s->injected++;
		return -ENOMEM;
	}
	s->data = vzalloc(s->length);
	if (!s->data)
		return -ENOMEM;
	s->allocations++;

	/* Private record fixtures. Never seed allocator padding. */
	switch (s->image) {
	case EMPTY_RECORD:
		break;
	case SPARSE_RECORD:
		s->data[PAGE_SIZE - 1] = 0x80;
		s->data[PAGE_SIZE] = 0x01;
		s->data[2 * PAGE_SIZE - 1] = 0xff;
		break;
	case LAST_BYTE:
		s->data[s->length - 1] = 0x42;
		break;
	case FULL_RECORD:
		memset(s->data, 0x7f, s->length);
		break;
	}
	return 0;
}

static int scan_next(struct scan *s)
{
	const struct page *page;
	const u8 *bytes;
	unsigned int i, used = 0;
	size_t len;

	if (!s->data || s->offset >= s->length)
		return -ESTALE;
	len = min_t(size_t, PAGE_SIZE, s->length - s->offset);
	/* Only full fragments can precede this one. On x86-64 use the
	 * borrowed page's existing direct alias, never a second mapping.
	 */
	page = vmalloc_to_page(s->data + s->offset);
	if (!page)
		return -EFAULT;
	s->borrows++;
	bytes = page_address(page);
	if (s->fault == FAIL_SECOND && s->visits == 1) {
		s->injected++;
		s->returns++;
		return -EIO;
	}
	for (i = 0; i < len; i++)
		used += READ_ONCE(bytes[i]) != 0;
	s->returns++;

	s->bytes[s->visits] = len;
	s->used[s->visits++] = used;
	s->offset += len;
	return used | (s->offset < s->length ? SCAN_MORE : 0);
}

static int scan_dispatch(struct scan *s, const struct bk_call *c,
			 const struct bk_request *r)
{
	int ret;

	if (s->owner != current || !in_task() || irqs_disabled() || in_atomic())
		return -EPERM;
	if (c->entry != SCAN_SCOPE || c->bus != SCAN_SCOPE || c->channel)
		return -EPROTO;
	if (c->pc != s->expected.pc || c->saved != s->expected.saved ||
	    c->reply != s->expected.reply)
		return -ESTALE;
	if (s->closed) {
		if (c->pc != 3 || !bk_match(r, BK_OP_FINISH, 0, 0, c->saved))
			return -ESTALE;
		s->expected.pc++;
		return 0;
	}
	if (r->role != SCAN_ROLE || r->arg || r->saved > s->offset)
		return -EPROTO;
	if (!c->pc) {
		if (!bk_match(r, SCAN_BEGIN, SCAN_ROLE, 1, 0))
			return -EPROTO;
		ret = scan_begin(s);
	} else if (s->offset < s->length) {
		if (r->op != SCAN_NEXT || r->resume != 2)
			return -EPROTO;
		ret = scan_next(s);
	} else {
		if (r->op != SCAN_RELEASE || r->resume != 3)
			return -EPROTO;
		scan_close(s);
		ret = 0;
	}
	if (ret >= 0)
		bk_resume(&s->expected, r, ret);
	return ret;
}

/* The common runner publishes only an accepted terminal echo. */
#define DEFINE_SCAN(name, leaf)							\
	BK_DEFINE_RUNNER(name##_steps, leaf, scan_dispatch, struct scan)		\
	static int name(struct scan *s, s32 *out)				\
	{									\
		int ret = name##_steps(s, SCAN_SCOPE, SCAN_SCOPE, 0, out);	\
										\
		scan_close(s);							\
		return ret;							\
	}

#endif
