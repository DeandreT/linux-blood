/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BK_TEST_LINK_REPORT_H
#define BK_TEST_LINK_REPORT_H

#include <linux/blood/binary_notice.h>

BK_DEFINE_BINARY_NOTICE(report_sample, bk_report_down_v1, bk_report_up_v1)

/* One synchronous observation, serialized by the owning test. Never
 * enter the notice runner from inside a PHY callback or with its locks.
 */
static int report_link(struct network_fixture *f, s32 *out)
{
	s32 sample;
	int ret;

	if (!f->enabled)
		return -EACCES;
	ret = link_call(&f->link, BK_LINK_STATUS, &sample);
	if (ret)
		return ret;
	return report_sample(&f->notice, sample, out);
}

static int report_open(struct network_fixture *f)
{
	int ret;

	/* network_init installed network_close before either component. */
	ret = network_start(f, LINK_COMPONENT, false);
	if (ret)
		return ret;
	return network_start(f, NOTICE_COMPONENT, false);
}

static void report_states(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	struct registers *v;
	static const struct {
		u16 bits;
		u16 unavailable;
	} observations[] = {
		{ BMSR_LSTATUS, 1 },
		{ BMSR_LSTATUS | BMSR_ANEGCOMPLETE, 0 },
		{ BMSR_ANEGCOMPLETE, 1 },
	};
	unsigned int i;
	s32 out;

	KUNIT_ASSERT_EQ(test, report_open(f), 0);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	KUNIT_ASSERT_EQ(test, link_call(&f->link, BK_LINK_ANEG, &out), 0);
	v = f->link.bus->priv;
	for (i = 0; i < ARRAY_SIZE(observations); i++) {
		v->status = observations[i].bits;
		out = -1;
		KUNIT_ASSERT_EQ(test, report_link(f, &out), 0);
		KUNIT_EXPECT_EQ(test, out, 0);
		KUNIT_EXPECT_EQ(test, check_notice_values(n, 1, observations[i].unavailable), 0);
		KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
		KUNIT_EXPECT_EQ(test, n->allocated, i + 1);
		KUNIT_EXPECT_EQ(test, n->handed, i + 1);
		KUNIT_EXPECT_EQ(test, n->cancelled, 0U);
	}
	network_close(f);
	KUNIT_EXPECT_NULL(test, n->net);
	KUNIT_EXPECT_NULL(test, n->rx);
	KUNIT_EXPECT_FALSE(test, n->registered || n->joined);
	KUNIT_EXPECT_NULL(test, f->link.phy);
	KUNIT_EXPECT_NULL(test, f->link.bus);
	KUNIT_EXPECT_EQ(test, f->link.removes, 1U);
}

static void report_gates(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	s32 out = -1;

	f->enabled = false;
	KUNIT_EXPECT_EQ(test, report_link(f, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, out, -1);
	f->enabled = true;
	KUNIT_ASSERT_EQ(test, report_open(f), 0);
	KUNIT_EXPECT_EQ(test, report_link(f, &out), -ENODATA);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	KUNIT_EXPECT_EQ(test, report_sample(n, -1, &out), -EPROTO);
	KUNIT_EXPECT_EQ(test, report_sample(n, 2, &out), -EPROTO);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	KUNIT_EXPECT_EQ(test, n->allocated, 0U);
	KUNIT_EXPECT_EQ(test, n->handed, 0U);
	KUNIT_EXPECT_EQ(test, n->cancelled, 0U);
}

static void report_errors(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	struct registers *v;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, report_open(f), 0);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	v = f->link.bus->priv;
	v->reject_status = true;
	KUNIT_EXPECT_EQ(test, report_link(f, &out), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, n->allocated, 0U);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	v->reject_status = false;
	v->status = BMSR_LSTATUS | BMSR_ANEGCOMPLETE;
	n->short_buffer = true;
	KUNIT_EXPECT_EQ(test, report_link(f, &out), -EMSGSIZE);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, n->allocated, 1U);
	KUNIT_EXPECT_EQ(test, n->cancelled, 1U);
	KUNIT_EXPECT_EQ(test, n->handed, 0U);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	n->short_buffer = false;
	KUNIT_ASSERT_EQ(test, report_link(f, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, check_notice_values(n, 1, 0), 0);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	KUNIT_EXPECT_EQ(test, n->handed, 1U);
	KUNIT_EXPECT_EQ(test, n->allocated, n->cancelled + n->handed);
}
#endif
