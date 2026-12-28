/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_FWCTL_H
#define _LINUX_BLOOD_FWCTL_H
#include <linux/blood/abi.h>
#include <linux/mutex.h>

#define BK_FWCTL_ID 0xa7
#define BK_FWCTL_ROLE 39
enum bk_fwctl_grant { BK_CAPACITY = 1, BK_HEALTH };
enum bk_fwctl_op { BK_CTL_INFO = 0xf0, BK_CTL_CAPACITY, BK_CTL_HEALTH };
enum bk_fwctl_case {
	BK_CTL_NORMAL, BK_CTL_OPEN_FAIL, BK_CTL_AFTER_OPEN, BK_CTL_BAD_SCOPE,
	BK_CTL_BAD_QUERY, BK_CTL_SHORT_IN, BK_CTL_LONG_IN, BK_CTL_SHORT_OUT,
	BK_CTL_LONG_OUT, BK_CTL_BAD_INFO, BK_CTL_BAD_LENGTH, BK_CTL_BAD_REPLY,
	BK_CTL_EMPTY, BK_CTL_LOW,
};

struct bk_fwctl_stats {
	unsigned int devices, puts, pins, unpins, contexts, freed;
	unsigned int opens, closes, scratch, discarded, revokes;
	unsigned int infos, calls, accepted, buffers, releases, reused, injected;
	bool hidden;
};

struct bk_fwctl_provider;
struct bk_fwctl_context;

/* Fixed-address, sleepable native fixture. Inspect counters only when idle. */
struct bk_fwctl {
	struct mutex gate;
	struct device *parent;
	struct bk_fwctl_provider *provider;
	struct bk_fwctl_context *ctx;
	struct bk_fwctl_stats stats;
	enum bk_fwctl_case scenario;
	bool stopping, revoked;
};

struct bk_fwctl_tx {
	struct bk_fwctl *owner;
	struct bk_call expected;
};

int bk_fwctl_init(struct bk_fwctl *o, enum bk_fwctl_grant grant,
		  enum bk_fwctl_case scenario);
void bk_fwctl_begin_revoke(struct bk_fwctl *o);
void bk_fwctl_revoke(struct bk_fwctl *o);
void bk_fwctl_close(struct bk_fwctl *o);
void bk_fwctl_destroy(struct bk_fwctl *o);
int bk_fwctl_begin(struct bk_fwctl *o, struct bk_fwctl_tx *tx);
int bk_fwctl_dispatch(struct bk_fwctl_tx *tx, const struct bk_call *call,
		      const struct bk_request *req);

/* Direct Blood symbol only. The native context selects the grant. */
#define BK_DEFINE_FWCTL_RUNNER(name, policy)					\
	BK_DEFINE_RUNNER(name##_run, policy, bk_fwctl_dispatch, struct bk_fwctl_tx) \
	static int name(struct bk_fwctl *o, s32 *out)				\
	{									\
		struct bk_fwctl_tx tx;						\
		s32 value;							\
		int ret;							\
		if (!out)							\
			return -EINVAL;						\
		ret = bk_fwctl_begin(o, &tx);					\
		if (ret)							\
			return ret;						\
		ret = name##_run(&tx, BK_FWCTL_ID, BK_FWCTL_ID,			\
				 tx.expected.channel, &value);			\
		if (!ret)							\
			*out = value;						\
		mutex_unlock(&o->gate);						\
		return ret;							\
	}
#endif
