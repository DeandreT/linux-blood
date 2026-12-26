// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/dma.h>
#include <linux/blood/irq.h>
#include <linux/completion.h>
#include <linux/hardirq.h>
#include <linux/irq_sim.h>
#include <linux/irq_work.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/blood/tcg_guest.h>

struct bk_irq {
	struct mutex lock;
	struct irq_domain *domain;
	unsigned int virq;
	bool threaded, pending, hold;
	u8 channel;
	struct completion delivered, entered, proceed;
	atomic_t hard, wakes, threads, holds, error;
	unsigned int releases;
};

int bk_irq_dispatch(struct bk_irq_decision *d, const struct bk_call *call,
		    const struct bk_request *req)
{
	if (call->entry != BK_IRQ_ENTRY || call->bus != BK_IRQ_BUS ||
	    call->channel != d->channel || d->channel > 3 || call->saved)
		return -EPROTO;
	if (d->op) {
		u64 reply = (u64)d->op << 56 | (u64)BK_IRQ_ROLE << 48;

		return call->pc == 1 && call->reply == reply &&
			bk_match(req, BK_OP_FINISH, 0, 0, 0) ? 0 : -EPROTO;
	}
	if (call->pc || call->reply || !bk_match(req, req->op, BK_IRQ_ROLE, 1, req->arg))
		return -EPROTO;
	/* A DMA allocation carries a u16 size, but no IRQ channel grants it. */
	if (req->op == BK_DMA_ALLOC)
		return req->arg <= U16_MAX ? -EACCES : -EPROTO;
	if (req->arg)
		return -EPROTO;
	if (d->channel == 3) {
		if (req->op != BK_IRQ_DONE)
			return -EACCES;
	} else if (req->op != BK_IRQ_HANDLED && !(d->channel && req->op == BK_IRQ_WAKE)) {
		return -EACCES;
	}
	d->op = req->op;
	return 0;
}

u8 bk_irq_channel(struct bk_irq *line)
{
	return READ_ONCE(line->channel);
}

irqreturn_t bk_irq_primary_result(struct bk_irq *line, int status, u8 op)
{
	atomic_inc(&line->hard);
	if (!in_hardirq() || !irqs_disabled())
		status = -EPROTO;
	if (status)
		atomic_set(&line->error, status);
	complete(&line->delivered);
	if (!status && line->threaded && op == BK_IRQ_WAKE) {
		atomic_inc(&line->wakes);
		return IRQ_WAKE_THREAD;
	}
	/* Even an invalid decision consumes this private simulated edge. */
	return IRQ_HANDLED;
}

irqreturn_t bk_irq_thread_result(struct bk_irq *line, int status)
{
	if (!in_task() || irqs_disabled())
		status = -EPROTO;
	atomic_inc(&line->threads);
	if (!status && READ_ONCE(line->hold)) {
		atomic_inc(&line->holds);
		complete(&line->entered);
		if (!wait_for_completion_timeout(&line->proceed, 5 * HZ))
			status = -ETIMEDOUT;
	}
	if (status)
		atomic_set(&line->error, status);
	return IRQ_HANDLED;
}

static void bk_irq_released(struct irq_domain *domain, irq_hw_number_t hwirq, void *data)
{
	struct bk_irq *line = data;

	line->releases++;
}

static const struct irq_sim_ops bk_sim_ops = {
	.irq_sim_irq_released = bk_irq_released,
};

struct bk_irq *bk_irq_register(irq_handler_t primary, irq_handler_t thread)
{
	struct bk_irq *line;
	int ret;

	if (!bk_tcg_guest())
		return ERR_PTR(-EOPNOTSUPP);
	if (!primary)
		return ERR_PTR(-EINVAL);
	line = kzalloc_obj(*line);
	if (!line)
		return ERR_PTR(-ENOMEM);
	mutex_init(&line->lock);
	init_completion(&line->delivered);
	init_completion(&line->entered);
	init_completion(&line->proceed);
	line->threaded = !!thread;
	line->domain = irq_domain_create_sim_full(NULL, 1, &bk_sim_ops, line);
	if (IS_ERR(line->domain)) {
		ret = PTR_ERR(line->domain);
		goto free_line;
	}
	line->virq = irq_create_mapping(line->domain, 0);
	if (!line->virq) {
		ret = -ENOSPC;
		goto domain;
	}
	if (thread)
		ret = request_threaded_irq(line->virq, primary, thread, IRQF_ONESHOT,
					   "blood-sim", line);
	else
		ret = request_irq(line->virq, primary, IRQF_NO_THREAD, "blood-sim", line);
	if (!ret)
		return line;
	irq_dispose_mapping(line->virq);
domain:
	irq_domain_remove_sim(line->domain);
free_line:
	mutex_destroy(&line->lock);
	kfree(line);
	return ERR_PTR(ret);
}

static void bk_irq_marker(struct irq_work *work)
{
}

int bk_irq_fire(struct bk_irq *line, bool urgent)
{
	struct irq_work marker = IRQ_WORK_INIT_HARD(bk_irq_marker);
	int ret;

	guard(mutex)(&line->lock);
	if (!line->virq)
		return -ENODEV;
	if (line->pending)
		return -EBUSY;
	reinit_completion(&line->delivered);
	reinit_completion(&line->entered);
	atomic_set(&line->error, 0);
	WRITE_ONCE(line->channel, line->threaded ? (urgent ? 2 : 1) : 0);
	/*
	 * irq_sim queues local hard irq_work. A pinned task cannot resume
	 * midway through that CPU's hard work list, even if the marker is
	 * processed first in the same batch. Drain before disposing a mapping:
	 * synchronize_irq alone cannot see a yet-to-be-delivered simulator edge.
	 */
	migrate_disable();
	ret = irq_set_irqchip_state(line->virq, IRQCHIP_STATE_PENDING, true);
	if (!ret) {
		line->pending = true;
		if (!wait_for_completion_timeout(&line->delivered, 2 * HZ)) {
			/* Even a timed-out edge must leave the local queue. */
			irq_work_queue(&marker);
			irq_work_sync(&marker);
			ret = -ETIMEDOUT;
		}
	}
	migrate_enable();
	return ret;
}

int bk_irq_drain(struct bk_irq *line)
{
	guard(mutex)(&line->lock);
	if (!line->virq)
		return -ENODEV;
	if (!line->pending)
		return -ENOENT;
	complete_all(&line->proceed);
	synchronize_irq(line->virq);
	line->pending = false;
	line->hold = false;
	return atomic_read(&line->error);
}

void bk_irq_close(struct bk_irq *line)
{
	guard(mutex)(&line->lock);
	if (!line->virq)
		return;
	disable_irq_nosync(line->virq);
	complete_all(&line->proceed);
	synchronize_irq(line->virq);
	free_irq(line->virq, line);
	irq_dispose_mapping(line->virq);
	irq_domain_remove_sim(line->domain);
	line->virq = 0;
}

void bk_irq_destroy(struct bk_irq *line)
{
	bk_irq_close(line);
	mutex_destroy(&line->lock);
	kfree(line);
}

void bk_irq_hold_thread(struct bk_irq *line)
{
	guard(mutex)(&line->lock);
	if (!line->pending && line->virq && line->threaded) {
		reinit_completion(&line->proceed);
		line->hold = true;
	}
}

int bk_irq_wait_thread(struct bk_irq *line)
{
	return wait_for_completion_timeout(&line->entered, 2 * HZ) ? 0 : -ETIMEDOUT;
}

void bk_irq_stats(struct bk_irq *line, struct bk_irq_stats *stats)
{
	guard(mutex)(&line->lock);
	stats->hard = atomic_read(&line->hard);
	stats->wakes = atomic_read(&line->wakes);
	stats->threads = atomic_read(&line->threads);
	stats->holds = atomic_read(&line->holds);
	stats->error = atomic_read(&line->error);
	stats->releases = line->releases;
}
