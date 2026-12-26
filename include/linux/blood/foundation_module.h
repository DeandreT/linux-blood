/* SPDX-License-Identifier: GPL-2.0-only */
/* Generated binding translation unit only. No callbacks supplied by consumers. */
#include <linux/blood/foundations.h>
#include <linux/module.h>
#include <linux/moduleparam.h>

extern u64 BK_F_POLICY(u64 event, u64 reply);
BK_DEFINE_RUNNER(bk_f_run, BK_F_POLICY, bk_f_dispatch, struct bk_f_init)

static_assert(BK_F_DECLARATION == (BK_F_SEED | (BK_F_CAPACITY << 16) |
				   (BK_F_RADIX == 16 ? BIT(22) : 0)));

static unsigned int bk_f_seed = BK_F_SEED;
static unsigned int bk_f_capacity = BK_F_CAPACITY;
static char bk_f_amount[BK_F_TEXT] = "71";
module_param_named(seed, bk_f_seed, uint, 0444);
module_param_named(capacity, bk_f_capacity, uint, 0444);
module_param_string(amount, bk_f_amount, sizeof(bk_f_amount), 0444);
MODULE_PARM_DESC(seed, "Initial unsigned addend (0..65535)");
MODULE_PARM_DESC(capacity, "Record capacity (1..32; three required to commit)");
MODULE_PARM_DESC(amount, "Unsigned addend in the declared radix");

static struct bk_f_owner bk_f_module;

/* Caller serializes initialization and release. No external references. */
static int bk_f_start(struct bk_f_owner *owner, struct bk_f_params params,
		      enum bk_f_fault fault)
{
	struct bk_f_init tx = {
		.owner = owner, .params = params, .fault = fault, .radix = BK_F_RADIX,
		.declaration = BK_F_DECLARATION,
	};
	s32 value;
	int ret;

	if (owner->state)
		return -EBUSY;
	ret = bk_f_run(&tx, BK_F_SCOPE, BK_F_SCOPE, 0, &value);
	if (!ret) {
		owner->state = tx.pending;
		tx.pending = NULL;
		owner->counts.transfers++;
	}
	bk_f_drop(&tx.pending, &owner->counts);
	return ret;
}

static int __init bk_f_load(void)
{
	struct bk_f_params params = {
		.seed = bk_f_seed, .capacity = bk_f_capacity,
		.amount = bk_f_amount, .extent = sizeof(bk_f_amount),
	};
	int ret = bk_f_start(&bk_f_module, params, BK_F_NONE);

	if (!ret)
		pr_info("%s: %s\n", KBUILD_MODNAME, bk_f_module.state->summary);
	return ret;
}

static void __exit bk_f_unload(void)
{
	bk_f_release(&bk_f_module);
}
module_init(bk_f_load);
module_exit(bk_f_unload);

#ifdef BK_F_SAMPLE_TESTS
#include "foundations_kunit.h"
#endif
