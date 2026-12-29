// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/abi.h>
#include <linux/blood/tcg_guest.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/hardirq.h>
#include <linux/interrupt.h>
#include <linux/irq_sim.h>
#include <linux/irq_work.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "handoff.h"

#define HO_SCOPE	0xb0
#define HO_ROLE		48
#define HO_CAPTURE	0xf0
#define HO_SETTLE	0xf1
#define HO_WORK		0x40
#define HO_MAX		63

extern u64 bk_irq_lanes_v1(u64 event, u64 reply);
extern u64 bk_irq_bucket_v1(u64 event, u64 reply);

struct handoff {
	struct irq_domain *domain;
	unsigned int virq;
	enum handoff_policy policy;
	struct work_struct work;
	struct completion delivered, ready, resume, done;
	raw_spinlock_t lock;
	enum handoff_pause pause;
	bool revoked, claimed;
	u8 input, captured;
	int status;
	struct handoff_stats stats;
};

/* Fresh on each stack. Nothing here is retained by the queued work. */
struct invocation {
	bool worker;
	u8 channel, op, sample, delay_ms;
};

static int dispatch(struct invocation *v, const struct bk_call *call,
		    const struct bk_request *req)
{
	u64 expected;
	u8 result;

	if (call->bus != HO_SCOPE || call->entry != HO_SCOPE ||
	    call->channel != v->channel || call->saved ||
	    v->channel > (HO_WORK | HO_MAX) || !!(v->channel & HO_WORK) != v->worker)
		return -EPROTO;
	if (v->worker ? (!in_task() || irqs_disabled() || !current_work()) :
			(!in_hardirq() || !irqs_disabled()))
		return -EACCES;
	if (v->op) {
		result = v->worker ? v->sample : 0;
		expected = (u64)v->op << 56 | (u64)HO_ROLE << 48 | result;
		return call->pc == 1 && call->reply == expected &&
		       bk_match(req, BK_OP_FINISH, 0, 0, result) ? 0 : -EPROTO;
	}
	if (call->pc || call->reply || req->role != HO_ROLE ||
	    req->resume != 1 || req->saved)
		return -EPROTO;
	switch (req->op) {
	case HO_CAPTURE:
		if (req->arg > HO_MAX)
			return -EPROTO;
		if (v->worker)
			return -EACCES;
		v->sample = req->arg;
		v->op = HO_CAPTURE;
		return 0;
	case HO_SETTLE:
		if (!req->arg || req->arg > 2)
			return -EPROTO;
		if (!v->worker)
			return -EACCES;
		v->op = HO_SETTLE;
		v->delay_ms = req->arg;
		usleep_range(1000 * req->arg, 1000 * req->arg + 500);
		return v->sample;
	default:
		return -EPROTO;
	}
}

/* Corrupt a real leaf's output; no driver can supply a function pointer. */
static u64 bad_sleep(u64 event, u64 reply)
{
	/* A valid nonzero settle request; even a bogus success cannot mask denial. */
	if (reply)
		return (u64)BK_OP_FINISH << 56;
	return bk_irq_lanes_v1(event | ((u64)HO_WORK << 32), 0);
}

static u64 bad_value(u64 event, u64 reply)
{
	return bk_irq_lanes_v1(event, reply) | 64;
}

static u64 bad_finish(u64 event, u64 reply)
{
	return bk_irq_lanes_v1(event, reply) | !!reply;
}

static u64 bad_work(u64 event, u64 reply)
{
	if (event & ((u64)HO_WORK << 32))
		return bk_irq_lanes_v1(event & ~((u64)HO_WORK << 32), reply);
	return bk_irq_lanes_v1(event, reply);
}

#define HO_RUNNER(name, fn) BK_DEFINE_RUNNER(name, fn, dispatch, struct invocation)
HO_RUNNER(run_lanes, bk_irq_lanes_v1)
HO_RUNNER(run_bucket, bk_irq_bucket_v1)
HO_RUNNER(run_sleep, bad_sleep)
HO_RUNNER(run_value, bad_value)
HO_RUNNER(run_finish, bad_finish)
HO_RUNNER(run_wrong_work, bad_work)

static int invoke(struct handoff *h, struct invocation *v)
{
	s32 result;

#define RUN(fn) fn(v, HO_SCOPE, HO_SCOPE, v->channel, &result)
	switch (h->policy) {
	case HANDOFF_LANES:
		return RUN(run_lanes);
	case HANDOFF_BUCKET:
		return RUN(run_bucket);
	case HANDOFF_BAD_SLEEP:
		return RUN(run_sleep);
	case HANDOFF_BAD_VALUE:
		return RUN(run_value);
	case HANDOFF_BAD_FINISH:
		return RUN(run_finish);
	case HANDOFF_BAD_WORK:
		return RUN(run_wrong_work);
	}
#undef RUN
	return -EINVAL;
}

/* Only the matching task worker may block. Never hold the raw lock here. */
static int pause_worker(struct handoff *h)
{
	if (!in_task() || irqs_disabled() || in_atomic() || current_work() != &h->work)
		return -EACCES;
	complete(&h->ready);
	return wait_for_completion_timeout(&h->resume, 5 * HZ) ? 0 : -ETIMEDOUT;
}

static void consume(struct work_struct *work)
{
	struct handoff *h = container_of(work, struct handoff, work);
	struct invocation v = { .worker = true };
	unsigned long flags;
	int ret;

	if (h->pause == HANDOFF_BEFORE_ADMISSION) {
		ret = pause_worker(h);
		if (ret)
			goto drop;
	}
	raw_spin_lock_irqsave(&h->lock, flags);
	v.sample = h->captured;
	v.channel = HO_WORK | v.sample;
	h->stats.started++;
	ret = h->revoked ? -ESHUTDOWN : 0;
	raw_spin_unlock_irqrestore(&h->lock, flags);

	if (!ret)
		ret = current_work() == &h->work ? invoke(h, &v) : -EACCES;
	if (!ret && h->pause == HANDOFF_BEFORE_PUBLISH)
		ret = pause_worker(h);
drop:
	raw_spin_lock_irqsave(&h->lock, flags);
	h->stats.sleeps += !!v.delay_ms;
	h->stats.delay_ms = v.delay_ms;
	h->stats.worker_error = ret;
	if (!ret && !h->revoked) {
		h->stats.value = v.sample;
		h->stats.published++;
	} else {
		h->stats.suppressed++;
	}
	h->captured = 0;
	h->stats.dropped++;
	raw_spin_unlock_irqrestore(&h->lock, flags);
	complete(&h->done);
}

static irqreturn_t primary(int irq, void *data)
{
	struct handoff *h = data;
	struct invocation v = { .channel = READ_ONCE(h->input) };
	int ret;

	if (irq != h->virq || !in_hardirq() || !irqs_disabled())
		ret = -EPROTO;
	else
		ret = invoke(h, &v);

	/* Only commit a successfully terminated capture. Never overwrite a slot. */
	raw_spin_lock(&h->lock);
	h->stats.hard++;
	h->stats.sleeps += !!v.delay_ms;
	if (!ret) {
		if (h->revoked) {
			ret = -ESHUTDOWN;
		} else if (h->claimed) {
			ret = -EBUSY;
		} else {
			h->captured = v.sample;
			h->claimed = true;
			if (schedule_work(&h->work)) {
				h->stats.queued++;
			} else {
				h->captured = 0;
				h->revoked = true;
				ret = -EIO;
			}
		}
	}
	h->status = ret;
	raw_spin_unlock(&h->lock);
	complete(&h->delivered);
	return IRQ_HANDLED;
}

static int acquired(struct irq_domain *domain, irq_hw_number_t number, void *data)
{
	struct handoff *h = data;

	h->stats.acquired++;
	return 0;
}

static void released(struct irq_domain *domain, irq_hw_number_t number, void *data)
{
	struct handoff *h = data;

	h->stats.released++;
}

static const struct irq_sim_ops ops = {
	.irq_sim_irq_requested = acquired,
	.irq_sim_irq_released = released,
};

struct handoff *handoff_bind(enum handoff_policy policy, enum handoff_pause pause)
{
	struct handoff *h;
	int ret;

	if (!in_task() || irqs_disabled() || in_atomic() || !bk_tcg_guest())
		return ERR_PTR(-EOPNOTSUPP);
	if ((unsigned int)policy > HANDOFF_BAD_WORK ||
	    (unsigned int)pause > HANDOFF_BEFORE_ADMISSION)
		return ERR_PTR(-EINVAL);
	h = kzalloc_obj(*h);
	if (!h)
		return ERR_PTR(-ENOMEM);
	h->policy = policy;
	h->pause = pause;
	raw_spin_lock_init(&h->lock);
	INIT_WORK(&h->work, consume);
	init_completion(&h->delivered);
	init_completion(&h->ready);
	init_completion(&h->resume);
	init_completion(&h->done);
	h->domain = irq_domain_create_sim_full(NULL, 1, &ops, h);
	if (IS_ERR(h->domain)) {
		ret = PTR_ERR(h->domain);
		goto drop;
	}
	h->virq = irq_create_mapping(h->domain, 0);
	if (!h->virq) {
		ret = -ENOSPC;
		goto domain;
	}
	ret = request_irq(h->virq, primary, IRQF_NO_THREAD, "blood-handoff", h);
	if (!ret)
		return h;
	irq_dispose_mapping(h->virq);
domain:
	irq_domain_remove_sim(h->domain);
drop:
	kfree(h);
	return ERR_PTR(ret);
}

static void fence_edge(struct irq_work *marker)
{
}

int handoff_fire(struct handoff *h, unsigned int sample)
{
	struct irq_work marker = IRQ_WORK_INIT_HARD(fence_edge);
	int ret;

	if (!h->virq)
		return -ENODEV;
	if (sample > HO_MAX)
		return -ERANGE;
	reinit_completion(&h->delivered);
	WRITE_ONCE(h->input, sample);
	/* irq_sim uses local hard irq_work. Fence even an undelivered edge. */
	migrate_disable();
	ret = irq_set_irqchip_state(h->virq, IRQCHIP_STATE_PENDING, true);
	if (!ret) {
		if (wait_for_completion_timeout(&h->delivered, 2 * HZ)) {
			ret = h->status;
		} else {
			irq_work_queue(&marker);
			irq_work_sync(&marker);
			ret = -ETIMEDOUT;
		}
	}
	migrate_enable();
	return ret;
}

int handoff_wait(struct handoff *h, bool paused)
{
	struct completion *point = paused ? &h->ready : &h->done;

	return wait_for_completion_timeout(point, 2 * HZ) ? 0 : -ETIMEDOUT;
}

void handoff_revoke(struct handoff *h)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&h->lock, flags);
	h->revoked = true;
	raw_spin_unlock_irqrestore(&h->lock, flags);
}

void handoff_resume(struct handoff *h)
{
	complete_all(&h->resume);
}

int handoff_unbind(struct handoff *h)
{
	if (h->virq) {
		handoff_revoke(h);
		disable_irq_nosync(h->virq);
		synchronize_irq(h->virq);
		handoff_resume(h);
		flush_work(&h->work);
		free_irq(h->virq, h);
		irq_dispose_mapping(h->virq);
		irq_domain_remove_sim(h->domain);
		h->virq = 0;
		h->domain = NULL;
	}
	return h->stats.worker_error;
}

void handoff_destroy(struct handoff *h)
{
	handoff_unbind(h);
	kfree(h);
}

void handoff_stats(struct handoff *h, struct handoff_stats *out)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&h->lock, flags);
	*out = h->stats;
	out->pending = h->captured;
	raw_spin_unlock_irqrestore(&h->lock, flags);
}
