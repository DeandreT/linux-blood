// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/abi.h>
#include <linux/blood/spanpool.h>
#include <linux/blood/tcg_guest.h>
#include <linux/gpu_buddy.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/string.h>

#define POOL_ID		0xc7
#define POOL_ROLE	71
#define RESERVE		0xf0
#define COMPLETE	0xf1
#define UNITS		16
#define UNIT		SZ_4K

extern u64 bk_spool_v1(u64 event, u64 reply);

struct span {
	struct list_head blocks;
	unsigned int first, count;
	u16 ticket;
};

struct totals {
	unsigned int accepted, full, completed, expired, cleared, recovered;
	unsigned int blocks, orders, coverage, stale, before_drain;
};

struct pool {
	struct gpu_buddy mm;
	struct bk_call expected;
	struct span slots[2];
	struct totals stats;
	u8 *ram;
};

static DEFINE_MUTEX(pool_lock);

static int geometry(unsigned int first, unsigned int count, unsigned int align)
{
	if (!count || first >= UNITS || count > UNITS - first)
		return -ERANGE;
	if (!is_power_of_2(align) || align > UNITS || !IS_ALIGNED(first | count, align))
		return -EINVAL;
	return 0;
}

/* Zero ticket with the current free count means logical ENOSPC only. */
static int reserve_span(struct pool *p, unsigned int first, unsigned int count,
			unsigned int align)
{
	struct gpu_buddy_block *block;
	struct span *s = NULL;
	u64 pos = first * UNIT, size = count * UNIT, end = pos + size;
	u64 before = p->mm.avail;
	unsigned int i;
	int ret;

	ret = geometry(first, count, align);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(p->slots); i++)
		if (!p->slots[i].ticket) {
			s = &p->slots[i];
			break;
		}
	if (!s)
		return -EBUSY;
	ret = gpu_buddy_alloc_blocks(&p->mm, pos, end, size, align * UNIT,
				     &s->blocks, GPU_BUDDY_RANGE_ALLOCATION);
	if (ret == -ENOSPC) {
		if (p->mm.avail != before || !list_empty(&s->blocks))
			return -EIO;
		p->stats.full++;
		return before / UNIT;
	}
	if (ret)
		return ret;

	/*
	 * Record ownership before inspecting the returned list. At most seven
	 * requests precede Finish, so tickets cannot wrap within one call.
	 */
	s->first = first;
	s->count = count;
	s->ticket = ++p->stats.accepted;
	list_for_each_entry(block, &s->blocks, link) {
		u64 len = gpu_buddy_block_size(&p->mm, block);

		if (gpu_buddy_block_is_free(block) ||
		    gpu_buddy_block_offset(block) != pos || !IS_ALIGNED(pos, len) ||
		    len < align * UNIT || len > end - pos)
			return -EIO;
		p->stats.blocks++;
		p->stats.orders |= BIT(gpu_buddy_block_order(block));
		p->stats.coverage |= GENMASK((pos + len) / UNIT - 1, pos / UNIT);
		pos += len;
	}
	if (pos != end || p->mm.avail + size != before ||
	    memchr_inv(p->ram + first * UNIT, 0, size))
		return -EIO;
	memset(p->ram + first * UNIT, s->ticket, size);
	return (s->ticket << 8) | (p->mm.avail / UNIT);
}

static int retire_span(struct pool *p, struct span *s, bool expire)
{
	u8 *data = p->ram + s->first * UNIT;
	size_t size = s->count * UNIT;
	u64 before = p->mm.avail;
	bool intact = !memchr_inv(data, s->ticket, size);

	memzero_explicit(data, size);
	if (!memchr_inv(data, 0, size))
		p->stats.cleared++;
	else
		intact = false;
	gpu_buddy_free_list(&p->mm, &s->blocks, 0);
	s->ticket = 0;
	if (expire)
		p->stats.expired++;
	else
		p->stats.completed++;
	if (!intact || !list_empty(&s->blocks) || p->mm.avail != before + size)
		return -EIO;
	return p->mm.avail / UNIT;
}

static int complete_span(struct pool *p, u16 ticket)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(p->slots); i++)
		if (ticket && p->slots[i].ticket == ticket)
			return retire_span(p, &p->slots[i], false);
	p->stats.stale++;
	return -ESTALE;
}

static bool valid_step(const struct pool *p, const struct bk_call *c,
		       const struct bk_request *r)
{
	const struct bk_call *e = &p->expected;

	if (c->entry != POOL_ID || c->bus != POOL_ID || c->channel != e->channel ||
	    c->pc != e->pc || c->saved != e->saved || c->reply != e->reply)
		return false;
	if (r->op == BK_OP_FINISH)
		return c->pc && bk_match(r, BK_OP_FINISH, 0, 0, p->mm.avail / UNIT);
	if (r->role != POOL_ROLE || r->resume != c->pc + 1 ||
	    r->resume >= BK_MAX_STEPS || r->saved > p->stats.accepted)
		return false;
	return r->op == RESERVE || (r->op == COMPLETE && r->saved && r->arg == r->saved);
}

static int dispatch_span(struct pool *p, const struct bk_call *c,
			 const struct bk_request *r)
{
	int ret;

	if (!valid_step(p, c, r))
		return -EPROTO;
	if (r->op == BK_OP_FINISH)
		return 0;
	if (r->op == RESERVE)
		ret = reserve_span(p, r->arg >> 16, (r->arg >> 8) & 0xff, r->arg & 0xff);
	else
		ret = complete_span(p, r->saved);
	if (ret >= 0)
		bk_resume(&p->expected, r, ret);
	return ret;
}

BK_DEFINE_RUNNER(run_spool, bk_spool_v1, dispatch_span, struct pool)

static int admission(void)
{
	if (!in_task() || irqs_disabled() || in_atomic() ||
	    !(current->flags & PF_KTHREAD) || current->mm || !bk_tcg_guest())
		return -EOPNOTSUPP;
	return bk_spanpool_ready() ? 0 : -ENODEV;
}

static int spool(u8 channel, struct totals *stats, s32 *out)
{
	struct pool p = { .expected.channel = channel };
	unsigned int i;
	s32 value;
	int ret;

	if (!channel || channel > 4 || !stats || !out)
		return -EINVAL;
	*stats = (struct totals){};
	ret = admission();
	if (ret)
		return ret;
	guard(mutex)(&pool_lock);
	p.ram = kzalloc(SZ_64K, GFP_KERNEL);
	if (!p.ram)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(p.slots); i++)
		INIT_LIST_HEAD(&p.slots[i].blocks);
	ret = gpu_buddy_init(&p.mm, SZ_64K, UNIT);
	if (ret)
		goto free_ram;
	gpu_buddy_driver_set_lock(&p.mm, &pool_lock);
	ret = run_spool(&p, POOL_ID, POOL_ID, channel, &value);
	p.stats.before_drain = p.mm.avail / UNIT;
	for (i = ARRAY_SIZE(p.slots); i--;)
		if (p.slots[i].ticket && retire_span(&p, &p.slots[i], true) < 0)
			ret = -EIO;
	p.stats.recovered = p.mm.avail / UNIT;
	if (p.mm.avail != p.mm.size || memchr_inv(p.ram, 0, SZ_64K) ||
	    p.stats.accepted != p.stats.completed + p.stats.expired ||
	    p.stats.cleared != p.stats.accepted)
		ret = -EIO;
	gpu_buddy_fini(&p.mm);
	*stats = p.stats;
	if (!ret)
		*out = value;
free_ram:
	kfree(p.ram);
	return ret;
}

static void spanpool_exact(struct kunit *test)
{
	struct totals s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, spool(1, &s, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 16);
	KUNIT_EXPECT_EQ(test, s.accepted, 1U);
	KUNIT_EXPECT_EQ(test, s.blocks, 3U);
	KUNIT_EXPECT_EQ(test, s.orders, 7U);
	KUNIT_EXPECT_EQ(test, s.coverage, 0x3f8U);
	KUNIT_EXPECT_EQ(test, s.completed, 1U);
	KUNIT_EXPECT_EQ(test, s.cleared, 1U);
	KUNIT_EXPECT_EQ(test, s.recovered, 16U);
}

static void spanpool_rotate(struct kunit *test)
{
	struct totals s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, spool(2, &s, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 16);
	KUNIT_EXPECT_EQ(test, s.full, 1U);
	KUNIT_EXPECT_EQ(test, s.accepted, 2U);
	KUNIT_EXPECT_EQ(test, s.completed, 2U);
	KUNIT_EXPECT_EQ(test, s.expired, 0U);
	KUNIT_EXPECT_EQ(test, s.cleared, 2U);
	KUNIT_EXPECT_EQ(test, s.blocks, 2U);
	KUNIT_EXPECT_EQ(test, s.orders, 16U);
	KUNIT_EXPECT_EQ(test, s.recovered, 16U);
}

static void spanpool_expired_ticket(struct kunit *test)
{
	struct totals s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, spool(3, &s, &out), -ESTALE);
	KUNIT_EXPECT_EQ(test, out, -1);
	KUNIT_EXPECT_EQ(test, s.full, 1U);
	KUNIT_EXPECT_EQ(test, s.accepted, 2U);
	KUNIT_EXPECT_EQ(test, s.stale, 1U);
	KUNIT_EXPECT_EQ(test, s.before_drain, 0U);
	KUNIT_EXPECT_EQ(test, s.completed, 1U);
	KUNIT_EXPECT_EQ(test, s.expired, 1U);
	KUNIT_EXPECT_EQ(test, s.cleared, 2U);
	KUNIT_EXPECT_EQ(test, s.recovered, 16U);
}

static void spanpool_expire_pair(struct kunit *test)
{
	struct totals s;
	s32 out = -1;

	KUNIT_ASSERT_EQ(test, spool(4, &s, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 8);
	KUNIT_EXPECT_EQ(test, s.before_drain, 8U);
	KUNIT_EXPECT_EQ(test, s.coverage, 0xf0fU);
	KUNIT_EXPECT_EQ(test, s.completed, 0U);
	KUNIT_EXPECT_EQ(test, s.expired, 2U);
	KUNIT_EXPECT_EQ(test, s.cleared, 2U);
	KUNIT_EXPECT_EQ(test, s.recovered, 16U);
}

static void spanpool_bounds(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, geometry(0, 0, 1), -ERANGE);
	KUNIT_EXPECT_EQ(test, geometry(15, 2, 1), -ERANGE);
	KUNIT_EXPECT_EQ(test, geometry(1, 4, 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, geometry(0, 3, 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, geometry(0, 4, 3), -EINVAL);
	KUNIT_EXPECT_EQ(test, geometry(12, 4, 4), 0);
}

static void spanpool_wire(struct kunit *test)
{
	struct pool p = { .expected.channel = 1 };
	struct bk_call c = { .entry = POOL_ID, .bus = POOL_ID, .channel = 1 };
	struct bk_request r = { .op = RESERVE, .role = POOL_ROLE, .resume = 2,
				.arg = 0x030701 };

	KUNIT_EXPECT_FALSE(test, valid_step(&p, &c, &r));
	r.resume = 1;
	r.saved = 1;
	KUNIT_EXPECT_FALSE(test, valid_step(&p, &c, &r));
	r.saved = 0;
	KUNIT_EXPECT_TRUE(test, valid_step(&p, &c, &r));
	r.role = 0;
	KUNIT_EXPECT_FALSE(test, valid_step(&p, &c, &r));
	KUNIT_EXPECT_EQ(test, p.stats.accepted, 0U);
}

static int spanpool_guest(struct kunit *test)
{
	return admission();
}

static struct kunit_case spanpool_cases[] = {
	KUNIT_CASE(spanpool_exact),
	KUNIT_CASE(spanpool_rotate),
	KUNIT_CASE(spanpool_expired_ticket),
	KUNIT_CASE(spanpool_expire_pair),
	KUNIT_CASE(spanpool_bounds),
	KUNIT_CASE(spanpool_wire),
	{}
};

static struct kunit_suite spanpool_suite = {
	.name = "blood-spanpool",
	.init = spanpool_guest,
	.test_cases = spanpool_cases,
};
kunit_test_suite(spanpool_suite);

MODULE_LICENSE("GPL");
