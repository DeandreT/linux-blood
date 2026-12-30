// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bio.h>
#include <linux/blk_plug.h>
#include <linux/blkdev.h>
#include <linux/blood/block.h>
#include <linux/blood/tcg_guest.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/idr.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/slab.h>

static DEFINE_IDA(bk_disk_ids);

struct bk_slot {
	struct bk_block *owner;
	struct bio bio;
	struct bio_vec vec;
	struct page *page;
	struct bk_block_io io;
	struct completion ready;
	struct request *rq;
	bool committed, failed;
	unsigned int ends;
};

struct bk_block {
	/* Sleepable submit/poll/reap/close gate. Callbacks only use lock. */
	struct mutex gate;
	spinlock_t lock;
	struct blk_mq_tag_set tags;
	struct gendisk *disk;
	struct bk_slot slots[BK_BLOCK_BATCH];
	struct bk_block_stats stats;
	int id;
	unsigned int sectors, nr;
	bool admission_stopped, closing;
#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST
	bool restrict_copy;
#endif
	u8 *ram;
};
#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST
extern u64 bk_block_copy_v1(u64 direction, u64 stopped);
#endif

int bk_block_dispatch(struct bk_block_call *ctx, const struct bk_call *call,
		      const struct bk_request *req)
{
	struct bk_call *e = &ctx->expected;
	int ret = 0;

	if (call->entry != BK_BLOCK_ENTRY || call->bus != BK_BLOCK_BUS ||
	    call->channel != e->channel || call->channel > 3 || call->saved ||
	    call->pc != e->pc || call->reply != e->reply)
		return -EPROTO;
	if (ctx->decision)
		return bk_match(req, BK_OP_FINISH, 0, 0, 0) ? 0 : -EPROTO;
	if (!bk_match(req, req->op, BK_BLOCK_ROLE, call->pc + 1, 0))
		return -EPROTO;
	if (call->channel < 2 && !call->pc) {
		if (req->op != BK_BLOCK_INFO)
			return -EPROTO;
		ret = ctx->info;
	} else {
		switch (call->channel) {
		case 0:
		case 1:
			if (req->op != BK_BLOCK_DENY &&
			    req->op != (call->channel ? BK_BLOCK_WRITE : BK_BLOCK_READ))
				return -EACCES;
			break;
		case 2:
			if (req->op != BK_BLOCK_COMMIT)
				return -EACCES;
			break;
		case 3:
			if (req->op != BK_BLOCK_END)
				return -EACCES;
			break;
		}
		ctx->decision = req->op;
	}
	bk_resume(e, req, ret);
	return ret;
}

void bk_block_map_queues(struct blk_mq_tag_set *set)
{
	struct blk_mq_queue_map *normal = &set->map[HCTX_TYPE_DEFAULT];
	struct blk_mq_queue_map *poll = &set->map[HCTX_TYPE_POLL];

	normal->nr_queues = 1;
	normal->queue_offset = 0;
	set->map[HCTX_TYPE_READ].nr_queues = 0;
	poll->nr_queues = 1;
	poll->queue_offset = 1;
	blk_mq_map_queues(normal);
	blk_mq_map_queues(poll);
}

static bool bk_valid(struct bk_block *b, const struct bk_block_io *io)
{
	return io->count && io->count <= PAGE_SECTORS && io->sector < b->sectors &&
	       io->count <= b->sectors - io->sector && (io->write || !io->pattern);
}

static void bk_end_io(struct bio *bio)
{
	struct bk_slot *s = bio->bi_private;
	struct bk_block *b = s->owner;
	unsigned long flags;

	spin_lock_irqsave(&b->lock, flags);
	s->ends++;
	b->stats.ends++;
	complete_all(&s->ready);
	spin_unlock_irqrestore(&b->lock, flags);
}

int bk_block_prepare(struct blk_mq_hw_ctx *hctx, struct request *rq,
		     struct bk_block_call *ctx)
{
	struct bk_block *b = hctx->queue->queuedata;
	struct bio *bio = rq->bio;
	struct bk_slot *s;
	unsigned int i;

	if (!bio || rq->q != hctx->queue || rq->mq_hctx != hctx ||
	    !blk_rq_is_poll(rq) || blk_rq_is_passthrough(rq) || bio->bi_next ||
	    bio->bi_bdev != b->disk->part0 || bio->bi_end_io != bk_end_io)
		return -EINVAL;
	for (i = 0; i < b->nr; i++)
		if (bio == &b->slots[i].bio)
			break;
	if (i == b->nr)
		return -EINVAL;
	s = &b->slots[i];
	if (bio->bi_private != s || !bk_valid(b, &s->io) ||
	    req_op(rq) != (s->io.write ? REQ_OP_WRITE : REQ_OP_READ) ||
	    blk_rq_pos(rq) != s->io.sector || blk_rq_bytes(rq) != s->io.count * SECTOR_SIZE ||
	    bio->bi_vcnt != 1 || bio->bi_io_vec != &s->vec || s->vec.bv_page != s->page ||
	    s->vec.bv_offset || s->vec.bv_len != blk_rq_bytes(rq))
		return -EINVAL;
	ctx->info = b->sectors << 16 | s->io.sector << 8 | s->io.count;
	return s->io.write;
}

blk_status_t bk_block_queue(struct blk_mq_hw_ctx *hctx, struct request *rq,
			    int status, u8 decision)
{
	struct bk_block *b = hctx->queue->queuedata;
	struct bk_slot *s = rq->bio->bi_private;
	unsigned long flags;

	spin_lock_irqsave(&b->lock, flags);
	b->stats.queues++;
	if (READ_ONCE(b->closing) || status ||
	    decision != (s->io.write ? BK_BLOCK_WRITE : BK_BLOCK_READ)) {
		b->stats.rejected++;
		spin_unlock_irqrestore(&b->lock, flags);
		/* Dispatch failure: blk-mq retains responsibility for end_io. */
		rq->rq_flags |= RQF_QUIET;
		return BLK_STS_IOERR;
	}
	spin_unlock_irqrestore(&b->lock, flags);
	blk_mq_start_request(rq);
	spin_lock_irqsave(&b->lock, flags);
	s->rq = rq;
	b->stats.starts++;
	spin_unlock_irqrestore(&b->lock, flags);
	return BLK_STS_OK;
}

void bk_block_commit(struct blk_mq_hw_ctx *hctx, bool fallback, int status)
{
	struct bk_block *b = hctx->queue->queuedata;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&b->lock, flags);
	if (fallback)
		b->stats.fallback_commits++;
	else
		b->stats.last_commits++;
	for (i = 0; i < b->nr; i++) {
		struct bk_slot *s = &b->slots[i];

		if (!s->rq || s->committed || s->rq->mq_hctx != hctx)
			continue;
		s->failed = status != 0;
		s->committed = true;
		complete_all(&s->ready);
	}
	spin_unlock_irqrestore(&b->lock, flags);
}

/* Detaching the pointer under lock transfers exclusive completion ownership. */
static int bk_finish_batch(struct bk_block *b, bool abort, int status)
{
	unsigned int i, count = 0;
	unsigned long flags;

	for (i = 0; i < b->nr; i++) {
		struct bk_slot *s = &b->slots[i];
		struct request *rq;
		bool failed;

		spin_lock_irqsave(&b->lock, flags);
		rq = s->rq;
		if (!rq || (!abort && !s->committed)) {
			spin_unlock_irqrestore(&b->lock, flags);
			continue;
		}
		s->rq = NULL;
		failed = abort || status || s->failed;
		b->stats.completed++;
		if (abort)
			b->stats.aborted++;
		spin_unlock_irqrestore(&b->lock, flags);
#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST
		/* The synchronous poll holds gate through claim, copy and end.
		 * Never consult the leaf for abort or a failed commit/poll.
		 */
		if (!failed && b->restrict_copy) {
			b->stats.copy_checks++;
			if (bk_block_copy_v1(s->io.write, b->admission_stopped) != 1) {
				b->stats.copy_denials++;
				failed = true;
			}
		}
#endif
		if (!failed) {
			u8 *ram = b->ram + s->io.sector * SECTOR_SIZE;
			void *page = page_address(s->page);
			size_t len = s->io.count * SECTOR_SIZE;

			if (s->io.write)
				memcpy(ram, page, len);
			else
				memcpy(page, ram, len);
		} else {
			rq->rq_flags |= RQF_QUIET;
		}
		blk_mq_end_request(rq, failed ? BLK_STS_IOERR : BLK_STS_OK);
		count++;
	}
	return count;
}

int bk_block_complete(struct blk_mq_hw_ctx *hctx, int status)
{
	struct bk_block *b = hctx->queue->queuedata;
	unsigned long flags;

	spin_lock_irqsave(&b->lock, flags);
	b->stats.polls++;
	spin_unlock_irqrestore(&b->lock, flags);
	return bk_finish_batch(b, false, status);
}

static const struct block_device_operations bk_disk_ops = {
	.owner = THIS_MODULE,
};

struct bk_block *bk_block_create(const struct blk_mq_ops *ops, unsigned int sectors,
				 unsigned int depth, enum bk_block_fault fault,
				 struct bk_block_setup *setup)
{
	struct queue_limits lim = {
		.logical_block_size = SECTOR_SIZE,
		.physical_block_size = SECTOR_SIZE,
		.max_hw_sectors = PAGE_SECTORS,
		.max_segments = 1,
	};
	struct bk_block_setup local = {};
	struct bk_block *b;
	int ret;

	if (!setup)
		setup = &local;
	*setup = (struct bk_block_setup) {};
	if (!bk_tcg_guest())
		return ERR_PTR(-EOPNOTSUPP);
	if (!ops || !ops->queue_rq || !ops->poll || !ops->commit_rqs ||
	    ops->map_queues != bk_block_map_queues || !is_power_of_2(sectors) ||
	    sectors < PAGE_SECTORS || sectors > 64 || depth < 2 || depth > 8 ||
	    !is_power_of_2(depth) || fault > BK_BLOCK_AFTER_ADD)
		return ERR_PTR(-EINVAL);
	b = kzalloc_obj(*b);
	if (!b)
		return ERR_PTR(-ENOMEM);
	b->ram = kcalloc(sectors, SECTOR_SIZE, GFP_KERNEL);
	if (!b->ram) {
		ret = -ENOMEM;
		goto free_owner;
	}
	b->id = ida_alloc_max(&bk_disk_ids, 1, GFP_KERNEL);
	if (b->id < 0) {
		ret = b->id;
		goto free_ram;
	}
	mutex_init(&b->gate);
	spin_lock_init(&b->lock);
	b->sectors = sectors;
	b->tags.ops = ops;
	b->tags.nr_hw_queues = 2;
	b->tags.nr_maps = HCTX_TYPE_POLL + 1;
	b->tags.queue_depth = depth;
	b->tags.numa_node = NUMA_NO_NODE;
	b->tags.flags = BLK_MQ_F_NO_SCHED_BY_DEFAULT;
	ret = blk_mq_alloc_tag_set(&b->tags);
	if (ret)
		goto free_id;
	setup->tags++;
	ret = -ENOMEM;
	if (fault == BK_BLOCK_AFTER_TAGS || b->tags.queue_depth != depth)
		goto free_tags;
	b->disk = blk_mq_alloc_disk(&b->tags, &lim, b);
	if (IS_ERR(b->disk)) {
		ret = PTR_ERR(b->disk);
		goto free_tags;
	}
	setup->disks++;
	b->disk->fops = &bk_disk_ops;
	b->disk->flags |= GENHD_FL_HIDDEN | GENHD_FL_NO_PART;
	snprintf(b->disk->disk_name, DISK_NAME_LEN, "bloodram%d", b->id);
	set_capacity(b->disk, sectors);
	if (fault == BK_BLOCK_AFTER_DISK)
		goto put;
	ret = add_disk(b->disk);
	if (ret)
		goto put;
	setup->added++;
	if (fault != BK_BLOCK_AFTER_ADD)
		return b;
	ret = -EIO;
	del_gendisk(b->disk);
	setup->deleted++;
put:
	put_disk(b->disk);
	setup->puts++;
free_tags:
	blk_mq_free_tag_set(&b->tags);
	setup->freed++;
free_id:
	mutex_destroy(&b->gate);
	ida_free(&bk_disk_ids, b->id);
free_ram:
	kfree(b->ram);
free_owner:
	kfree(b);
	return ERR_PTR(ret);
}

#ifdef CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST
struct bk_block *bk_block_create_restricted(const struct blk_mq_ops *ops,
					    unsigned int sectors, unsigned int depth)
{
	struct bk_block *b = bk_block_create(ops, sectors, depth, BK_BLOCK_NORMAL, NULL);

	if (!IS_ERR(b))
		b->restrict_copy = true;
	return b;
}

/* Serialized test observation after reap, before close. No RAM pointer escapes. */
bool bk_block_ram_matches(struct bk_block *b, const u8 *expected, size_t bytes)
{
	guard(mutex)(&b->gate);
	return b->disk && !b->nr && bytes == b->sectors * SECTOR_SIZE &&
	       !memcmp(b->ram, expected, bytes);
}
#endif

static void bk_drop_slots(struct bk_block *b)
{
	while (b->nr) {
		struct bk_slot *s = &b->slots[--b->nr];

		bio_uninit(&s->bio);
		__free_page(s->page);
		memset(s, 0, sizeof(*s));
	}
}

bool bk_block_stop_admission(struct bk_block *b)
{
	guard(mutex)(&b->gate);
	if (b->admission_stopped || READ_ONCE(b->closing))
		return false;
	b->admission_stopped = true;
	return true;
}

int bk_block_submit(struct bk_block *b, const struct bk_block_io *io, unsigned int nr)
{
	struct blk_plug plug;
	unsigned int i;
	int ret;

	if (!io || !nr || nr > BK_BLOCK_BATCH || current->plug || current->bio_list)
		return -EINVAL;
	guard(mutex)(&b->gate);
	if (b->admission_stopped || READ_ONCE(b->closing))
		return -ENODEV;
	if (b->nr)
		return -EBUSY;
	for (i = 0; i < nr; i++) {
		struct bk_slot *s = &b->slots[i];
		blk_opf_t op = io[i].write ? REQ_OP_WRITE : REQ_OP_READ;
		unsigned int len;

		if (!bk_valid(b, &io[i])) {
			ret = -ERANGE;
			goto fail;
		}
		s->page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!s->page) {
			ret = -ENOMEM;
			goto fail;
		}
		s->owner = b;
		s->io = io[i];
		init_completion(&s->ready);
		bio_init(&s->bio, b->disk->part0, &s->vec, 1,
			 op | REQ_NOMERGE | REQ_POLLED | REQ_SYNC | REQ_NOWAIT);
		b->nr++;
		s->bio.bi_iter.bi_sector = io[i].sector;
		s->bio.bi_private = s;
		s->bio.bi_end_io = bk_end_io;
		len = io[i].count * SECTOR_SIZE;
		if (io[i].write)
			memset(page_address(s->page), io[i].pattern, len);
		if (bio_add_page(&s->bio, s->page, len, 0) != len) {
			ret = -EIO;
			goto fail;
		}
	}
	blk_start_plug(&plug);
	for (i = 0; i < nr; i++)
		submit_bio(&b->slots[i].bio);
	blk_finish_plug(&plug);
	for (i = 0; i < nr; i++) {
		if (!wait_for_completion_timeout(&b->slots[i].ready, 3 * HZ)) {
			WRITE_ONCE(b->closing, true);
			return -ETIMEDOUT; /* Retain submitted storage through close. */
		}
	}
	return 0;
fail:
	bk_drop_slots(b);
	return ret;
}

int bk_block_poll(struct bk_block *b)
{
	unsigned int i;
	int ret = 0;

	guard(mutex)(&b->gate);
	if (READ_ONCE(b->closing))
		return -ENODEV;
	if (current->plug)
		return -EBUSY;
	/* One poll hctx serves the entire batch. Retain bios through reap. */
	for (i = 0; i < b->nr; i++) {
		struct bk_slot *s = &b->slots[i];

		if (!s->committed)
			continue;
		rcu_read_lock();
		ret = bio_poll(&s->bio, NULL, BLK_POLL_ONESHOT);
		rcu_read_unlock();
		break;
	}
	return ret;
}

int bk_block_reap(struct bk_block *b, struct bk_block_result *out, unsigned int nr)
{
	unsigned long flags;
	unsigned int i;

	guard(mutex)(&b->gate);
	if (READ_ONCE(b->closing))
		return -ENODEV;
	if (!out || !nr || nr != b->nr)
		return -EINVAL;
	spin_lock_irqsave(&b->lock, flags);
	for (i = 0; i < nr; i++) {
		if (!b->slots[i].ends) {
			spin_unlock_irqrestore(&b->lock, flags);
			return -EAGAIN;
		}
	}
	spin_unlock_irqrestore(&b->lock, flags);
	for (i = 0; i < nr; i++) {
		struct bk_slot *s = &b->slots[i];
		u8 *page = page_address(s->page);

		out[i] = (struct bk_block_result) {
			.status = s->bio.bi_status, .ends = s->ends,
			.first = page[0], .last = page[s->io.count * SECTOR_SIZE - 1],
		};
	}
	bk_drop_slots(b);
	return 0;
}

void bk_block_close(struct bk_block *b)
{
	struct request_queue *q;
	unsigned int i;

	WRITE_ONCE(b->closing, true);
	guard(mutex)(&b->gate);
	if (!b->disk)
		return;
	q = b->disk->queue;
	blk_mq_quiesce_queue(q);
	bk_finish_batch(b, true, -ESHUTDOWN);
	/* Late dispatch sees closing and leaves completion to blk-mq. */
	blk_mq_unquiesce_queue(q);
	del_gendisk(b->disk);
	/* Dispatch and end_io have drained; retain the unreaped batch only. */
	b->stats.drain_nr = b->nr;
	for (i = 0; i < b->nr; i++)
		b->stats.drain_ends[i] = b->slots[i].ends;
	bk_drop_slots(b);
	put_disk(b->disk);
	b->disk = NULL;
	blk_mq_free_tag_set(&b->tags);
	ida_free(&bk_disk_ids, b->id);
	kfree(b->ram);
	b->stats.removed++;
}

void bk_block_destroy(struct bk_block *b)
{
	bk_block_close(b);
	mutex_destroy(&b->gate);
	kfree(b);
}

void bk_block_stats(struct bk_block *b, struct bk_block_stats *stats)
{
	unsigned long flags;

	guard(mutex)(&b->gate);
	spin_lock_irqsave(&b->lock, flags);
	*stats = b->stats;
	spin_unlock_irqrestore(&b->lock, flags);
}

bool bk_block_hidden(struct bk_block *b)
{
	unsigned int required = GENHD_FL_HIDDEN | GENHD_FL_NO_PART;

	guard(mutex)(&b->gate);
	return b->disk && (b->disk->flags & required) == required &&
	       device_is_registered(disk_to_dev(b->disk)) &&
	       !disk_to_dev(b->disk)->devt && !disk_has_partscan(b->disk) &&
	       get_capacity(b->disk) == b->sectors && b->disk->queue->tag_set == &b->tags;
}
