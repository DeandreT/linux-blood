// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/blood/log.h>
#include <linux/module.h>

#define BOTH (BK_LOG_PRINT | BK_LOG_TRACE)
#define HAS_PRINT IS_ENABLED(CONFIG_PRINTK)
#define HAS_TRACE IS_ENABLED(CONFIG_TRACEPOINTS)
#define HAS_SINK (HAS_PRINT || HAS_TRACE)

BK_LOG_POLICY(offset, bk_offset_log_v1)
BK_LOG_POLICY(status, bk_status_log_v1)

BK_LOG_SITE(offset, boot, 1, BK_LOG_START);
BK_LOG_SITE(offset, peer, 2, BK_LOG_START);
BK_LOG_SITE(status, boot, 3, BK_LOG_START);
BK_LOG_SITE(offset, reading, 4, BK_LOG_SAMPLE);
BK_LOG_SITE(status, reading, 5, BK_LOG_SAMPLE);
BK_LOG_SITE(offset, error, 6, BK_LOG_ERROR);
BK_LOG_SITE(status, error, 7, BK_LOG_ERROR);
BK_LOG_SITE(offset, check, 8, BK_LOG_CONDITION);
BK_LOG_SITE(status, check, 9, BK_LOG_CONDITION);
BK_LOG_SITE(offset, event, 10, BK_LOG_EVENT);
BK_LOG_SITE(status, event, 11, BK_LOG_EVENT);
BK_LOG_SITE(offset, stop, 12, BK_LOG_STOP);
BK_LOG_SITE(offset, loaded, 100, BK_LOG_START);
BK_LOG_SITE(status, unloaded, 101, BK_LOG_STOP);

struct observation {
	u32 count;
	u32 site;
	u32 line;
	u32 seq;
	u8 op;
	s32 value;
};

struct owner {
	struct bk_log *log;
	struct observation seen;
	bool listening;
};

/* Only synchronous private emitters in the serial suite. Count unexpected IDs. */
static void observe(void *data, u32 site, u32 line, u8 op, s32 value, u32 seq)
{
	struct owner *owner = data;

	owner->seen = (struct observation) {
		.count = owner->seen.count + 1, .site = site, .line = line,
		.seq = seq, .op = op, .value = value,
	};
}

static int listen(struct owner *owner)
{
	int ret;

	if (owner->listening)
		return -EALREADY;
	ret = register_trace_blood_log_emit(observe, owner);
	if (!ret)
		owner->listening = true;
	return ret;
}

static int detach(struct owner *owner)
{
	int ret;

	if (!owner->listening)
		return 0;
	ret = unregister_trace_blood_log_emit(observe, owner);
	tracepoint_synchronize_unregister();
	if (!ret)
		owner->listening = false;
	return ret;
}

static int owner_init(struct owner *owner)
{
	int ret;

	owner->log = bk_log_new();
	if (!owner->log)
		return -ENOMEM;
	ret = listen(owner);
	if (!HAS_TRACE && ret == -ENOSYS)
		return 0;
	if (ret) {
		bk_log_put(owner->log);
		owner->log = NULL;
	}
	return ret;
}

static int owner_stop(struct owner *owner, const struct bk_log_site *site,
		      struct bk_log_result *result)
{
	int ret, drain;

	ret = bk_log_emit(owner->log, site, 42, BOTH, result);
	drain = detach(owner);
	bk_log_put(owner->log);
	owner->log = NULL;
	return ret ?: drain;
}

static void cleanup(void *data)
{
	struct owner *owner = data;

	detach(owner);
	if (owner->log)
		bk_log_put(owner->log);
}

static int logging_init(struct kunit *test)
{
	struct owner *owner = kunit_kzalloc(test, sizeof(*owner), GFP_KERNEL);
	int ret;

	if (!owner)
		return -ENOMEM;
	ret = owner_init(owner);
	if (ret)
		return ret;
	test->priv = owner;
	return kunit_add_action_or_reset(test, cleanup, owner);
}

static void expect_event(struct kunit *test, const struct bk_log_site *site,
			 u8 op, s32 value, u32 count, u32 seq)
{
	struct owner *owner = test->priv;
	const struct observation *seen = &owner->seen;

	if (!HAS_TRACE) {
		KUNIT_EXPECT_EQ(test, seen->count, 0U);
		return;
	}
	KUNIT_EXPECT_EQ(test, seen->count, count);
	KUNIT_EXPECT_EQ(test, seen->site, site->id);
	KUNIT_EXPECT_EQ(test, seen->line, site->line);
	KUNIT_EXPECT_EQ(test, seen->op, op);
	KUNIT_EXPECT_EQ(test, seen->value, value);
	KUNIT_EXPECT_EQ(test, seen->seq, seq);
}

static void logging_levels(struct kunit *test)
{
	struct owner *o = test->priv;
	struct bk_log_result r;

	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_reading, 99, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_INFO);
	KUNIT_EXPECT_EQ(test, r.printed, !!HAS_PRINT);
	if (HAS_PRINT)
		KUNIT_EXPECT_NOT_NULL(test, strstr(r.text, "site=4 value=99 seq=1"));
	expect_event(test, &offset_reading, BK_LOG_INFO, 99, 1, 1);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_reading, 100, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_NOTICE);
	expect_event(test, &offset_reading, BK_LOG_NOTICE, 100, 2, 2);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_reading, 0x1234, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.value, 4);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_NOTICE);
	expect_event(test, &status_reading, BK_LOG_NOTICE, 4, 3, 3);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_reading, 0x1200, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_INFO);
	expect_event(test, &status_reading, BK_LOG_INFO, 0, 4, 4);
}

static void logging_once(struct kunit *test)
{
	struct owner *o = test->priv;
	struct bk_log_result r;
	u16 sample = 42;
	int i;

	KUNIT_ASSERT_EQ(test, BK_LOG_MESSAGE(o->log, &offset_boot, sample++, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.printed, !!HAS_PRINT);
	KUNIT_EXPECT_EQ(test, r.traced, !!HAS_TRACE);
	for (i = 0; i < 4; i++) {
		KUNIT_ASSERT_EQ(test, BK_LOG_MESSAGE(o->log, &offset_boot, sample++, BOTH, &r), 0);
		KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
		KUNIT_EXPECT_STREQ(test, r.text, "");
	}
	KUNIT_EXPECT_EQ(test, sample, HAS_SINK ? 43 : 42);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_boot, 99, BOTH, &r), 0);
	KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
	expect_event(test, &offset_boot, BK_LOG_INFO_ONCE, 42, 1, 1);
	KUNIT_ASSERT_NE(test, offset_boot.line, offset_peer.line);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_peer, 42, BOTH, &r), 0);
	expect_event(test, &offset_peer, BK_LOG_INFO_ONCE, 42, 2, 2);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_boot, 42, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_NOTICE_ONCE);
	expect_event(test, &status_boot, BK_LOG_NOTICE_ONCE, 10, 3, 3);
	KUNIT_EXPECT_EQ(test, o->log->seq, HAS_SINK ? 3U : 0U);
}

static void logging_disabled(struct kunit *test)
{
	struct owner *o = test->priv;
	struct bk_log_result r;
	u16 sample = 42;

	KUNIT_ASSERT_EQ(test, BK_LOG_MESSAGE(o->log, &offset_boot, sample++, 0, &r), 0);
	KUNIT_EXPECT_EQ(test, sample, 42);
	KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
	KUNIT_EXPECT_STREQ(test, r.text, "");
	KUNIT_EXPECT_NULL(test, o->log->once[0]);
	KUNIT_EXPECT_EQ(test, o->seen.count, 0U);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_boot, 42, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.seq, HAS_SINK ? 1U : 0U);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_event, 31, BK_LOG_PRINT, &r), 0);
	KUNIT_EXPECT_FALSE(test, r.traced || r.printed || r.seq);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_reading, 12, BK_LOG_TRACE, &r), 0);
	KUNIT_EXPECT_FALSE(test, r.printed);
	KUNIT_EXPECT_STREQ(test, r.text, "");
	expect_event(test, &offset_reading, BK_LOG_INFO, 12, 2, 2);
}

static void logging_format(struct kunit *test)
{
	char buf[BK_LOG_TEXT], exact[BK_LOG_TEXT];
	int n;

	n = bk_log_format(buf, sizeof(buf), &offset_error, -4095, U32_MAX);
	KUNIT_ASSERT_GT(test, n, 0);
	KUNIT_ASSERT_LT(test, n + 1, (int)sizeof(exact));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "offset.error:"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(buf, "site=6 value=-4095 seq=4294967295"));
	memset(exact, 'X', sizeof(exact));
	KUNIT_EXPECT_EQ(test, bk_log_format(exact, n + 1, &offset_error, -4095, U32_MAX), n);
	KUNIT_EXPECT_STREQ(test, exact, buf);
	KUNIT_EXPECT_EQ(test, exact[n + 1], 'X');
	exact[n] = 'Y';
	KUNIT_EXPECT_EQ(test, bk_log_format(exact, n, &offset_error, -4095, U32_MAX), -ENOSPC);
	KUNIT_EXPECT_EQ(test, exact[n], 'Y');
	KUNIT_EXPECT_STREQ(test, exact, "");
	exact[0] = 'Z';
	KUNIT_EXPECT_EQ(test, bk_log_format(exact, 0, &offset_error, 1, 1), -ENOSPC);
	KUNIT_EXPECT_EQ(test, exact[0], 'Z');
}

static void logging_errors(struct kunit *test)
{
	struct owner *o = test->priv;
	struct bk_log_result r;

	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_error, 16, BOTH, &r), -ENODATA);
	KUNIT_EXPECT_EQ(test, o->log->seq, 0U);
	KUNIT_EXPECT_EQ(test, o->seen.count, 0U);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_error, 0, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.value, -EIO);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_ERRNO);
	if (HAS_PRINT)
		KUNIT_EXPECT_NOT_NULL(test, strstr(r.text, "value=-5 seq=1"));
	expect_event(test, &offset_error, BK_LOG_ERRNO, -EIO, 1, 1);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_error, 17, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.value, -EAGAIN);
	expect_event(test, &status_error, BK_LOG_ERRNO, -EAGAIN, 2, 2);
}

static void logging_condition(struct kunit *test)
{
	struct owner *o = test->priv;
	struct bk_log_result r;

	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_check, 100, BOTH, &r), 0);
	KUNIT_ASSERT_FALSE(test, r.would_warn);
	KUNIT_EXPECT_FALSE(test, r.printed);
	expect_event(test, &offset_check, BK_LOG_WARN_IF, 0, 1, 1);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_check, 101, BOTH, &r), 0);
	KUNIT_EXPECT_TRUE(test, r.would_warn);
	KUNIT_EXPECT_FALSE(test, r.printed);
	expect_event(test, &offset_check, BK_LOG_WARN_IF, 1, 2, 2);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_check, 101, 0, &r), 0);
	KUNIT_EXPECT_FALSE(test, r.would_warn);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_check, 0x8000, 0, &r), 0);
	KUNIT_EXPECT_TRUE(test, r.would_warn);
	KUNIT_EXPECT_FALSE(test, r.printed || r.traced);
}

static void logging_trace_drain(struct kunit *test)
{
	struct owner *o = test->priv;
	struct bk_log_result r;
	u32 next;

	KUNIT_EXPECT_EQ(test, listen(o), HAS_TRACE ? -EALREADY : -ENOSYS);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_event, 0x12ab, BOTH, &r), 0);
	KUNIT_EXPECT_FALSE(test, r.printed);
	KUNIT_EXPECT_EQ(test, r.traced, !!HAS_TRACE);
	expect_event(test, &offset_event, BK_LOG_TRACE_ONLY, 171, 1, 1);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &status_event, 0x12ab, BOTH, &r), 0);
	expect_event(test, &status_event, BK_LOG_TRACE_ONLY, 11, 2, 2);
	KUNIT_ASSERT_EQ(test, detach(o), 0);
	KUNIT_EXPECT_EQ(test, detach(o), 0);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_event, 1, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, o->seen.count, HAS_TRACE ? 2U : 0U);
	if (HAS_TRACE) {
		next = o->log->seq + 1;
		KUNIT_ASSERT_EQ(test, listen(o), 0);
		KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_event, 2, BOTH, &r), 0);
		expect_event(test, &offset_event, BK_LOG_TRACE_ONLY, 2, 3, next);
	}
}

static void logging_wire(struct kunit *test)
{
	struct bk_request req = {
		.op = BK_LOG_ERRNO, .role = BK_LOG_ROLE, .resume = 1, .arg = 4096,
	};
	struct bk_call call = {
		.bus = BK_LOG_DOMAIN, .entry = BK_LOG_DOMAIN, .channel = BK_LOG_ERROR, .pc = 1,
	};
	u64 reply = (u64)BK_LOG_ERRNO << 56 | (u64)BK_LOG_ROLE << 48;

	KUNIT_EXPECT_EQ(test, bk_log_validate(BK_LOG_ERROR, &req), -ERANGE);
	req.arg = 0;
	KUNIT_EXPECT_EQ(test, bk_log_validate(BK_LOG_ERROR, &req), -ERANGE);
	req.arg = 5;
	KUNIT_EXPECT_EQ(test, bk_log_validate(BK_LOG_SAMPLE, &req), -EPROTO);
	req.role--;
	KUNIT_EXPECT_EQ(test, bk_log_validate(BK_LOG_ERROR, &req), -EPROTO);
	req.role++;
	req.saved = 1;
	KUNIT_EXPECT_EQ(test, bk_log_validate(BK_LOG_ERROR, &req), -EPROTO);
	req.saved = 0;
	req.resume = 2;
	KUNIT_EXPECT_EQ(test, bk_log_validate(BK_LOG_ERROR, &req), -EPROTO);
	req.resume = 1;
	KUNIT_EXPECT_EQ(test, bk_offset_log_v1(bk_event(&call) | 1, reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_status_log_v1(bk_event(&call) | 1, reply), 0ULL);
	req.op = BK_LOG_WARN_IF;
	KUNIT_EXPECT_EQ(test, bk_log_validate(BK_LOG_CONDITION, &req), -ERANGE);
	KUNIT_EXPECT_EQ(test, bk_offset_log_v1(bk_event(&call), reply | 1), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_status_log_v1(bk_event(&call), reply ^ BIT_ULL(56)), 0ULL);
	call.bus--;
	KUNIT_EXPECT_EQ(test, bk_offset_log_v1(bk_event(&call), reply), 0ULL);
}

static void logging_teardown(struct kunit *test)
{
	struct owner *o = test->priv;
	struct bk_log_result r;
	struct bk_log *alias = bk_log_get(o->log);

	/* No fatal assertion before the retained reference is released. */
	KUNIT_EXPECT_EQ(test, kref_read(&alias->refs), 2U);
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &offset_boot, 42, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, bk_log_emit(alias, &status_reading, 31, BOTH, &r), 0);
	expect_event(test, &status_reading, BK_LOG_NOTICE, 15, 2, 2);
	KUNIT_EXPECT_EQ(test, owner_stop(o, &offset_stop, &r), 0);
	expect_event(test, &offset_stop, BK_LOG_EXIT, 42, 3, 3);
	KUNIT_EXPECT_FALSE(test, o->listening);
	KUNIT_EXPECT_EQ(test, kref_read(&alias->refs), 1U);
	KUNIT_EXPECT_EQ(test, bk_log_emit(alias, &status_reading, 0, BOTH, &r), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, bk_log_emit(alias, &offset_stop, 42, BOTH, &r), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, alias->seq, HAS_SINK ? 3U : 0U);
	KUNIT_EXPECT_EQ(test, bk_log_put(alias), 1);
}

static int shared_start(struct bk_log *log, u64 sinks, u32 *sample,
			struct bk_log_result *r)
{
	return BK_LOG_ONCE(log, offset, shared, 13, (*sample)++, sinks, r);
}

static void logging_shared_once(struct kunit *test)
{
	static bool exercised;
	struct owner *o = test->priv;
	struct bk_log *peer;
	struct bk_log_result r;
	u32 sample = 42, line;

	if (exercised) {
		KUNIT_EXPECT_EQ(test, shared_start(o->log, BOTH, &sample, &r), 0);
		KUNIT_EXPECT_EQ(test, sample, 42U);
		KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
		KUNIT_EXPECT_EQ(test, o->seen.count, 0U);
		return;
	}
	peer = bk_log_new();
	KUNIT_ASSERT_NOT_NULL(test, peer);
	/* Keep both owners live until the last nonfatal assertion. */
	KUNIT_EXPECT_EQ(test, shared_start(o->log, BOTH | BIT(2), &sample, &r), -EINVAL);
	KUNIT_EXPECT_EQ(test, shared_start(o->log, 0, &sample, &r), 0);
	KUNIT_EXPECT_EQ(test, sample, 42U);
	o->log->seq = U32_MAX;
	KUNIT_EXPECT_EQ(test, shared_start(o->log, BOTH, &sample, &r),
			HAS_SINK ? -EOVERFLOW : 0);
	KUNIT_EXPECT_FALSE(test, r.printed || r.traced);
	o->log->seq = 0;
	sample = 42;
	KUNIT_EXPECT_EQ(test, shared_start(o->log, BK_LOG_TRACE, &sample, &r), 0);
	KUNIT_EXPECT_EQ(test, r.traced, !!HAS_TRACE);
	KUNIT_EXPECT_FALSE(test, r.printed);
	line = o->seen.line;
	if (HAS_TRACE) {
		KUNIT_EXPECT_EQ(test, o->seen.site, 13U);
		KUNIT_EXPECT_EQ(test, o->seen.value, 42);
		KUNIT_EXPECT_GT(test, line, 0U);
	}
	KUNIT_EXPECT_EQ(test, shared_start(peer, BOTH, &sample, &r), 0);
	KUNIT_EXPECT_EQ(test, r.printed, !!HAS_PRINT);
	KUNIT_EXPECT_FALSE(test, r.traced);
	KUNIT_EXPECT_EQ(test, shared_start(o->log, BOTH, &sample, &r), 0);
	KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
	KUNIT_EXPECT_EQ(test, sample, 42U + HAS_TRACE + HAS_PRINT);
	KUNIT_EXPECT_EQ(test, o->seen.count, HAS_TRACE ? 1U : 0U);
	KUNIT_EXPECT_EQ(test, peer->seq, HAS_PRINT ? 1U : 0U);
	KUNIT_EXPECT_EQ(test, BK_LOG_ONCE(o->log, offset, shared, 14, sample++, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.printed, !!HAS_PRINT);
	KUNIT_EXPECT_EQ(test, r.traced, !!HAS_TRACE);
	if (HAS_TRACE) {
		KUNIT_EXPECT_EQ(test, o->seen.site, 14U);
		KUNIT_EXPECT_NE(test, o->seen.line, line);
		KUNIT_EXPECT_EQ(test, o->seen.count, 2U);
	}
	KUNIT_EXPECT_NULL(test, o->log->once[0]);
	KUNIT_EXPECT_NULL(test, peer->once[0]);
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &offset_boot, 42, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.printed || r.traced, !!HAS_SINK);
	KUNIT_EXPECT_EQ(test, bk_log_emit(peer, &offset_boot, 42, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.printed || r.traced, !!HAS_SINK);
	KUNIT_EXPECT_EQ(test, bk_log_put(peer), 1);
	exercised = true;
}

static void logging_bounds(struct kunit *test)
{
	static const struct bk_log_site sites[] = {
#define SLOT(n) { "offset.slot" #n, 20 + (n), __LINE__, BK_LOG_START, offset_decide }
		SLOT(0), SLOT(1), SLOT(2), SLOT(3), SLOT(4),
		SLOT(5), SLOT(6), SLOT(7), SLOT(8),
#undef SLOT
	};
	struct owner *o = test->priv;
	struct bk_log_result r;
	int i;

	for (i = 0; i < 8; ++i) {
		KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &sites[i], i, BOTH, &r), 0);
		KUNIT_EXPECT_EQ(test, r.seq, HAS_SINK ? i + 1 : 0);
	}
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &sites[8], 8, BOTH, &r),
			HAS_SINK ? -ENOSPC : 0);
	KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &sites[7], 9, BOTH, &r), 0);
	KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
	KUNIT_EXPECT_EQ(test, o->log->seq, HAS_SINK ? 8U : 0U);
	KUNIT_EXPECT_EQ(test, o->seen.count, HAS_TRACE ? 8U : 0U);
}

static void logging_denials(struct kunit *test)
{
	static const struct bk_log_site oversized = {
		.name = "offset.abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz"
			"abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz",
		.id = 29, .line = __LINE__, .channel = BK_LOG_START, .decide = offset_decide,
	};
	struct owner *o = test->priv;
	struct bk_log_result r;
	u32 sample = 42;

	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &offset_boot, 1, BIT(2), &r), -EINVAL);
	KUNIT_EXPECT_EQ(test, BK_LOG_MESSAGE(o->log, &offset_boot, sample++,
					    BOTH | BIT_ULL(40), &r), -EINVAL);
	KUNIT_EXPECT_EQ(test, sample, 42U);
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &offset_boot, 65536, BOTH, &r), -ERANGE);
	KUNIT_EXPECT_EQ(test, BK_LOG_MESSAGE(o->log, &offset_boot, -1, BOTH, &r),
			HAS_SINK ? -ERANGE : 0);
	if (HAS_PRINT) {
		KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &oversized, 1, BOTH, &r), -ENOSPC);
		KUNIT_EXPECT_STREQ(test, r.text, "");
		KUNIT_EXPECT_FALSE(test, r.printed || r.traced || r.seq);
	}
	KUNIT_EXPECT_NULL(test, o->log->once[0]);
	KUNIT_EXPECT_EQ(test, o->log->seq, 0U);
	o->log->seq = U32_MAX - 1;
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_reading, 1, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.seq, HAS_SINK ? U32_MAX : 0U);
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &offset_boot, 1, BOTH, &r),
			HAS_SINK ? -EOVERFLOW : 0);
	KUNIT_EXPECT_NULL(test, o->log->once[0]);
	KUNIT_EXPECT_EQ(test, o->log->seq, HAS_SINK ? U32_MAX : U32_MAX - 1);
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &offset_stop, 42, BOTH | BIT(2), &r),
			-EINVAL);
	KUNIT_EXPECT_TRUE(test, o->log->closed);
	KUNIT_EXPECT_EQ(test, bk_log_emit(o->log, &offset_reading, 1, BOTH, &r), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, o->seen.count, HAS_TRACE ? 1U : 0U);
}

static void logging_lifecycle(struct kunit *test)
{
	struct owner *o = test->priv;
	struct bk_log_result r;

	KUNIT_ASSERT_EQ(test, offset_loaded.id, 100U);
	KUNIT_ASSERT_EQ(test, status_unloaded.id, 101U);
	KUNIT_ASSERT_EQ(test, bk_log_emit(o->log, &offset_loaded, 42, BOTH, &r), 0);
	KUNIT_EXPECT_EQ(test, r.printed, !!HAS_PRINT);
	KUNIT_EXPECT_EQ(test, r.traced, !!HAS_TRACE);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_INFO_ONCE);
	KUNIT_EXPECT_EQ(test, r.value, 42);
	KUNIT_EXPECT_EQ(test, r.seq, HAS_SINK ? 1U : 0U);
	expect_event(test, &offset_loaded, BK_LOG_INFO_ONCE, 42, 1, 1);
	KUNIT_ASSERT_EQ(test, owner_stop(o, &status_unloaded, &r), 0);
	KUNIT_ASSERT_FALSE(test, o->listening);
	KUNIT_EXPECT_EQ(test, r.printed, !!HAS_PRINT);
	KUNIT_EXPECT_EQ(test, r.traced, !!HAS_TRACE);
	KUNIT_EXPECT_EQ(test, r.op, BK_LOG_EXIT);
	KUNIT_EXPECT_EQ(test, r.value, 10);
	KUNIT_EXPECT_EQ(test, r.seq, HAS_SINK ? 2U : 0U);
	expect_event(test, &status_unloaded, BK_LOG_EXIT, 10, 2, 2);
}

static struct kunit_case logging_cases[] = {
	KUNIT_CASE(logging_levels),
	KUNIT_CASE(logging_once),
	KUNIT_CASE(logging_shared_once),
	KUNIT_CASE(logging_disabled),
	KUNIT_CASE(logging_format),
	KUNIT_CASE(logging_errors),
	KUNIT_CASE(logging_condition),
	KUNIT_CASE(logging_trace_drain),
	KUNIT_CASE(logging_wire),
	KUNIT_CASE(logging_bounds),
	KUNIT_CASE(logging_denials),
	KUNIT_CASE(logging_lifecycle),
	KUNIT_CASE(logging_teardown),
	{}
};

static struct kunit_suite logging_suite = {
	.name = "blood-logging",
	.init = logging_init,
	.test_cases = logging_cases,
};
kunit_test_suite(logging_suite);

#ifdef CONFIG_SAMPLE_BLOOD_LIFE_LOG_KUNIT_TEST
#include "life_samples.h"
#endif

MODULE_DESCRIPTION("Blood typed logging and tracepoint fixtures");
MODULE_LICENSE("GPL");
