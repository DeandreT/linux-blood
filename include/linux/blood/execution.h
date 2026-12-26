/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_EXECUTION_H
#define _LINUX_BLOOD_EXECUTION_H

#include <linux/blood/abi.h>

#define BK_EXEC_ID	0x9f
#define BK_EXEC_ROLE	31

enum bk_exec_op {
	BK_CPU_HERE = 0xf0, BK_CPU_MEMBER, BK_CPU_REMOVE, BK_CPU_RESTORE,
	BK_CPU_RELAX, BK_CPU_COUNT, BK_CPU_TEST,
	BK_SELF_PID, BK_SELF_TGID, BK_SELF_PENDING, BK_SELF_RESCHED, BK_PEER_WAKE,
};

#define BK_EXEC_RIGHT(op) BIT((op) - BK_CPU_HERE)
#define BK_EXEC_CPU GENMASK(6, 0)
#define BK_EXEC_TASK GENMASK(11, 7)

enum bk_exec_fault {
	BK_EXEC_NORMAL, BK_EXEC_FAIL_MASK, BK_EXEC_FAIL_WORKER, BK_EXEC_FAIL_REFS,
	BK_EXEC_STOP_HELD,
};

/* Diagnostics contain no task, namespace or credential identifiers. */
struct bk_exec_stats {
	unsigned int retained, joined, masks, freed, refs, puts;
	unsigned int initial_count, relaxed, peer_runs;
	bool pinned, restored, same_group, rescheduled, queried, staged, held;
	bool peer_stopped_before_start;
};

/* Sleepable guest fixture only. All work, including failed work, joins inline. */
bool bk_exec_schedulable(void);
int bk_exec_run(u8 channel, u16 grants, enum bk_exec_fault fault,
		struct bk_exec_stats *stats, s32 *out);
int bk_exec_check(u16 grants, const struct bk_call *expected,
		  const struct bk_call *call, const struct bk_request *req);

#endif
