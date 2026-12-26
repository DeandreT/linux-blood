/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_CLOCK_H
#define _LINUX_BLOOD_CLOCK_H

#include <linux/blood/abi.h>
#include <linux/clk.h>
#include <linux/limits.h>

#define BK_OP_CLOCK_GET		BK_OP_CLOCK_BASE
#define BK_OP_CLOCK_ENABLE	(BK_OP_CLOCK_BASE + 1)
#define BK_OP_CLOCK_RATE	(BK_OP_CLOCK_BASE + 2)

/*
 * Zero-initialize and serialize in sleepable context. Devres owns the
 * reference; the driver must balance enable before releasing that reference.
 */
struct bk_clock {
	struct clk *clk;
	bool looked_up;
	bool enabled;
};

static inline int bk_clock_get(struct bk_clock *clock, struct device *dev,
			       const char *id, bool optional)
{
	struct clk *clk;

	if (clock->looked_up)
		return -EPROTO;
	clk = optional ? devm_clk_get_optional(dev, id) : devm_clk_get(dev, id);
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	if (!clk && !optional)
		return -ENOENT;
	clock->clk = clk;
	clock->looked_up = true;
	return !!clk;
}

static inline int bk_clock_enable(struct bk_clock *clock)
{
	int ret;

	if (!clock->clk || clock->enabled)
		return -EPROTO;
	ret = clk_prepare_enable(clock->clk);
	if (!ret)
		clock->enabled = true;
	return ret;
}

static inline int bk_clock_rate(struct bk_clock *clock)
{
	unsigned long rate;

	if (!clock->enabled)
		return -EPROTO;
	rate = clk_get_rate(clock->clk);
	if (rate > INT_MAX)
		return -ERANGE;
	return rate;
}

static inline void bk_clock_disable(struct bk_clock *clock)
{
	if (clock->enabled) {
		clk_disable_unprepare(clock->clk);
		clock->enabled = false;
	}
}

#endif /* _LINUX_BLOOD_CLOCK_H */
