/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_RESET_H
#define _LINUX_BLOOD_RESET_H

#include <linux/blood/abi.h>
#include <linux/reset.h>

#define BK_OP_RESET_GET_EXCLUSIVE	BK_OP_RESET_BASE
#define BK_OP_RESET_DEASSERT		(BK_OP_RESET_BASE + 1)

/*
 * For exclusive level resets whose idle state is asserted. Start zeroed,
 * serialize in sleepable context and restore before devres drops the handle.
 */
struct bk_reset {
	struct reset_control *rst;
	bool looked_up;
	bool deasserted;
};

static inline int bk_reset_get_exclusive(struct bk_reset *reset, struct device *dev,
					 const char *id, bool optional)
{
	struct reset_control *rst;

	if (reset->looked_up)
		return -EPROTO;
	if (optional)
		rst = devm_reset_control_get_optional_exclusive(dev, id);
	else
		rst = devm_reset_control_get_exclusive(dev, id);
	if (IS_ERR(rst))
		return PTR_ERR(rst);
	if (!rst && !optional)
		return -ENOENT;
	reset->rst = rst;
	reset->looked_up = true;
	return !!rst;
}

static inline int bk_reset_deassert(struct bk_reset *reset)
{
	int ret;

	if (!reset->rst || reset->deasserted)
		return -EPROTO;
	ret = reset_control_deassert(reset->rst);
	if (!ret)
		reset->deasserted = true;
	return ret;
}

static inline int bk_reset_restore(struct bk_reset *reset)
{
	if (!reset->deasserted)
		return 0;
	/* Consume the obligation once, even if the provider reports failure. */
	reset->deasserted = false;
	return reset_control_assert(reset->rst);
}

#endif /* _LINUX_BLOOD_RESET_H */
