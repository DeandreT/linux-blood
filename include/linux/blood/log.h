/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_LOG_H
#define _LINUX_BLOOD_LOG_H

#include <linux/blood/abi.h>
#include <linux/build_bug.h>
#include <linux/kref.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <trace/events/blood_log.h>

#define BK_LOG_DOMAIN	0x9a
#define BK_LOG_ROLE	26
#define BK_LOG_TEXT	96
#define BK_LOG_PRINT	BIT(0)
#define BK_LOG_TRACE	BIT(1)

enum bk_log_channel {
	BK_LOG_START, BK_LOG_SAMPLE, BK_LOG_ERROR, BK_LOG_CONDITION,
	BK_LOG_EVENT, BK_LOG_STOP,
};

enum bk_log_op {
	BK_LOG_INFO_ONCE = 0xf0, BK_LOG_NOTICE_ONCE, BK_LOG_INFO,
	BK_LOG_NOTICE, BK_LOG_ERRNO, BK_LOG_WARN_IF, BK_LOG_TRACE_ONLY,
	BK_LOG_EXIT,
};

struct bk_log_site {
	const char *name;
	u32 id;
	u32 line;
	enum bk_log_channel channel;
	int (*decide)(u8 channel, u16 input, struct bk_request *req);
};

struct bk_log_result {
	char text[BK_LOG_TEXT];
	s32 value;
	u32 seq;
	u8 op;
	bool printed;
	bool traced;
	bool would_warn;
};

struct bk_log {
	struct kref refs;
	struct mutex lock;
	/* Identity is the static declaration, never a Blood-supplied index. */
	const struct bk_log_site *once[8];
	u32 seq;
	bool closed;
};

static inline int bk_log_validate(u8 channel, const struct bk_request *req)
{
	if (req->role != BK_LOG_ROLE || req->resume != 1 || req->saved)
		return -EPROTO;
	switch (channel) {
	case BK_LOG_START:
		if (req->op != BK_LOG_INFO_ONCE && req->op != BK_LOG_NOTICE_ONCE)
			return -EPROTO;
		break;
	case BK_LOG_SAMPLE:
		if (req->op != BK_LOG_INFO && req->op != BK_LOG_NOTICE)
			return -EPROTO;
		break;
	case BK_LOG_ERROR:
		if (req->op != BK_LOG_ERRNO)
			return -EPROTO;
		return req->arg && req->arg <= MAX_ERRNO ? 0 : -ERANGE;
	case BK_LOG_CONDITION:
		if (req->op != BK_LOG_WARN_IF)
			return -EPROTO;
		return req->arg <= 1 ? 0 : -ERANGE;
	case BK_LOG_EVENT:
		if (req->op != BK_LOG_TRACE_ONLY)
			return -EPROTO;
		break;
	case BK_LOG_STOP:
		if (req->op != BK_LOG_EXIT)
			return -EPROTO;
		break;
	default:
		return -EPROTO;
	}
	return req->arg <= U16_MAX ? 0 : -ERANGE;
}

/* Acknowledge a valid decision, then require a terminal before any effect. */
#define BK_LOG_POLICY(tag, policy)							\
extern u64 policy(u64 event, u64 reply);						\
static int tag##_decide(u8 channel, u16 input, struct bk_request *req)			\
{											\
	struct bk_call call = { .entry = BK_LOG_DOMAIN, .bus = BK_LOG_DOMAIN,		\
				.channel = channel, .saved = input };			\
	struct bk_request end;								\
	int ret;									\
											\
	if (bk_decode(policy(bk_event(&call), 0), req))					\
		return -EPROTO;								\
	if (req->op == BK_OP_FAIL)							\
		return -(int)req->arg;							\
	ret = bk_log_validate(channel, req);						\
	if (ret)									\
		return ret;								\
	bk_resume(&call, req, 0);							\
	if (bk_decode(policy(bk_event(&call), call.reply), &end))			\
		return -EPROTO;								\
	if (end.op == BK_OP_FAIL)							\
		return -(int)end.arg;							\
	return end.op == BK_OP_FINISH && !end.arg ? 0 : -EPROTO;			\
}

#define BK_LOG_SITE(tag, label, number, kind)						\
	static_assert((number) > 0 && (number) <= U32_MAX);				\
	static const struct bk_log_site tag##_##label = {				\
		.name = #tag "." #label, .id = (number), .line = __LINE__,		\
		.channel = (kind), .decide = tag##_decide,				\
	}

static inline struct bk_log *bk_log_new(void)
{
	struct bk_log *log = kzalloc(sizeof(*log), GFP_KERNEL);

	if (log) {
		kref_init(&log->refs);
		mutex_init(&log->lock);
	}
	return log;
}

static inline void bk_log_free(struct kref *ref)
{
	kfree(container_of(ref, struct bk_log, refs));
}

static inline struct bk_log *bk_log_get(struct bk_log *log)
{
	kref_get(&log->refs);
	return log;
}

static inline int bk_log_put(struct bk_log *log)
{
	return kref_put(&log->refs, bk_log_free);
}

/* Only the trusted site label and fixed-width public values reach printk. */
static inline int bk_log_format(char *dst, size_t size, const struct bk_log_site *site,
				s32 value, u32 seq)
{
	int n;

	if (!size)
		return -ENOSPC;
	n = snprintf(dst, size, "%s:%u site=%u value=%d seq=%u",
		     site->name, site->line, site->id, value, seq);
	if (n < 0 || n >= size) {
		dst[0] = '\0';
		return -ENOSPC;
	}
	return n;
}

static inline int bk_log_locked(struct bk_log *log, const struct bk_log_site *site,
				u64 input, u64 sinks, struct bk_log_result *out,
				bool per_logger)
{
	struct bk_request req;
	bool print, trace;
	int slot = -1;
	int ret, i;

	lockdep_assert_held(&log->lock);
	*out = (struct bk_log_result){};
	if (log->closed)
		return -ESHUTDOWN;
	if (site->channel == BK_LOG_STOP)
		log->closed = true;
	if (sinks & ~(BK_LOG_PRINT | BK_LOG_TRACE))
		return -EINVAL;
	if (input > U16_MAX)
		return -ERANGE;
	ret = site->decide(site->channel, input, &req);
	if (ret)
		return ret;
	out->op = req.op;
	out->value = req.op == BK_LOG_ERRNO ? -(s32)req.arg : (s32)req.arg;
	out->would_warn = req.op == BK_LOG_WARN_IF && req.arg;
	print = IS_ENABLED(CONFIG_PRINTK) && (sinks & BK_LOG_PRINT) &&
		req.op != BK_LOG_TRACE_ONLY && req.op != BK_LOG_WARN_IF;
	trace = (sinks & BK_LOG_TRACE) && trace_blood_log_emit_enabled();
	if (!print && !trace)
		return 0;
	if (per_logger && site->channel == BK_LOG_START) {
		for (i = 0; i < ARRAY_SIZE(log->once); i++) {
			if (log->once[i] == site)
				return 0;
			if (!log->once[i]) {
				slot = i;
				break;
			}
		}
		if (slot < 0)
			return -ENOSPC;
	}
	if (log->seq == U32_MAX)
		return -EOVERFLOW;
	if (print) {
		ret = bk_log_format(out->text, sizeof(out->text), site, out->value,
				    log->seq + 1);
		if (ret < 0)
			return ret;
	}
	if (slot >= 0)
		log->once[slot] = site;
	out->seq = ++log->seq;
	if (print) {
		switch (req.op) {
		case BK_LOG_ERRNO:
			pr_err("blood: %s\n", out->text);
			break;
		case BK_LOG_NOTICE:
		case BK_LOG_NOTICE_ONCE:
			pr_notice("blood: %s\n", out->text);
			break;
		default:
			pr_info("blood: %s\n", out->text);
		}
		out->printed = true;
	}
	if (trace) {
		trace_blood_log_emit(site->id, site->line, req.op, out->value, out->seq);
		out->traced = true;
	}
	return 0;
}

/* Sleepable. The caller retains log and owns out through return. */
static inline int bk_log_emit(struct bk_log *log, const struct bk_log_site *site,
			      u64 input, u64 sinks, struct bk_log_result *out)
{
	guard(mutex)(&log->lock);
	return bk_log_locked(log, site, input, sinks, out, true);
}

/* Optional lazy form for messages only. Never skip errors, decisions or close. */
static inline int bk_log_ready(struct bk_log *log, const struct bk_log_site *site,
			       u64 sinks, bool per_logger)
{
	int i;

	lockdep_assert_held(&log->lock);
	if (log->closed)
		return -ESHUTDOWN;
	if (sinks & ~(BK_LOG_PRINT | BK_LOG_TRACE))
		return -EINVAL;
	if (site->channel != BK_LOG_START && site->channel != BK_LOG_SAMPLE &&
	    site->channel != BK_LOG_EVENT)
		return -EINVAL;
	if (per_logger && site->channel == BK_LOG_START)
		for (i = 0; i < ARRAY_SIZE(log->once); i++)
			if (log->once[i] == site)
				return 0;
	return (site->channel != BK_LOG_EVENT && IS_ENABLED(CONFIG_PRINTK) &&
		(sinks & BK_LOG_PRINT)) ||
	       ((sinks & BK_LOG_TRACE) && trace_blood_log_emit_enabled());
}

/* input must be a bounded scalar expression that cannot re-enter this log. */
#define BK_LOG_MESSAGE(log, site, input, sinks, out) ({				\
	struct bk_log *__bk_log = (log);						\
	const struct bk_log_site *__bk_site = (site);					\
	struct bk_log_result *__bk_out = (out);						\
	u64 __bk_sinks = (sinks);							\
	int __bk_ret;									\
											\
	guard(mutex)(&__bk_log->lock);							\
	__bk_ret = bk_log_ready(__bk_log, __bk_site, __bk_sinks, true);			\
	if (__bk_ret > 0)								\
		__bk_ret = bk_log_locked(__bk_log, __bk_site, (input),			\
					  __bk_sinks, __bk_out, true);				\
	else										\
		*__bk_out = (struct bk_log_result){};					\
	__bk_ret;									\
})

/* One static claim per expansion, across loggers. Lock site before logger.
 * Keep print and trace independent; commit only dispatched sinks.
 */
#define BK_LOG_ONCE(logger, tag, label, number, input, sinks, result) ({		\
	BK_LOG_SITE(tag, label, number, BK_LOG_START);				\
	static DEFINE_MUTEX(__bk_gate);							\
	static u64 __bk_done;								\
	struct bk_log *__bk_log = (logger);						\
	struct bk_log_result *__bk_out = (result);					\
	u64 __bk_mask = (sinks);							\
	int __bk_ret;									\
											\
	guard(mutex)(&__bk_gate);							\
	guard(mutex)(&__bk_log->lock);							\
	__bk_mask &= ~__bk_done;							\
	*__bk_out = (struct bk_log_result){};						\
	__bk_ret = bk_log_ready(__bk_log, &tag##_##label, __bk_mask, false);		\
	if (__bk_ret > 0) {								\
		__bk_ret = bk_log_locked(__bk_log, &tag##_##label, (input),		\
					  __bk_mask, __bk_out, false);				\
		if (__bk_out->printed)							\
			__bk_done |= BK_LOG_PRINT;						\
		if (__bk_out->traced)							\
			__bk_done |= BK_LOG_TRACE;						\
	}										\
	__bk_ret;									\
})

#endif
