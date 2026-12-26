/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_TIMING_H
#define _LINUX_BLOOD_TIMING_H

#include <linux/blood/abi.h>
#include <linux/completion.h>
#include <linux/hrtimer.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define BK_TIMING_BUS		0x95
#define BK_TIMING_ENTRY		0x95
#define BK_TIMING_ROLE		21
#define BK_TIMING_STOP		0x40
#define BK_TIMING_NOW		0x80
#define BK_TIMING_LATER		0x81

enum bk_timing_op {
	BK_TM_MARK = 0xf0,
	BK_TM_ELAPSED,
	BK_TM_JIFFIES,
	BK_TM_SLEEP,
	BK_TM_BUSY,
	BK_TM_AFTER,
	BK_TM_AT,
	BK_TM_FORWARD,
	BK_TM_QUEUE,
	BK_TM_DELAYED,
	BK_TM_BH,
	BK_TM_DRAIN,
	BK_TM_CANCEL,
};

#define BK_TM_RIGHT(op)		BIT((op) - BK_TM_MARK)
#define BK_TM_CLOCKS		GENMASK(4, 0)
#define BK_TM_TIMERS		GENMASK(7, 5)
#define BK_TM_WORK		GENMASK(10, 8)
#define BK_TM_START_RIGHTS	(BK_TM_CLOCKS | BK_TM_TIMERS | BK_TM_WORK)
#define BK_TM_WORKER_RIGHTS	(BK_TM_CLOCKS | BK_TM_RIGHT(BK_TM_CANCEL))
#define BK_TM_MAX_US		16000000U
#define BK_TM_MAX_RESULT	0x7fffff

enum bk_clock_domain {
	BK_TM_MONO = 1,
	BK_TM_BOOT,
	BK_TM_RAW,
};

struct bk_instant {
	enum bk_clock_domain domain;
	ktime_t ns;
};

enum bk_timing_state {
	BK_TM_IDLE,
	BK_TM_LIVE,
	BK_TM_STOPPING,
	BK_TM_DEAD,
};

struct bk_work_result {
	struct completion done;
	int error;
	s32 value;
};

/* Initialize once in stable, non-stack storage. Never move a live instance. */
struct bk_timing {
	const void *owner;
	struct mutex control;
	spinlock_t lock;
	enum bk_timing_state state;
	struct hrtimer timer;
	struct work_struct immediate;
	struct delayed_work delayed;
	struct work_struct bottom;
	ktime_t interval;
	u8 remaining;
	u8 ticks;
	u8 forwards;
	u16 worker_rights;
	struct completion expired;
	struct completion bottom_done;
	ktime_t bottom_stamp;
	struct bk_work_result results[2];
	bool allocated;
#ifdef CONFIG_BLOOD_TIMING_KUNIT_TEST
	u8 entries[2];
	u8 stop_entries[2];
	u8 stop_ticks;
	bool timer_started;
	bool delayed_queued;
	bool delayed_pending_at_publish;
	bool expired_at_stop;
	bool fail_after_queue;
	bool hold_worker;
	bool gate_timeout;
	int self_drain;
	struct completion entered;
	struct completion release;
	struct completion stopping;
#endif
};

struct bk_timing_call {
	struct bk_timing *service;
	struct bk_instant mark;
	struct bk_call expected;
	u16 rights;
	u16 worker_rights;
	u16 jobs;
	u8 repeats;
	ktime_t expiry;
	ktime_t interval;
	unsigned long delay;
	bool slept;
	bool spun;
	bool cancel;
};

int bk_instant_read(enum bk_clock_domain domain, struct bk_instant *out);
int bk_delta_us(const struct bk_instant *from, const struct bk_instant *to);
int bk_deadline_us(const struct bk_instant *mark, u32 us, ktime_t *out);
int bk_timing_init(struct bk_timing *t, const void *owner, work_func_t now, work_func_t later);
struct bk_timing *bk_timing_alloc(const void *owner, work_func_t now, work_func_t later);
int bk_timing_drain(struct bk_timing *t, const void *owner);
int bk_timing_destroy(struct bk_timing *t, const void *owner);
int bk_timing_begin(struct bk_timing_call *ctx, struct bk_timing *t, const void *owner,
		    u8 channel, u16 rights, u16 worker_rights);
int bk_timing_dispatch(struct bk_timing_call *ctx, const struct bk_call *call,
		       const struct bk_request *req);
int bk_timing_end(struct bk_timing_call *ctx, int ret, s32 value, s32 *out);
int bk_timing_worker_begin(struct bk_timing_call *ctx, struct bk_timing *t, u8 channel);
void bk_timing_worker_end(struct bk_timing_call *ctx, int ret, s32 value);

/*
 * Both native thunks call a fixed, direct policy symbol. No callback address
 * or workqueue selector enters the wire format.
 */
#define BK_DEFINE_TIMING_RUNNER(name, policy)						\
	BK_DEFINE_RUNNER(name##_pump, policy, bk_timing_dispatch, struct bk_timing_call) \
	static void name##_run_job(struct bk_timing *t, u8 channel)			\
	{										\
		struct bk_timing_call ctx = { };						\
		s32 value = 0;								\
		int ret = bk_timing_worker_begin(&ctx, t, channel);			\
											\
		if (!ret)								\
			ret = name##_pump(&ctx, BK_TIMING_ENTRY, BK_TIMING_BUS, channel, &value); \
		bk_timing_worker_end(&ctx, ret, value);					\
	}										\
	static void name##_now(struct work_struct *w)					\
	{										\
		name##_run_job(container_of(w, struct bk_timing, immediate), BK_TIMING_NOW); \
	}										\
	static void name##_later(struct work_struct *w)					\
	{										\
		name##_run_job(container_of(to_delayed_work(w), struct bk_timing, delayed), \
			       BK_TIMING_LATER);						\
	}										\
	static __maybe_unused int name##_init(struct bk_timing *t, const void *owner)	\
	{										\
		return bk_timing_init(t, owner, name##_now, name##_later);		\
	}										\
	static __maybe_unused struct bk_timing *name##_alloc(const void *owner)		\
	{										\
		return bk_timing_alloc(owner, name##_now, name##_later);			\
	}										\
	static int name(struct bk_timing *t, const void *owner, u8 channel,		\
			u16 rights, u16 worker_rights, s32 *out)				\
	{										\
		struct bk_timing_call ctx = { };						\
		s32 value = 0;								\
		int ret;								\
											\
		if (!t || !out || t->immediate.func != name##_now ||			\
		    t->delayed.work.func != name##_later)					\
			return -EINVAL;							\
		ret = bk_timing_begin(&ctx, t, owner, channel, rights, worker_rights);	\
		if (ret)								\
			return ret;							\
		ret = name##_pump(&ctx, BK_TIMING_ENTRY, BK_TIMING_BUS, channel, &value); \
		return bk_timing_end(&ctx, ret, value, out);				\
	}

#endif /* _LINUX_BLOOD_TIMING_H */
