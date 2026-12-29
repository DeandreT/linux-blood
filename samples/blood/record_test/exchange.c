// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/tcg_guest.h>
#include "exchange.h"

RVX_BIND(admit_job, bk_rv_priority_v1)
RVX_BIND(correct_sample, bk_rv_correction_v1)

#define SLOT 7
#define PRIOR 107
#define ITEM(tag, value) (((tag) << 16) | (value))

/* Fixture setup uses the real legacy owner. These rights cannot authorize RVX. */
static int legacy(struct rv_owner *v, u8 op, u32 arg)
{
	struct rv_scope s = { .owner = v, .rights = U16_MAX };
	struct bk_call c = { .entry = RV_ID, .bus = RV_ID };
	struct bk_request r = { .op = op, .role = RV_ROLE, .resume = 1, .arg = arg };
	int ret;

	guard(mutex)(&v->lock);
	ret = rv_dispatch(&s, &c, &r);
	rv_expire(&s);
	return ret;
}

static int exchange_init(struct kunit *test)
{
	struct rv_owner *v;
	int ret, i;

	if (!bk_tcg_guest())
		return -EPERM;
	v = kunit_kzalloc(test, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	ret = rv_init(v);
	if (ret)
		return ret;
	ret = legacy(v, RV_RESERVE, RV_LIMIT);
	for (i = 0; !ret && i < RV_LIMIT; i++) {
		ret = legacy(v, RV_OFFER, ITEM(3, 100 + i));
		if (!ret)
			ret = legacy(v, RV_PUSH, 0);
	}
	if (ret) {
		rv_close(v);
		mutex_destroy(&v->lock);
		return ret < 0 ? ret : -ENOSPC;
	}
	test->priv = v;
	return 0;
}

static void exchange_exit(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	unsigned int i;

	if (!v)
		return;
	KUNIT_EXPECT_NULL(test, v->borrower);
	KUNIT_EXPECT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_NULL(test, v->items);
	KUNIT_EXPECT_NULL(test, v->offer);
	KUNIT_EXPECT_NULL(test, v->pin);
	KUNIT_EXPECT_EQ(test, v->finals, v->created);
	for (i = 0; i < RV_IDS; i++)
		KUNIT_EXPECT_EQ(test, v->drops[i], i < v->created ? 1U : 0U);
	mutex_destroy(&v->lock);
}

/* An actual refused append leaves exactly one live producer reference. */
static int pending(struct rv_owner *v, u32 word, struct rvx_grant *g)
{
	int ret = legacy(v, RV_OFFER, word);

	if (ret)
		return ret;
	ret = legacy(v, RV_PUSH, 0);
	if (ret != 1)
		return ret ?: -EPROTO;
	*g = (struct rvx_grant) {
		.owner = v, .generation = v->generation, .index = SLOT,
		.offer_id = v->offer->id, .exchange = true,
	};
	return 0;
}

struct snapshot {
	struct rv_record **array, *slots[RV_LIMIT], *offer, *pin;
	unsigned int created, finals, refused, accepted;
	u16 generation;
	int word;
};

static void capture(struct rv_owner *v, struct snapshot *s)
{
	s->array = v->items;
	memcpy(s->slots, v->items, sizeof(s->slots));
	s->offer = v->offer;
	s->pin = v->pin;
	s->word = rvx_word(v->offer);
	s->created = v->created;
	s->finals = v->finals;
	s->refused = v->refused;
	s->accepted = v->accepted;
	s->generation = v->generation;
}

static void check_result(struct kunit *test, const struct snapshot *s, bool exchanged)
{
	struct rv_owner *v = test->priv;
	int i;

	KUNIT_ASSERT_PTR_EQ(test, v->items, s->array);
	KUNIT_ASSERT_EQ(test, v->len, RV_LIMIT);
	KUNIT_EXPECT_EQ(test, v->capacity, RV_LIMIT);
	KUNIT_EXPECT_EQ(test, v->generation, s->generation + exchanged);
	KUNIT_EXPECT_EQ(test, v->created, s->created);
	KUNIT_EXPECT_EQ(test, v->finals, s->finals);
	KUNIT_EXPECT_EQ(test, v->accepted, s->accepted);
	KUNIT_EXPECT_EQ(test, v->refused, s->refused);
	KUNIT_EXPECT_PTR_EQ(test, v->pin, s->pin);
	KUNIT_ASSERT_PTR_EQ(test, v->offer, exchanged ? s->slots[SLOT] : s->offer);
	KUNIT_EXPECT_EQ(test, rvx_word(v->offer), exchanged ? ITEM(3, PRIOR) : s->word);
	KUNIT_EXPECT_EQ(test, kref_read(&v->offer->ref), 1U + (v->pin == v->offer));
	for (i = 0; i < RV_LIMIT; i++) {
		bool changed = exchanged && i == SLOT;

		KUNIT_ASSERT_PTR_EQ(test, v->items[i], changed ? s->offer : s->slots[i]);
		KUNIT_EXPECT_EQ(test, rvx_word(v->items[i]), changed ? s->word : ITEM(3, 100 + i));
		KUNIT_EXPECT_EQ(test, kref_read(&v->items[i]->ref), 1U + (v->pin == v->items[i]));
	}
}

static void full_priority(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rvx_grant g;
	struct snapshot s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, pending(v, ITEM(9, 500), &g), 0);
	capture(v, &s);
	v->deny_array = v->deny_record = true;
	KUNIT_ASSERT_EQ(test, admit_job(v, &g, &out), 0);
	KUNIT_EXPECT_EQ(test, out, PRIOR);
	check_result(test, &s, true);
	KUNIT_EXPECT_TRUE(test, v->deny_array);
	KUNIT_EXPECT_TRUE(test, v->deny_record);
	KUNIT_EXPECT_EQ(test, legacy(v, RV_PEEK, 0), ITEM(3, PRIOR));
	out = -1;
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, out, -1);
	check_result(test, &s, true);
}

static void pinned_correction(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rvx_grant g;
	struct snapshot s;
	struct rv_range old = { .owner = v, .generation = v->generation, .start = SLOT, .count = 1 };
	s32 out = -1;
	u8 id;

	KUNIT_ASSERT_EQ(test, legacy(v, RV_PIN, SLOT), 0);
	id = v->pin->id;
	KUNIT_ASSERT_EQ(test, pending(v, ITEM(3, 0), &g), 0);
	capture(v, &s);
	KUNIT_ASSERT_EQ(test, correct_sample(v, &g, &out), 0);
	KUNIT_EXPECT_EQ(test, out, PRIOR);
	check_result(test, &s, true);
	{
		guard(mutex)(&v->lock);
		KUNIT_EXPECT_EQ(test, rv_validate(v, &old), -ESTALE);
	}
	KUNIT_ASSERT_EQ(test, legacy(v, RV_DISCARD, 0), 0);
	KUNIT_EXPECT_EQ(test, v->drops[id], 0U);
	KUNIT_EXPECT_EQ(test, v->pin->value, PRIOR);
	KUNIT_EXPECT_EQ(test, kref_read(&v->pin->ref), 1U);
	KUNIT_ASSERT_EQ(test, legacy(v, RV_UNPIN, 0), 0);
	KUNIT_EXPECT_EQ(test, v->drops[id], 1U);
}

static void policy_refusals(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rvx_grant g;
	struct snapshot s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, pending(v, ITEM(3, PRIOR), &g), 0);
	capture(v, &s);
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -EAGAIN);
	KUNIT_EXPECT_EQ(test, correct_sample(v, &g, &out), -EAGAIN);
	check_result(test, &s, false);
	KUNIT_ASSERT_EQ(test, legacy(v, RV_DISCARD, 0), 0);
	KUNIT_ASSERT_EQ(test, pending(v, ITEM(2, 90), &g), 0);
	capture(v, &s);
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -EAGAIN);
	KUNIT_EXPECT_EQ(test, correct_sample(v, &g, &out), -EINVAL);
	KUNIT_EXPECT_EQ(test, out, -1);
	check_result(test, &s, false);
}

static void admission_guards(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rvx_grant g = { .owner = v, .exchange = true }, stale;
	struct rv_scope borrow = { .owner = v, .rights = RV_RIGHT(RV_SLICE) };
	struct bk_call call = { .entry = RV_ID, .bus = RV_ID };
	struct bk_request req = { .op = RV_SLICE, .role = RV_ROLE, .resume = 1, .arg = 1 };
	struct snapshot s;
	s32 out = -1;
	int ret;

	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -ENOENT);
	KUNIT_ASSERT_EQ(test, pending(v, ITEM(8, 12), &g), 0);
	stale = g;
	KUNIT_ASSERT_EQ(test, legacy(v, RV_DISCARD, 0), 0);
	KUNIT_ASSERT_EQ(test, pending(v, ITEM(8, 12), &g), 0);
	capture(v, &s);
	KUNIT_EXPECT_EQ(test, admit_job(v, &stale, &out), -ESTALE);
	g.exchange = false;
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -EACCES);
	g.exchange = true;
	g.owner = NULL;
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -EACCES);
	g.owner = v;
	g.index = RV_LIMIT;
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -ERANGE);
	g.index = SLOT;
	{
		guard(mutex)(&v->lock);
		ret = rv_dispatch(&borrow, &call, &req);
	}
	KUNIT_EXPECT_GT(test, ret, 0);
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -EBUSY);
	KUNIT_EXPECT_PTR_EQ(test, v->borrower, &borrow);
	{
		guard(mutex)(&v->lock);
		rv_expire(&borrow);
	}
	KUNIT_EXPECT_EQ(test, out, -1);
	check_result(test, &s, false);
}

static void generation_limit(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rvx_grant g;
	struct snapshot s;
	s32 out = -1;

	v->generation = U16_MAX - 1;
	KUNIT_ASSERT_EQ(test, pending(v, ITEM(255, 65535), &g), 0);
	capture(v, &s);
	KUNIT_ASSERT_EQ(test, admit_job(v, &g, &out), 0);
	check_result(test, &s, true);
	g.generation = v->generation;
	g.offer_id = v->offer->id;
	out = -1;
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, out, -1);
	check_result(test, &s, true);
	KUNIT_ASSERT_EQ(test, rv_close(v), 0);
	KUNIT_EXPECT_EQ(test, admit_job(v, &g, &out), -ESHUTDOWN);
}

/* Direct protocol controls: never give a policy an address or a second grant. */
static void bad_edge(struct kunit *test, const struct rvx_grant *g, int fault)
{
	struct rv_owner *v = test->priv;
	struct rvx_tx tx, copy;
	struct bk_call c = { .entry = RVX_ID, .bus = RVX_ID, .channel = SLOT };
	struct bk_request read = { .op = RVX_INSPECT, .role = RVX_ROLE, .resume = 1 };
	struct bk_request stage = { .op = RVX_STAGE, .role = RVX_ROLE, .resume = 2,
				    .saved = 9, .arg = SLOT };
	struct bk_request finish = { .op = BK_OP_FINISH, .arg = PRIOR };
	struct bk_request recheck = { .op = RVX_RECHECK, .role = RVX_ROLE,
				      .resume = 3, .saved = PRIOR };
	int ret;

	guard(mutex)(&v->lock);
	/* Fatal KUnit assertions can bypass the mutex guard's cleanup. */
	ret = rvx_begin(&tx, v, g);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret)
		return;
	copy = tx;
	KUNIT_EXPECT_EQ(test, rvx_dispatch(&copy, &c, &read), -ESTALE);
	ret = rvx_dispatch(&tx, &c, &read);
	KUNIT_EXPECT_EQ(test, ret, ITEM(9, 500));
	if (ret != ITEM(9, 500))
		return;
	bk_resume(&c, &read, ret);
	switch (fault) {
	case 0: stage.arg++; break;
	case 1: stage.role = RV_ROLE; break;
	case 2: stage.saved++; break;
	case 3: stage.resume++; break;
	case 4: stage.op = RV_INSERT; break;
	case 5: c.reply ^= 1; break;
	case 6: stage = finish; break;
	}
	ret = rvx_dispatch(&tx, &c, &stage);
	if (fault >= 7) {
		KUNIT_EXPECT_EQ(test, ret, ITEM(3, PRIOR));
		if (ret != ITEM(3, PRIOR))
			return;
		bk_resume(&c, &stage, ret);
		switch (fault) {
		case 7: finish.arg++; break;
		case 8: finish.saved = 1; break;
		case 9: c.saved++; break;
		case 10: c.channel++; break;
		case 11: c.pc++; break;
		case 12: c.reply ^= 1; break;
		case 13: finish = stage; break;
		case 14: finish = recheck; finish.saved++; break;
		case 15:
		case 16:
			ret = rvx_dispatch(&tx, &c, &recheck);
			KUNIT_EXPECT_EQ(test, ret, ITEM(9, 500));
			if (ret != ITEM(9, 500))
				return;
			bk_resume(&c, &recheck, ret);
			if (fault == 15)
				c.reply ^= 1;
			else
				finish.resume = 1;
			break;
		}
		ret = rvx_dispatch(&tx, &c, &finish);
	}
	KUNIT_EXPECT_EQ(test, ret, -EPROTO);
	KUNIT_EXPECT_EQ(test, rvx_dispatch(&tx, &c, &finish), -ESTALE);
}

static void rollback_edges(struct kunit *test)
{
	struct rv_owner *v = test->priv;
	struct rvx_grant g;
	struct snapshot s;
	int i;

	KUNIT_ASSERT_EQ(test, pending(v, ITEM(9, 500), &g), 0);
	capture(v, &s);
	for (i = 0; i <= 16; i++) {
		bad_edge(test, &g, i);
		check_result(test, &s, false);
	}
}

static void typed_wire(struct kunit *test)
{
	struct bk_call c = { .entry = RVX_ID, .bus = RVX_ID, .channel = SLOT, .pc = 1 };
	u64 reply = (u64)RVX_INSPECT << 56 | (u64)RVX_ROLE << 48 | ITEM(9, 500);

	KUNIT_EXPECT_EQ(test, bk_rv_priority_v1(bk_event(&c), reply | BIT_ULL(32)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_rv_correction_v1(bk_event(&c), reply ^ BIT_ULL(48)), 0ULL);
	c.saved = 1;
	KUNIT_EXPECT_EQ(test, bk_rv_priority_v1(bk_event(&c), reply), 0ULL);
	c.saved = 0;
	c.channel = RV_LIMIT;
	KUNIT_EXPECT_EQ(test, bk_rv_correction_v1(bk_event(&c), reply), 0ULL);
}

static struct kunit_case exchange_cases[] = {
	KUNIT_CASE(full_priority),
	KUNIT_CASE(pinned_correction),
	KUNIT_CASE(policy_refusals),
	KUNIT_CASE(admission_guards),
	KUNIT_CASE(generation_limit),
	KUNIT_CASE(rollback_edges),
	KUNIT_CASE(typed_wire),
	{}
};

static struct kunit_suite exchange_suite = {
	.name = "blood-record-exchange",
	.init = exchange_init,
	.exit = exchange_exit,
	.test_cases = exchange_cases,
};
kunit_test_suite(exchange_suite);
