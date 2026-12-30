// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/tcg_guest.h>
#include <linux/irqflags.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include "pending.h"

#define BUILD_WINDOW (RV_RIGHT(RV_RESERVE) | RV_RIGHT(RV_OFFER) | RV_RIGHT(RV_PUSH))
#define SEED_WINDOW (BUILD_WINDOW | RV_RIGHT(RV_SLICE) | RV_RIGHT(RV_GET))
#define LATE_WINDOW (BUILD_WINDOW | RV_RIGHT(RV_PEEK) | RV_RIGHT(RV_INSERT))

RV_BIND(seed_window, bk_record_window_v1)
extern u64 bk_rv_pending_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(recover_steps, bk_rv_pending_v1, rvp_dispatch, struct rvp_call)

/* Start channel 1 once. Capture a fresh grant only on its failed growth. */
static int late_sample(struct rv_owner *v, struct rvp_grant *grant, s32 *out)
{
	struct rv_scope s = { .owner = v, .channel = 1, .rights = LATE_WINDOW };
	int ret;

	guard(mutex)(&v->lock);
	*grant = (struct rvp_grant){};
	if (v->closed)
		return -ESHUTDOWN;
	if (v->offer || v->borrower)
		return -EBUSY;
	if (v->len != 2 || v->capacity != 2 ||
	    v->items[0]->tag != 2 || v->items[0]->value != 40 ||
	    v->items[1]->tag != 7 || v->items[1]->value != 90)
		return -EINVAL;
	ret = seed_window_run(&s, RV_ID, RV_ID, s.channel, out);
	rv_expire(&s);
	if (ret == -ENOMEM && v->offer)
		*grant = (struct rvp_grant) {
			.owner = v, .generation = v->generation,
			.rights = RVP_RIGHTS, .id = v->offer->id,
		};
	return ret;
}

static int recover_sample(struct rv_owner *v, const struct rvp_grant *grant, s32 *out)
{
	guard(mutex)(&v->lock);
	struct rvp_call tx = { .owner = v, .grant = *grant };

	return recover_steps(&tx, RV_ID, RV_ID, RVP_CHANNEL, out);
}

struct pending_fixture {
	struct rv_owner owner;
	struct rvp_grant grant;
};

static int pending_init(struct kunit *test)
{
	struct pending_fixture *f;
	s32 out = -1;
	int ret;

	test->priv = NULL;
	if (in_atomic() || irqs_disabled() || !bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	test->priv = f;
	ret = rv_init(&f->owner);
	if (ret)
		return ret;
	ret = seed_window(&f->owner, 0, SEED_WINDOW, &out);
	if (ret)
		return ret;
	return f->owner.len == 2 && f->owner.capacity == 2 && out == 90 ? 0 : -EINVAL;
}

static void pending_exit(struct kunit *test)
{
	struct pending_fixture *f = test->priv;
	struct rv_owner *v;
	unsigned int i;

	if (!f || !f->owner.generation)
		return;
	v = &f->owner;
	KUNIT_EXPECT_NULL(test, v->borrower);
	KUNIT_EXPECT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_NULL(test, v->items);
	KUNIT_EXPECT_NULL(test, v->offer);
	KUNIT_EXPECT_NULL(test, v->pin);
	KUNIT_EXPECT_EQ(test, v->created, v->finals);
	for (i = 0; i < v->created; i++)
		KUNIT_EXPECT_EQ(test, v->drops[i], 1U);
}

/* Use the original dispatcher for competing operations, never edit an ID. */
static int control(struct rv_owner *v, u8 op, u32 arg)
{
	struct rv_scope s = { .owner = v, .rights = RV_RIGHT(op) };
	struct bk_call c = { .entry = RV_ID, .bus = RV_ID };
	struct bk_request r = { .op = op, .role = RV_ROLE, .resume = 1, .arg = arg };

	guard(mutex)(&v->lock);
	return rv_dispatch(&s, &c, &r);
}

static int fail_growth(struct pending_fixture *f)
{
	struct rv_owner *v = &f->owner;
	s32 out = -17;
	int ret;

	v->deny_array = true;
	ret = late_sample(v, &f->grant, &out);
	if (ret != -ENOMEM || v->deny_array || !v->offer || out != -17 ||
	    f->grant.owner != v || f->grant.id != v->offer->id || v->refused != 1)
		return -EINVAL;
	return 0;
}

static void pending_transfer(struct kunit *test)
{
	struct pending_fixture *f = test->priv;
	struct rv_owner *v = &f->owner;
	struct rv_record **array = v->items;
	struct rv_record *left = array[0], *right = array[1], *item;
	u16 gen = v->generation;
	s32 out = -17;
	int i;

	KUNIT_ASSERT_EQ(test, control(v, RV_PIN, 1), 0);
	KUNIT_ASSERT_EQ(test, fail_growth(f), 0);
	item = v->offer;
	KUNIT_EXPECT_EQ(test, seed_window(v, 1, LATE_WINDOW, &out), -EBUSY);
	v->deny_record = true;
	for (i = 0; i < 2; i++) {
		v->deny_array = true;
		KUNIT_ASSERT_EQ(test, recover_sample(v, &f->grant, &out), -ENOMEM);
		KUNIT_EXPECT_FALSE(test, v->deny_array);
		KUNIT_EXPECT_EQ(test, out, -17);
		KUNIT_ASSERT_PTR_EQ(test, v->items, array);
		KUNIT_ASSERT_PTR_EQ(test, v->offer, item);
		KUNIT_EXPECT_EQ(test, kref_read(&item->ref), 1U);
		KUNIT_EXPECT_EQ(test, v->len, 2);
		KUNIT_EXPECT_EQ(test, v->capacity, 2);
		KUNIT_EXPECT_EQ(test, v->generation, gen);
		KUNIT_EXPECT_EQ(test, v->accepted, 2U);
		KUNIT_EXPECT_EQ(test, v->finals, 0U);
	}
	KUNIT_ASSERT_EQ(test, recover_sample(v, &f->grant, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, v->len, 3);
	KUNIT_EXPECT_EQ(test, v->capacity, 3);
	KUNIT_EXPECT_EQ(test, v->generation, gen + 1);
	KUNIT_EXPECT_PTR_EQ(test, v->items[0], left);
	KUNIT_ASSERT_PTR_EQ(test, v->items[1], item);
	KUNIT_ASSERT_PTR_EQ(test, v->items[2], right);
	KUNIT_EXPECT_PTR_EQ(test, v->pin, right);
	KUNIT_EXPECT_EQ(test, kref_read(&right->ref), 2U);
	KUNIT_EXPECT_EQ(test, kref_read(&item->ref), 1U);
	KUNIT_EXPECT_NULL(test, v->offer);
	KUNIT_EXPECT_TRUE(test, v->deny_record);
	KUNIT_EXPECT_EQ(test, v->accepted, 3U);
	KUNIT_EXPECT_EQ(test, v->created, 3U);
	out = -17;
	KUNIT_EXPECT_EQ(test, recover_sample(v, &f->grant, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, v->accepted, 3U);
}

static void pending_replaced(struct kunit *test)
{
	struct pending_fixture *f = test->priv;
	struct rv_owner *v = &f->owner;
	s32 out = -17;

	KUNIT_ASSERT_EQ(test, fail_growth(f), 0);
	KUNIT_ASSERT_EQ(test, control(v, RV_DISCARD, 0), 0);
	KUNIT_EXPECT_EQ(test, v->drops[f->grant.id], 1U);
	KUNIT_EXPECT_EQ(test, recover_sample(v, &f->grant, &out), -ENOENT);
	KUNIT_ASSERT_EQ(test, control(v, RV_OFFER, 0x04003c), 0);
	KUNIT_ASSERT_NOT_NULL(test, v->offer);
	KUNIT_EXPECT_NE(test, v->offer->id, f->grant.id);
	KUNIT_EXPECT_EQ(test, v->generation, f->grant.generation);
	KUNIT_EXPECT_EQ(test, recover_sample(v, &f->grant, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, v->len, 2);
	KUNIT_EXPECT_NOT_NULL(test, v->offer);
}

static void pending_changed(struct kunit *test)
{
	struct pending_fixture *f = test->priv;
	struct rv_owner *v = &f->owner;
	struct rv_record *item;
	s32 out = -17;

	KUNIT_ASSERT_EQ(test, fail_growth(f), 0);
	item = v->offer;
	KUNIT_ASSERT_EQ(test, control(v, RV_EDIT, 41), 0);
	KUNIT_EXPECT_EQ(test, recover_sample(v, &f->grant, &out), -ESTALE);
	KUNIT_EXPECT_PTR_EQ(test, v->offer, item);
	KUNIT_ASSERT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_EQ(test, recover_sample(v, &f->grant, &out), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, out, -17);
}

static void pending_denied(struct kunit *test)
{
	struct pending_fixture *f = test->priv;
	struct rv_owner *v = &f->owner;
	struct rvp_grant bad;
	struct rv_owner other;
	s32 out = -17;
	int i;

	KUNIT_ASSERT_EQ(test, fail_growth(f), 0);
	KUNIT_ASSERT_EQ(test, rv_init(&other), 0);
	KUNIT_EXPECT_EQ(test, recover_sample(&other, &f->grant, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, rv_close(&other), 0);
	for (i = 0; i < 16; i++) {
		bad = f->grant;
		bad.rights ^= BIT(i);
		KUNIT_EXPECT_EQ(test, recover_sample(v, &bad, &out), -EACCES);
	}
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, v->len, 2);
	KUNIT_EXPECT_NOT_NULL(test, v->offer);
}

static void pending_protocol(struct kunit *test)
{
	struct pending_fixture *f = test->priv;
	struct rv_owner *v = &f->owner;
	struct bk_call c = { .entry = RV_ID, .bus = RV_ID, .channel = RVP_CHANNEL };
	struct bk_request peek = { .op = RV_PEEK, .role = RV_ROLE, .resume = 1 };
	struct bk_request end = { .op = BK_OP_FINISH, .arg = 1 };
	struct rvp_call tx;
	struct rv_scope slice = { .owner = v, .rights = RV_RIGHT(RV_SLICE) };
	struct bk_request borrow = { .op = RV_SLICE, .role = RV_ROLE, .resume = 1, .arg = 1 };
	struct bk_call read = { .entry = RV_ID, .bus = RV_ID };
	int i;

	KUNIT_ASSERT_EQ(test, fail_growth(f), 0);
	guard(mutex)(&v->lock);
	KUNIT_EXPECT_GT(test, rv_dispatch(&slice, &read, &borrow), 0);
	tx = (struct rvp_call){ .owner = v, .grant = f->grant };
	KUNIT_EXPECT_EQ(test, rvp_dispatch(&tx, &c, &peek), -EBUSY);
	rv_expire(&slice);
	tx = (struct rvp_call){ .owner = v, .grant = f->grant };
	KUNIT_EXPECT_EQ(test, rvp_dispatch(&tx, &c, &end), -EPROTO);
	for (i = 0; i < 3; i++) {
		struct bk_call next = c;
		struct bk_request bad = end;

		tx = (struct rvp_call){ .owner = v, .grant = f->grant };
		KUNIT_EXPECT_EQ(test, rvp_dispatch(&tx, &c, &peek), 0x04003c);
		bk_resume(&next, &peek, 0x04003c);
		if (i == 0)
			bad.arg = 2;
		else if (i == 1)
			bad.saved = 1;
		else
			next.reply ^= BIT_ULL(32);
		KUNIT_EXPECT_EQ(test, rvp_dispatch(&tx, &next, &bad), -EPROTO);
		KUNIT_EXPECT_EQ(test, rvp_dispatch(&tx, &next, &end), -EPROTO);
	}
	KUNIT_EXPECT_EQ(test, v->generation, f->grant.generation);
	KUNIT_EXPECT_EQ(test, v->len, 2);
	KUNIT_EXPECT_NOT_NULL(test, v->offer);
}

static void pending_wire(struct kunit *test)
{
	struct bk_call c = { .entry = RV_ID, .bus = RV_ID, .channel = RVP_CHANNEL, .pc = 1 };
	u64 event = bk_event(&c);
	u64 reply = (u64)RV_PEEK << 56 | (u64)RV_ROLE << 48 | 0x04003c;
	u64 stale = (u64)BK_OP_FAIL << 56 | ESTALE;

	KUNIT_EXPECT_EQ(test, bk_rv_pending_v1(event, reply), BIT_ULL(56) | 1);
	KUNIT_EXPECT_EQ(test, bk_rv_pending_v1(event, reply ^ 1), stale);
	KUNIT_EXPECT_EQ(test, bk_rv_pending_v1(event, reply ^ BIT_ULL(16)), stale);
	KUNIT_EXPECT_EQ(test, bk_rv_pending_v1(event, reply | BIT_ULL(24)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_rv_pending_v1(event, reply | BIT_ULL(32)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_rv_pending_v1(event, reply ^ BIT_ULL(48)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_rv_pending_v1(event, reply ^ BIT_ULL(56)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_rv_pending_v1(event ^ BIT_ULL(32), reply), 0ULL);
}

static void pending_limits(struct kunit *test)
{
	struct pending_fixture *f = test->priv;
	struct rv_owner *v = &f->owner;
	s32 out = -17;

	v->deny_record = true;
	KUNIT_ASSERT_EQ(test, late_sample(v, &f->grant, &out), -ENOMEM);
	KUNIT_EXPECT_NULL(test, f->grant.owner);
	KUNIT_EXPECT_NULL(test, v->offer);
	KUNIT_EXPECT_EQ(test, recover_sample(v, &f->grant, &out), -EACCES);
	KUNIT_ASSERT_EQ(test, fail_growth(f), 0);
	/* Inject the last generation without wrapping the real counter. */
	v->generation = U16_MAX;
	f->grant.generation = U16_MAX;
	KUNIT_EXPECT_EQ(test, recover_sample(v, &f->grant, &out), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, out, -17);
	KUNIT_EXPECT_EQ(test, v->len, 2);
	KUNIT_EXPECT_NOT_NULL(test, v->offer);
}

static struct kunit_case pending_cases[] = {
	KUNIT_CASE(pending_transfer),
	KUNIT_CASE(pending_replaced),
	KUNIT_CASE(pending_changed),
	KUNIT_CASE(pending_denied),
	KUNIT_CASE(pending_protocol),
	KUNIT_CASE(pending_wire),
	KUNIT_CASE(pending_limits),
	{}
};

static struct kunit_suite pending_suite = {
	.name = "blood-record-pending",
	.init = pending_init,
	.exit = pending_exit,
	.test_cases = pending_cases,
};
kunit_test_suite(pending_suite);
MODULE_LICENSE("GPL");
