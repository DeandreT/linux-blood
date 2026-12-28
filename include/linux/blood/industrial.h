/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_INDUSTRIAL_H
#define _LINUX_BLOOD_INDUSTRIAL_H

#include <linux/blood/abi.h>
#include <linux/kconfig.h>
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
#include <linux/blood/regmap.h>
#endif

#define BK_IND_SCOPE	0xac
#define BK_IND_ROLE	44

enum bk_ind_op {
	BK_IND_PROCESSED = 0xf0, BK_IND_RAW, BK_IND_OFFSET, BK_IND_SCALE,
	BK_IND_CONVERT,
};

/* Fixed, immutable RAM fixtures selected by native code only. */
enum bk_ind_profile {
	BK_IND_NORMAL, BK_IND_LOW, BK_IND_ALT_GAIN, BK_IND_NO_RAW,
	BK_IND_NO_OFFSET, BK_IND_NO_SCALE, BK_IND_RAW_ERROR,
	BK_IND_SCALE_ERROR, BK_IND_BAD_FORMAT,
};

struct bk_ind_stats {
	u64 generation, borrows, returns, published;
	u64 raw_calls, offset_calls, scale_calls, conversions, processed;
	int raw_format, offset_format, scale_format, status;
	int raw, offset, numerator, denominator, value;
	bool closed, drained, hidden_at_free;
	unsigned int frees;
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
	struct bk_rm_sample frozen;
#endif
};

struct bk_ind_owner;

#if IS_ENABLED(CONFIG_BLOOD_GUEST_INDUSTRIAL)
struct bk_ind_owner *bk_ind_create(const void *key, enum bk_ind_profile profile);
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
struct bk_ind_owner *bk_ind_from_map(const void *key, struct bk_rm *map,
				     enum bk_ind_profile profile);
#endif
int bk_ind_close(struct bk_ind_owner *owner, const void *key);
void bk_ind_destroy(struct bk_ind_owner *owner);
void bk_ind_stats(struct bk_ind_owner *owner, struct bk_ind_stats *stats);

/* Internal synchronous runner protocol. A successful begin holds the mutex. */
int bk_ind_begin(struct bk_ind_owner *owner, const void *key, u64 generation);
int bk_ind_dispatch(struct bk_ind_owner *owner, const struct bk_call *call,
		    const struct bk_request *req);
int bk_ind_end(struct bk_ind_owner *owner, int ret, s32 value, s32 *out);

#define BK_DEFINE_INDUSTRIAL(name, symbol)					\
	BK_DEFINE_RUNNER(name##_steps, symbol, bk_ind_dispatch, struct bk_ind_owner) \
	static int name(struct bk_ind_owner *owner, const void *key,	\
			u64 generation, s32 *out)				\
	{									\
		s32 value = 0;							\
		int ret;							\
										\
		if (!out)							\
			return -EINVAL;						\
		ret = bk_ind_begin(owner, key, generation);			\
		if (ret)							\
			return ret;						\
		ret = name##_steps(owner, BK_IND_SCOPE, BK_IND_SCOPE, 0, &value); \
		return bk_ind_end(owner, ret, value, out);			\
	}
#else
static inline struct bk_ind_owner *bk_ind_create(const void *key,
						enum bk_ind_profile profile)
{
	return ERR_PTR(-EOPNOTSUPP);
}
#endif
#endif
