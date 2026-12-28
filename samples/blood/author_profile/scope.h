/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BK_SCOPED_VALUE_H
#define BK_SCOPED_VALUE_H

#include <linux/types.h>

struct bk_alarm_cell;
struct bk_budget_cell;

/* Sleepable callers must retain the owning pair until the call returns. */
#define BK_HIDDEN __attribute__((visibility("hidden")))
int bk_alarm_invoke_v3(struct bk_alarm_cell *cell, u32 *result) BK_HIDDEN;
int bk_budget_invoke_v3(struct bk_budget_cell *cell, u32 *result) BK_HIDDEN;
extern s64 bk_alarm_policy_v3(u64 scope) BK_HIDDEN;
extern s64 bk_budget_policy_v3(u64 scope) BK_HIDDEN;
extern s64 bk_value_snapshot_v3(u64 scope) BK_HIDDEN;
extern s64 bk_value_propose_v3(u64 scope, u32 candidate) BK_HIDDEN;

#endif /* BK_SCOPED_VALUE_H */
