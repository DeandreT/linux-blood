// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/execution.h>
#include <linux/blood/tcg_guest.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/cred.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/wait.h>

extern u64 bk_masks_v1(u64 event, u64 reply);
extern u64 bk_tasks_v1(u64 event, u64 reply);

struct execution {
	struct task_struct *worker, *peer;
	struct completion done, peer_done, holding;
	wait_queue_head_t stop_wait;
	struct bk_call expected;
	struct bk_exec_stats stats;
	enum bk_exec_fault fault;
	u16 grants;
	u16 required;
	u16 seen;
	cpumask_var_t copy;
	unsigned int cpu;
	struct pid_namespace *ns;
	pid_t self_pid;
	s32 result;
};

bool bk_exec_schedulable(void)
{
	/* PREEMPT_COUNT is required. Callers must also hold no nonsleepable locks. */
	return in_task() && preemptible();
}

/* Check the complete wire shape before constructing a rights bit or indexing. */
int bk_exec_check(u16 grants, const struct bk_call *expected,
		  const struct bk_call *call, const struct bk_request *req)
{
	if (call->entry != BK_EXEC_ID || call->bus != BK_EXEC_ID ||
	    call->channel != expected->channel || call->pc != expected->pc ||
	    call->reply != expected->reply || call->saved)
		return -EPROTO;
	if (req->op == BK_OP_FINISH)
		return call->pc && bk_match(req, BK_OP_FINISH, 0, 0, (u32)call->reply) ?
			0 : -EPROTO;
	if (req->op < BK_CPU_HERE || req->op > BK_PEER_WAKE ||
	    call->pc >= BK_MAX_STEPS - 1 ||
	    !bk_match(req, req->op, BK_EXEC_ROLE, call->pc + 1, req->arg))
		return -EPROTO;
	if (!(grants & BK_EXEC_RIGHT(req->op)))
		return -EACCES;
	switch (req->op) {
	case BK_CPU_RELAX:
		return req->arg && req->arg <= 64 ? 0 : -ERANGE;
	case BK_CPU_TEST:
		return req->arg < nr_cpu_ids && req->arg <= U16_MAX ? 0 : -ERANGE;
	default:
		return req->arg ? -EPROTO : 0;
	}
}

/* Only nonblocking operations are reachable between get_cpu and put_cpu. */
static int mask_step(struct execution *x, u8 op, u32 arg)
{
	unsigned int i;

	if (smp_processor_id() != x->cpu)
		return -EXDEV;
	switch (op) {
	case BK_CPU_HERE:
		return x->cpu;
	case BK_CPU_MEMBER:
		return cpumask_test_cpu(x->cpu, x->copy);
	case BK_CPU_REMOVE:
		cpumask_clear_cpu(x->cpu, x->copy);
		return 0;
	case BK_CPU_RESTORE:
		if (!(x->seen & BK_EXEC_RIGHT(BK_CPU_REMOVE)))
			return -EPROTO;
		cpumask_set_cpu(x->cpu, x->copy);
		return 0;
	case BK_CPU_RELAX:
		for (i = 0; i < arg; i++)
			cpu_relax();
		x->stats.relaxed = arg;
		return 0;
	case BK_CPU_COUNT:
		return cpumask_weight(x->copy);
	case BK_CPU_TEST:
		if (!cpu_possible(arg))
			return -ENODEV;
		return cpumask_test_cpu(arg, x->copy);
	default:
		return -EACCES;
	}
}

static int task_step(struct execution *x, u8 op)
{
	pid_t id;

	if (!bk_exec_schedulable())
		return -EWOULDBLOCK;
	switch (op) {
	case BK_SELF_PID:
		id = task_pid_nr_ns(current, x->ns);
		x->self_pid = id;
		break;
	case BK_SELF_TGID:
		id = task_tgid_nr_ns(current, x->ns);
		x->stats.same_group = id > 0 && id == x->self_pid;
		break;
	case BK_SELF_PENDING:
		x->stats.queried = true;
		return !!signal_pending(current);
	case BK_SELF_RESCHED:
		might_sleep();
		cond_resched();
		x->stats.rescheduled = true;
		return 0;
	case BK_PEER_WAKE:
		if (!x->peer || !x->stats.same_group || !x->stats.queried ||
		    !x->stats.rescheduled || signal_pending(current))
			return -EACCES;
		x->stats.staged = true;
		return 0;
	default:
		return -EACCES;
	}
	if (id <= 0 || id > 0x7fffff)
		return -ERANGE;
	return id;
}

static int dispatch(struct execution *x, const struct bk_call *call,
		    const struct bk_request *req)
{
	int ret;

	if (current != x->worker)
		return -EACCES;
	ret = bk_exec_check(x->grants, &x->expected, call, req);
	if (ret)
		return ret;
	if (req->op == BK_OP_FINISH)
		return x->seen == x->required ? 0 : -EPROTO;
	if (x->stats.staged || (x->seen & BK_EXEC_RIGHT(req->op)))
		return -EPROTO;
	if (x->expected.channel <= 2)
		ret = mask_step(x, req->op, req->arg);
	else
		ret = task_step(x, req->op);
	if (ret >= 0) {
		x->seen |= BK_EXEC_RIGHT(req->op);
		bk_resume(&x->expected, req, ret);
	}
	return ret;
}

BK_DEFINE_RUNNER(run_masks, bk_masks_v1, dispatch, struct execution)
BK_DEFINE_RUNNER(run_tasks, bk_tasks_v1, dispatch, struct execution)

static int run_pinned(struct execution *x)
{
	int ret;

	if (x->fault == BK_EXEC_FAIL_MASK || !alloc_cpumask_var(&x->copy, GFP_KERNEL))
		return -ENOMEM;
	x->stats.masks++;
	cpus_read_lock();
	cpumask_copy(x->copy, cpu_online_mask);
	x->stats.initial_count = cpumask_weight(x->copy);
	x->cpu = get_cpu();
	if (x->cpu >= nr_cpu_ids || !cpu_possible(x->cpu) || !cpu_online(x->cpu)) {
		ret = -ENODEV;
	} else {
		x->stats.pinned = true;
		ret = run_masks(x, BK_EXEC_ID, BK_EXEC_ID, x->expected.channel, &x->result);
		x->stats.restored = cpumask_equal(x->copy, cpu_online_mask);
		if (!ret && !x->stats.restored)
			ret = -EPROTO;
	}
	put_cpu();
	cpus_read_unlock();
	free_cpumask_var(x->copy);
	x->stats.freed++;
	return ret;
}

static int run_self(struct execution *x)
{
	const struct cred *snapshot;
	int ret;

	/* Borrow only this worker's active namespace, then hold it across scheduling. */
	x->ns = get_pid_ns(task_active_pid_ns(current));
	snapshot = get_current_cred();
	x->stats.refs += 2;
	if (x->fault == BK_EXEC_FAIL_REFS) {
		ret = -ENOMEM;
	} else if (x->fault == BK_EXEC_STOP_HELD) {
		x->stats.held = true;
		complete(&x->holding);
		wait_event(x->stop_wait, kthread_should_stop());
		ret = -ECANCELED;
	} else {
		ret = run_tasks(x, BK_EXEC_ID, BK_EXEC_ID, x->expected.channel, &x->result);
	}
	/* Only reference lifetime is in scope. No fields are read or changed. */
	put_cred(snapshot);
	put_pid_ns(x->ns);
	x->ns = NULL;
	x->stats.puts += 2;
	return ret;
}

static int worker_main(void *data)
{
	struct execution *x = data;
	int ret;

	if (current != x->worker || !(current->flags & PF_KTHREAD) || current->mm)
		ret = -EACCES;
	else if (!bk_exec_schedulable())
		ret = -EWOULDBLOCK;
	else if (x->expected.channel <= 2)
		ret = run_pinned(x);
	else
		ret = run_self(x);
	complete(&x->done);
	return ret;
}

static int peer_main(void *data)
{
	struct execution *x = data;

	if (current != x->peer || !(current->flags & PF_KTHREAD) || current->mm)
		return -EACCES;
	x->stats.peer_runs++;
	complete(&x->peer_done);
	return 0;
}

/* Wake only a just-created retained task. Even a timeout requires a real join. */
static int wake_join(struct execution *x, struct task_struct **slot, struct completion *event)
{
	unsigned long observed;
	int ret;

	wake_up_process(*slot);
	observed = wait_for_completion_timeout(event, msecs_to_jiffies(5000));
	ret = kthread_stop_put(*slot);
	*slot = NULL;
	x->stats.joined++;
	return observed ? ret : -ETIMEDOUT;
}

static int launch(struct execution *x)
{
	struct task_struct *task;
	int ret;

	if (x->grants & BK_EXEC_RIGHT(BK_PEER_WAKE)) {
		task = kthread_create(peer_main, x, "bk-exec-peer");
		if (IS_ERR(task))
			return PTR_ERR(task);
		x->peer = get_task_struct(task);
		x->stats.retained++;
	}
	if (x->fault == BK_EXEC_FAIL_WORKER) {
		ret = -ENOMEM;
		goto out;
	}
	task = kthread_create(worker_main, x, "bk-exec-work");
	if (IS_ERR(task)) {
		ret = PTR_ERR(task);
		goto out;
	}
	x->worker = get_task_struct(task);
	x->stats.retained++;
	ret = wake_join(x, &x->worker, x->fault == BK_EXEC_STOP_HELD ?
			&x->holding : &x->done);
	if (!ret && x->stats.staged)
		ret = wake_join(x, &x->peer, &x->peer_done);
out:
	if (x->peer) {
		/* Stop before first wake: the kernel skips peer_main entirely. */
		x->stats.peer_stopped_before_start = kthread_stop_put(x->peer) == -EINTR;
		x->peer = NULL;
		x->stats.joined++;
	}
	return ret;
}

int bk_exec_run(u8 channel, u16 grants, enum bk_exec_fault fault,
		struct bk_exec_stats *stats, s32 *out)
{
	static const u16 allowed[] = {
		0, BK_EXEC_CPU, BK_EXEC_RIGHT(BK_CPU_TEST), BK_EXEC_TASK,
		BK_EXEC_TASK, BK_EXEC_RIGHT(BK_SELF_PENDING),
	};
	struct execution *x;
	int ret;

	if (!stats || !out || !channel || channel >= ARRAY_SIZE(allowed) ||
	    (unsigned int)fault > BK_EXEC_STOP_HELD)
		return -EINVAL;
	if (!bk_exec_schedulable())
		return -EWOULDBLOCK;
	if (!bk_tcg_guest())
		return -EOPNOTSUPP;
	if (!(current->flags & PF_KTHREAD) || current->mm)
		return -EACCES;
	if (grants & ~allowed[channel])
		return -EACCES;
	if ((fault == BK_EXEC_STOP_HELD || fault == BK_EXEC_FAIL_REFS) && channel <= 2)
		return -EINVAL;
	might_sleep();
	x = kzalloc(sizeof(*x), GFP_KERNEL);
	if (!x)
		return -ENOMEM;
	init_completion(&x->done);
	init_completion(&x->peer_done);
	init_completion(&x->holding);
	init_waitqueue_head(&x->stop_wait);
	x->expected = (struct bk_call){ .entry = BK_EXEC_ID, .bus = BK_EXEC_ID,
					.channel = channel };
	x->grants = grants;
	x->required = allowed[channel];
	x->fault = fault;
	ret = launch(x);
	*stats = x->stats;
	if (!ret)
		*out = x->result;
	kfree(x);
	return ret;
}
