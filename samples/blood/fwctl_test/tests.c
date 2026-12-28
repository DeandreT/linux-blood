// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/fwctl.h>
#include <linux/blood/tcg_guest.h>
#include <linux/completion.h>
#include <linux/module.h>
#include <linux/workqueue.h>

extern u64 bk_capacity_v1(u64 event, u64 reply);
extern u64 bk_health_v1(u64 event, u64 reply);
BK_DEFINE_FWCTL_RUNNER(capacity, bk_capacity_v1)
BK_DEFINE_FWCTL_RUNNER(health, bk_health_v1)

static int guest_only(struct kunit *test)
{
	if (bk_tcg_guest())
		return 0;
	kunit_err(test, "requires isolated opted-in QEMU TCG guest");
	return -EOPNOTSUPP;
}

static void balanced(struct kunit *test, const struct bk_fwctl_stats *s)
{
	KUNIT_EXPECT_TRUE(test, s->hidden);
	KUNIT_EXPECT_EQ(test, s->devices, 1U);
	KUNIT_EXPECT_EQ(test, s->devices, s->puts);
	KUNIT_EXPECT_EQ(test, s->pins, 1U);
	KUNIT_EXPECT_EQ(test, s->pins, s->unpins);
	KUNIT_EXPECT_EQ(test, s->contexts, 1U);
	KUNIT_EXPECT_EQ(test, s->contexts, s->freed);
	KUNIT_EXPECT_EQ(test, s->scratch, 1U);
	KUNIT_EXPECT_EQ(test, s->scratch, s->discarded);
	KUNIT_EXPECT_EQ(test, s->opens, s->closes);
	KUNIT_EXPECT_EQ(test, s->buffers, s->releases);
}

static void capacity_test(struct kunit *test)
{
	struct bk_fwctl o;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_fwctl_init(&o, BK_CAPACITY, BK_CTL_NORMAL), 0);
	KUNIT_EXPECT_EQ(test, capacity(&o, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 512);
	KUNIT_EXPECT_EQ(test, o.stats.infos, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.accepted, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.reused, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.buffers, 2U);
	bk_fwctl_close(&o);
	bk_fwctl_close(&o);
	KUNIT_EXPECT_EQ(test, o.stats.closes, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.unpins, 1U);
	KUNIT_EXPECT_EQ(test, capacity(&o, &out), -ENODEV);
	bk_fwctl_destroy(&o);
	balanced(test, &o.stats);
}

static void health_test(struct kunit *test)
{
	struct bk_fwctl o;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, bk_fwctl_init(&o, BK_HEALTH, BK_CTL_NORMAL), 0);
	KUNIT_EXPECT_EQ(test, health(&o, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 96);
	KUNIT_EXPECT_EQ(test, o.stats.accepted, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.reused, 0U);
	KUNIT_EXPECT_EQ(test, o.stats.buffers, 3U);
	bk_fwctl_revoke(&o);
	bk_fwctl_revoke(&o);
	KUNIT_EXPECT_EQ(test, o.stats.revokes, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.closes, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.unpins, 0U);
	KUNIT_EXPECT_EQ(test, o.stats.freed, 0U);
	out = -7;
	KUNIT_EXPECT_EQ(test, health(&o, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, -7);
	KUNIT_EXPECT_EQ(test, o.stats.infos, 1U);
	bk_fwctl_destroy(&o);
	balanced(test, &o.stats);
}

static void open_rollback_test(struct kunit *test)
{
	struct bk_fwctl o = {};
	int ret;

	ret = bk_fwctl_init(&o, BK_CAPACITY, BK_CTL_OPEN_FAIL);
	if (!ret)
		bk_fwctl_destroy(&o);
	KUNIT_ASSERT_EQ(test, ret, -ENOMEM);
	KUNIT_EXPECT_EQ(test, o.stats.injected, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.opens, 0U);
	KUNIT_EXPECT_EQ(test, o.stats.closes, 0U);
	balanced(test, &o.stats);
	ret = bk_fwctl_init(&o, BK_HEALTH, BK_CTL_AFTER_OPEN);
	if (!ret)
		bk_fwctl_destroy(&o);
	KUNIT_ASSERT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, o.stats.injected, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.opens, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.closes, 1U);
	balanced(test, &o.stats);
}

static void rpc_refusal_test(struct kunit *test)
{
	static const struct {
		enum bk_fwctl_case scenario;
		int error;
	} cases[] = {
		{ BK_CTL_BAD_SCOPE, -EACCES }, { BK_CTL_BAD_QUERY, -EACCES },
		{ BK_CTL_SHORT_IN, -EMSGSIZE }, { BK_CTL_LONG_IN, -EMSGSIZE },
		{ BK_CTL_SHORT_OUT, -EMSGSIZE }, { BK_CTL_LONG_OUT, -EMSGSIZE },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct bk_fwctl o;
		s32 out = -9;

		KUNIT_ASSERT_EQ(test, bk_fwctl_init(&o, BK_HEALTH, cases[i].scenario), 0);
		KUNIT_EXPECT_EQ_MSG(test, health(&o, &out), cases[i].error, "case %u", i);
		bk_fwctl_destroy(&o);
		KUNIT_EXPECT_EQ(test, out, -9);
		KUNIT_EXPECT_EQ(test, o.stats.injected, 1U);
		KUNIT_EXPECT_EQ(test, o.stats.calls, 1U);
		KUNIT_EXPECT_EQ(test, o.stats.accepted, 0U);
		KUNIT_EXPECT_EQ(test, o.stats.buffers, 2U);
		balanced(test, &o.stats);
	}
}

static void reply_rollback_test(struct kunit *test)
{
	static const enum bk_fwctl_case cases[] = {
		BK_CTL_BAD_INFO, BK_CTL_BAD_LENGTH, BK_CTL_BAD_REPLY,
	};
	unsigned int i, grant;

	for (grant = BK_CAPACITY; grant <= BK_HEALTH; grant++) {
		for (i = 0; i < ARRAY_SIZE(cases); i++) {
			struct bk_fwctl o;
			s32 out = -13;
			int ret;

			KUNIT_ASSERT_EQ(test, bk_fwctl_init(&o, grant, cases[i]), 0);
			ret = grant == BK_CAPACITY ? capacity(&o, &out) : health(&o, &out);
			bk_fwctl_destroy(&o);
			KUNIT_EXPECT_EQ(test, ret, -EPROTO);
			KUNIT_EXPECT_EQ(test, out, -13);
			KUNIT_EXPECT_EQ(test, o.stats.injected, 1U);
			KUNIT_EXPECT_EQ(test, o.stats.accepted, i ? 1U : 0U);
			KUNIT_EXPECT_EQ(test, o.stats.buffers,
					!i ? 1U : (grant == BK_CAPACITY ? 2U : 3U));
			balanced(test, &o.stats);
		}
	}
}

static void policy_test(struct kunit *test)
{
	struct bk_fwctl o;
	s32 out = -15;

	KUNIT_ASSERT_EQ(test, bk_fwctl_init(&o, BK_HEALTH, BK_CTL_LOW), 0);
	KUNIT_EXPECT_EQ(test, capacity(&o, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, o.stats.calls, 0U);
	KUNIT_EXPECT_EQ(test, health(&o, &out), -EAGAIN);
	KUNIT_EXPECT_EQ(test, o.stats.accepted, 1U);
	bk_fwctl_destroy(&o);
	balanced(test, &o.stats);
	KUNIT_ASSERT_EQ(test, bk_fwctl_init(&o, BK_CAPACITY, BK_CTL_EMPTY), 0);
	KUNIT_EXPECT_EQ(test, health(&o, &out), -EACCES);
	KUNIT_EXPECT_EQ(test, o.stats.calls, 0U);
	KUNIT_EXPECT_EQ(test, capacity(&o, &out), -ENOSPC);
	KUNIT_EXPECT_EQ(test, o.stats.accepted, 1U);
	KUNIT_EXPECT_EQ(test, out, -15);
	bk_fwctl_destroy(&o);
	balanced(test, &o.stats);
}

static void wire_test(struct kunit *test)
{
	struct bk_fwctl o;
	struct bk_fwctl_tx tx;
	struct bk_call c;
	struct bk_request r = { .op = BK_CTL_INFO, .role = BK_FWCTL_ROLE, .resume = 1 };
	int ret;

	KUNIT_ASSERT_EQ(test, bk_fwctl_init(&o, BK_CAPACITY, BK_CTL_NORMAL), 0);
	ret = bk_fwctl_begin(&o, &tx);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (!ret) {
		c = tx.expected;
		r.arg = 1;
		KUNIT_EXPECT_EQ(test, bk_fwctl_dispatch(&tx, &c, &r), -EPROTO);
		r.arg = 0;
		r.role--;
		KUNIT_EXPECT_EQ(test, bk_fwctl_dispatch(&tx, &c, &r), -EPROTO);
		r.role++;
		KUNIT_EXPECT_EQ(test, bk_fwctl_dispatch(&tx, &c, &r), (int)BK_CAPACITY);
		KUNIT_EXPECT_EQ(test, bk_fwctl_dispatch(&tx, &c, &r), -EPROTO);
		c = tx.expected;
		r.resume = 2;
		r.op = BK_CTL_HEALTH;
		KUNIT_EXPECT_EQ(test, bk_fwctl_dispatch(&tx, &c, &r), -EACCES);
		r.op = BK_CTL_CAPACITY;
		c.reply ^= 1;
		KUNIT_EXPECT_EQ(test, bk_fwctl_dispatch(&tx, &c, &r), -EPROTO);
		mutex_unlock(&o.gate);
	}
	KUNIT_EXPECT_EQ(test, o.stats.calls, 0U);
	bk_fwctl_destroy(&o);
	balanced(test, &o.stats);
}

struct revoke_job {
	struct work_struct work;
	struct completion stopping;
	struct bk_fwctl *owner;
	bool contended;
};

static void revoke_work(struct work_struct *work)
{
	struct revoke_job *job = container_of(work, struct revoke_job, work);

	bk_fwctl_begin_revoke(job->owner);
	job->contended = !mutex_trylock(&job->owner->gate);
	if (!job->contended)
		mutex_unlock(&job->owner->gate);
	complete(&job->stopping);
	bk_fwctl_revoke(job->owner);
}

static void revoke_test(struct kunit *test)
{
	struct bk_fwctl o;
	struct bk_fwctl_tx tx;
	struct revoke_job job = { .owner = &o };
	struct bk_request r = { .op = BK_CTL_INFO, .role = BK_FWCTL_ROLE, .resume = 1 };
	struct bk_call c;
	unsigned long seen = 0;
	s32 out = -1;
	int ret;

	KUNIT_ASSERT_EQ(test, bk_fwctl_init(&o, BK_HEALTH, BK_CTL_NORMAL), 0);
	ret = bk_fwctl_begin(&o, &tx);
	if (ret) {
		bk_fwctl_destroy(&o);
		KUNIT_FAIL(test, "begin returned %d", ret);
		return;
	}
	c = tx.expected;
	KUNIT_EXPECT_EQ(test, bk_fwctl_dispatch(&tx, &c, &r), (int)BK_HEALTH);
	init_completion(&job.stopping);
	INIT_WORK_ONSTACK(&job.work, revoke_work);
	if (schedule_work(&job.work))
		seen = wait_for_completion_timeout(&job.stopping, 5 * HZ);
	if (seen) {
		c = tx.expected;
		r.op = BK_CTL_HEALTH;
		r.resume = 2;
		KUNIT_EXPECT_EQ(test, bk_fwctl_dispatch(&tx, &c, &r), -ENODEV);
		KUNIT_EXPECT_EQ(test, o.stats.closes, 0U);
	}
	mutex_unlock(&o.gate);
	flush_work(&job.work);
	destroy_work_on_stack(&job.work);
	KUNIT_EXPECT_NE(test, seen, 0UL);
	KUNIT_EXPECT_TRUE(test, job.contended);
	KUNIT_EXPECT_EQ(test, o.stats.revokes, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.closes, 1U);
	KUNIT_EXPECT_EQ(test, o.stats.unpins, 0U);
	KUNIT_EXPECT_EQ(test, health(&o, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, o.stats.calls, 0U);
	KUNIT_EXPECT_EQ(test, o.stats.infos, 1U);
	bk_fwctl_destroy(&o);
	balanced(test, &o.stats);
}

static struct kunit_case ctl_cases[] = {
	KUNIT_CASE(capacity_test),
	KUNIT_CASE(health_test),
	KUNIT_CASE(open_rollback_test),
	KUNIT_CASE(rpc_refusal_test),
	KUNIT_CASE(reply_rollback_test),
	KUNIT_CASE(policy_test),
	KUNIT_CASE(wire_test),
	KUNIT_CASE(revoke_test),
	{}
};
static struct kunit_suite ctl_suite = {
	.name = "blood-fwctl",
	.init = guest_only,
	.test_cases = ctl_cases,
};
kunit_test_suite(ctl_suite);
MODULE_LICENSE("GPL");
