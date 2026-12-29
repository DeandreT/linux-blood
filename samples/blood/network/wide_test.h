/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_NETWORK_WIDE_TEST_H
#define BLOOD_NETWORK_WIDE_TEST_H

static struct wide_grant wide_allow(struct network_fixture *f, u8 kind, u32 input, u8 param)
{
	return (struct wide_grant) {
		.owner = &f->notice, .kind = kind, .input = input, .parameter = param,
		.allow = true,
	};
}

static int wide_setup(struct network_fixture *f)
{
	int ret = network_start(f, NOTICE_COMPONENT, false);

	return ret ?: bk_notice_join(&f->notice);
}

/* Alignment makes the old u16 and new u32 occupy the same space. Check raw
 * types (including flags), individual lengths, order and exact termination.
 */
static int wide_parse(struct bk_notice *n, struct sk_buff *skb, u8 kind, u32 value)
{
	struct nlmsghdr *nlh = nlmsg_hdr(skb);
	struct genlmsghdr *gen;
	struct nlattr *a;
	int left = nla_total_size(sizeof(u8)) + nla_total_size(sizeof(u32));

	if (skb->len != NLMSG_HDRLEN + GENL_HDRLEN + left ||
	    NETLINK_CB(skb).dst_group != n->family->mcgrp_offset ||
	    nlh->nlmsg_len != skb->len || nlh->nlmsg_type != n->family->id ||
	    nlh->nlmsg_seq != 1 || nlh->nlmsg_pid || nlh->nlmsg_flags)
		return -EBADMSG;
	gen = nlmsg_data(nlh);
	if (gen->cmd != 1 || gen->version != 1 || gen->reserved)
		return -EBADMSG;
	a = (struct nlattr *)((u8 *)gen + GENL_HDRLEN);
	if (!nla_ok(a, left) || a->nla_type != BK_NOTICE_KIND ||
	    nla_len(a) != sizeof(u8) || nla_get_u8(a) != kind)
		return -EBADMSG;
	a = nla_next(a, &left);
	if (!nla_ok(a, left) || a->nla_type != W_ATTR_VALUE ||
	    nla_len(a) != sizeof(u32) || nla_get_u32(a) != value ||
	    left != nla_total_size(sizeof(u32)))
		return -EBADMSG;
	return 0;
}

static int wide_receive(struct bk_notice *n, u8 kind, u32 value, bool check_bad)
{
	struct sock *sk = n->rx->sk;
	struct sk_buff *skb;
	int ret;

	skb = skb_recv_datagram(sk, MSG_DONTWAIT, &ret);
	if (!skb)
		return ret;
	ret = wide_parse(n, skb, kind, value);
	if (!ret && check_bad) {
		struct sk_buff *copy = skb_copy(skb, GFP_KERNEL);
		struct nlattr *a;

		if (!copy) {
			ret = -ENOMEM;
			goto out;
		}
		if (wide_parse(n, copy, kind, value))
			ret = -EPROTO;
		a = (struct nlattr *)(copy->data + NLMSG_HDRLEN + GENL_HDRLEN +
				      nla_total_size(sizeof(u8)));
		a->nla_type = BK_NOTICE_COUNT;
		if (wide_parse(n, copy, kind, value) != -EBADMSG)
			ret = -EPROTO;
		a->nla_type = W_ATTR_VALUE | NLA_F_NESTED;
		if (wide_parse(n, copy, kind, value) != -EBADMSG)
			ret = -EPROTO;
		a->nla_type = W_ATTR_VALUE;
		a->nla_len = nla_attr_size(sizeof(u16));
		if (wide_parse(n, copy, kind, value) != -EBADMSG)
			ret = -EPROTO;
		kfree_skb(copy);
	}
out:
	skb_free_datagram(sk, skb);
	return ret;
}

static void wide_totals(struct kunit *test)
{
	static const struct { u32 base; u8 batch; u32 expected; } rows[] = {
		{ 0, 0, 0 }, { 65534, 1, 65535 }, { 65535, 1, 65536 },
		{ 99900, 100, 100000 }, { 0x7fffffff, 1, 0x80000000 },
		{ 0xffffff00, 255, U32_MAX },
	};
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, wide_setup(f), 0);
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		struct wide_grant g = wide_allow(f, W_TOTAL, rows[i].base, rows[i].batch);
		s32 out = -1;

		KUNIT_ASSERT_EQ(test, wide_total_run(f, &g, &out), 0);
		KUNIT_EXPECT_EQ(test, out, 0);
		KUNIT_EXPECT_EQ(test, wide_receive(n, W_TOTAL, rows[i].expected, !i), 0);
		KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	}
	KUNIT_EXPECT_EQ(test, n->handed, i);
	KUNIT_EXPECT_EQ(test, n->allocated, i);
}

static void wide_masks(struct kunit *test)
{
	static const struct { u32 observed; u8 enabled; u32 expected; } rows[] = {
		{ U32_MAX, 0, 0 }, { U32_MAX, 255, U32_MAX },
		{ 0x80000001, 0x80, 0x80000000 }, { 0xa55ac33c, 0x0f, 0x050a030c },
	};
	struct network_fixture *f = test->priv;
	unsigned int i;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, wide_setup(f), 0);
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		struct wide_grant g = wide_allow(f, W_MASK, rows[i].observed, rows[i].enabled);

		KUNIT_ASSERT_EQ(test, wide_mask_run(f, &g, &out), 0);
		KUNIT_EXPECT_EQ(test, out, 0);
		KUNIT_EXPECT_EQ(test, wide_receive(&f->notice, W_MASK, rows[i].expected, false), 0);
	}
	KUNIT_EXPECT_EQ(test, check_notification(&f->notice), -EAGAIN);
	KUNIT_ASSERT_EQ(test, notify_run(&f->notice, BK_NOTICE_SEND, &out), 0);
	KUNIT_EXPECT_EQ(test, check_notification(&f->notice), 0);
}

static void wide_authority(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	struct wide_grant g = wide_allow(f, W_TOTAL, 1, 2);
	s32 out = -1;

	KUNIT_EXPECT_EQ(test, wide_total_run(f, &g, &out), -ENODEV);
	KUNIT_ASSERT_EQ(test, network_start(f, NOTICE_COMPONENT, false), 0);
	g = wide_allow(f, W_TOTAL, 1, 2);
	KUNIT_EXPECT_EQ(test, wide_total_run(f, &g, &out), -ENODATA);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	KUNIT_EXPECT_EQ(test, wide_total_run(f, &g, &out), -EACCES);
	g = wide_allow(f, W_MASK, 1, 2);
	KUNIT_EXPECT_EQ(test, wide_total_run(f, &g, &out), -EACCES);
	g = wide_allow(f, W_TOTAL, 1, 2);
	g.owner = NULL;
	KUNIT_EXPECT_EQ(test, wide_total_run(f, &g, &out), -EACCES);
	g = wide_allow(f, W_MASK, 1, 2);
	f->enabled = false;
	KUNIT_EXPECT_EQ(test, wide_mask_run(f, &g, &out), -EACCES);
	f->enabled = true;
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, n->allocated, 0U);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
}

static void wide_failures(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	struct wide_grant g = wide_allow(f, W_TOTAL, 3, 1);
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, wide_setup(f), 0);
	g.fail_alloc = true;
	KUNIT_EXPECT_EQ(test, wide_total_run(f, &g, &out), -ENOMEM);
	KUNIT_EXPECT_EQ(test, n->allocated, 0U);
	g = wide_allow(f, W_TOTAL, U32_MAX, 1);
	KUNIT_EXPECT_EQ(test, wide_total_run(f, &g, &out), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, n->cancelled, 1U);
	n->short_buffer = true;
	g = wide_allow(f, W_MASK, U32_MAX, 1);
	KUNIT_EXPECT_EQ(test, wide_mask_run(f, &g, &out), -EMSGSIZE);
	n->short_buffer = false;
	KUNIT_EXPECT_EQ(test, n->cancelled, 2U);
	KUNIT_EXPECT_EQ(test, n->handed, 0U);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	g = wide_allow(f, W_MASK, U32_MAX, 1);
	KUNIT_ASSERT_EQ(test, wide_mask_run(f, &g, &out), 0);
	KUNIT_EXPECT_EQ(test, wide_receive(n, W_MASK, 0x01010101, false), 0);
	KUNIT_EXPECT_EQ(test, n->allocated, n->handed + n->cancelled);
}

enum wide_fault {
	W_SKIP_LOW, W_BIG_LOW, W_REPEAT_LOW, W_BIG_HIGH, W_WRONG_HIGH,
	W_FORGE_SAVED, W_FORGE_REPLY, W_WRONG_KIND, W_WRONG_ROLE, W_WRONG_RESUME,
	W_WRONG_CHANNEL, W_EARLY_END, W_WRONG_ENTRY, W_BAD_SEND, W_STALE_PC, W_ABANDON,
	W_LOST_LISTENER, W_BAD_FINISH,
};

/* Exercise the real leaf and decoder. No assertion can escape with a live skb. */
static int wide_fault_run(struct network_fixture *f, enum wide_fault fault)
{
	struct wide_grant g = wide_allow(f, W_TOTAL, 65535, 1);
	struct bk_call c = { .entry = WIDE_ID, .bus = WIDE_ID, .channel = 1 };
	struct wide_tx tx, copy;
	struct bk_request r;
	int target = 4;
	int ret, i;

	switch (fault) {
	case W_WRONG_KIND: target = 2; break;
	case W_SKIP_LOW:
	case W_BIG_LOW:
	case W_WRONG_ROLE:
	case W_WRONG_RESUME:
	case W_WRONG_CHANNEL:
	case W_WRONG_ENTRY: target = 3; break;
	case W_BAD_SEND:
	case W_LOST_LISTENER: target = 5; break;
	case W_BAD_FINISH: target = 6; break;
	default: break;
	}
	ret = wide_open(&tx, f, &g, W_TOTAL);
	if (ret)
		return ret;
	copy = tx;
	if (wide_dispatch(&copy, &c, &(struct bk_request){}) != -ESTALE) {
		ret = -EINVAL;
		goto out;
	}
	for (i = 0; i < 7; i++) {
		ret = bk_decode(bk_notice_total_v1(bk_event(&c), c.reply), &r);
		if (ret || c.pc != i) {
			ret = -EINVAL;
			goto out;
		}
		if (i == 2 && fault == W_WRONG_KIND)
			r.arg = W_MASK;
		if (i == 3) {
			switch (fault) {
			case W_SKIP_LOW: r.op = W_HIGH; break;
			case W_BIG_LOW: r.arg = 65536; break;
			case W_WRONG_ROLE: r.role = BK_NETWORK_ROLE; break;
			case W_WRONG_RESUME: r.resume++; break;
			case W_WRONG_CHANNEL: c.channel++; break;
			case W_WRONG_ENTRY: c.entry++; break;
			default: break;
			}
		}
		if (i == 4) {
			switch (fault) {
			case W_REPEAT_LOW: r.op = W_LOW; break;
			case W_BIG_HIGH: r.arg = 65536; break;
			case W_WRONG_HIGH: r.arg ^= 1; break;
			case W_FORGE_SAVED: c.saved ^= 1; break;
			case W_FORGE_REPLY: c.reply ^= 1; break;
			case W_STALE_PC: c.pc--; break;
			case W_EARLY_END: r = (struct bk_request){ .op = BK_OP_FINISH }; break;
			case W_ABANDON: ret = -ECANCELED; goto out;
			default: break;
			}
		}
		if (i == 5 && fault == W_BAD_SEND)
			r.arg = 1;
		if (i == 5 && fault == W_LOST_LISTENER) {
			ret = bk_notice_leave(&f->notice);
			if (ret)
				goto out;
		}
		if (i == 6 && fault == W_BAD_FINISH)
			r.arg = 1;
		ret = wide_dispatch(&tx, &c, &r);
		if (ret < 0) {
			if (i != target || wide_dispatch(&tx, &c, &r) != -ESTALE)
				ret = -EINVAL;
			goto out;
		}
		bk_resume(&c, &r, ret);
	}
	ret = -EINVAL;
out:
	wide_release(&tx);
	wide_release(&tx);
	return ret;
}

static void wide_protocol(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, wide_setup(f), 0);
	for (i = 0; i <= W_ABANDON; i++) {
		int ret = wide_fault_run(f, i);

		KUNIT_EXPECT_EQ(test, ret, i == W_ABANDON ? -ECANCELED : -EPROTO);
		KUNIT_EXPECT_EQ(test, n->allocated, i + 1);
		KUNIT_EXPECT_EQ(test, n->cancelled, i + 1);
		KUNIT_EXPECT_EQ(test, n->handed, 0U);
		KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	}
}

static void wide_consumption(struct kunit *test)
{
	struct network_fixture *f = test->priv;
	struct bk_notice *n = &f->notice;
	struct wide_grant g;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, wide_setup(f), 0);
	KUNIT_EXPECT_EQ(test, wide_fault_run(f, W_LOST_LISTENER), -ESRCH);
	KUNIT_EXPECT_EQ(test, n->handed, 1U);
	KUNIT_EXPECT_EQ(test, n->cancelled, 0U);
	KUNIT_ASSERT_EQ(test, bk_notice_join(n), 0);
	KUNIT_EXPECT_EQ(test, wide_fault_run(f, W_BAD_FINISH), -EPROTO);
	KUNIT_EXPECT_EQ(test, wide_receive(n, W_TOTAL, 65536, false), 0);
	KUNIT_EXPECT_EQ(test, check_notification(n), -EAGAIN);
	g = wide_allow(f, W_TOTAL, 5, 1);
	KUNIT_ASSERT_EQ(test, wide_total_run(f, &g, &out), 0);
	KUNIT_EXPECT_EQ(test, n->allocated, 3U);
	KUNIT_EXPECT_EQ(test, n->handed, 3U);
	KUNIT_EXPECT_EQ(test, n->cancelled, 0U);
	KUNIT_EXPECT_EQ(test, bk_notice_close(n), 0);
	KUNIT_EXPECT_EQ(test, bk_notice_close(n), 0);
	KUNIT_EXPECT_NULL(test, n->net);
	KUNIT_EXPECT_NULL(test, n->rx);
	KUNIT_EXPECT_FALSE(test, n->registered || n->joined);
	g = wide_allow(f, W_TOTAL, 5, 1);
	out = -1;
	KUNIT_EXPECT_EQ(test, wide_total_run(f, &g, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, -1);
}

static void wide_wire(struct kunit *test)
{
	struct bk_call c = { .entry = WIDE_ID, .bus = WIDE_ID, .pc = 3 };
	u64 reply = (u64)W_KIND << 56 | (u64)WIDE_ROLE << 48;

	KUNIT_EXPECT_EQ(test, bk_notice_total_v1(bk_event(&c), reply | BIT_ULL(32)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_notice_total_v1(bk_event(&c), reply | BIT_ULL(16)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_notice_mask_v1(bk_event(&c), reply ^ BIT_ULL(48)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_notice_mask_v1(bk_event(&c), reply ^ BIT_ULL(56)), 0ULL);
	c.pc = 7;
	KUNIT_EXPECT_EQ(test, bk_notice_total_v1(bk_event(&c), reply), 0ULL);
}
#endif
