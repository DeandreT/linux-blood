// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/author_assert.h>
#include <linux/blood/collections.h>
#include <linux/blood/owned.h>
#include <linux/blood/tcg_guest.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>
#include <kunit/resource.h>

enum bka_op {
	BKA_OPEN = 0xf0, BKA_APPEND, BKA_GROW_FAULT, BKA_READ, BKA_CAPACITY,
	BKA_INSERT, BKA_REPLACE_FAULT, BKA_LOOKUP, BKA_CLEANUP,
};

/* Registered before the fixture action and retained through its release. */
struct bka_report {
	unsigned int calls, actions, drops, remaining;
	char message[160];
};

struct bka_fixture {
	struct bka_report *report;
	struct bk_owned bytes;
	struct bk_collection *index;
	bool acquired;
};

static void bka_release(void *data)
{
	struct bka_fixture *f = data;
	struct bka_report *r = f->report;

	r->actions++;
	if (f->index) {
		bk_collection_close(f->index);
		r->remaining = bk_collection_allocated(f->index);
		bk_collection_destroy(f->index);
		r->drops++;
	} else {
		bk_owned_close(&f->bytes);
		r->drops += f->bytes.releases;
	}
	mutex_destroy(&f->bytes.lock);
	kfree(f);
}

static int byte_op(struct bka_fixture *f, u8 op, u32 arg, bool inject)
{
	struct bk_owned *b = &f->bytes;
	struct bk_request req = {
		.op = op, .role = BK_ROLE_OWNED, .resume = 1, .arg = arg,
	};
	struct bk_grant grant;
	int ret, end;

	guard(mutex)(&b->lock);
	ret = bk_owned_begin(b, &grant, BK_OWN_ALLOW(op));
	if (ret)
		return ret;
	b->fail_alloc = inject;
	ret = bk_owned_apply(b, &grant, &req);
	b->fail_alloc = false;
	end = bk_owned_end(b, &grant, ret < 0 ? ret : 0);
	return end ?: ret;
}

static int index_op(struct bk_collection *index, u8 cmd, u32 arg, bool inject)
{
	struct bk_call call = { .entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS };
	struct bk_request req = {
		.op = BK_XARRAY, .role = BK_COLLECTION_ROLE, .resume = 1,
		.saved = cmd, .arg = (arg >> 8) << 16 | (arg & 255),
	};
	struct bk_request finish = { .op = BK_OP_FINISH };
	int ret, end;

	/* Exactly one committed record. Clone it, then fail the new node. */
	if (inject)
		bk_collection_fail_after(index, 1);
	ret = bk_collection_begin(index, 0, BIT(cmd), false);
	if (ret) {
		/* A real clone failure cannot satisfy the replacement assertion. */
		if (inject)
			ret = -EPROTO;
		goto out;
	}
	ret = bk_collection_dispatch(index, &call, &req);
	end = ret;
	if (ret >= 0) {
		bk_resume(&call, &req, ret);
		end = bk_collection_dispatch(index, &call, &finish);
		if (end)
			ret = end;
	}
	bk_collection_end(index, end);
out:
	if (inject)
		bk_collection_fail_after(index, -1);
	return ret;
}

/* Protocol failures never enter the author-comparable result domain. */
static int operation(struct bka_fixture *f, bool indexed, u8 op, u32 arg)
{
	struct bk_collection *index;
	int ret;

	if (!f->acquired) {
		if (op != BKA_OPEN || arg)
			return -EPROTO;
		if (indexed) {
			index = bk_collection_create(BK_XARRAY, 1);
			if (IS_ERR(index))
				return PTR_ERR(index);
			f->index = index;
		} else {
			ret = byte_op(f, BK_OWN_BYTES, 1, false);
			if (ret)
				return ret;
		}
		f->acquired = true;
		return 0;
	}
	if (indexed) {
		if (arg > 0xffff)
			return -EPROTO;
		switch (op) {
		case BKA_INSERT:
			return index_op(f->index, BK_INSERT, arg, false);
		case BKA_REPLACE_FAULT:
			if (bk_collection_allocated(f->index) != 1)
				break;
			ret = index_op(f->index, BK_REPLACE, arg, true);
			if (bk_collection_allocated(f->index) != 1)
				return -EPROTO;
			return ret;
		case BKA_LOOKUP:
			if (arg & 255)
				break;
			ret = index_op(f->index, BK_LOOKUP, arg, false);
			if (ret < 0)
				return ret;
			if ((ret >> 8) != (arg | (arg >> 8)))
				return -EPROTO;
			return ret & 255;
		}
	} else {
		switch (op) {
		case BKA_APPEND:
			if (arg <= 255)
				return byte_op(f, BK_OWN_APPEND, arg, false);
			break;
		case BKA_GROW_FAULT:
			if (!arg && f->bytes.length == 1)
				return byte_op(f, BK_OWN_RESERVE, 2, true);
			break;
		case BKA_READ:
			if (!arg)
				return byte_op(f, BK_OWN_READ, 0, false);
			break;
		case BKA_CAPACITY:
			if (!arg)
				return byte_op(f, BK_OWN_CAPACITY, 0, false);
			break;
		}
	}
	return -EPROTO;
}

static bool valid_expectation(u8 op, int expected)
{
	switch (op) {
	case BKA_APPEND:
	case BKA_INSERT:
		return !expected || expected == -ENOSPC;
	case BKA_GROW_FAULT:
	case BKA_REPLACE_FAULT:
		return expected == -ENOMEM;
	case BKA_LOOKUP:
		return expected == -ENOENT || (expected >= 0 && expected <= 255);
	case BKA_READ:
	case BKA_CAPACITY:
		return expected >= 0 && expected <= 255;
	case BKA_CLEANUP:
		return expected == 1;
	default:
		return !expected;
	}
}

static void activate(struct kunit *test, const struct bka_script *s, struct bka_report *r)
{
	struct bk_call call = { .entry = 0xb1, .bus = 0xb1, .channel = 1 };
	struct bka_fixture *f;
	struct bk_request req;
	const char *label = "setup";
	int i, actual, expected;
	u64 word;

	if (!s->step || s->count < 2 || s->count >= BK_MAX_STEPS)
		goto invalid;
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		goto setup;
	f->report = r;
	bk_owned_init(&f->bytes);
	if (kunit_add_action_or_reset(test, bka_release, f))
		goto setup;

	for (i = 0; i <= s->count; i++) {
		label = i == s->count ? "finish" : s->labels[i];
		r->calls++;
		word = s->step(bk_event(&call), call.reply);
		if (bk_decode(word, &req))
			goto invalid;
		if (i == s->count) {
			if (bk_match(&req, BK_OP_FINISH, 0, 0, 0) &&
			    r->calls == s->count + 1 && r->actions == 1 &&
			    r->drops == 1 && !r->remaining)
				return;
			goto invalid;
		}
		expected = sign_extend32(req.saved, 15);
		if (req.role != 49 || req.resume != i + 1 ||
		    !valid_expectation(req.op, expected))
			goto invalid;
		if (i + 1 == s->count) {
			if (req.op != BKA_CLEANUP || req.arg || !f->acquired)
				goto invalid;
			kunit_release_action(test, bka_release, f);
			f = NULL;
			actual = r->drops;
		} else {
			actual = operation(f, s->indexed, req.op, req.arg);
			if (actual == -EPROTO)
				goto invalid;
		}
		if (actual != expected) {
			scnprintf(r->message, sizeof(r->message),
				  "%s:%s: got %d, expected %d",
				  s->name, label, actual, expected);
			goto fail;
		}
		/* The service is an assertion. Only equality acknowledges it. */
		bk_resume(&call, &req, 0);
	}
invalid:
	scnprintf(r->message, sizeof(r->message), "%s:%s: invalid script", s->name, label);
	goto fail;
setup:
	scnprintf(r->message, sizeof(r->message), "%s: fixture unavailable", s->name);
fail:
	kunit_set_failure(test);
}

void bka_run(struct kunit *test, const struct bka_script *script)
{
	struct bka_report *r;

	KUNIT_ASSERT_FALSE(test, in_atomic() || irqs_disabled());
	KUNIT_ASSERT_TRUE(test, bk_tcg_guest());
	r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r);
	activate(test, script, r);
	if (r->message[0])
		kunit_err(test, "%s\n", r->message);
}
