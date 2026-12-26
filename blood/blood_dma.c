// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/dma.h>
#include <linux/array_size.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/idr.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/blood/tcg_guest.h>

static DEFINE_IDA(bk_dma_ids);

struct bk_dma_buffer {
	u8 *cpu;
	dma_addr_t handle;
	unsigned int size;
	struct page *pages[2];
	struct sg_table table;
	bool mapped, device_owned;
};

struct bk_dma {
	struct mutex lock;
	struct device *dev;
	int id;
	unsigned int limit;
	enum bk_dma_access access;
	enum dma_data_direction dir;
	struct bk_dma_buffer buf;
	struct bk_call expected;
	bool closing, finished;
	enum bk_dma_fault fault;
	struct completion mapped, resume;
	struct bk_dma_stats stats;
};

struct bk_dma *bk_dma_create(enum bk_dma_access access, unsigned int limit)
{
	struct bk_dma *o;
	char name[40];
	int ret;

	if (!bk_tcg_guest())
		return ERR_PTR(-EOPNOTSUPP);
	if (!limit || limit > 2 * PAGE_SIZE ||
	    (access != BK_DMA_OUT && access != BK_DMA_BOTH))
		return ERR_PTR(-EINVAL);
	o = kzalloc_obj(*o);
	if (!o)
		return ERR_PTR(-ENOMEM);
	o->id = ida_alloc(&bk_dma_ids, GFP_KERNEL);
	if (o->id < 0) {
		ret = o->id;
		goto free_owner;
	}
	snprintf(name, sizeof(name), "blood-dma-%d", o->id);
	o->dev = root_device_register(name);
	if (IS_ERR(o->dev)) {
		ret = PTR_ERR(o->dev);
		goto free_id;
	}
	ret = dma_coerce_mask_and_coherent(o->dev, DMA_BIT_MASK(64));
	if (ret) {
		root_device_unregister(o->dev);
		goto free_id;
	}
	mutex_init(&o->lock);
	init_completion(&o->mapped);
	init_completion(&o->resume);
	o->limit = limit;
	o->access = access;
	o->dir = access == BK_DMA_OUT ? DMA_TO_DEVICE : DMA_BIDIRECTIONAL;
	return o;
free_id:
	ida_free(&bk_dma_ids, o->id);
free_owner:
	kfree(o);
	return ERR_PTR(ret);
}

static void bk_dma_release(struct bk_dma *o)
{
	struct bk_dma_buffer *b = &o->buf;
	unsigned int i;

	if (b->mapped) {
		dma_unmap_sgtable(o->dev, &b->table, o->dir, 0);
		o->stats.unmaps++;
	}
	if (b->table.sgl)
		sg_free_table(&b->table);
	for (i = 0; i < ARRAY_SIZE(b->pages); i++) {
		if (b->pages[i]) {
			__free_page(b->pages[i]);
			o->stats.drops++;
		}
	}
	if (b->cpu) {
		dma_free_coherent(o->dev, b->size, b->cpu, b->handle);
		o->stats.frees++;
	}
	*b = (struct bk_dma_buffer) {};
}

static int bk_dma_allocate(struct bk_dma *o, unsigned int size)
{
	struct bk_dma_buffer *b = &o->buf;
	struct scatterlist *sg;
	unsigned int i, left = size;
	int ret;

	if (b->cpu)
		return -EALREADY;
	if (!size || size > o->limit)
		return -ERANGE;
	b->size = size;
	b->cpu = dma_alloc_coherent(o->dev, size, &b->handle, GFP_KERNEL);
	if (!b->cpu)
		return -ENOMEM;
	o->stats.allocations++;
	memset(b->cpu, 0, size);
	ret = sg_alloc_table(&b->table, DIV_ROUND_UP(size, PAGE_SIZE), GFP_KERNEL);
	if (ret) {
		/* sg_alloc_table already releases its partial table. */
		b->table.sgl = NULL;
		return ret;
	}
	for_each_sgtable_sg(&b->table, sg, i) {
		unsigned int len = min_t(unsigned int, left, PAGE_SIZE);

		if (i == 1 && o->fault == BK_DMA_SECOND_PAGE)
			return -ENOMEM;
		b->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!b->pages[i])
			return -ENOMEM;
		o->stats.pages++;
		sg_set_page(sg, b->pages[i], len, 0);
		left -= len;
	}
	return 0;
}

static int bk_dma_map(struct bk_dma *o)
{
	struct bk_dma_buffer *b = &o->buf;
	struct scatterlist *sg;
	unsigned int i, left = b->size;
	int ret;

	if (b->mapped)
		return -EALREADY;
	if (o->fault == BK_DMA_BEFORE_MAP)
		return -EIO;
	ret = dma_map_sgtable(o->dev, &b->table, o->dir, 0);
	if (ret)
		return ret;
	b->mapped = true;
	b->device_owned = true;
	o->stats.maps++;
	if (o->fault == BK_DMA_AFTER_MAP)
		return -EIO;
	if (!b->table.nents || b->table.nents > b->table.orig_nents)
		return -EIO;
	for_each_sgtable_dma_sg(&b->table, sg, i) {
		unsigned int len = sg_dma_len(sg);

		if (!len || len > left)
			return -EIO;
		left -= len;
		o->stats.segments++;
	}
	if (left)
		return -EIO;
	if (o->fault == BK_DMA_HOLD) {
		complete(&o->mapped);
		if (!wait_for_completion_timeout(&o->resume, 5 * HZ))
			return -ETIMEDOUT;
		if (READ_ONCE(o->closing))
			return -ESHUTDOWN;
	}
	return 0;
}

static int bk_dma_execute(struct bk_dma *o, u8 op, u32 arg)
{
	struct bk_dma_buffer *b = &o->buf;
	struct scatterlist *sg;
	unsigned int i, offset;

	if (op == BK_DMA_ALLOC)
		return bk_dma_allocate(o, arg);
	if (!b->cpu)
		return -ENODATA;
	switch (op) {
	case BK_DMA_WRITE:
	case BK_DMA_READ:
		if (b->device_owned)
			return -EBUSY;
		offset = op == BK_DMA_WRITE ? arg >> 8 : arg;
		if (offset >= b->size)
			return -ERANGE;
		if (op == BK_DMA_WRITE) {
			b->cpu[offset] = (u8)arg;
			return sg_pcopy_from_buffer(b->table.sgl, b->table.orig_nents,
						    b->cpu + offset, 1, offset) == 1 ? 0 : -EIO;
		}
		if (!b->mapped)
			return -ENODATA;
		if (sg_pcopy_to_buffer(b->table.sgl, b->table.orig_nents,
				       b->cpu + offset, 1, offset) != 1)
			return -EIO;
		return b->cpu[offset];
	case BK_DMA_SEGMENT:
		if (!b->mapped)
			return -ENODATA;
		if (arg >= b->table.nents)
			return -ERANGE;
		for_each_sgtable_dma_sg(&b->table, sg, i)
			if (i == arg)
				return sg_dma_len(sg);
		return -EIO;
	case BK_DMA_MAP:
	case BK_DMA_CPU:
	case BK_DMA_DEVICE:
		if (arg != o->access)
			return -EACCES;
		if (op == BK_DMA_MAP)
			return bk_dma_map(o);
		if (!b->mapped)
			return -ENODATA;
		if (op == BK_DMA_CPU) {
			if (!b->device_owned)
				return -EALREADY;
			dma_sync_sgtable_for_cpu(o->dev, &b->table, o->dir);
			o->stats.cpu_syncs++;
			b->device_owned = false;
		} else {
			if (b->device_owned)
				return -EALREADY;
			dma_sync_sgtable_for_device(o->dev, &b->table, o->dir);
			o->stats.device_syncs++;
			b->device_owned = true;
		}
		return 0;
	default:
		return -EPROTO;
	}
}

int bk_dma_begin(struct bk_dma *o, u8 channel)
{
	mutex_lock(&o->lock);
	if (READ_ONCE(o->closing)) {
		mutex_unlock(&o->lock);
		return -ENODEV;
	}
	o->expected = (struct bk_call) {
		.entry = BK_DMA_ENTRY, .bus = BK_DMA_BUS, .channel = channel,
	};
	o->finished = false;
	return 0;
}

int bk_dma_dispatch(struct bk_dma *o, const struct bk_call *call, const struct bk_request *req)
{
	struct bk_call *e = &o->expected;
	int ret;

	lockdep_assert_held(&o->lock);
	if (READ_ONCE(o->closing))
		return -ESHUTDOWN;
	if (o->finished || call->entry != e->entry || call->bus != e->bus ||
	    call->channel != e->channel || call->saved || call->pc != e->pc ||
	    call->reply != e->reply)
		return -EPROTO;
	if (req->op == BK_OP_FINISH) {
		if (e->reply >> 56 != BK_DMA_READ ||
		    !bk_match(req, BK_OP_FINISH, 0, 0, (u32)e->reply))
			return -EPROTO;
		o->finished = true;
		return 0;
	}
	if (req->op < BK_DMA_ALLOC || req->op > BK_DMA_SEGMENT ||
	    req->arg > 0xffffff || req->resume >= BK_MAX_STEPS ||
	    !bk_match(req, req->op, BK_DMA_ROLE, e->pc + 1, req->arg))
		return -EPROTO;
	ret = bk_dma_execute(o, req->op, req->arg);
	if (ret >= 0)
		bk_resume(e, req, ret);
	return ret;
}

int bk_dma_end(struct bk_dma *o, int status)
{
	lockdep_assert_held(&o->lock);
	if (!status && !o->finished)
		status = -EPROTO;
	bk_dma_release(o);
	mutex_unlock(&o->lock);
	return status;
}

void bk_dma_close(struct bk_dma *o)
{
	WRITE_ONCE(o->closing, true);
	complete_all(&o->resume);
	guard(mutex)(&o->lock);
	if (o->dev) {
		root_device_unregister(o->dev);
		ida_free(&bk_dma_ids, o->id);
		o->dev = NULL;
		o->stats.removals++;
	}
}

void bk_dma_destroy(struct bk_dma *o)
{
	bk_dma_close(o);
	mutex_destroy(&o->lock);
	kfree(o);
}

void bk_dma_fault(struct bk_dma *o, enum bk_dma_fault fault)
{
	guard(mutex)(&o->lock);
	o->fault = fault;
}

int bk_dma_wait_mapped(struct bk_dma *o)
{
	return wait_for_completion_timeout(&o->mapped, 2 * HZ) ? 0 : -ETIMEDOUT;
}

void bk_dma_stats(struct bk_dma *o, struct bk_dma_stats *stats)
{
	guard(mutex)(&o->lock);
	*stats = o->stats;
}
