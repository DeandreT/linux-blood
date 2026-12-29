/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_LIFE_LOG_H
#define _LINUX_BLOOD_LIFE_LOG_H

#include <linux/blood/lifecycle.h>
#include <linux/blood/log.h>

/* Only built-in lifecycle boundaries supply these immutable exports. */
extern const struct bk_life_api bk_series_step_v1_api;
extern const struct bk_life_api bk_palette_step_v1_api;

static inline int bk_life_log_scalar(s32 value, u16 *input)
{
	if (value < 0 || value > U16_MAX)
		return -ERANGE;
	*input = value;
	return 0;
}

/* Expand after the existing BK_LOG_POLICY declarations. Keep both owners
 * alive through return. Read admission belongs to the lifecycle boundary;
 * after it unlocks, a successful snapshot may be delivered independently.
 */
#define BK_LIFE_LOG(source, phase, policy, label, number)				\
	static_assert((phase) == BKL_DEFAULT || (phase) == BKL_OTHER);			\
	BK_LOG_SITE(policy, label, number, BK_LOG_SAMPLE);				\
	static inline int sample_##policy##_##label(struct bk_life *life,			\
						   struct bk_log *log, u64 sinks,	\
						   struct bk_log_result *out)		\
	{										\
		s32 value;								\
		u16 input;								\
		int ret;								\
											\
		*out = (struct bk_log_result){};						\
		ret = bk_##source##_step_v1_api.read(life, phase, &value);			\
		if (ret)								\
			return ret;							\
		lockdep_assert_not_held(&life->vector.lock);				\
		ret = bk_life_log_scalar(value, &input);					\
		if (ret)								\
			return ret;							\
		return bk_log_emit(log, &policy##_##label, input, sinks, out);		\
	}

#endif
