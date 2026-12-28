/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BK_SCOPED_VALUE_FIXTURE_H
#define BK_SCOPED_VALUE_FIXTURE_H

#include <linux/completion.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include "scope.h"

struct platform_device;

enum bk_domain {
	BK_ALARM,
	BK_BUDGET,
	BK_DOMAINS,
};

struct bk_counts {
	u32 starts;
	u32 snapshots;
	u32 proposals;
	u32 commits;
	u32 revokes;
};

/* Test inputs are set only on an idle, exclusively owned synthetic cell. */
struct bk_cell {
	struct mutex guard;
	enum bk_domain domain;
	bool closing;
	bool may_read;
	bool may_update;
	u32 sample;
	u32 output;
	struct bk_counts counts;
	s64 policy_status;
	int proposal_error;
	bool pause;
	bool timed_out;
	struct completion proposed;
	struct completion resume;
};

struct bk_alarm_cell { struct bk_cell state; };
struct bk_budget_cell { struct bk_cell state; };

struct bk_pair {
	struct kref refs;
	struct bk_alarm_cell alarm;
	struct bk_budget_cell budget;
	struct completion closing;
	struct completion drained;
};

struct bk_denials {
	int recursive;
	int nested;
	bool advanced;
	int wrong_domain;
	int reordered;
	int stale;
	int duplicate_snapshot;
	int alarm_range;
	int budget_range;
	int duplicate_proposal;
	int bad_return;
	int exhausted;
};

struct platform_device *bk_pair_create(bool fail_probe);
struct bk_pair *bk_pair_get(struct platform_device *pdev);
void bk_pair_put(struct bk_pair *pair);
unsigned int bk_pair_releases(struct platform_device *pdev);
int bk_test_foreign(struct bk_alarm_cell *alarm);
int bk_test_denials(struct bk_pair *pair, struct bk_denials *errors, u32 *result);

#endif /* BK_SCOPED_VALUE_FIXTURE_H */
