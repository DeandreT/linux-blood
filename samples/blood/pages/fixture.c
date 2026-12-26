// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/pages.h>
#include <linux/module.h>

extern u64 bk_pair_step_v1(u64 event, u64 reply);
extern u64 bk_space_step_v1(u64 event, u64 reply);

BK_DEFINE_PAGES_RUNNER(run_pair, bk_pair_step_v1, 0)
BK_DEFINE_PAGES_RUNNER(run_space, bk_space_step_v1, 1)

static void pair_policy(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, run_pair(), 0);
}

static void space_policy(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, run_space(), 0);
}

static void partial_pair(struct kunit *test)
{
	struct bk_pages_counts counts = {};

	KUNIT_EXPECT_EQ(test, run_pair_observed(BK_PAGES_AFTER_FIRST, &counts), -ENOMEM);
	KUNIT_EXPECT_EQ(test, counts.injected, 1U);
	KUNIT_EXPECT_EQ(test, counts.pages, 1U);
	KUNIT_EXPECT_EQ(test, counts.page_puts, 1U);
	KUNIT_EXPECT_EQ(test, counts.users, 0U);
	KUNIT_EXPECT_EQ(test, counts.user_puts, 0U);
}

static void partial_space(struct kunit *test)
{
	struct bk_pages_counts counts = {};

	KUNIT_EXPECT_EQ(test, run_space_observed(BK_PAGES_AFTER_MM, &counts), -ENOMEM);
	KUNIT_EXPECT_EQ(test, counts.injected, 1U);
	KUNIT_EXPECT_EQ(test, counts.users, 1U);
	KUNIT_EXPECT_EQ(test, counts.user_puts, 1U);
	KUNIT_EXPECT_EQ(test, counts.pages, 0U);
	KUNIT_EXPECT_EQ(test, counts.page_puts, 0U);
}

/* Direct negative controls use the same authorizer. No fatal assertions
 * between acquisition and cleanup: KUnit aborts by exiting the test thread.
 */
static int step(struct bk_pages *s, u8 op, u32 arg)
{
	struct bk_call c = {
		.entry = BK_PAGES_ID, .bus = BK_PAGES_ID,
		.channel = s->channel, .pc = s->next,
	};
	struct bk_request r = {
		.op = op, .role = BK_PAGES_ROLE, .resume = s->next + 1, .arg = arg,
	};

	return bk_pages_dispatch(s, &c, &r);
}

static void page_limits(struct kunit *test)
{
	struct bk_pages s = { .owner = current };
	struct page *dest;
	char bytes[4];
	int ret, i, alias_count;

	KUNIT_EXPECT_EQ(test, step(&s, 0xf7, 0), -EPROTO);
	ret = step(&s, 0xf0, 0);
	KUNIT_EXPECT_EQ(test, ret, 2);
	if (ret != 2)
		goto out;
	KUNIT_EXPECT_EQ(test, bk_pages_pair_count(&s), 2);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, step(&s, 0xf1 + i, 2), -EPROTO);
		ret = step(&s, 0xf1 + i, i);
		KUNIT_EXPECT_EQ(test, ret, page_to_nid(s.page[i]));
	}
	KUNIT_EXPECT_EQ(test, step(&s, 0xf3, 0xff0002), -ERANGE);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf3, 0x00ff02), -ERANGE);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf3, 0), -ERANGE);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf3, 33), -ERANGE);
	/* Temporarily substitute the source for the destination; restore
	 * ownership before any assertion or release.
	 */
	dest = s.page[1];
	s.page[1] = s.page[0];
	alias_count = bk_pages_pair_count(&s);
	ret = step(&s, 0xf3, 0xfc04);
	s.page[1] = dest;
	KUNIT_EXPECT_EQ(test, alias_count, -ESTALE);
	KUNIT_EXPECT_EQ(test, ret, -ESTALE);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf3, 0xfc04), 0);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf4, 0xff02), -ERANGE);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf4, 0xfd02), 0);
	memcpy_from_page(bytes, s.page[1], 252, sizeof(bytes));
	KUNIT_EXPECT_MEMEQ(test, bytes, "A\0\0D", 4);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf5, 256), -ERANGE);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf5, 253), 0);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf6, 0), 0);
	KUNIT_EXPECT_EQ(test, bk_pages_pair_count(&s), -ESTALE);
	KUNIT_EXPECT_EQ(test, s.counts.page_puts, 2U);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf0, 0), -ESTALE);
out:
	bk_pages_close(&s, false);
	KUNIT_EXPECT_NULL(test, s.page[0]);
	KUNIT_EXPECT_NULL(test, s.page[1]);
}

static void space_trial(struct kunit *test, bool abort_mapped)
{
	struct bk_pages s = { .owner = current, .channel = 1 };
	struct mm_struct *mm;
	struct page *page;
	bool revived;
	int ret;

	ret = step(&s, 0xf7, 0);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret)
		goto out;
	mm = s.mm;
	page = s.page[0];
	KUNIT_EXPECT_EQ(test, step(&s, 0xfb, 0), -EPROTO);
	ret = step(&s, 0xf8, 0);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret)
		goto out;
	/* Actual miss and fallback, before the private VMA exists. */
	KUNIT_EXPECT_EQ(test, bk_pages_view(mm, true), 0);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf9, 3), -EACCES);
	KUNIT_EXPECT_EQ(test, step(&s, 0xf9, 5), -EACCES);
	KUNIT_EXPECT_EQ(test, mm->map_count, 0);
	ret = step(&s, 0xf9, 1);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret)
		goto out;
	KUNIT_EXPECT_EQ(test, step(&s, 0xfa, 0), 1);
	KUNIT_EXPECT_EQ(test, bk_pages_view(mm, true), 1);
	KUNIT_EXPECT_EQ(test, step(&s, 0xfb, 1), -EPROTO);
	ret = step(&s, 0xfb, 0);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret)
		goto out;
	KUNIT_EXPECT_TRUE(test, folio_mapped(page_folio(page)));
	KUNIT_EXPECT_EQ(test, bk_pages_view(mm, false), 1);
	KUNIT_EXPECT_EQ(test, step(&s, 0xfd, 0), -EPROTO);
	/* Observer pins keep only storage alive, never an extra mm user. */
	mmgrab(mm);
	get_page(page);
	if (abort_mapped) {
		bk_pages_close(&s, false);
	} else {
		KUNIT_EXPECT_EQ(test, step(&s, 0xfc, 0), 0);
		KUNIT_EXPECT_FALSE(test, folio_mapped(page_folio(page)));
		/* Zap removed the PTE, not the VMA. */
		KUNIT_EXPECT_EQ(test, bk_pages_view(mm, false), 1);
		KUNIT_EXPECT_EQ(test, step(&s, 0xfd, 1), 0);
	}
	KUNIT_EXPECT_EQ(test, s.counts.users, 2U);
	KUNIT_EXPECT_EQ(test, s.counts.user_puts, 2U);
	KUNIT_EXPECT_EQ(test, s.counts.pages, 1U);
	KUNIT_EXPECT_EQ(test, s.counts.page_puts, 1U);
	KUNIT_EXPECT_FALSE(test, folio_mapped(page_folio(page)));
	KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(page)), 1);
	revived = mmget_not_zero(mm);
	KUNIT_EXPECT_FALSE(test, revived);
	if (revived)
		mmput(mm);
	KUNIT_EXPECT_EQ(test, step(&s, 0xfa, 0), -ESTALE);
	put_page(page);
	mmdrop(mm);
out:
	bk_pages_close(&s, false);
	KUNIT_EXPECT_NULL(test, s.mm);
	KUNIT_EXPECT_NULL(test, s.page[0]);
}

static void mapped_abort(struct kunit *test)
{
	space_trial(test, true);
}

static void deferred_release(struct kunit *test)
{
	space_trial(test, false);
}

static void denied_scope(struct kunit *test)
{
	struct bk_pages s = {};
	struct bk_call c = { .entry = BK_PAGES_ID, .bus = BK_PAGES_ID };
	struct bk_request r = { .op = 0xf0, .role = BK_PAGES_ROLE, .resume = 1 };

	KUNIT_EXPECT_EQ(test, bk_pages_dispatch(&s, &c, &r), -EPERM);
	s.owner = current;
	r.role--;
	KUNIT_EXPECT_EQ(test, bk_pages_dispatch(&s, &c, &r), -EPROTO);
	r.role++;
	c.bus = BK_BUS_USB;
	KUNIT_EXPECT_EQ(test, bk_pages_dispatch(&s, &c, &r), -EPROTO);
	c.bus = BK_PAGES_ID;
	c.pc = 1;
	KUNIT_EXPECT_EQ(test, bk_pages_dispatch(&s, &c, &r), -ESTALE);
	KUNIT_EXPECT_NULL(test, s.page[0]);
	bk_pages_close(&s, false);
}

static struct kunit_case pages_cases[] = {
	KUNIT_CASE(pair_policy),
	KUNIT_CASE(space_policy),
	KUNIT_CASE(page_limits),
	KUNIT_CASE(mapped_abort),
	KUNIT_CASE(deferred_release),
	KUNIT_CASE(denied_scope),
	KUNIT_CASE(partial_pair),
	KUNIT_CASE(partial_space),
	{}
};

static struct kunit_suite pages_suite = {
	.name = "blood-pages",
	.test_cases = pages_cases,
};
kunit_test_suite(pages_suite);
