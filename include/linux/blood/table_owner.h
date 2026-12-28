/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_TABLE_OWNER_H
#define _LINUX_BLOOD_TABLE_OWNER_H

#include <linux/blood/abi.h>

#define BK_TABLE_ID	0xb3
#define BK_TABLE_ROLE	51

enum bk_table_format { BK_TABLE_S1 = 1, BK_TABLE_S2 };
enum bk_table_mode { BK_TABLE_PLAN = 1, BK_TABLE_CREATE };
enum bk_table_op {
	BK_TABLE_CONFIG = 0xf0, BK_TABLE_OPEN, BK_TABLE_READ, BK_TABLE_DROP,
};
enum bk_table_property {
	BK_TABLE_STAGE = 1, BK_TABLE_INPUT, BK_TABLE_OUTPUT, BK_TABLE_SIZES,
};

/* Counts only. No native configuration, identifier or device escapes. */
struct bk_table_stats {
	unsigned int configured, devices, attempts, acquired, reads;
	unsigned int callbacks, freed, released;
};

struct bk_table_owner;
typedef int (*bk_table_runner)(struct bk_table_owner *, u8, u8, u8, s32 *);
int bk_table_dispatch(struct bk_table_owner *o, const struct bk_call *c,
		      const struct bk_request *r);
int bk_table_run(bk_table_runner run, enum bk_table_format grant,
		 enum bk_table_mode mode, struct bk_table_stats *stats, s32 *out);

/* Only a trusted binding chooses the format grant and evaluation mode. */
#define BK_DEFINE_TABLE_OWNER(name, policy, grant)				\
	BK_DEFINE_RUNNER(name##_steps, policy, bk_table_dispatch, struct bk_table_owner) \
	static int name(enum bk_table_mode mode, struct bk_table_stats *s, s32 *out) \
	{									\
		return bk_table_run(name##_steps, grant, mode, s, out);		\
	}
#endif
