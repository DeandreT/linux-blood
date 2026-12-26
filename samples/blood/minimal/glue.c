// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/types.h>

extern u32 blood_hysteresis(u32 active, u32 level);

static int __init blood_minimal_init(void)
{
	static const struct {
		u32 level;
		u32 expected;
	} steps[] = {
		{ 69, 0 }, { 70, 1 }, { 71, 1 }, { 69, 1 },
		{ 31, 1 }, { 30, 0 }, { 29, 0 }, { 31, 0 },
		{ U32_MAX, 1 }, { 0, 0 },
	};
	u32 active = 0;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(steps); i++) {
		active = blood_hysteresis(active, steps[i].level);
		if (active != steps[i].expected) {
			pr_err("step %zu: expected %u, got %u\n",
			       i, steps[i].expected, active);
			return -EINVAL;
		}
	}

	if (blood_hysteresis(U32_MAX, 50) != 1) {
		pr_err("failed to normalize active state\n");
		return -EINVAL;
	}

	pr_info("hysteresis self-check passed\n");
	return 0;
}

static void __exit blood_minimal_exit(void)
{
	pr_info("unloaded\n");
}

module_init(blood_minimal_init);
module_exit(blood_minimal_exit);

MODULE_DESCRIPTION("Blood hysteresis self-check");
MODULE_LICENSE("GPL");
