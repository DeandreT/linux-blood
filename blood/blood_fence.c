// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/fence.h>
#include <linux/dma-fence.h>
#include <linux/dma-resv.h>
#include <linux/hardirq.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

static_assert(BK_VERSION == 1 && BK_MAX_STEPS == 8);

/* The only references are the creator, the private reservation and its
 * short-lived query iterators. The final put runs release synchronously.
 */
struct point {
	struct dma_fence base;
	struct dma_fence_cb watch;
	struct bk_fence_report *report;
	unsigned int slot;
	bool armed;
};

struct bk_fence_state {
	struct bk_fence_scope *owner;
	struct bk_call next;
	struct dma_resv resv;
	struct point *points[2];
	struct work_struct work;
	struct bk_fence_report log;
	enum bk_fence_fault fault;
	int error;
	bool pending;
};

static const char *driver_name(struct dma_fence *f)
{
	return "blood-software";
}

static const char *timeline_name(struct dma_fence *f)
{
	return container_of(f, struct point, base)->slot ? "writer" : "reader";
}

static void release_point(struct dma_fence *f)
{
	struct point *p = container_of(f, struct point, base);

	p->report->released++;
	/* base is the first member. Only the allocation survives into RCU. */
	dma_fence_free(f);
}

static const struct dma_fence_ops point_ops = {
	.get_driver_name = driver_name,
	.get_timeline_name = timeline_name,
	.release = release_point,
};

/* Locked, IRQs disabled. No policy entry, allocation, put or sleeping. */
static void observed(struct dma_fence *f, struct dma_fence_cb *watch)
{
	struct point *p = container_of(watch, struct point, watch);

	p->report->calls[p->slot]++;
	p->report->observed[p->slot] = dma_fence_get_status_locked(f);
	p->armed = false;
}

static void signal_first(struct work_struct *work)
{
	struct bk_fence_state *s = container_of(work, struct bk_fence_state, work);

	dma_fence_signal(&s->points[s->log.first]->base);
}

static void join_first(struct bk_fence_state *s)
{
	if (!s->pending)
		return;
	flush_work(&s->work);
	s->pending = false;
	s->log.joined++;
}

int bk_fence_begin(struct bk_fence_scope *scope, u8 channel, enum bk_fence_fault fault)
{
	struct bk_fence_state *s;

	if (!scope || channel > 1 || (unsigned int)fault > BK_FENCE_AFTER_JOIN)
		return -EINVAL;
	if (!in_task() || !preemptible() || !(current->flags & PF_KTHREAD) ||
	    current->mm || !bk_fence_guest())
		return -EOPNOTSUPP;
	if (scope->state)
		return -EBUSY;
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	dma_resv_init(&s->resv);
	INIT_WORK(&s->work, signal_first);
	s->owner = scope;
	s->next = (struct bk_call){ .entry = BK_FENCE_ID, .bus = BK_FENCE_ID,
				    .channel = channel };
	s->fault = fault;
	scope->state = s;
	return 0;
}

/* Bit 0: a prospective reader can proceed. Bit 1: a writer can proceed.
 * Query usages differ from publication usages. Never wait under resv.lock.
 */
static int snapshot(struct bk_fence_state *s, unsigned int stage, u8 expected)
{
	unsigned int i;
	u8 mask = 0;

	for (i = 0; i < 2; i++) {
		enum dma_resv_usage usage = dma_resv_usage_rw(i != 0);
		bool ready = dma_resv_test_signaled(&s->resv, usage);
		long wait = dma_resv_wait_timeout(&s->resv, usage, false, 0);

		if (wait != (ready ? 1 : 0))
			return -EIO;
		if (ready)
			mask |= BIT(i);
	}
	s->log.ready[stage] = mask;
	return mask == expected ? mask : -EIO;
}

static int publish(struct bk_fence_state *s, unsigned int slot)
{
	struct point *p;
	int ret;

	if (slot && s->fault == BK_FENCE_NO_SECOND)
		return -ENOMEM;
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->slot = slot;
	p->report = &s->log;
	dma_fence_init(&p->base, &point_ops, NULL, dma_fence_context_alloc(1), 1);
	s->points[slot] = p;
	s->log.created++;
	if (dma_fence_get_status(&p->base) ||
	    dma_fence_wait_timeout(&p->base, false, 0) != 0)
		return -EIO;
	if (slot) {
		s->log.distinct = p->base.context != s->points[0]->base.context;
		if (!s->log.distinct)
			return -EIO;
	}
	ret = dma_resv_lock(&s->resv, NULL);
	if (ret)
		return ret;
	ret = dma_resv_reserve_fences(&s->resv, 1);
	if (!ret && slot && s->fault == BK_FENCE_RESERVED)
		ret = -ECANCELED;
	if (!ret) {
		dma_resv_add_fence(&s->resv, &p->base,
				   slot ? DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ);
		s->log.added++;
	}
	dma_resv_unlock(&s->resv);
	if (ret)
		return ret;
	return snapshot(s, slot, slot ? 0 : 1);
}

static int unwatch(struct point *p)
{
	if (!dma_fence_remove_callback(&p->base, &p->watch))
		return -EIO;
	p->armed = false;
	p->report->removed++;
	return 0;
}

static int watch_pair(struct bk_fence_state *s, unsigned int remove)
{
	unsigned int i;
	int ret;

	for (i = 0; i < 2; i++) {
		struct point *p = s->points[i];

		ret = dma_fence_add_callback(&p->base, &p->watch, observed);
		if (ret)
			return ret;
		p->armed = true;
		s->log.armed++;
		if (!i && s->fault == BK_FENCE_ONE_WATCH)
			return -ECANCELED;
	}
	return unwatch(s->points[remove]);
}

static int complete_first(struct bk_fence_state *s, unsigned int first)
{
	s->log.first = first;
	if (!schedule_work(&s->work)) {
		flush_work(&s->work);
		return -EBUSY;
	}
	s->pending = true;
	s->log.queued++;
	if (s->fault == BK_FENCE_QUEUED)
		return -ECANCELED;
	join_first(s);
	if (s->fault == BK_FENCE_AFTER_JOIN)
		return -ECANCELED;
	if (dma_fence_get_status(&s->points[first]->base) != 1 ||
	    dma_fence_get_status(&s->points[first ^ 1]->base))
		return -EIO;
	return snapshot(s, 2, first ? 1 : 0);
}

static int complete_last(struct bk_fence_state *s, bool error)
{
	struct dma_fence *f = &s->points[s->log.first ^ 1]->base;

	if (dma_fence_get_status(f))
		return -EIO;
	if (error)
		dma_fence_set_error(f, -EIO);
	dma_fence_signal(f);
	if (dma_fence_get_status(f) != (error ? -EIO : 1))
		return -EIO;
	return snapshot(s, 3, 3);
}

static int audit(struct bk_fence_state *s)
{
	struct bk_fence_report *r = &s->log;
	unsigned int i;
	bool error = false;

	if (r->removed != 1 || r->calls[0] + r->calls[1] != 1)
		return -EIO;
	for (i = 0; i < 2; i++) {
		struct point *p = s->points[i];
		int status = dma_fence_get_status(&p->base);

		if (p->armed || (status != 1 && status != -EIO) ||
		    (r->calls[i] && r->observed[i] != status) ||
		    dma_fence_wait_timeout(&p->base, false, 0) != 1)
			return -EIO;
		error |= status < 0;
	}
	r->audited = true;
	/* Distinguish the intermediate decision from final dependency health. */
	return r->decision | (error ? 4 : 0);
}

static int perform(struct bk_fence_state *s, u32 arg)
{
	switch (s->next.pc) {
	case 0:
	case 1:
		return arg ? -EPROTO : publish(s, s->next.pc);
	case 2:
		return arg > 1 ? -ERANGE : watch_pair(s, arg);
	case 3:
		return arg > 1 ? -ERANGE : complete_first(s, arg);
	case 4:
		/* bit 1 chooses the prospective access, bit 0 is its verdict. */
		if (arg > 3 || (arg & 1) != !!(s->log.ready[2] & BIT(arg >> 1)))
			return -EPROTO;
		s->log.decision = arg;
		return s->log.ready[2];
	case 5:
		return arg > 1 ? -ERANGE : complete_last(s, arg);
	case 6:
		return arg ? -EPROTO : audit(s);
	default:
		return -EPROTO;
	}
}

int bk_fence_dispatch(struct bk_fence_scope *scope, const struct bk_call *call,
		      const struct bk_request *req)
{
	struct bk_fence_state *s = scope->state;
	struct bk_call *x;
	int ret;

	if (!s || s->owner != scope)
		return -ESTALE;
	if (s->error)
		return s->error;
	x = &s->next;
	if (s->log.finished || call->entry != x->entry || call->bus != x->bus ||
	    call->channel != x->channel || call->pc != x->pc || call->saved ||
	    call->reply != x->reply)
		return s->error = -EPROTO;
	if (x->pc == 7) {
		if (!s->log.audited || !bk_match(req, BK_OP_FINISH, 0, 0, (u32)x->reply))
			return s->error = -EPROTO;
		s->log.finished = true;
		return 0;
	}
	if (!bk_match(req, BK_FENCE_READ + x->pc, BK_FENCE_ROLE, x->pc + 1, req->arg))
		return s->error = -EPROTO;
	ret = perform(s, req->arg);
	if (ret < 0)
		s->error = ret;
	else
		bk_resume(x, req, ret);
	return ret;
}

int bk_fence_end(struct bk_fence_scope *scope, int status, struct bk_fence_report *report)
{
	struct bk_fence_state *s = scope->state;
	unsigned int i;

	if (!s || s->owner != scope)
		return -ESTALE;
	scope->state = NULL;
	status = s->error ?: status;
	if (!status && !s->log.finished)
		status = -EPROTO;
	/* No timeout, status bit or callback count substitutes for this join. */
	join_first(s);
	for (i = 0; i < s->log.created; i++) {
		struct point *p = s->points[i];

		if (p->armed && unwatch(p) && !status)
			status = -EIO;
		if (!dma_fence_get_status(&p->base)) {
			dma_fence_set_error(&p->base, -ECANCELED);
			dma_fence_signal(&p->base);
			s->log.cancelled++;
		}
		s->log.status[i] = dma_fence_get_status(&p->base);
		if (s->log.status[i])
			s->log.signalled++;
	}
	dma_resv_fini(&s->resv);
	s->log.finalized = true;
	for (i = 0; i < s->log.created; i++) {
		dma_fence_put(&s->points[i]->base);
		s->log.puts++;
	}
	if (!status && s->log.released != s->log.created)
		status = -EIO;
	*report = s->log;
	kfree(s);
	return status;
}
