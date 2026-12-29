// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/module.h>
#include <linux/blood/tcg_guest.h>

#ifdef CONFIG_SAMPLE_BLOOD_NETLINK_KUNIT_TEST
#include <linux/blood/notice.h>
BK_NOTICE_FAMILY(test_family, "bk_notice_9e", "bk_private");
BK_DEFINE_NOTICE(notify_run, bk_notice_step_v1)
#endif
#ifdef CONFIG_SAMPLE_BLOOD_PHY_KUNIT_TEST
#include "virtual.h"
#endif

enum component { NOTICE_COMPONENT, LINK_COMPONENT };

struct network_fixture {
	bool enabled;
#ifdef CONFIG_SAMPLE_BLOOD_NETLINK_KUNIT_TEST
	struct bk_notice notice;
#endif
#ifdef CONFIG_SAMPLE_BLOOD_PHY_KUNIT_TEST
	struct link_fixture link;
#endif
};

static void network_close(void *data)
{
	struct network_fixture *f = data;

	f->enabled = false;
#ifdef CONFIG_SAMPLE_BLOOD_PHY_KUNIT_TEST
	link_close(&f->link);
#endif
#ifdef CONFIG_SAMPLE_BLOOD_NETLINK_KUNIT_TEST
	bk_notice_close(&f->notice);
#endif
}

static int network_init(struct kunit *test)
{
	struct network_fixture *f;

	if (!bk_tcg_guest())
		return -EPERM;
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	if (!f)
		return -ENOMEM;
	f->enabled = true;
#ifdef CONFIG_SAMPLE_BLOOD_NETLINK_KUNIT_TEST
	f->notice.family = &test_family;
#endif
	test->priv = f;
	return kunit_add_action_or_reset(test, network_close, f);
}

static int network_start(struct network_fixture *f, enum component which, bool abort_setup)
{
	if (!f->enabled)
		return -EACCES;
#ifdef CONFIG_SAMPLE_BLOOD_NETLINK_KUNIT_TEST
	if (which == NOTICE_COMPONENT) {
		s32 out;
		int ret = notify_run(&f->notice, BK_NOTICE_REGISTER, &out);

		if (ret || !abort_setup)
			return ret;
		ret = bk_notice_join(&f->notice);
		bk_notice_close(&f->notice);
		return ret ?: -ECANCELED;
	}
#endif
#ifdef CONFIG_SAMPLE_BLOOD_PHY_KUNIT_TEST
	if (which == LINK_COMPONENT)
		return link_open(&f->link, abort_setup);
#endif
	return -EOPNOTSUPP;
}

static void network_disabled(struct kunit *test)
{
	struct network_fixture *f = test->priv;

	f->enabled = false;
	KUNIT_EXPECT_EQ(test, network_start(f, NOTICE_COMPONENT, false), -EACCES);
	KUNIT_EXPECT_EQ(test, network_start(f, LINK_COMPONENT, false), -EACCES);
	f->enabled = true;
#ifdef CONFIG_SAMPLE_BLOOD_NETLINK_KUNIT_TEST
	KUNIT_EXPECT_NULL(test, f->notice.net);
	KUNIT_EXPECT_FALSE(test, f->notice.registered);
#else
	KUNIT_EXPECT_EQ(test, network_start(f, NOTICE_COMPONENT, false), -EOPNOTSUPP);
#endif
#ifdef CONFIG_SAMPLE_BLOOD_PHY_KUNIT_TEST
	KUNIT_EXPECT_NULL(test, f->link.bus);
	KUNIT_EXPECT_FALSE(test, f->link.driver_live);
#else
	KUNIT_EXPECT_EQ(test, network_start(f, LINK_COMPONENT, false), -EOPNOTSUPP);
#endif
}

#ifdef CONFIG_SAMPLE_BLOOD_NETLINK_KUNIT_TEST
static void notice_listeners(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, NOTICE_COMPONENT, false), 0);
	KUNIT_EXPECT_FALSE(test, net_eq(n->net, &init_net));
	KUNIT_EXPECT_GT(test, n->family->mcgrp_offset, 0U);
	KUNIT_EXPECT_EQ(test, network_start(f, NOTICE_COMPONENT, false), -EALREADY);
	KUNIT_ASSERT_EQ(test, notify_run(n, BK_NOTICE_QUERY, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, notify_run(n, BK_NOTICE_IF_PRESENT, &out), -ENODATA);
	KUNIT_EXPECT_EQ(test, n->allocated, 0U);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	KUNIT_EXPECT_TRUE(test, net_eq(sock_net(n->rx->sk), n->net));
	KUNIT_EXPECT_EQ(test, bk_notice_join(n), -EALREADY);
	KUNIT_EXPECT_EQ(test, genl_has_listeners(n->family, n->net, 0), 1);
	KUNIT_ASSERT_EQ(test, notify_run(n, BK_NOTICE_QUERY, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_ASSERT_EQ(test, bk_notice_leave(n), 0);
	KUNIT_ASSERT_EQ(test, notify_run(n, BK_NOTICE_QUERY, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, bk_notice_leave(n), -ENODEV);
}

/* Release the received reference on every parse outcome, before assertions. */
static int check_notice_values(struct bk_notice *n, u8 kind, u16 count)
{
	static const struct nla_policy schema[] = {
		[BK_NOTICE_KIND] = { .type = NLA_U8 },
		[BK_NOTICE_COUNT] = { .type = NLA_U16 },
	};
	struct nlattr *attrs[ARRAY_SIZE(schema)] = {};
	struct sock *sk = n->rx->sk;
	struct genlmsghdr *gen;
	struct nlmsghdr *nlh;
	struct sk_buff *skb;
	int ret;

	skb = skb_recv_datagram(sk, MSG_DONTWAIT, &ret);
	if (!skb)
		return ret;
	ret = -EBADMSG;
	if (skb->len != NLMSG_HDRLEN + GENL_HDRLEN + nla_total_size(1) + nla_total_size(2) ||
	    NETLINK_CB(skb).dst_group != n->family->mcgrp_offset)
		goto out;
	nlh = nlmsg_hdr(skb);
	if (nlh->nlmsg_len != skb->len || nlh->nlmsg_type != n->family->id ||
	    nlh->nlmsg_seq != 1 || nlh->nlmsg_pid || nlh->nlmsg_flags)
		goto out;
	gen = nlmsg_data(nlh);
	if (gen->cmd != 1 || gen->version != 1 || gen->reserved)
		goto out;
	ret = genlmsg_parse(nlh, n->family, attrs, BK_NOTICE_COUNT, schema, NULL);
	if (!ret && (!attrs[BK_NOTICE_KIND] || !attrs[BK_NOTICE_COUNT] ||
		     nla_get_u8(attrs[BK_NOTICE_KIND]) != kind ||
		     nla_get_u16(attrs[BK_NOTICE_COUNT]) != count))
		ret = -EBADMSG;
out:
	skb_free_datagram(sk, skb);
	return ret;
}

static int check_notification(struct bk_notice *n)
{
	return check_notice_values(n, 2, 513);
}

static void notice_delivery(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, NOTICE_COMPONENT, false), 0);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	KUNIT_EXPECT_EQ(test, bk_notice_filter(n->net->genl_sock, NULL, n), 1);
	KUNIT_ASSERT_EQ(test, notify_run(n, BK_NOTICE_IF_PRESENT, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	KUNIT_EXPECT_EQ(test, check_notification(n), 0);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	KUNIT_EXPECT_EQ(test, n->allocated, 1U);
	KUNIT_EXPECT_EQ(test, n->handed, 1U);
	KUNIT_EXPECT_EQ(test, n->cancelled, 0U);
}

static void notice_cancel(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, NOTICE_COMPONENT, false), 0);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	KUNIT_EXPECT_EQ(test, notify_run(n, BK_NOTICE_CANCEL, &out), -ECANCELED);
	n->short_buffer = true;
	KUNIT_EXPECT_EQ(test, notify_run(n, BK_NOTICE_SEND, &out), -EMSGSIZE);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, n->cancelled, 2U);
	KUNIT_EXPECT_EQ(test, n->handed, 0U);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	n->short_buffer = false;
	KUNIT_ASSERT_EQ(test, notify_run(n, BK_NOTICE_SEND, &out), 0);
	KUNIT_EXPECT_EQ(test, check_notification(n), 0);
	KUNIT_EXPECT_EQ(test, n->allocated, n->cancelled + n->handed);
}

static void notice_ownership(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, NOTICE_COMPONENT, false), 0);
	KUNIT_EXPECT_EQ(test, notify_run(n, BK_NOTICE_SEND, &out), -ESRCH);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, n->handed, 1U);
	KUNIT_EXPECT_EQ(test, n->cancelled, 0U);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	KUNIT_ASSERT_EQ(test, notify_run(n, BK_NOTICE_SEND, &out), 0);
	/* Leave one datagram queued for socket release. */
	KUNIT_EXPECT_EQ(test, bk_notice_close(n), 0);
	KUNIT_EXPECT_EQ(test, bk_notice_close(n), 0);
	KUNIT_EXPECT_EQ(test, notify_run(n, BK_NOTICE_QUERY, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, n->handed, 2U);
	KUNIT_EXPECT_NULL(test, n->rx);
	KUNIT_EXPECT_NULL(test, n->net);
}

static void notice_rollback(struct kunit *test)
{
	struct network_fixture *f = test->priv;

	KUNIT_ASSERT_EQ(test, network_start(f, NOTICE_COMPONENT, true), -ECANCELED);
	KUNIT_EXPECT_NULL(test, f->notice.net);
	KUNIT_EXPECT_NULL(test, f->notice.rx);
	KUNIT_EXPECT_FALSE(test, f->notice.registered);
	KUNIT_ASSERT_EQ(test, network_start(f, NOTICE_COMPONENT, false), 0);
	KUNIT_ASSERT_EQ(test, bk_notice_join(&f->notice), 0);
}
#endif

#ifdef CONFIG_SAMPLE_BLOOD_PHY_KUNIT_TEST
static void link_registration(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct link_fixture *l = &f->link;
	struct registers *v;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, LINK_COMPONENT, false), 0);
	v = l->bus->priv;
	KUNIT_EXPECT_EQ(test, v->probes, 1U);
	KUNIT_EXPECT_EQ(test, l->phy->state, PHY_READY);
	KUNIT_EXPECT_PTR_EQ(test, l->phy->drv, &virtual_driver);
	KUNIT_EXPECT_PTR_EQ(test, l->bus->mdio_map[TEST_ADDR], &l->phy->mdio);
	KUNIT_EXPECT_EQ(test, network_start(f, LINK_COMPONENT, false), -EALREADY);
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_PROBE, &out), -ENODEV);
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_C22, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0x1234);
	KUNIT_EXPECT_EQ(test, v->base, 0x1234);
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_C45, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0xabcd);
	KUNIT_EXPECT_EQ(test, v->vendor, 0xabcd);
	KUNIT_EXPECT_EQ(test, v->writes45, 1U);
	KUNIT_EXPECT_EQ(test, v->reads45, 1U);
	KUNIT_EXPECT_EQ(test, v->base, 0x1234);
}

static void link_pages(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct link_fixture *l = &f->link;
	struct registers *v;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, LINK_COMPONENT, false), 0);
	v = l->bus->priv;
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_PAGE, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0x5678);
	KUNIT_EXPECT_EQ(test, v->bank, 0x5678);
	KUNIT_EXPECT_EQ(test, v->base, 0);
	KUNIT_EXPECT_EQ(test, v->page, 0);
	KUNIT_EXPECT_EQ(test, v->restores, 2U);
	out = -1;
	v->reject_data = true;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_PAGE, &out), -EIO);
	KUNIT_EXPECT_EQ(test, v->page, 0);
	KUNIT_EXPECT_EQ(test, v->restores, 3U);
	KUNIT_EXPECT_EQ(test, out, -1);
	v->reject_restore = true;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_PAGE, &out), -EIO);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, v->page, BK_PHY_PAGE);
	KUNIT_EXPECT_EQ(test, v->restores, 4U);
	v->reject_data = false;
	v->reject_restore = false;
	KUNIT_ASSERT_EQ(test, phy_write(l->phy, BK_PHY_SELECTOR, 0), 0);
	KUNIT_EXPECT_EQ(test, v->page, 0);

	/* Make the completed page write visible despite the restore error. */
	v->bank = 0;
	v->reject_restore = true;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_PAGE, &out), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, v->page, BK_PHY_PAGE);
	KUNIT_EXPECT_EQ(test, v->bank, 0x5678);
	KUNIT_EXPECT_EQ(test, v->restores, 6U);
	v->reject_restore = false;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_C22, &out), -EUCLEAN);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, v->page, BK_PHY_PAGE);
	KUNIT_EXPECT_EQ(test, v->base, 0);
	KUNIT_EXPECT_EQ(test, v->bank, 0x5678);
	KUNIT_EXPECT_EQ(test, v->restores, 6U);

	KUNIT_ASSERT_EQ(test, phy_write(l->phy, BK_PHY_SELECTOR, 0), 0);
	KUNIT_EXPECT_EQ(test, v->page, 0);
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_C22, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0x1234);
	KUNIT_EXPECT_EQ(test, v->base, 0x1234);
	KUNIT_EXPECT_EQ(test, v->bank, 0x5678);
	KUNIT_EXPECT_EQ(test, v->restores, 7U);
}

static void link_transitions(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct link_fixture *l = &f->link;
	struct registers *v;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, LINK_COMPONENT, false), 0);
	v = l->bus->priv;
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_ANEG, &out), 0);
	KUNIT_EXPECT_EQ(test, v->control, BMCR_ANENABLE | BMCR_ANRESTART);
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_STATUS, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	v->status = BMSR_LSTATUS;
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_STATUS, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	v->status |= BMSR_ANEGCOMPLETE;
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_STATUS, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 1);
	KUNIT_EXPECT_EQ(test, l->phy->speed, SPEED_100);
	KUNIT_EXPECT_EQ(test, l->phy->duplex, DUPLEX_FULL);
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_SUSPEND, &out), 0);
	KUNIT_EXPECT_TRUE(test, l->phy->suspended);
	KUNIT_EXPECT_FALSE(test, l->phy->link);
	KUNIT_EXPECT_EQ(test, v->control, BMCR_PDOWN);
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_STATUS, &out), -EHOSTDOWN);
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_RESUME, &out), 0);
	KUNIT_EXPECT_FALSE(test, l->phy->suspended);
	KUNIT_EXPECT_EQ(test, v->control, BMCR_ANENABLE);
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_RESUME, &out), -EALREADY);
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_STATUS, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
}

static void link_refusals(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct link_fixture *l = &f->link;
	struct registers *v;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, LINK_COMPONENT, false), 0);
	v = l->bus->priv;
	v->reject_c45 = true;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_C45, &out), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, v->reads45, 0U);
	KUNIT_EXPECT_EQ(test, v->vendor, 0);
	v->reject_control = true;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_ANEG, &out), -EIO);
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_SUSPEND, &out), -EIO);
	KUNIT_EXPECT_FALSE(test, l->phy->suspended);
	v->reject_status = true;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_STATUS, &out), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, out, -1);
	v->reject_control = false;
	KUNIT_ASSERT_EQ(test, link_call(l, BK_LINK_SUSPEND, &out), 0);
	v->reject_control = true;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_RESUME, &out), -EIO);
	KUNIT_EXPECT_TRUE(test, l->phy->suspended);
	v->reject_control = false;
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_RESUME, &out), 0);
}

static void link_rollback(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct link_fixture *l = &f->link;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, network_start(f, LINK_COMPONENT, true), -ECANCELED);
	KUNIT_EXPECT_NULL(test, l->phy);
	KUNIT_EXPECT_NULL(test, l->bus);
	KUNIT_EXPECT_FALSE(test, l->driver_live || l->bus_live || l->device_live);
	KUNIT_EXPECT_EQ(test, l->removes, 1U);
	KUNIT_ASSERT_EQ(test, network_start(f, LINK_COMPONENT, false), 0);
	link_close(l);
	link_close(l);
	KUNIT_EXPECT_EQ(test, l->removes, 2U);
	KUNIT_EXPECT_EQ(test, link_call(l, BK_LINK_STATUS, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, -1);
}
#endif

#ifdef CONFIG_SAMPLE_BLOOD_LINK_REPORT_KUNIT_TEST
#include "report.h"
#endif

#ifdef CONFIG_SAMPLE_BLOOD_NOTICE_U32_KUNIT_TEST
#include "wide.h"
#include "wide_test.h"
#endif

static struct kunit_case network_cases[] = {
	KUNIT_CASE(network_disabled),
#ifdef CONFIG_SAMPLE_BLOOD_NETLINK_KUNIT_TEST
	KUNIT_CASE(notice_listeners),
	KUNIT_CASE(notice_delivery),
	KUNIT_CASE(notice_cancel),
	KUNIT_CASE(notice_ownership),
	KUNIT_CASE(notice_rollback),
#endif
#ifdef CONFIG_SAMPLE_BLOOD_PHY_KUNIT_TEST
	KUNIT_CASE(link_registration),
	KUNIT_CASE(link_pages),
	KUNIT_CASE(link_transitions),
	KUNIT_CASE(link_refusals),
	KUNIT_CASE(link_rollback),
#endif
#ifdef CONFIG_SAMPLE_BLOOD_LINK_REPORT_KUNIT_TEST
	KUNIT_CASE(report_states),
	KUNIT_CASE(report_gates),
	KUNIT_CASE(report_errors),
#endif
#ifdef CONFIG_SAMPLE_BLOOD_NOTICE_U32_KUNIT_TEST
	KUNIT_CASE(wide_totals),
	KUNIT_CASE(wide_masks),
	KUNIT_CASE(wide_authority),
	KUNIT_CASE(wide_failures),
	KUNIT_CASE(wide_protocol),
	KUNIT_CASE(wide_consumption),
	KUNIT_CASE(wide_wire),
#endif
	{}
};

static struct kunit_suite network_suite = {
	.name = "blood-network",
	.init = network_init,
	.test_cases = network_cases,
};
kunit_test_suite(network_suite);
MODULE_LICENSE("GPL");
