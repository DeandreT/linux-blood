// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/table_owner.h>
#include <linux/blood/tcg_guest.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io-pgtable.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>

enum table_phase { EMPTY, PLANNED, OWNED, DROPPED, FINISHED, FAILED };

/* One synchronous runner, no publication, lookup, background work or sharing. */
struct bk_table_owner {
	struct bk_call expected;
	struct bk_table_stats stats;
	enum bk_table_format grant;
	enum table_phase phase;
	struct io_pgtable_cfg cfg;
	struct io_pgtable_ops *table;
	int last;
};

/* Ordered wire bits: 4K required, optional 2M, 1G and alternative 16K. */
static unsigned int size_code(unsigned long sizes)
{
	return (!!(sizes & SZ_4K)) | (!!(sizes & SZ_2M) << 1) |
	       (!!(sizes & SZ_1G) << 2) | (!!(sizes & SZ_16K) << 3);
}

static int configure(struct bk_table_owner *o, u32 arg)
{
	unsigned int stage = arg >> 16, bits = (arg >> 8) & 255, sizes = arg & 255;

	if (o->phase != EMPTY)
		return -EBUSY;
	if (stage != BK_TABLE_S1 && stage != BK_TABLE_S2)
		return -EOPNOTSUPP;
	if (stage != o->grant)
		return -EACCES;
	if ((bits != 36 && bits != 48) || !(sizes & 1) || sizes > 15)
		return -EINVAL;

	o->cfg.ias = bits;
	o->cfg.oas = 48;
	o->cfg.coherent_walk = true;
	o->cfg.pgsize_bitmap = SZ_4K | (sizes & 2 ? SZ_2M : 0) |
		(sizes & 4 ? SZ_1G : 0) | (sizes & 8 ? SZ_16K : 0);
	o->stats.configured++;
	o->phase = PLANNED;
	return size_code(o->cfg.pgsize_bitmap);
}

#ifdef CONFIG_BLOOD_GUEST_TABLE_LPAE
struct private_device {
	struct device dev;
	struct bk_table_stats *stats;
};

static void release_device(struct device *dev)
{
	struct private_device *p = container_of(dev, struct private_device, dev);

	p->stats->released++;
	kfree(p);
}

/* No walker can ever see this root. Witness the synchronous free callback. */
static void table_flush(void *cookie)
{
	struct bk_table_owner *o = cookie;

	o->stats.callbacks++;
}

static const struct iommu_flush_ops table_tlb = {
	.tlb_flush_all = table_flush,
};

static void release_table(struct bk_table_owner *o)
{
	if (o->table) {
		free_io_pgtable_ops(o->table);
		o->table = NULL;
		o->stats.freed++;
	}
	if (o->cfg.iommu_dev) {
		put_device(o->cfg.iommu_dev);
		o->cfg.iommu_dev = NULL;
	}
}

static int create_table(struct bk_table_owner *o)
{
	enum io_pgtable_fmt fmt = o->grant == BK_TABLE_S1 ?
		ARM_64_LPAE_S1 : ARM_64_LPAE_S2;
	unsigned long expected = o->cfg.pgsize_bitmap & ~SZ_16K;
	unsigned int bits = o->cfg.ias;
	struct private_device *p;

	BUILD_BUG_ON(PAGE_SIZE != SZ_4K);
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->stats = &o->stats;
	p->dev.release = release_device;
	device_initialize(&p->dev);
	o->stats.devices++;
	o->cfg.iommu_dev = &p->dev;
	o->cfg.tlb = &table_tlb;
	o->stats.attempts++;
	o->table = alloc_io_pgtable_ops(fmt, &o->cfg, o);
	if (!o->table)
		return -ENOMEM;
	o->stats.acquired++;
	/* The helper returns its effective configuration through cfg. */
	if (o->cfg.ias != bits || o->cfg.oas != 48 || !o->cfg.coherent_walk ||
	    o->cfg.pgsize_bitmap != expected || device_is_registered(&p->dev))
		return -EIO;
	o->phase = OWNED;
	return 0;
}
#else
static int create_table(struct bk_table_owner *o)
{
	return -EOPNOTSUPP;
}

static void release_table(struct bk_table_owner *o) { }
#endif

static int property(struct bk_table_owner *o, u32 key)
{
	switch (key) {
	case BK_TABLE_STAGE:
		return o->grant;
	case BK_TABLE_INPUT:
		return o->cfg.ias;
	case BK_TABLE_OUTPUT:
		return o->cfg.oas;
	case BK_TABLE_SIZES:
		return size_code(o->cfg.pgsize_bitmap);
	default:
		return -EINVAL;
	}
}

static int command(struct bk_table_owner *o, const struct bk_request *r)
{
	int value;

	if (r->op == BK_TABLE_CONFIG)
		return configure(o, r->arg);
	if (o->expected.channel != BK_TABLE_CREATE)
		return -EACCES;
	switch (r->op) {
	case BK_TABLE_OPEN:
		if (r->arg)
			return -EINVAL;
		if (o->phase != PLANNED)
			return -EPROTO;
		return create_table(o);
	case BK_TABLE_READ:
		if (o->phase != OWNED)
			return -ENOENT;
		value = property(o, r->arg);
		if (value >= 0)
			o->stats.reads++;
		return value;
	case BK_TABLE_DROP:
		if (r->arg)
			return -EINVAL;
		if (o->phase != OWNED)
			return -ENOENT;
		release_table(o);
		if (o->stats.callbacks != 1 || o->stats.freed != 1 || o->stats.released != 1)
			return -EIO;
		o->phase = DROPPED;
		return o->last;
	default:
		return -EACCES;
	}
}

int bk_table_dispatch(struct bk_table_owner *o, const struct bk_call *c,
		      const struct bk_request *r)
{
	struct bk_call *x = &o->expected;
	int ret = -EPROTO;

	if (o->phase == FINISHED || o->phase == FAILED)
		return -EPROTO;
	if (c->entry != BK_TABLE_ID || c->bus != BK_TABLE_ID ||
	    c->channel != x->channel || c->pc != x->pc || c->saved ||
	    c->reply != x->reply)
		goto fail;
	if (r->op == BK_OP_FINISH) {
		if (!bk_match(r, BK_OP_FINISH, 0, 0, o->last))
			goto fail;
		if (x->channel == BK_TABLE_PLAN ? o->phase != PLANNED :
		    (o->phase != DROPPED || !o->stats.reads))
			goto fail;
		o->phase = FINISHED;
		return 0;
	}
	if (c->pc >= BK_MAX_STEPS - 1 ||
	    !bk_match(r, r->op, BK_TABLE_ROLE, c->pc + 1, r->arg))
		goto fail;
	ret = command(o, r);
	if (ret < 0)
		goto fail;
	o->last = ret;
	bk_resume(x, r, ret);
	return ret;
fail:
	o->phase = FAILED;
	return ret;
}

int bk_table_run(bk_table_runner run, enum bk_table_format grant,
		 enum bk_table_mode mode, struct bk_table_stats *stats, s32 *out)
{
	struct bk_table_owner o = { .grant = grant, .expected.channel = mode };
	s32 value = -1;
	int ret;

	if (!run || !stats || !out || (grant != BK_TABLE_S1 && grant != BK_TABLE_S2) ||
	    (mode != BK_TABLE_PLAN && mode != BK_TABLE_CREATE))
		return -EINVAL;
	*stats = (struct bk_table_stats){};
	if (!in_task() || irqs_disabled() || in_atomic() ||
	    !(current->flags & PF_KTHREAD) || current->mm || !bk_tcg_guest())
		return -EOPNOTSUPP;

	ret = run(&o, BK_TABLE_ID, BK_TABLE_ID, mode, &value);
	release_table(&o);
	*stats = o.stats;
	if (o.stats.callbacks != o.stats.acquired || o.stats.freed != o.stats.acquired ||
	    o.stats.devices != o.stats.released)
		return -EIO;
	if (ret)
		return ret;
	if (o.phase != FINISHED || value != o.last)
		return -EPROTO;
	*out = value;
	return 0;
}
