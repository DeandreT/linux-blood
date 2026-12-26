// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/blood/dma.h>
#include <linux/blood/irq.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <linux/blood/tcg_guest.h>

extern u64 bk_irq_events_v1(u64 event, u64 reply);
extern u64 bk_dma_frames_v1(u64 event, u64 reply);

BK_DEFINE_IRQ_SERVICE(events, bk_irq_events_v1)
BK_DEFINE_DMA_SERVICE(frames, bk_dma_frames_v1)
/* A real primary calling a policy that requests allocation must fail closed. */
BK_DEFINE_IRQ_SERVICE(wrong_context, bk_dma_frames_v1)

KUNIT_DEFINE_ACTION_WRAPPER(drop_line, bk_irq_destroy, struct bk_irq *)
KUNIT_DEFINE_ACTION_WRAPPER(drop_owner, bk_dma_destroy, struct bk_dma *)

static struct bk_irq *keep_line(struct kunit *test, struct bk_irq *line)
{
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, line);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, drop_line, line), 0);
	return line;
}

static struct bk_dma *new_owner(struct kunit *test, enum bk_dma_access access)
{
	struct bk_dma *o = bk_dma_create(access, 8192);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, o);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, drop_owner, o), 0);
	return o;
}

static void bk_irq_hard_test(struct kunit *test)
{
	struct bk_irq *line = keep_line(test, events_open(false));
	struct bk_irq_stats s;

	KUNIT_ASSERT_EQ(test, bk_irq_fire(line, true), 0);
	KUNIT_EXPECT_EQ(test, bk_irq_fire(line, false), -EBUSY);
	KUNIT_ASSERT_EQ(test, bk_irq_drain(line), 0);
	KUNIT_EXPECT_EQ(test, bk_irq_drain(line), -ENOENT);
	bk_irq_close(line);
	bk_irq_close(line);
	bk_irq_stats(line, &s);
	KUNIT_EXPECT_EQ(test, s.hard, 1U);
	KUNIT_EXPECT_EQ(test, s.wakes, 0U);
	KUNIT_EXPECT_EQ(test, s.threads, 0U);
	KUNIT_EXPECT_EQ(test, s.releases, 1U);
	KUNIT_EXPECT_EQ(test, bk_irq_fire(line, true), -ENODEV);
}

static void bk_irq_threaded_test(struct kunit *test)
{
	struct bk_irq *line = keep_line(test, events_open(true));
	struct bk_irq_stats s;

	KUNIT_ASSERT_EQ(test, bk_irq_fire(line, false), 0);
	KUNIT_ASSERT_EQ(test, bk_irq_drain(line), 0);
	bk_irq_stats(line, &s);
	KUNIT_EXPECT_EQ(test, s.threads, 0U);
	KUNIT_ASSERT_EQ(test, bk_irq_fire(line, true), 0);
	KUNIT_ASSERT_EQ(test, bk_irq_drain(line), 0);
	bk_irq_stats(line, &s);
	KUNIT_EXPECT_EQ(test, s.hard, 2U);
	KUNIT_EXPECT_EQ(test, s.wakes, 1U);
	KUNIT_EXPECT_EQ(test, s.threads, 1U);
	KUNIT_EXPECT_EQ(test, s.holds, 0U);
	KUNIT_EXPECT_EQ(test, s.error, 0);
}

static void bk_irq_pending_test(struct kunit *test)
{
	struct bk_irq *line = keep_line(test, events_open(true));
	struct bk_irq_stats s;

	bk_irq_hold_thread(line);
	KUNIT_ASSERT_EQ(test, bk_irq_fire(line, true), 0);
	KUNIT_ASSERT_EQ(test, bk_irq_wait_thread(line), 0);
	bk_irq_close(line);
	bk_irq_close(line);
	bk_irq_stats(line, &s);
	KUNIT_EXPECT_EQ(test, s.threads, 1U);
	KUNIT_EXPECT_EQ(test, s.holds, 1U);
	KUNIT_EXPECT_EQ(test, s.releases, 1U);
	KUNIT_EXPECT_EQ(test, s.error, 0);
	KUNIT_EXPECT_EQ(test, bk_irq_drain(line), -ENODEV);
}

static void bk_irq_denied_test(struct kunit *test)
{
	struct bk_irq *line = keep_line(test, wrong_context_open(false));
	struct bk_irq_decision d = {};
	struct bk_call call = { .entry = BK_IRQ_ENTRY, .bus = BK_IRQ_BUS };
	struct bk_request req = { .op = BK_IRQ_WAKE, .role = BK_IRQ_ROLE, .resume = 1 };
	struct bk_irq_stats s;

	KUNIT_ASSERT_EQ(test, bk_irq_fire(line, false), 0);
	KUNIT_EXPECT_EQ(test, bk_irq_drain(line), -EACCES);
	bk_irq_stats(line, &s);
	KUNIT_EXPECT_EQ(test, s.hard, 1U);
	KUNIT_EXPECT_EQ(test, s.error, -EACCES);
	KUNIT_EXPECT_EQ(test, s.wakes, 0U);
	KUNIT_EXPECT_EQ(test, s.threads, 0U);

	req.op = BK_DMA_ALLOC;
	req.arg = 64;
	KUNIT_EXPECT_EQ(test, bk_irq_dispatch(&d, &call, &req), -EACCES);
	req.saved = 1;
	KUNIT_EXPECT_EQ(test, bk_irq_dispatch(&d, &call, &req), -EPROTO);
	req.saved = 0;
	req.arg = 1U << 16;
	KUNIT_EXPECT_EQ(test, bk_irq_dispatch(&d, &call, &req), -EPROTO);
	KUNIT_EXPECT_EQ(test, d.op, 0);
	req.op = BK_IRQ_WAKE;
	req.arg = 0;
	KUNIT_EXPECT_EQ(test, bk_irq_dispatch(&d, &call, &req), -EACCES);
	req.op = BK_IRQ_DONE;
	KUNIT_EXPECT_EQ(test, bk_irq_dispatch(&d, &call, &req), -EACCES);
	d.channel = call.channel = 3;
	req.op = BK_IRQ_WAKE;
	KUNIT_EXPECT_EQ(test, bk_irq_dispatch(&d, &call, &req), -EACCES);
	req.op = BK_IRQ_DONE;
	req.arg = 1;
	KUNIT_EXPECT_EQ(test, bk_irq_dispatch(&d, &call, &req), -EPROTO);
}

static void check_released(struct kunit *test, struct bk_dma_stats *s)
{
	KUNIT_EXPECT_EQ(test, s->allocations, s->frees);
	KUNIT_EXPECT_EQ(test, s->pages, s->drops);
	KUNIT_EXPECT_EQ(test, s->maps, s->unmaps);
}

static void bk_dma_frame_test(struct kunit *test)
{
	struct bk_dma *o = new_owner(test, BK_DMA_OUT);
	struct bk_dma_stats s;
	s32 result = -1;

	KUNIT_ASSERT_EQ(test, frames(o, 0, &result), 0);
	KUNIT_EXPECT_EQ(test, result, 93);
	bk_dma_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.allocations, 1U);
	KUNIT_EXPECT_EQ(test, s.pages, 2U);
	KUNIT_EXPECT_EQ(test, s.maps, 1U);
	KUNIT_EXPECT_GE(test, s.segments, 1U);
	KUNIT_EXPECT_LE(test, s.segments, 2U);
	KUNIT_EXPECT_EQ(test, s.cpu_syncs, 1U);
	check_released(test, &s);
}

static void bk_dma_ownership_test(struct kunit *test)
{
	struct bk_dma *both = new_owner(test, BK_DMA_BOTH);
	struct bk_dma *out = new_owner(test, BK_DMA_OUT);
	struct bk_dma_stats s;
	s32 result = -1;

	KUNIT_EXPECT_EQ(test, frames(out, 1, &result), -EACCES);
	KUNIT_EXPECT_EQ(test, result, -1);
	bk_dma_stats(out, &s);
	KUNIT_EXPECT_EQ(test, s.maps, 0U);
	check_released(test, &s);
	bk_dma_close(out);
	KUNIT_ASSERT_EQ(test, frames(both, 1, &result), 0);
	KUNIT_EXPECT_EQ(test, result, 37);
	bk_dma_stats(both, &s);
	KUNIT_EXPECT_EQ(test, s.device_syncs, 1U);
	KUNIT_EXPECT_EQ(test, s.cpu_syncs, 2U);
	check_released(test, &s);
}

/* Drive invalid edges through the same dispatcher without a fake DMA backend. */
struct edge {
	u8 op;
	u32 arg;
};

static int reject_edges(struct bk_dma *o, const struct edge *edges, unsigned int n)
{
	struct bk_call call = { .entry = BK_DMA_ENTRY, .bus = BK_DMA_BUS };
	unsigned int i;
	int ret;

	ret = bk_dma_begin(o, 0);
	if (ret)
		return ret;
	for (i = 0; i < n; i++) {
		struct bk_request req = {
			.op = edges[i].op, .role = BK_DMA_ROLE, .arg = edges[i].arg,
			.resume = i + 1,
		};

		ret = bk_dma_dispatch(o, &call, &req);
		if (ret < 0)
			break;
		bk_resume(&call, &req, ret);
	}
	return bk_dma_end(o, ret < 0 ? ret : -ECANCELED);
}

#define REJECT(o, ...) ({						\
	const struct edge edges[] = { __VA_ARGS__ };			\
	reject_edges(o, edges, ARRAY_SIZE(edges));			\
})
#define SMALL	{ BK_DMA_ALLOC, 64 }
#define MAPPED	SMALL, { BK_DMA_MAP, BK_DMA_OUT }
#define CPU_VIEW MAPPED, { BK_DMA_CPU, BK_DMA_OUT }

static void bk_dma_denied_test(struct kunit *test)
{
	struct bk_dma *o = new_owner(test, BK_DMA_OUT);
	struct bk_dma_stats s;

	KUNIT_EXPECT_EQ(test, REJECT(o, { BK_DMA_ALLOC, 0 }), -ERANGE);
	KUNIT_EXPECT_EQ(test, REJECT(o, { BK_DMA_ALLOC, 8193 }), -ERANGE);
	KUNIT_EXPECT_EQ(test, REJECT(o, { BK_IRQ_WAKE }), -EPROTO);
	KUNIT_EXPECT_EQ(test, REJECT(o, SMALL, SMALL), -EALREADY);
	KUNIT_EXPECT_EQ(test, REJECT(o, SMALL, { BK_DMA_WRITE, 64 << 8 }), -ERANGE);
	KUNIT_EXPECT_EQ(test, REJECT(o, SMALL, { BK_DMA_CPU, BK_DMA_OUT }), -ENODATA);
	KUNIT_EXPECT_EQ(test, REJECT(o, MAPPED, { BK_DMA_SEGMENT, 1 }), -ERANGE);
	KUNIT_EXPECT_EQ(test, REJECT(o, MAPPED, { BK_DMA_READ }), -EBUSY);
	KUNIT_EXPECT_EQ(test, REJECT(o, MAPPED, { BK_DMA_WRITE }), -EBUSY);
	KUNIT_EXPECT_EQ(test, REJECT(o, MAPPED, { BK_DMA_CPU, BK_DMA_BOTH }), -EACCES);
	KUNIT_EXPECT_EQ(test, REJECT(o, CPU_VIEW, { BK_DMA_DEVICE, BK_DMA_BOTH }), -EACCES);
	KUNIT_EXPECT_EQ(test, REJECT(o, MAPPED, { BK_DMA_DEVICE, BK_DMA_OUT }), -EALREADY);
	KUNIT_EXPECT_EQ(test, REJECT(o, MAPPED, { BK_DMA_MAP, BK_DMA_OUT }), -EALREADY);
	KUNIT_EXPECT_EQ(test, REJECT(o, CPU_VIEW, { BK_DMA_CPU, BK_DMA_OUT }), -EALREADY);
	KUNIT_EXPECT_EQ(test, REJECT(o, CPU_VIEW, { BK_DMA_READ, 64 }), -ERANGE);
	bk_dma_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.device_syncs, 0U);
	check_released(test, &s);
}

static void bk_dma_rollback_test(struct kunit *test)
{
	struct bk_dma *o = new_owner(test, BK_DMA_OUT);
	struct bk_dma_stats s;
	s32 result = -1;

	bk_dma_fault(o, BK_DMA_SECOND_PAGE);
	KUNIT_EXPECT_EQ(test, frames(o, 0, &result), -ENOMEM);
	KUNIT_EXPECT_EQ(test, result, -1);
	bk_dma_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.allocations, 1U);
	KUNIT_EXPECT_EQ(test, s.pages, 1U);
	KUNIT_EXPECT_EQ(test, s.maps, 0U);
	check_released(test, &s);
	bk_dma_fault(o, BK_DMA_BEFORE_MAP);
	KUNIT_EXPECT_EQ(test, frames(o, 0, &result), -EIO);
	KUNIT_EXPECT_EQ(test, result, -1);
	bk_dma_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.pages, 3U);
	KUNIT_EXPECT_EQ(test, s.maps, 0U);
	check_released(test, &s);
	bk_dma_fault(o, BK_DMA_AFTER_MAP);
	KUNIT_EXPECT_EQ(test, frames(o, 0, &result), -EIO);
	KUNIT_EXPECT_EQ(test, result, -1);
	bk_dma_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.maps, 1U);
	check_released(test, &s);
	bk_dma_fault(o, BK_DMA_NORMAL);
	KUNIT_ASSERT_EQ(test, frames(o, 0, &result), 0);
	KUNIT_EXPECT_EQ(test, result, 93);
	bk_dma_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.maps, 2U);
	check_released(test, &s);
}

struct pending_frame {
	struct work_struct work;
	struct bk_dma *owner;
	int status;
	s32 result;
};

static void run_frame(struct work_struct *work)
{
	struct pending_frame *f = container_of(work, struct pending_frame, work);

	f->status = frames(f->owner, 0, &f->result);
}

static void bk_dma_pending_test(struct kunit *test)
{
	struct bk_dma *o = new_owner(test, BK_DMA_OUT);
	struct pending_frame f = { .owner = o, .result = -1 };
	struct bk_dma_stats s;
	int ret;

	bk_dma_fault(o, BK_DMA_HOLD);
	INIT_WORK_ONSTACK(&f.work, run_frame);
	ret = schedule_work(&f.work) ? bk_dma_wait_mapped(o) : -EBUSY;
	/* No assertion or return until the worker has relinquished stack storage. */
	bk_dma_close(o);
	flush_work(&f.work);
	destroy_work_on_stack(&f.work);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, f.status, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, f.result, -1);
	bk_dma_close(o);
	KUNIT_EXPECT_EQ(test, frames(o, 0, &f.result), -ENODEV);
	bk_dma_stats(o, &s);
	KUNIT_EXPECT_EQ(test, s.maps, 1U);
	KUNIT_EXPECT_EQ(test, s.removals, 1U);
	check_released(test, &s);
}

static int guest_only(struct kunit *test)
{
	if (!bk_tcg_guest()) {
		kunit_err(test, "expected opted-in QEMU TCG with hypervisor CPUID");
		return -EOPNOTSUPP;
	}
	return 0;
}

static struct kunit_case interrupt_cases[] = {
	KUNIT_CASE(bk_irq_hard_test),
	KUNIT_CASE(bk_irq_threaded_test),
	KUNIT_CASE(bk_irq_pending_test),
	KUNIT_CASE(bk_irq_denied_test),
	KUNIT_CASE(bk_dma_frame_test),
	KUNIT_CASE(bk_dma_ownership_test),
	KUNIT_CASE(bk_dma_denied_test),
	KUNIT_CASE(bk_dma_rollback_test),
	KUNIT_CASE(bk_dma_pending_test),
	{}
};

static struct kunit_suite interrupt_suite = {
	.name = "blood-interrupts",
	.init = guest_only,
	.test_cases = interrupt_cases,
};
kunit_test_suite(interrupt_suite);

MODULE_DESCRIPTION("Blood guest-only interrupt and DMA fixtures");
MODULE_LICENSE("GPL");
