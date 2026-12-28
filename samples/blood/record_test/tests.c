// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>
#include "records.h"

RV_BIND(window, bk_record_window_v1)
RV_BIND(jobs, bk_record_jobs_v1)

#define BUILD_RIGHTS (RV_RIGHT(RV_RESERVE) | RV_RIGHT(RV_OFFER) | RV_RIGHT(RV_PUSH))
#define READ_RIGHTS (RV_RIGHT(RV_SLICE) | RV_RIGHT(RV_GET))
#define WINDOW_SEED (BUILD_RIGHTS | READ_RIGHTS)
#define WINDOW_LATE (BUILD_RIGHTS | RV_RIGHT(RV_INSERT) | RV_RIGHT(RV_PEEK))
#define WINDOW_EDIT (READ_RIGHTS | RV_RIGHT(RV_RETAIN) | RV_RIGHT(RV_EDIT))
#define JOB_SERVICE (READ_RIGHTS | RV_RIGHT(RV_DRAIN) | RV_RIGHT(RV_PIN) | \
		     RV_RIGHT(RV_REMOVE) | RV_RIGHT(RV_DISCARD) | RV_RIGHT(RV_UNPIN))

static int guest_only(struct kunit_suite *suite)
{
	return bk_tcg_guest() ? 0 : -EPERM;
}

static int prepare(struct kunit *test)
{
	struct rv_owner *v = kunit_kzalloc(test, sizeof(*v), GFP_KERNEL);

	if (!v)
		return -ENOMEM;
	test->priv = v;
	return rv_init(v);
}

static void finish(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	unsigned int i;

	if (!v || !v->generation)
		return;
	KUNIT_EXPECT_NULL(test, v->borrower);
	KUNIT_EXPECT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_TRUE(test, v->closed);
	KUNIT_EXPECT_NULL(test, v->items);
	KUNIT_EXPECT_NULL(test, v->offer);
	KUNIT_EXPECT_NULL(test, v->pin);
	KUNIT_EXPECT_EQ(test, v->len, 0);
	KUNIT_EXPECT_EQ(test, v->capacity, 0);
	KUNIT_EXPECT_EQ(test, v->finals, v->created);
	for (i = 0; i < RV_IDS; i++)
		KUNIT_EXPECT_EQ(test, v->drops[i], i < v->created ? 1U : 0U);
}

/* Native controls use the same dispatcher. Never retain a stack scope. */
static int issue(struct rv_scope *s, u8 op, u32 arg)
{
	struct bk_call c = { .entry = RV_ID, .bus = RV_ID, .channel = s->channel };
	struct bk_request r = { .op = op, .role = RV_ROLE, .resume = 1, .arg = arg };

	return rv_dispatch(s, &c, &r);
}

static int one(struct rv_owner *v, u8 op, u32 arg)
{
	struct rv_scope s = { .owner = v, .rights = U16_MAX };
	int ret;

	guard(mutex)(&v->lock);
	ret = issue(&s, op, arg);
	rv_expire(&s);
	return ret;
}

static void sample_window(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rv_record *old;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, window(v, 0, WINDOW_SEED, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 90);
	KUNIT_ASSERT_EQ(test, v->len, 2);
	old = v->items[1];
	KUNIT_EXPECT_NULL(test, v->borrower);
	KUNIT_ASSERT_EQ(test, window(v, 1, WINDOW_LATE, &out), 0);
	KUNIT_ASSERT_EQ(test, v->len, 3);
	KUNIT_EXPECT_EQ(test, v->capacity, 4);
	KUNIT_EXPECT_EQ(test, v->refused, 1U);
	KUNIT_EXPECT_EQ(test, v->accepted, 3U);
	KUNIT_EXPECT_EQ(test, v->created, 3U);
	KUNIT_EXPECT_NULL(test, v->offer);
	KUNIT_EXPECT_PTR_EQ(test, v->items[2], old);
	KUNIT_EXPECT_EQ(test, v->items[1]->id, 2);
	KUNIT_EXPECT_EQ(test, v->items[1]->value, 60);
	KUNIT_ASSERT_EQ(test, window(v, 2, WINDOW_EDIT, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 61);
	KUNIT_ASSERT_EQ(test, v->len, 2);
	KUNIT_EXPECT_EQ(test, v->items[0]->tag, 4);
	KUNIT_EXPECT_EQ(test, v->items[0]->value, 61);
	KUNIT_EXPECT_PTR_EQ(test, v->items[1], old);
	KUNIT_EXPECT_EQ(test, v->drops[0], 1U);
	KUNIT_EXPECT_EQ(test, v->finals, 1U);
}

static void pending_jobs(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, jobs(v, 0, BUILD_RIGHTS, &out), 0);
	KUNIT_ASSERT_EQ(test, v->len, 3);
	KUNIT_EXPECT_EQ(test, v->capacity, 3);
	KUNIT_ASSERT_EQ(test, jobs(v, 1, JOB_SERVICE, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 303);
	KUNIT_ASSERT_EQ(test, v->len, 1);
	KUNIT_EXPECT_EQ(test, v->items[0]->id, 2);
	KUNIT_EXPECT_EQ(test, v->drops[0], 1U);
	KUNIT_EXPECT_EQ(test, v->drops[1], 1U);
	KUNIT_EXPECT_EQ(test, v->drops[2], 0U);
	KUNIT_EXPECT_NULL(test, v->pin);
	KUNIT_ASSERT_EQ(test, jobs(v, 2, RV_RIGHT(RV_SLICE) | RV_RIGHT(RV_END) |
				    RV_RIGHT(RV_TRUNCATE), &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, v->len, 0);
	KUNIT_EXPECT_EQ(test, v->finals, 3U);
}

static void recover_offer(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rv_record *item;
	u16 gen;
	s32 out;

	KUNIT_ASSERT_EQ(test, window(v, 0, WINDOW_SEED, &out), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_OFFER, 0x08004d), 0);
	item = v->offer;
	gen = v->generation;
	KUNIT_EXPECT_EQ(test, one(v, RV_PUSH, 0), 1);
	KUNIT_EXPECT_EQ(test, one(v, RV_INSERT, 1), 1);
	KUNIT_EXPECT_EQ(test, one(v, RV_OFFER, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, one(v, RV_REMOVE, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, one(v, RV_INSERT, 3), -ERANGE);
	KUNIT_EXPECT_EQ(test, v->generation, gen);
	KUNIT_EXPECT_PTR_EQ(test, v->offer, item);
	KUNIT_EXPECT_EQ(test, one(v, RV_PEEK, 0), 0x08004d);
	KUNIT_ASSERT_EQ(test, one(v, RV_PUSH, 1), 0);
	KUNIT_ASSERT_EQ(test, v->len, 3);
	KUNIT_EXPECT_PTR_EQ(test, v->items[2], item);
	KUNIT_EXPECT_NULL(test, v->offer);
	KUNIT_ASSERT_EQ(test, one(v, RV_REMOVE, 2), 1);
	KUNIT_EXPECT_PTR_EQ(test, v->offer, item);
	KUNIT_ASSERT_EQ(test, one(v, RV_INSERT, 0), 0);
	KUNIT_EXPECT_PTR_EQ(test, v->items[0], item);
	KUNIT_EXPECT_EQ(test, v->finals, 0U);
}

static void allocation_errors(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rv_record **before;
	struct rv_record *item;
	u16 gen;
	s32 out = -17;

	v->deny_array = true;
	KUNIT_EXPECT_EQ(test, window(v, 0, WINDOW_SEED, &out), -ENOMEM);
	KUNIT_EXPECT_FALSE(test, v->deny_array);
	KUNIT_EXPECT_NULL(test, v->items);
	KUNIT_EXPECT_EQ(test, out, -17);
	v->deny_record = true;
	KUNIT_EXPECT_EQ(test, one(v, RV_OFFER, 1), -ENOMEM);
	KUNIT_EXPECT_FALSE(test, v->deny_record);
	KUNIT_EXPECT_EQ(test, v->created, 0U);
	KUNIT_ASSERT_EQ(test, window(v, 0, WINDOW_SEED, &out), 0);
	before = v->items;
	gen = v->generation;
	v->deny_array = true;
	out = -17;
	KUNIT_EXPECT_EQ(test, window(v, 1, WINDOW_LATE, &out), -ENOMEM);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, v->refused, 1U);
	KUNIT_EXPECT_FALSE(test, v->deny_array);
	KUNIT_ASSERT_NOT_NULL(test, v->offer);
	item = v->offer;
	KUNIT_EXPECT_EQ(test, item->value, 60);
	v->deny_array = true;
	KUNIT_EXPECT_EQ(test, one(v, RV_RESERVE, 0x101), -ENOMEM);
	KUNIT_EXPECT_FALSE(test, v->deny_array);
	v->deny_array = true;
	KUNIT_EXPECT_EQ(test, one(v, RV_PUSH, 1), -ENOMEM);
	KUNIT_EXPECT_FALSE(test, v->deny_array);
	KUNIT_EXPECT_PTR_EQ(test, v->offer, item);
	KUNIT_ASSERT_PTR_EQ(test, v->items, before);
	KUNIT_ASSERT_EQ(test, v->len, 2);
	KUNIT_EXPECT_EQ(test, v->capacity, 2);
	KUNIT_EXPECT_EQ(test, v->generation, gen);
	KUNIT_EXPECT_EQ(test, v->items[0]->value, 40);
	KUNIT_EXPECT_EQ(test, v->items[1]->value, 90);
	KUNIT_ASSERT_EQ(test, one(v, RV_RESERVE, 0x101), 0);
	KUNIT_EXPECT_EQ(test, v->capacity, 3);
	KUNIT_EXPECT_EQ(test, v->generation, gen + 1);
	KUNIT_EXPECT_PTR_EQ(test, v->offer, item);
	KUNIT_ASSERT_EQ(test, one(v, RV_RESERVE, 4), 0);
	KUNIT_EXPECT_EQ(test, v->capacity, 4);
	KUNIT_ASSERT_EQ(test, one(v, RV_INSERT, 1), 0);
	KUNIT_EXPECT_PTR_EQ(test, v->items[1], item);
}

static void scoped_slices(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rv_scope s = { .owner = v, .rights = U16_MAX };
	struct rv_scope other = { .owner = v, .rights = U16_MAX };
	struct rv_range old;
	u16 gen;
	s32 out;

	KUNIT_ASSERT_EQ(test, window(v, 0, WINDOW_SEED, &out), 0);
	gen = v->generation;
	out = -5;
	KUNIT_EXPECT_EQ(test, window(v, 3, WINDOW_EDIT, &out), -EBUSY);
	KUNIT_EXPECT_EQ(test, out, -5);
	KUNIT_EXPECT_NULL(test, v->borrower);
	KUNIT_EXPECT_EQ(test, one(v, RV_SLICE, 0), -ERANGE);
	KUNIT_EXPECT_EQ(test, one(v, RV_SLICE, 0x0102), -ERANGE);
	KUNIT_EXPECT_EQ(test, one(v, RV_SLICE, 0x10001), -EPROTO);
	mutex_lock(&v->lock);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_SLICE, 0x0101), 0x01010000 | gen);
	old = s.slice;
	KUNIT_EXPECT_EQ(test, issue(&s, RV_GET, gen), 0x07005a);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_GET, gen + 1), -ESTALE);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_GET, BIT(16) | gen), -ERANGE);
	KUNIT_EXPECT_EQ(test, issue(&other, RV_GET, gen), -ESTALE);
	KUNIT_EXPECT_EQ(test, issue(&other, RV_END, gen), -ESTALE);
	KUNIT_EXPECT_EQ(test, issue(&other, RV_SLICE, 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_RESERVE, 8), -EBUSY);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_RESERVE, 0x100), -EBUSY);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_TRUNCATE, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_EDIT, 55), -EBUSY);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_END, gen), 0);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_GET, gen), -ESTALE);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_SLICE, 1), -ESTALE);
	KUNIT_EXPECT_EQ(test, rv_validate(v, &old), 0);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_RESERVE, 8), 0);
	KUNIT_EXPECT_EQ(test, rv_validate(v, &old), -ESTALE);
	KUNIT_EXPECT_EQ(test, issue(&other, RV_SLICE, 1), 0x10000 | (gen + 1));
	KUNIT_EXPECT_EQ(test, issue(&other, RV_GET, gen), -ESTALE);
	KUNIT_EXPECT_EQ(test, issue(&other, RV_GET, gen + 1), 0x020028);
	rv_expire(&s);
	rv_expire(&other);
	mutex_unlock(&v->lock);
}

static void exclusive_edit(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	u16 gen;
	s32 out;

	KUNIT_ASSERT_EQ(test, jobs(v, 0, BUILD_RIGHTS, &out), 0);
	gen = v->generation;
	KUNIT_ASSERT_EQ(test, one(v, RV_PIN, 1), 0);
	KUNIT_ASSERT_NOT_NULL(test, v->pin);
	KUNIT_EXPECT_EQ(test, kref_read(&v->pin->ref), 2U);
	KUNIT_EXPECT_EQ(test, one(v, RV_EDIT, 0x010001), -EBUSY);
	KUNIT_EXPECT_EQ(test, one(v, RV_EDIT, 0x030001), -ERANGE);
	KUNIT_EXPECT_EQ(test, v->pin->value, 202);
	KUNIT_EXPECT_EQ(test, v->generation, gen);
	KUNIT_ASSERT_EQ(test, one(v, RV_UNPIN, 0), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_EDIT, 0x010001), 0);
	KUNIT_EXPECT_EQ(test, v->generation, gen + 1);
	KUNIT_EXPECT_EQ(test, v->items[1]->value, 1);
	KUNIT_ASSERT_EQ(test, one(v, RV_PIN, 1), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_RETAIN, 7), 1);
	KUNIT_EXPECT_EQ(test, v->drops[1], 0U);
	KUNIT_EXPECT_EQ(test, kref_read(&v->pin->ref), 1U);
	KUNIT_EXPECT_EQ(test, one(v, RV_UNPIN, 0), 0);
	KUNIT_EXPECT_EQ(test, v->drops[1], 1U);
	KUNIT_EXPECT_EQ(test, one(v, RV_UNPIN, 0), -ENOENT);
}

static void partial_drain(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	u16 gen;
	s32 out;

	KUNIT_ASSERT_EQ(test, jobs(v, 0, BUILD_RIGHTS, &out), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_OFFER, 404), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_PUSH, 1), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_OFFER, 505), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_PUSH, 1), 0);
	gen = v->generation;
	KUNIT_EXPECT_EQ(test, one(v, RV_DRAIN, 0x010304), -ERANGE);
	KUNIT_EXPECT_EQ(test, one(v, RV_DRAIN, 0x030301), -ERANGE);
	KUNIT_EXPECT_EQ(test, one(v, RV_DRAIN, 0x010300), 0);
	KUNIT_EXPECT_EQ(test, one(v, RV_TRUNCATE, 6), -ERANGE);
	KUNIT_EXPECT_EQ(test, v->generation, gen);
	KUNIT_EXPECT_EQ(test, v->finals, 0U);
	KUNIT_ASSERT_EQ(test, one(v, RV_DRAIN, 0x010302), 2);
	KUNIT_ASSERT_EQ(test, v->len, 3);
	KUNIT_EXPECT_EQ(test, v->items[0]->value, 101);
	KUNIT_EXPECT_EQ(test, v->items[1]->value, 404);
	KUNIT_EXPECT_EQ(test, v->items[2]->value, 505);
	KUNIT_EXPECT_EQ(test, v->drops[1], 1U);
	KUNIT_EXPECT_EQ(test, v->drops[2], 1U);
	KUNIT_EXPECT_EQ(test, v->finals, 2U);
	KUNIT_EXPECT_EQ(test, one(v, RV_TRUNCATE, 1), 2);
	KUNIT_EXPECT_EQ(test, v->finals, 4U);
}

static void limits_and_close(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rv_record *item;
	s32 out = -11;
	int i;

	KUNIT_EXPECT_EQ(test, one(v, RV_RESERVE, 0x100), 0);
	KUNIT_EXPECT_EQ(test, one(v, RV_RESERVE, 0x201), -EPROTO);
	KUNIT_EXPECT_EQ(test, one(v, RV_RESERVE, 0x10101), -EPROTO);
	KUNIT_EXPECT_EQ(test, one(v, RV_RESERVE, 0xff), -ERANGE);
	KUNIT_EXPECT_NULL(test, v->items);
	KUNIT_EXPECT_EQ(test, v->generation, 1);
	KUNIT_EXPECT_EQ(test, one(v, RV_RESERVE, 0), -ERANGE);
	KUNIT_EXPECT_EQ(test, one(v, RV_RESERVE, RV_LIMIT + 1), -ERANGE);
	KUNIT_ASSERT_EQ(test, one(v, RV_RESERVE, RV_LIMIT), 0);
	for (i = 0; i < RV_LIMIT - 1; i++) {
		KUNIT_ASSERT_EQ(test, one(v, RV_OFFER, i), 0);
		KUNIT_ASSERT_EQ(test, one(v, RV_PUSH, 0), 0);
	}
	KUNIT_EXPECT_EQ(test, window(v, 0, WINDOW_SEED, &out), -ERANGE);
	KUNIT_EXPECT_EQ(test, out, -11);
	KUNIT_EXPECT_EQ(test, v->created, 15U);
	KUNIT_EXPECT_EQ(test, v->len, 15);
	KUNIT_ASSERT_EQ(test, one(v, RV_RESERVE, 0x101), 0);
	KUNIT_EXPECT_EQ(test, v->capacity, 16);
	KUNIT_EXPECT_EQ(test, v->generation, 17);
	KUNIT_ASSERT_EQ(test, one(v, RV_OFFER, i), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_PUSH, 0), 0);
	KUNIT_ASSERT_EQ(test, one(v, RV_OFFER, 99), 0);
	item = v->offer;
	KUNIT_EXPECT_EQ(test, one(v, RV_PUSH, 1), 1);
	KUNIT_EXPECT_PTR_EQ(test, v->offer, item);
	KUNIT_ASSERT_EQ(test, one(v, RV_PIN, 0), 0);
	/* Seed the last legal generation on this otherwise private fixture. */
	v->generation = U16_MAX - 1;
	KUNIT_ASSERT_EQ(test, one(v, RV_EDIT, 0x010007), 0);
	KUNIT_EXPECT_EQ(test, v->generation, U16_MAX);
	KUNIT_EXPECT_EQ(test, one(v, RV_RESERVE, 0x100), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, one(v, RV_EDIT, 0x010008), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, one(v, RV_TRUNCATE, 0), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, v->items[1]->value, 7);
	KUNIT_EXPECT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_EQ(test, v->finals, RV_LIMIT + 1U);
	KUNIT_EXPECT_EQ(test, jobs(v, 0, BUILD_RIGHTS, &out), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, one(v, RV_OFFER, 0), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, out, -11);
}

static void denied_requests(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rv_scope s = { .owner = v, .rights = RV_RIGHT(RV_PUSH) };
	struct bk_call c = { .entry = RV_ID, .bus = RV_ID };
	struct bk_request r = { .op = RV_PUSH, .role = RV_ROLE, .resume = 1 };
	s32 out = -11;

	KUNIT_EXPECT_EQ(test, window(v, 0, READ_RIGHTS, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, out, -11);
	KUNIT_EXPECT_EQ(test, v->capacity, 0);
	mutex_lock(&v->lock);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_RESERVE, 0x101), -EACCES);
	KUNIT_EXPECT_EQ(test, issue(&s, RV_PUSH, 1), -EACCES);
	r.role--;
	KUNIT_EXPECT_EQ(test, rv_dispatch(&s, &c, &r), -EPROTO);
	r.role++;
	r.saved = 1;
	KUNIT_EXPECT_EQ(test, rv_dispatch(&s, &c, &r), -EPROTO);
	r.saved = 0;
	r.resume++;
	KUNIT_EXPECT_EQ(test, rv_dispatch(&s, &c, &r), -EPROTO);
	r.resume = 1;
	c.bus--;
	KUNIT_EXPECT_EQ(test, rv_dispatch(&s, &c, &r), -EPROTO);
	c.bus++;
	c.channel++;
	KUNIT_EXPECT_EQ(test, rv_dispatch(&s, &c, &r), -EPROTO);
	c.channel--;
	c.pc = BK_MAX_STEPS - 1;
	r.resume = BK_MAX_STEPS;
	KUNIT_EXPECT_EQ(test, rv_dispatch(&s, &c, &r), -EPROTO);
	mutex_unlock(&v->lock);
	KUNIT_EXPECT_EQ(test, v->created, 0U);
}

static void expect_exhausted(struct kunit *test, struct rv_owner *v)
{
	unsigned int id;

	KUNIT_EXPECT_EQ(test, v->created, 64U);
	KUNIT_EXPECT_EQ(test, v->finals, 64U);
	for (id = 0; id < RV_IDS; id++)
		KUNIT_EXPECT_EQ(test, v->drops[id], 1U);
	KUNIT_EXPECT_NULL(test, v->offer);
	KUNIT_EXPECT_NULL(test, v->pin);
	KUNIT_EXPECT_NULL(test, v->borrower);
	KUNIT_EXPECT_NULL(test, v->items);
	KUNIT_EXPECT_EQ(test, v->len, 0);
	KUNIT_EXPECT_EQ(test, v->capacity, 0);
	KUNIT_EXPECT_EQ(test, v->generation, 1);
	KUNIT_EXPECT_EQ(test, v->accepted, 0U);
	KUNIT_EXPECT_EQ(test, v->refused, 0U);
	KUNIT_EXPECT_FALSE(test, v->closed);
	KUNIT_EXPECT_FALSE(test, v->deny_record);
	KUNIT_EXPECT_FALSE(test, v->deny_array);
}

static void lifetime_ceiling(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, RV_IDS, 64);
	for (i = 0; i < RV_IDS; i++) {
		KUNIT_ASSERT_EQ(test, one(v, RV_OFFER, i), 0);
		KUNIT_ASSERT_NOT_NULL(test, v->offer);
		KUNIT_ASSERT_EQ(test, v->offer->id, i);
		KUNIT_ASSERT_EQ(test, v->created, i + 1);
		KUNIT_ASSERT_EQ(test, v->drops[i], 0U);
		KUNIT_ASSERT_EQ(test, one(v, RV_DISCARD, 0), 0);
		KUNIT_ASSERT_NULL(test, v->offer);
		KUNIT_ASSERT_EQ(test, v->drops[i], 1U);
		KUNIT_ASSERT_EQ(test, v->finals, i + 1);
	}

	expect_exhausted(test, v);
	KUNIT_EXPECT_EQ(test, one(v, RV_OFFER, 64), -ENOSPC);
	expect_exhausted(test, v);
}

static struct kunit_case record_cases[] = {
	KUNIT_CASE(sample_window),
	KUNIT_CASE(pending_jobs),
	KUNIT_CASE(recover_offer),
	KUNIT_CASE(allocation_errors),
	KUNIT_CASE(scoped_slices),
	KUNIT_CASE(exclusive_edit),
	KUNIT_CASE(partial_drain),
	KUNIT_CASE(limits_and_close),
	KUNIT_CASE(denied_requests),
	KUNIT_CASE(lifetime_ceiling),
	{}
};

static struct kunit_suite record_suite = {
	.name = "blood-record-vector",
	.suite_init = guest_only,
	.init = prepare,
	.exit = finish,
	.test_cases = record_cases,
};
kunit_test_suite(record_suite);
MODULE_LICENSE("GPL");
