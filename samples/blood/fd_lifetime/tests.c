// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include "owner.h"

static int lifetime_init(struct kunit *test)
{
	return offer_isolate();
}

/* Every expectation runs after the last put, including error cases. */
static void check_offer(struct kunit *test, bool parity, u8 tag, u8 payload, int expected)
{
	struct offer o = {};
	unsigned int published = expected != -ECANCELED;
	s32 out = -1;
	int ret;

	ret = offer_run(&o, parity, tag, payload, &out);
	KUNIT_EXPECT_EQ(test, ret, expected < 0 ? expected : 0);
	KUNIT_EXPECT_EQ(test, out, expected < 0 ? -1 : expected);
	KUNIT_EXPECT_EQ(test, o.reservations, 1U);
	KUNIT_EXPECT_EQ(test, o.abandons, 1U - published);
	KUNIT_EXPECT_EQ(test, o.creates, 1U);
	KUNIT_EXPECT_EQ(test, o.installs, published);
	KUNIT_EXPECT_EQ(test, o.lookups, published);
	KUNIT_EXPECT_EQ(test, o.reads, published);
	KUNIT_EXPECT_EQ(test, o.closes, published);
	KUNIT_EXPECT_EQ(test, o.releases, 1U);
	KUNIT_EXPECT_TRUE(test, o.release_order_ok);
	KUNIT_EXPECT_EQ(test, o.phase, !published ? 5 : expected < 0 ? 3 : 4);
	KUNIT_EXPECT_EQ(test, o.slot, -1);
	KUNIT_EXPECT_NULL(test, o.pin);
	KUNIT_EXPECT_TRUE(test, offer_empty(current->files, false));
}

static void parity_reuse(struct kunit *test)
{
	check_offer(test, true, 129, 7, -ECANCELED);
	check_offer(test, true, 126, 7, 7);
}

static void floor_reuse(struct kunit *test)
{
	check_offer(test, false, 126, 42, -ECANCELED);
	check_offer(test, false, 129, 42, 42);
}

static void refused_after_read(struct kunit *test)
{
	check_offer(test, true, 128, 255, -EBADMSG);
	check_offer(test, false, 128, 255, -EBADMSG);
	check_offer(test, false, 128, 0, 0);
}

static void slot_full(struct kunit *test)
{
	struct offer o;
	s32 out = -1;
	int blocker, ret, cleanup;
	bool occupied;

	ret = offer_start(&o, 128, 17);
	if (ret) {
		KUNIT_FAIL(test, "private table unavailable: %d", ret);
		return;
	}
	blocker = __get_unused_fd_flags(0, 1);
	if (blocker < 0) {
		KUNIT_FAIL(test, "cannot reserve blocker: %d", blocker);
		return;
	}
	ret = offer_floor(&o, OFFER_SCOPE, OFFER_SCOPE, 0, &out);
	cleanup = offer_end(&o);
	occupied = !offer_empty(current->files, false);
	put_unused_fd(blocker);
	KUNIT_EXPECT_EQ(test, blocker, 0);
	KUNIT_EXPECT_EQ(test, ret, -EMFILE);
	KUNIT_EXPECT_EQ(test, cleanup, 0);
	KUNIT_EXPECT_TRUE(test, occupied);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, o.reservations, 0U);
	KUNIT_EXPECT_EQ(test, o.creates, 0U);
	KUNIT_EXPECT_EQ(test, o.releases, 0U);
	KUNIT_EXPECT_TRUE(test, offer_empty(current->files, false));
	check_offer(test, false, 128, 17, 17);
}

/* Native negative control: replay the install request in the read phase.
 * Supply the current reply so only the prohibited edge causes refusal.
 */
static void duplicate_install(struct kunit *test)
{
	struct offer o;
	struct bk_call c = { .entry = OFFER_SCOPE, .bus = OFFER_SCOPE };
	struct bk_request r = { .role = OFFER_ROLE, .op = OFFER_RESERVE, .resume = 1 };
	int ret, cleanup;

	ret = offer_start(&o, 128, 9);
	if (ret) {
		KUNIT_FAIL(test, "private table unavailable: %d", ret);
		return;
	}
	ret = offer_dispatch(&o, &c, &r);
	if (ret >= 0) {
		bk_resume(&c, &r, ret);
		r.op = OFFER_INSTALL;
		r.resume = 2;
		ret = offer_dispatch(&o, &c, &r);
		if (!ret) {
			bk_resume(&c, &r, ret);
			ret = offer_dispatch(&o, &c, &r);
		}
	}
	cleanup = offer_end(&o);
	KUNIT_EXPECT_EQ(test, ret, -EPROTO);
	KUNIT_EXPECT_EQ(test, cleanup, 0);
	KUNIT_EXPECT_EQ(test, o.phase, 2);
	KUNIT_EXPECT_EQ(test, o.installs, 1U);
	KUNIT_EXPECT_EQ(test, o.reads, 0U);
	KUNIT_EXPECT_EQ(test, o.closes, 1U);
	KUNIT_EXPECT_EQ(test, o.releases, 1U);
	KUNIT_EXPECT_TRUE(test, o.release_order_ok);
	KUNIT_EXPECT_TRUE(test, offer_empty(current->files, false));
}

static struct kunit_case lifetime_cases[] = {
	KUNIT_CASE(parity_reuse),
	KUNIT_CASE(floor_reuse),
	KUNIT_CASE(refused_after_read),
	KUNIT_CASE(slot_full),
	KUNIT_CASE(duplicate_install),
	{}
};

static struct kunit_suite lifetime_suite = {
	.name = "blood-fd-lifetime",
	.init = lifetime_init,
	.test_cases = lifetime_cases,
};
kunit_test_suite(lifetime_suite);
