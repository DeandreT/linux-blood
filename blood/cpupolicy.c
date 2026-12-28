// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/cpupolicy.h>
#include <linux/blood/tcg_guest.h>

/* Bounds in kHz. Normalize to actual entries before using sorted searches. */
static int refresh(struct bk_cp_owner *o, struct bk_cp_state *s, u32 lo, u32 hi)
{
	struct cpufreq_policy *p = &o->policy;
	struct cpufreq_policy_data data = {
		.cpuinfo = p->cpuinfo, .freq_table = p->freq_table,
		.min = lo, .max = hi,
	};
	int first, last, ret;

	if (!lo || lo > hi || lo > data.cpuinfo.max_freq || hi < data.cpuinfo.min_freq)
		return -ERANGE;
	ret = cpufreq_generic_frequency_table_verify(&data);
	if (ret)
		return ret;
	/* The verifier can relax a gap downwards. Never widen the grant. */
	if (data.min < lo || data.max > hi)
		return -ERANGE;
	first = cpufreq_frequency_table_target(p, data.min, data.min, data.max,
					       CPUFREQ_RELATION_L);
	last = cpufreq_frequency_table_target(p, data.max, data.min, data.max,
					      CPUFREQ_RELATION_H);
	if (!cpufreq_is_in_limits(p, data.min, data.max, first) ||
	    !cpufreq_is_in_limits(p, data.min, data.max, last) || first > last)
		return -ERANGE;
	s->low = o->table[first].frequency;
	s->high = o->table[last].frequency;
	s->khz = clamp(s->khz, s->low, s->high);
	return s->khz;
}

static void publish(struct bk_cp_owner *o, const struct bk_cp_state *s)
{
	o->state = *s;
	o->policy.min = s->low;
	o->policy.max = s->high;
	o->policy.cur = s->khz;
	o->policy.suspended = s->asleep;
}

/* Fresh zeroed storage only. Build in place; publish only after full validation. */
int bk_cp_init(struct bk_cp_owner *o, const void *key, const u32 *khz,
	       unsigned int n, bool fast)
{
	struct bk_cp_state s = {};
	struct cpufreq_policy *p;
	unsigned int i, valid = 0;
	u32 low = 0, high = 0;
	int ret;

	if (!bk_tcg_guest())
		return -EPERM;
	if (!o || !key || !khz || !n || n > BK_CP_SLOTS)
		return -EINVAL;
	if (o->epoch)
		return -EALREADY;
	p = &o->policy;
	for (i = 0; i < n; i++) {
		u32 f = khz[i];

		if (f != CPUFREQ_ENTRY_INVALID) {
			if (!f || f > 4095000 || f <= high)
				return -EINVAL;
			if (!valid)
				low = f;
			valid++;
			high = f;
		}
		o->table[i].frequency = f;
	}
	if (!valid)
		return -EINVAL;
	o->table[n].frequency = CPUFREQ_TABLE_END;
	p->freq_table = o->table;
	p->freq_table_sorted = CPUFREQ_TABLE_SORTED_ASCENDING;
	p->cpuinfo.min_freq = low;
	p->cpuinfo.max_freq = high;
	if (cpufreq_table_count_valid_entries(p) != valid)
		return -EINVAL;
	ret = refresh(o, &s, low, high);
	if (ret < 0)
		return ret;
	s.khz = 0;
	publish(o, &s);
	atomic_set(&o->busy, 0);
	o->count = n;
	o->fast_capable = fast;
	o->key = key;
	o->epoch = 1;
	o->live = true;
	return 0;
}

static int acquire(struct bk_cp_owner *o, const void *key)
{
	if (!o || !key)
		return -EINVAL;
	if (atomic_cmpxchg_acquire(&o->busy, 0, 1))
		return -EBUSY;
	if (!o->live || o->key != key) {
		int ret = o->live ? -EACCES : -ENODEV;

		atomic_set_release(&o->busy, 0);
		return ret;
	}
	return 0;
}

int bk_cp_close(struct bk_cp_owner *o, const void *key)
{
	int ret = acquire(o, key);

	if (ret)
		return ret;
	o->live = false;
	o->key = NULL;
	o->policy.freq_table = NULL;
	publish(o, &(struct bk_cp_state){});
	atomic_set_release(&o->busy, 0);
	return 0;
}

int bk_cp_begin(struct bk_cp_call *ctx, struct bk_cp_owner *o, const void *key,
		u64 epoch, u8 channel, unsigned int rights, bool fast)
{
	int ret = acquire(o, key);

	if (ret)
		return ret;
	if (epoch != o->epoch)
		ret = -ESTALE;
	else if (epoch == U64_MAX)
		ret = -EOVERFLOW;
	else if (rights & ~BK_CP_ALL)
		ret = -EINVAL;
	else if (fast && !o->fast_capable)
		ret = -EOPNOTSUPP;
	else if (fast && (!irqs_disabled() || rights != BK_CP_RIGHT(BK_CP_FAST)))
		ret = -EACCES;
	if (ret) {
		atomic_set_release(&o->busy, 0);
		return ret;
	}
	*ctx = (struct bk_cp_call){
		.owner = o, .staged = o->state, .rights = rights, .fast = fast,
		.expected = { .entry = BK_CP_SCOPE, .bus = BK_CP_SCOPE, .channel = channel },
	};
	return 0;
}

void bk_cp_end(struct bk_cp_call *ctx, bool commit)
{
	struct bk_cp_owner *o = ctx->owner;

	if (commit) {
		publish(o, &ctx->staged);
		o->epoch++;
	}
	ctx->owner = NULL;
	atomic_set_release(&o->busy, 0);
}

static int transition(struct bk_cp_call *ctx, u8 op, u32 arg)
{
	struct bk_cp_owner *o = ctx->owner;
	struct bk_cp_state *s = &ctx->staged;
	int idx;

	if (op == BK_CP_ON || op == BK_CP_OFF) {
		if (arg > 1)
			return -ERANGE;
		if (s->asleep)
			return -EBUSY;
		if (!!(s->members & BIT(arg)) == (op == BK_CP_ON))
			return -EALREADY;
		s->members ^= BIT(arg);
		s->khz = s->members ? (s->khz ?: s->low) : 0;
		return s->members;
	}
	if (!s->members)
		return -ENODEV;
	if (op == BK_CP_WAKE) {
		if (!s->asleep)
			return -EINVAL;
		s->asleep = false;
		s->khz = s->restore;
		s->restore = 0;
		return s->khz;
	}
	if (s->asleep)
		return -EBUSY;
	switch (op) {
	case BK_CP_READ:
		return s->khz;
	case BK_CP_SLEEP:
		s->restore = s->khz;
		s->asleep = true;
		s->khz = s->low;
		return s->khz;
	case BK_CP_LIMITS:
		return refresh(o, s, (arg >> 12) * 1000, (arg & 4095) * 1000);
	case BK_CP_INDEX:
		if (arg >= o->count || o->table[arg].frequency == CPUFREQ_ENTRY_INVALID)
			return -ERANGE;
		idx = cpufreq_frequency_table_get_index(&o->policy, o->table[arg].frequency);
		break;
	case BK_CP_FAST:
	case BK_CP_TARGET:
		if (!arg || arg > 4095000)
			return -ERANGE;
		idx = cpufreq_frequency_table_target(&o->policy, arg, s->low, s->high,
						    CPUFREQ_RELATION_C);
		break;
	default:
		return -EPROTO;
	}
	if (idx < 0 || idx >= o->count || !cpufreq_is_in_limits(&o->policy, s->low, s->high, idx))
		return -ERANGE;
	s->khz = o->table[idx].frequency;
	return s->khz;
}

int bk_cp_dispatch(struct bk_cp_call *ctx, const struct bk_call *call,
		   const struct bk_request *req)
{
	struct bk_call *e = &ctx->expected;
	u8 op = req->op;
	int ret;

	if (!ctx->owner)
		return -ESTALE;
	if (call->entry != e->entry || call->bus != e->bus || call->channel != e->channel ||
	    call->pc != e->pc || call->saved != e->saved || call->reply != e->reply)
		return -EPROTO;
	if (op == BK_OP_FINISH)
		return e->pc && bk_match(req, op, 0, 0, (u32)e->reply) ? 0 : -EPROTO;
	if (op < BK_CP_ON || op > BK_CP_READ || req->arg > 0xffffff ||
	    !bk_match(req, op, BK_CP_ROLE, e->pc + 1, req->arg) ||
	    (req->arg && (op == BK_CP_SLEEP || op == BK_CP_WAKE || op == BK_CP_READ)))
		return -EPROTO;
	if (!(ctx->rights & BK_CP_RIGHT(op)) || ctx->fast != (op == BK_CP_FAST) ||
	    (ctx->fast && (e->pc || !irqs_disabled())))
		return -EACCES;
	ret = transition(ctx, op, req->arg);
	if (ret >= 0)
		bk_resume(e, req, ret);
	return ret;
}
