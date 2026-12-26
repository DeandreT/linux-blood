/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_POWER_H
#define _LINUX_BLOOD_POWER_H

#include <linux/blood/abi.h>
#include <linux/mutex.h>
#include <linux/preempt.h>
#include <linux/pwm.h>

struct clk_hw;
struct regulator;

#define BK_POWER_ID	0x9b
#define BK_POWER_ROLE	27
#define BK_PWR_BIT(op, sub)	BIT_ULL(4 * ((op) - 0xf0) + (sub))
#define BK_PWR_CLOCK	GENMASK_ULL(12, 0)
#define BK_PWR_RAIL	GENMASK_ULL(28, 16)
#define BK_PWR_OPP	GENMASK_ULL(44, 32)
#define BK_PWR_PWM	GENMASK_ULL(60, 48)

/* Fixed C bindings, stable until close. Each owner has exclusive providers. */
struct bk_power_binding {
	struct device *dev;
	const char *clock_id;
	const char *supply;
	struct clk_hw *hw;
	void *rail_data;
	struct pwm_chip *chip;
};

struct bk_power {
	struct mutex lock;
	struct bk_power_binding bind;
	bool closed;
	struct clk *clk;
	unsigned long old_rate;
	bool prepared, enabled, combined, rate_changed;
	struct regulator *rail;
	bool managed;
	int old_uv;
	bool powered, voltage_changed;
	int token;
	unsigned int added;
	struct pwm_device *pwm;
	struct pwm_waveform rounded;
	bool applied;
	int cleanup_error;
#ifdef CONFIG_SAMPLE_BLOOD_POWER_KUNIT_TEST
	int clock_error, rail_error;
#endif
};

struct bk_power_call {
	struct bk_power *owner;
	struct bk_call expected;
	u64 rights;
};

void bk_power_init(struct bk_power *p, const struct bk_power_binding *binding);
int bk_power_close(struct bk_power *p);
int bk_power_dispatch(struct bk_power_call *ctx, const struct bk_call *call,
		      const struct bk_request *req);
int bk_power_unwind(struct bk_power *p);

#define BK_DEFINE_POWER_RUNNER(name, policy)					\
	BK_DEFINE_RUNNER(name##_pump, policy, bk_power_dispatch, struct bk_power_call) \
	static int name(struct bk_power *p, u8 ch, u64 rights, s32 *out)		\
	{									\
		struct bk_power_call ctx = {					\
			.owner = p, .rights = rights,				\
			.expected = { .entry = BK_POWER_ID, .bus = BK_POWER_ID,	\
				      .channel = ch },				\
		};								\
		s32 value;							\
		int ret, cleanup;						\
										\
		if (!out || !p || !in_task() || irqs_disabled())		\
			return -EINVAL;						\
		guard(mutex)(&p->lock);						\
		if (p->closed || p->cleanup_error)				\
			return -ENODEV;						\
		ret = name##_pump(&ctx, BK_POWER_ID, BK_POWER_ID, ch, &value); \
		cleanup = bk_power_unwind(p);					\
		if (!ret && !cleanup)						\
			*out = value;						\
		return ret ?: cleanup;						\
	}

#endif
