/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_REGMAP_H
#define _LINUX_BLOOD_REGMAP_H

#include <linux/blood/abi.h>
#include <linux/err.h>

#define BK_RM_ID 0xab
#define BK_RM_ROLE 43

struct bk_rm;

/* Copied together under the owner gate. No register or provider references. */
struct bk_rm_sample {
	u8 raw, gain, alarm_mask;
};

#ifdef CONFIG_BLOOD_GUEST_REGMAP
struct bk_rm *bk_rm_create(const void *key);
int bk_rm_sample(struct bk_rm *o, const void *key, struct bk_rm_sample *out);
int bk_rm_sync(struct bk_rm *o, const void *key);
int bk_rm_reset(struct bk_rm *o, const void *key);
void bk_rm_stop(struct bk_rm *o);
void bk_rm_close(struct bk_rm *o);
void bk_rm_destroy(struct bk_rm *o);

enum bk_rm_op {
	BK_RM_GAIN_READ = 0xf0, BK_RM_GAIN_WRITE, BK_RM_GAIN_UPDATE,
	BK_RM_ALARM_READ, BK_RM_ALARM_WRITE, BK_RM_ALARM_UPDATE,
	BK_RM_RAW, BK_RM_CACHE_ONLY, BK_RM_SYNC,
};

#define BK_RM_RIGHT(op) BIT((op) - BK_RM_GAIN_READ)
#define BK_RM_ALL GENMASK(BK_RM_SYNC - BK_RM_GAIN_READ, 0)

/* Native glue only. End exactly once in the same task after a successful begin. */
struct bk_rm_tx {
	struct bk_rm *owner;
	struct bk_call expected;
	unsigned int rights;
	bool finished;
};

int bk_rm_begin(struct bk_rm_tx *tx, struct bk_rm *o, const void *key, unsigned int rights);
int bk_rm_dispatch(struct bk_rm_tx *tx, const struct bk_call *call, const struct bk_request *r);
int bk_rm_end(struct bk_rm_tx *tx, int status);

#define BK_DEFINE_REGMAP(name, symbol, permissions)				\
	BK_DEFINE_RUNNER(name##_steps, symbol, bk_rm_dispatch, struct bk_rm_tx) \
	static int name(struct bk_rm *o, const void *key, s32 *out)		\
	{									\
		struct bk_rm_tx tx;						\
		s32 value;							\
		int ret;							\
		if (!out)							\
			return -EINVAL;						\
		ret = bk_rm_begin(&tx, o, key, (permissions));			\
		if (ret)							\
			return ret;						\
		ret = name##_steps(&tx, BK_RM_ID, BK_RM_ID, 0, &value);		\
		ret = bk_rm_end(&tx, ret);					\
		if (!ret)							\
			*out = value;						\
		return ret;							\
	}

#else
static inline struct bk_rm *bk_rm_create(const void *key)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static inline int bk_rm_sample(struct bk_rm *o, const void *key, struct bk_rm_sample *out)
{
	return -EOPNOTSUPP;
}
#endif
#endif
