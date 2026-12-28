/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_REGMAP_TEST_H
#define _LINUX_BLOOD_REGMAP_TEST_H
#include <linux/blood/regmap.h>

#if defined(CONFIG_BLOOD_GUEST_REGMAP) && (defined(CONFIG_SAMPLE_BLOOD_REGMAP_KUNIT_TEST) || \
	defined(CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST))
#define BK_RM_TEST_CONTROLS
struct bk_rm_stats {
	unsigned int maps, exits, fields, frees, freed_at_exit;
	unsigned int reads, writes, stored, errors, syncs, resets;
	unsigned int changes, unchanged, staged, writes_at_stage;
	u8 ram_at_stage, cache_at_stage;
	bool configured, pending, closed;
};

/* Test-only failure and observation controls. Never reachable from a policy. */
int bk_rm_test_partial(struct bk_rm_stats *s);
int bk_rm_test_input(struct bk_rm *o, u8 raw);
int bk_rm_test_fail_next(struct bk_rm *o, bool write);
int bk_rm_test_views(struct bk_rm *o, unsigned int *cached, unsigned int *ram);
void bk_rm_test_stats(struct bk_rm *o, struct bk_rm_stats *s);
#endif
#endif
