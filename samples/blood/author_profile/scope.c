// SPDX-License-Identifier: GPL-2.0-only
/* Two typed consumers of one synchronous, device-owned value service. */
#include <linux/build_bug.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/preempt.h>
#include <linux/property.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "fixture.h"

static_assert(sizeof(u64) == 8 && sizeof(s64) == 8 && sizeof(u32) == 4);
static_assert(__same_type(&bk_alarm_invoke_v3, int (*)(struct bk_alarm_cell *, u32 *)));
static_assert(__same_type(&bk_budget_invoke_v3, int (*)(struct bk_budget_cell *, u32 *)));
static_assert(__same_type(&bk_alarm_policy_v3, s64 (*)(u64)));
static_assert(__same_type(&bk_budget_policy_v3, s64 (*)(u64)));
static_assert(__same_type(&bk_value_snapshot_v3, s64 (*)(u64)));
static_assert(__same_type(&bk_value_propose_v3, s64 (*)(u64, u32)));

enum bk_phase {
	BK_SNAPSHOT,
	BK_PROPOSAL,
	BK_PENDING,
	BK_FAILED,
};

struct bk_session {
	struct task_struct *owner;
	struct bk_cell *cell;
	enum bk_domain domain;
	u64 token;
	enum bk_phase phase;
	u32 pending;
	int first;
};

struct bk_registry {
	struct bk_session *active[BK_DOMAINS];
	u64 generation;
};

/*
 * A cell guard pins one transaction through the final commit. The registry
 * mutex protects both slots, their phases and admission to closing cells.
 * A slot pointer never escapes a locked lookup. No reader needs to take
 * the cell guard: the synchronous caller already holds it.
 */
static DEFINE_MUTEX(registry_lock);
static struct bk_registry sessions;

static u32 domain_limit(enum bk_domain domain)
{
	return domain == BK_ALARM ? 1 : 100;
}

static int admission(struct bk_registry *reg, struct bk_cell *cell, enum bk_domain domain)
{
	int i;

	lockdep_assert_held(&registry_lock);
	if (cell->closing)
		return -ENODEV;
	if (domain >= BK_DOMAINS || cell->domain != domain)
		return -EPROTO;
	for (i = 0; i < BK_DOMAINS; i++)
		if (reg->active[i] && (i == domain || reg->active[i]->owner == current))
			return -EBUSY;
	if (reg->generation == U64_MAX)
		return -EOVERFLOW;
	return 0;
}

static int begin(struct bk_registry *reg, struct bk_session *s, struct bk_cell *cell,
		 enum bk_domain domain)
{
	int ret;

	if (!in_task())
		return -EINVAL;
	/* Reject recursive callers before attempting another lifetime guard. */
	scoped_guard(mutex, &registry_lock) {
		ret = admission(reg, cell, domain);
		if (ret)
			return ret;
	}
	if (!mutex_trylock(&cell->guard))
		return -EBUSY;
	scoped_guard(mutex, &registry_lock) {
		ret = admission(reg, cell, domain);
		if (ret)
			goto unlock_cell;
		*s = (struct bk_session) {
			.owner = current,
			.cell = cell,
			.domain = domain,
			.token = ++reg->generation,
			.phase = BK_SNAPSHOT,
		};
		reg->active[domain] = s;
		cell->counts.starts++;
	}
	return 0;

unlock_cell:
	mutex_unlock(&cell->guard);
	return ret;
}

static struct bk_session *lookup(struct bk_registry *reg, u64 token)
{
	int i;

	lockdep_assert_held(&registry_lock);
	for (i = 0; i < BK_DOMAINS; i++) {
		struct bk_session *s = reg->active[i];

		if (s && token && s->token == token && s->owner == current &&
		    s->domain == i && s->cell->domain == i)
			return s;
	}
	return NULL;
}

static int refuse(struct bk_session *s, int error)
{
	if (!s->first)
		s->first = error;
	s->phase = BK_FAILED;
	return s->first;
}

static int validate(struct bk_session *s, enum bk_phase phase)
{
	if (!s)
		return -ESTALE;
	if (s->first)
		return s->first;
	if (s->cell->closing)
		return refuse(s, -ENODEV);
	if (s->phase != phase)
		return refuse(s, -EPROTO);
	return 0;
}

static s64 snapshot(struct bk_registry *reg, u64 token)
{
	struct bk_session *s;
	struct bk_cell *cell;
	int ret;

	if (!in_task())
		return -ESTALE;
	guard(mutex)(&registry_lock);
	s = lookup(reg, token);
	ret = validate(s, BK_SNAPSHOT);
	if (ret)
		return ret;
	cell = s->cell;
	cell->counts.snapshots++;
	if (!cell->may_read)
		return refuse(s, -EACCES);
	if (cell->sample > 4095)
		return refuse(s, -ERANGE);
	s->phase = BK_PROPOSAL;
	return cell->sample;
}

static s64 propose_locked(struct bk_registry *reg, u64 token, u32 candidate)
{
	struct bk_session *s = lookup(reg, token);
	struct bk_cell *cell;
	int ret;

	ret = validate(s, BK_PROPOSAL);
	if (ret)
		return ret;
	cell = s->cell;
	cell->counts.proposals++;
	if (!cell->may_update)
		return refuse(s, -EACCES);
	if (candidate > domain_limit(s->domain))
		return refuse(s, -ERANGE);
	if (cell->proposal_error > 0 || cell->proposal_error < -MAX_ERRNO)
		return refuse(s, -EPROTO);
	if (cell->proposal_error)
		return refuse(s, cell->proposal_error);
	s->pending = candidate;
	s->phase = BK_PENDING;
	return 0;
}

noinline s64 bk_value_snapshot_v3(u64 token)
{
	return snapshot(&sessions, token);
}

noinline s64 bk_value_propose_v3(u64 token, u32 candidate)
{
	if (!in_task())
		return -ESTALE;
	guard(mutex)(&registry_lock);
	return propose_locked(&sessions, token, candidate);
}

static int finish(struct bk_registry *reg, struct bk_session *s, s64 status, u32 *out)
{
	struct bk_cell *cell = s->cell;
	int ret;

	lockdep_assert_held(&cell->guard);
	/* The fixture can hold the caller after policy return, before commit. */
	cell->timed_out = false;
	if (cell->pause) {
		complete(&cell->proposed);
		if (!wait_for_completion_timeout(&cell->resume, msecs_to_jiffies(15000)))
			cell->timed_out = true;
	}
	scoped_guard(mutex, &registry_lock) {
		/* Taking the lookup mutex drains every previously admitted shim. */
		reg->active[s->domain] = NULL;
		cell->counts.revokes++;
		cell->policy_status = status;
		ret = s->first;
		if (!ret && (status || s->phase != BK_PENDING || cell->domain != s->domain))
			ret = -EPROTO;
		if (!ret && cell->timed_out)
			ret = -ETIMEDOUT;
		if (!ret && cell->closing)
			ret = -ENODEV;
		if (!ret && (!cell->may_read || !cell->may_update))
			ret = -EACCES;
		if (!ret && s->pending > domain_limit(s->domain))
			ret = -ERANGE;
		if (!ret) {
			cell->output = s->pending;
			cell->counts.commits++;
			*out = s->pending;
		}
	}
	mutex_unlock(&cell->guard);
	return ret;
}

noinline int bk_alarm_invoke_v3(struct bk_alarm_cell *cell, u32 *out)
{
	struct bk_session s;
	int ret;

	if (!cell || !out)
		return -EINVAL;
	ret = begin(&sessions, &s, &cell->state, BK_ALARM);
	if (ret)
		return ret;
	return finish(&sessions, &s, bk_alarm_policy_v3(s.token), out);
}

noinline int bk_budget_invoke_v3(struct bk_budget_cell *cell, u32 *out)
{
	struct bk_session s;
	int ret;

	if (!cell || !out)
		return -EINVAL;
	ret = begin(&sessions, &s, &cell->state, BK_BUDGET);
	if (ret)
		return ret;
	return finish(&sessions, &s, bk_budget_policy_v3(s.token), out);
}

/* A foreign task tries the exact live selector, without exposing it. */
int bk_test_foreign(struct bk_alarm_cell *alarm)
{
	struct bk_session *s;

	guard(mutex)(&registry_lock);
	s = sessions.active[BK_ALARM];
	if (!s || s->cell != &alarm->state || s->owner == current)
		return -ENOENT;
	return propose_locked(&sessions, s->token, 0);
}

/* Private malformed sequences use the same helpers and an isolated counter. */
static int test_propose(struct bk_registry *reg, u64 token, u32 value)
{
	guard(mutex)(&registry_lock);
	return propose_locked(reg, token, value);
}

int bk_test_denials(struct bk_pair *pair, struct bk_denials *errors, u32 *result)
{
	struct bk_registry local = { .generation = U64_MAX - 6 };
	struct bk_cell *a = &pair->alarm.state;
	struct bk_cell *b = &pair->budget.state;
	struct bk_session s, nested;
	u64 stale;
	int ret;

	errors->wrong_domain = begin(&local, &s, a, BK_BUDGET);
	if (!errors->wrong_domain)
		goto unexpected;
	ret = begin(&local, &s, a, BK_ALARM);
	if (ret)
		return ret;
	errors->recursive = begin(&local, &nested, a, BK_ALARM);
	if (!errors->recursive) {
		finish(&local, &nested, 0, result);
		goto unexpected;
	}
	errors->nested = begin(&local, &nested, b, BK_BUDGET);
	if (!errors->nested) {
		finish(&local, &nested, 0, result);
		goto unexpected;
	}
	stale = s.token;
	errors->reordered = test_propose(&local, s.token, 1);
	if (finish(&local, &s, 0, result) != -EPROTO)
		return -EPROTO;

	ret = begin(&local, &s, b, BK_BUDGET);
	if (ret)
		return ret;
	errors->advanced = s.token > stale;
	errors->stale = snapshot(&local, stale);
	if (snapshot(&local, s.token) < 0)
		goto unexpected;
	errors->duplicate_snapshot = snapshot(&local, s.token);
	if (finish(&local, &s, 0, result) != -EPROTO)
		return -EPROTO;

	ret = begin(&local, &s, a, BK_ALARM);
	if (ret)
		return ret;
	if (snapshot(&local, s.token) < 0)
		goto unexpected;
	errors->alarm_range = test_propose(&local, s.token, 2);
	if (finish(&local, &s, 0, result) != -ERANGE)
		return -EPROTO;
	ret = begin(&local, &s, b, BK_BUDGET);
	if (ret)
		return ret;
	if (snapshot(&local, s.token) < 0)
		goto unexpected;
	errors->budget_range = test_propose(&local, s.token, 101);
	if (finish(&local, &s, 0, result) != -ERANGE)
		return -EPROTO;

	ret = begin(&local, &s, a, BK_ALARM);
	if (ret)
		return ret;
	if (snapshot(&local, s.token) < 0 || test_propose(&local, s.token, 1))
		goto unexpected;
	errors->duplicate_proposal = test_propose(&local, s.token, 0);
	if (finish(&local, &s, 0, result) != -EPROTO)
		return -EPROTO;
	ret = begin(&local, &s, b, BK_BUDGET);
	if (ret)
		return ret;
	if (snapshot(&local, s.token) < 0 || test_propose(&local, s.token, 100))
		goto unexpected;
	errors->bad_return = finish(&local, &s, -EIO, result);
	errors->exhausted = begin(&local, &s, a, BK_ALARM);
	if (!errors->exhausted)
		goto unexpected;
	return 0;

unexpected:
	finish(&local, &s, -EPROTO, result);
	return -EPROTO;
}

#define BK_PAIR_NAME "bk-scoped-value"

static const struct device_type pair_type = {
	.name = BK_PAIR_NAME,
};

struct bk_fixture_data {
	bool fail_probe;
	unsigned int releases;
};

static void free_pair(struct kref *ref)
{
	kfree(container_of(ref, struct bk_pair, refs));
}

void bk_pair_put(struct bk_pair *pair)
{
	kref_put(&pair->refs, free_pair);
}

static void close_pair(struct bk_pair *pair)
{
	struct bk_cell *a = &pair->alarm.state;
	struct bk_cell *b = &pair->budget.state;

	scoped_guard(mutex, &registry_lock) {
		a->closing = true;
		b->closing = true;
		complete_all(&pair->closing);
	}
	/* Close both admissions first. Never hold two cell guards together. */
	mutex_lock(&a->guard);
	mutex_unlock(&a->guard);
	mutex_lock(&b->guard);
	mutex_unlock(&b->guard);
	complete_all(&pair->drained);
}

struct bk_managed_pair {
	struct bk_pair *pair;
	struct bk_fixture_data *fixture;
};

static void release_pair(void *data)
{
	struct bk_managed_pair *managed = data;

	close_pair(managed->pair);
	managed->fixture->releases++;
	bk_pair_put(managed->pair);
}

static void init_cell(struct bk_cell *cell, enum bk_domain domain)
{
	mutex_init(&cell->guard);
	cell->domain = domain;
	cell->may_read = true;
	cell->may_update = true;
	init_completion(&cell->proposed);
	init_completion(&cell->resume);
}

static int pair_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bk_fixture_data *fixture = dev_get_platdata(dev);
	struct bk_managed_pair *managed;
	struct bk_pair *pair;
	int ret;

	if (dev->type != &pair_type || strcmp(pdev->name, BK_PAIR_NAME) || !fixture ||
	    device_has_driver_override(dev) || dev_fwnode(dev) || pdev->num_resources)
		return -ENODEV;
	managed = devm_kzalloc(dev, sizeof(*managed), GFP_KERNEL);
	if (!managed)
		return -ENOMEM;
	pair = kzalloc(sizeof(*pair), GFP_KERNEL);
	if (!pair)
		return -ENOMEM;
	kref_init(&pair->refs);
	init_cell(&pair->alarm.state, BK_ALARM);
	init_cell(&pair->budget.state, BK_BUDGET);
	init_completion(&pair->closing);
	init_completion(&pair->drained);
	managed->pair = pair;
	managed->fixture = fixture;
	ret = devm_add_action_or_reset(dev, release_pair, managed);
	if (ret)
		return ret;
	if (fixture->fail_probe)
		return -EIO;
	platform_set_drvdata(pdev, pair);
	return 0;
}

static void pair_shutdown(struct platform_device *pdev)
{
	close_pair(platform_get_drvdata(pdev));
}

static struct platform_driver pair_driver = {
	.probe = pair_probe,
	.shutdown = pair_shutdown,
	.driver.name = BK_PAIR_NAME,
	.driver.probe_type = PROBE_FORCE_SYNCHRONOUS,
};
module_platform_driver(pair_driver);

struct platform_device *bk_pair_create(bool fail_probe)
{
	const struct bk_fixture_data fixture = { .fail_probe = fail_probe };
	struct platform_device *pdev;
	int ret;

	pdev = platform_device_alloc(BK_PAIR_NAME, PLATFORM_DEVID_NONE);
	if (!pdev)
		return ERR_PTR(-ENOMEM);
	pdev->dev.type = &pair_type;
	ret = platform_device_add_data(pdev, &fixture, sizeof(fixture));
	if (!ret)
		ret = platform_device_add(pdev);
	if (ret) {
		platform_device_put(pdev);
		return ERR_PTR(ret);
	}
	return pdev;
}

struct bk_pair *bk_pair_get(struct platform_device *pdev)
{
	struct bk_pair *pair = NULL;

	device_lock(&pdev->dev);
	if (pdev->dev.driver == &pair_driver.driver) {
		pair = platform_get_drvdata(pdev);
		if (pair)
			kref_get(&pair->refs);
	}
	device_unlock(&pdev->dev);
	return pair ?: ERR_PTR(-ENODEV);
}

unsigned int bk_pair_releases(struct platform_device *pdev)
{
	struct bk_fixture_data *fixture = dev_get_platdata(&pdev->dev);

	return fixture->releases;
}

MODULE_DESCRIPTION("Blood scoped alarm and budget consumers");
MODULE_LICENSE("GPL");
