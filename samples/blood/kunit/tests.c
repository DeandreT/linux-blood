// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the linked Blood policy and the synchronous v1 runner. */
#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/blood/abi.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/module.h>

extern u64 bk_kunit_step_v1(u64 event, u64 reply);

#define UNTOUCHED	0x12345678
#define READ_WORD	0x3004010000000029ULL
#define CORRECTION	0x91a2b30000abc123ULL
#define FINISH_ZERO	0x0100000000000000ULL

struct sensor {
	int sample;
	int correction;
	int publish;
	unsigned int dispatches;
	unsigned int operations;
};

/* Each fixture is bound to one invocation. Count only authorized operations. */
static int sensor_dispatch(struct sensor *s, const struct bk_call *call,
			   const struct bk_request *req)
{
	s->dispatches++;
	if (call->bus != BK_BUS_I2C || call->channel)
		return -EPROTO;

	if (!s->operations && !call->pc && !call->saved && !call->reply) {
		if (call->entry == BK_ENTRY_PROBE &&
		    bk_match(req, BK_OP_PUBLISH_TEMP, BK_ROLE_TEMP, 1, 0)) {
			s->operations++;
			return s->publish;
		}
		if (call->entry == BK_ENTRY_READ_TEMP &&
		    bk_match(req, BK_OP_SMBUS_READ_WORD, BK_ROLE_I2C, 1, 0x29)) {
			s->operations++;
			return s->sample;
		}
		return -EPROTO;
	}

	if (call->entry == BK_ENTRY_PROBE && s->operations == 1 &&
	    call->pc == 1 && !call->saved && call->reply == 0x4005000000000000ULL &&
	    req->op == BK_OP_FINISH && !bk_value(req))
		return 0;

	if (call->entry != BK_ENTRY_READ_TEMP || (unsigned int)s->sample > U16_MAX)
		return -EPROTO;
	if (s->operations == 1 && call->pc == 1 && !call->saved &&
	    call->reply == (0x3004000000000000ULL | s->sample) &&
	    req->op == 0x91 && req->role == 0xa2 && req->resume == 0xb3 &&
	    req->saved == s->sample && req->arg == 0xabc123) {
		s->operations++;
		return s->correction;
	}
	if (s->operations == 2 && call->pc == 0xb3 && call->saved == s->sample &&
	    (unsigned int)s->correction <= U8_MAX &&
	    call->reply == (0x91a2000000000000ULL | s->correction) &&
	    req->op == BK_OP_FINISH && bk_value(req) >= -32768 && bk_value(req) <= 33022)
		return 0;
	return -EPROTO;
}

BK_DEFINE_RUNNER(sensor_run, bk_kunit_step_v1, sensor_dispatch, struct sensor)

static void bk_wire_test(struct kunit *test)
{
	struct bk_call call = { .entry = BK_ENTRY_READ_TEMP, .bus = BK_BUS_I2C };
	struct bk_request req;
	u64 word;

	KUNIT_EXPECT_EQ(test, bk_event(&call), 0x0102020000000000ULL);
	word = bk_kunit_step_v1(bk_event(&call), 0);
	KUNIT_ASSERT_EQ(test, word, READ_WORD);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	bk_resume(&call, &req, 0xfedc);
	KUNIT_EXPECT_EQ(test, call.reply, 0x300400000000fedcULL);
	word = bk_kunit_step_v1(bk_event(&call), call.reply);
	KUNIT_ASSERT_EQ(test, word, 0x91a2b3fedcabc123ULL);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	bk_resume(&call, &req, 1);
	KUNIT_EXPECT_EQ(test, bk_event(&call), 0x01020200b3fedc00ULL);
	KUNIT_EXPECT_EQ(test, call.reply, 0x91a2000000000001ULL);
	word = bk_kunit_step_v1(bk_event(&call), call.reply);
	KUNIT_ASSERT_EQ(test, word, 0x0100000000fffeddULL);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	KUNIT_EXPECT_EQ(test, bk_value(&req), -291);

	KUNIT_ASSERT_EQ(test, bk_decode(FINISH_ZERO | 0x800000, &req), 0);
	KUNIT_EXPECT_EQ(test, bk_value(&req), -8388608);
	KUNIT_ASSERT_EQ(test, bk_decode(FINISH_ZERO | 0x7fffff, &req), 0);
	KUNIT_EXPECT_EQ(test, bk_value(&req), 8388607);
	KUNIT_EXPECT_EQ(test, bk_kunit_step_v1(bk_event(&call) ^ BIT_ULL(56), call.reply), 0);
	KUNIT_EXPECT_EQ(test, bk_kunit_step_v1(bk_event(&call) | 1, call.reply), 0);
	KUNIT_EXPECT_EQ(test, bk_kunit_step_v1(bk_event(&call), call.reply ^ BIT_ULL(48)), 0);
	KUNIT_EXPECT_EQ(test, bk_kunit_step_v1(bk_event(&call), call.reply | BIT_ULL(32)), 0);
}

static void bk_temperature_test(struct kunit *test)
{
	static const struct {
		int sample, correction, expected;
	} cases[] = {
		{ 0, 0, 0 }, { 0x61a8, 0, 25000 }, { 0xffff, 0, -1 },
		{ 0x8000, 0, -32768 }, { 0x7fff, 255, 33022 }, { 0xffff, 2, 1 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct sensor s = { .sample = cases[i].sample, .correction = cases[i].correction };
		s32 value = UNTOUCHED;

		KUNIT_ASSERT_EQ(test, sensor_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &value), 0);
		KUNIT_EXPECT_EQ(test, value, cases[i].expected);
		KUNIT_EXPECT_EQ(test, s.operations, 2);
		KUNIT_EXPECT_EQ(test, s.dispatches, 3);
	}
}

/* Suspend two reads after the word transfer and complete them in reverse. */
static void bk_interleave_test(struct kunit *test)
{
	struct bk_call a = { .entry = BK_ENTRY_READ_TEMP, .bus = BK_BUS_I2C };
	struct bk_call b = a;
	struct bk_request req;
	u64 word;

	word = bk_kunit_step_v1(bk_event(&a), 0);
	KUNIT_ASSERT_EQ(test, word, READ_WORD);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	bk_resume(&a, &req, 0xfffe);
	word = bk_kunit_step_v1(bk_event(&a), a.reply);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	bk_resume(&a, &req, 1);

	word = bk_kunit_step_v1(bk_event(&b), 0);
	KUNIT_ASSERT_EQ(test, word, READ_WORD);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	bk_resume(&b, &req, 1000);
	word = bk_kunit_step_v1(bk_event(&b), b.reply);
	KUNIT_ASSERT_EQ(test, bk_decode(word, &req), 0);
	bk_resume(&b, &req, 23);

	KUNIT_EXPECT_EQ(test, bk_kunit_step_v1(bk_event(&b), b.reply), FINISH_ZERO | 1023);
	KUNIT_EXPECT_EQ(test, bk_kunit_step_v1(bk_event(&a), a.reply), FINISH_ZERO | 0xffffff);
}

static void bk_probe_test(struct kunit *test)
{
	struct sensor s = {};
	s32 value = UNTOUCHED;

	KUNIT_ASSERT_EQ(test, sensor_run(&s, BK_ENTRY_PROBE, BK_BUS_I2C, 0, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0);
	KUNIT_EXPECT_EQ(test, s.operations, 1);
	KUNIT_EXPECT_EQ(test, s.dispatches, 2);

	s = (struct sensor){ .publish = -EPROBE_DEFER };
	value = UNTOUCHED;
	KUNIT_EXPECT_EQ(test, sensor_run(&s, BK_ENTRY_PROBE, BK_BUS_I2C, 0, &value),
			-EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, value, UNTOUCHED);
	KUNIT_EXPECT_EQ(test, s.dispatches, 1);
	/* The runner latches errors, so also inspect Blood's response directly. */
	KUNIT_EXPECT_EQ(test, bk_kunit_step_v1(0x0101020001000000ULL, 0x40050000fffffdfbULL),
			0x0200000000000205ULL);
}

static void bk_error_test(struct kunit *test)
{
	static const struct {
		int sample, correction, error;
		unsigned int operations;
	} cases[] = {
		{ -EIO, 0, -EIO, 1 }, { 65536, 0, -ERANGE, 1 },
		{ 42, -ENODEV, -ENODEV, 2 }, { 42, 256, -ERANGE, 2 },
		{ -4096, 0, -EPROTO, 1 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct sensor s = { .sample = cases[i].sample, .correction = cases[i].correction };
		s32 value = UNTOUCHED;

		KUNIT_EXPECT_EQ(test, sensor_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &value),
				cases[i].error);
		KUNIT_EXPECT_EQ(test, s.operations, cases[i].operations);
		KUNIT_EXPECT_EQ(test, s.dispatches, s.operations);
		KUNIT_EXPECT_EQ(test, value, UNTOUCHED);
	}
	KUNIT_EXPECT_EQ(test, bk_kunit_step_v1(0x01020200b3002a00ULL, 0x91a20000ffffffedULL),
			0x0200000000000013ULL);
}

/* Only the C fault injector sees this per-test script. No sensor is stored here. */
struct script {
	u64 first;
	u64 next;
	u64 last_event;
	u64 last_reply;
	unsigned int calls;
};

static u64 scripted_step(u64 event, u64 reply)
{
	struct script *script = kunit_get_current_test()->priv;

	script->last_event = event;
	script->last_reply = reply;
	return ++script->calls == 1 ? script->first : script->next;
}

BK_DEFINE_RUNNER(scripted_run, scripted_step, sensor_dispatch, struct sensor)

static void bk_forbidden_test(struct kunit *test)
{
	static const u64 forbidden[] = {
		READ_WORD ^ BIT_ULL(48), /* role */
		READ_WORD ^ BIT_ULL(41), /* resume */
		READ_WORD | BIT_ULL(24), /* scratch */
		READ_WORD ^ 1, /* register */
		0x2003010000000029ULL, /* SPI */
		0x4005010000000000ULL, /* publish during read */
		CORRECTION, FINISH_ZERO,
	};
	struct script script;
	struct sensor s = {};
	s32 value = UNTOUCHED;
	unsigned int i;

	test->priv = &script;
	for (i = 0; i < ARRAY_SIZE(forbidden); i++) {
		script = (struct script){ .first = forbidden[i] };
		KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &value),
				-EPROTO);
		/* A rejected Finish is already terminal; only I/O gets a reply. */
		KUNIT_EXPECT_EQ(test, script.calls, forbidden[i] == FINISH_ZERO ? 1 : 2);
		KUNIT_EXPECT_EQ(test, s.operations, 0);
	}
	script = (struct script){ .first = READ_WORD };
	KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_SPI, 0, &value), -EPROTO);
	script = (struct script){ .first = READ_WORD };
	KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_PROBE, BK_BUS_I2C, 0, &value), -EPROTO);
	KUNIT_EXPECT_EQ(test, s.operations, 0);

	script = (struct script){ .first = READ_WORD, .next = READ_WORD };
	KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &value), -EPROTO);
	KUNIT_EXPECT_EQ(test, s.operations, 1);
	KUNIT_EXPECT_EQ(test, value, UNTOUCHED);
	test->priv = NULL;
}

static void bk_malformed_test(struct kunit *test)
{
	static const u64 malformed[] = {
		0, 0x0f04010000000029ULL, 0x3000010000000029ULL, 0x3004000000000029ULL,
		FINISH_ZERO | BIT_ULL(48), FINISH_ZERO | BIT_ULL(40), FINISH_ZERO | BIT_ULL(24),
		0x0200000000000000ULL, 0x0200000000001000ULL, 0x0200000001000001ULL,
	};
	struct sensor s = {};
	struct script script = {};
	s32 value = UNTOUCHED;
	unsigned int i;

	test->priv = &script;
	KUNIT_EXPECT_EQ(test, scripted_run(&s, 0, BK_BUS_I2C, 0, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_PROBE, 0, 0, &value), -EINVAL);
	KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_PROBE, BK_BUS_I2C, 0, NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, script.calls, 0);
	for (i = 0; i < ARRAY_SIZE(malformed); i++) {
		script = (struct script){ .first = malformed[i] };
		KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &value),
				-EPROTO);
		KUNIT_EXPECT_EQ(test, script.calls, 1);
	}
	script = (struct script){ .first = 0x020000000000000bULL };
	KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &value), -EAGAIN);
	KUNIT_EXPECT_EQ(test, script.calls, 1);
	KUNIT_EXPECT_EQ(test, sensor_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0x80, &value), -EPROTO);
	KUNIT_EXPECT_EQ(test, s.dispatches, 0);
	KUNIT_EXPECT_EQ(test, value, UNTOUCHED);
	test->priv = NULL;
}

static void bk_ignored_error_test(struct kunit *test)
{
	static const u64 responses[] = { FINISH_ZERO, READ_WORD, 0x0200000000000005ULL, 0 };
	struct script script;
	unsigned int i;

	test->priv = &script;
	for (i = 0; i < ARRAY_SIZE(responses); i++) {
		struct sensor s = { .sample = -EPROBE_DEFER };
		s32 value = UNTOUCHED;

		script = (struct script){ .first = READ_WORD, .next = responses[i] };
		KUNIT_EXPECT_EQ(test, scripted_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &value),
				-EPROBE_DEFER);
		KUNIT_EXPECT_EQ(test, script.calls, 2);
		KUNIT_EXPECT_EQ(test, script.last_event, 0x0102020001000000ULL);
		KUNIT_EXPECT_EQ(test, script.last_reply, 0x30040000fffffdfbULL);
		KUNIT_EXPECT_EQ(test, s.dispatches, 1);
		KUNIT_EXPECT_EQ(test, value, UNTOUCHED);
	}
	test->priv = NULL;
}

/* A separate fixture allows repeated reads and returns their count as data. */
static int count_dispatch(struct sensor *s, const struct bk_call *call,
			  const struct bk_request *req)
{
	s->dispatches++;
	if (call->entry != BK_ENTRY_READ_TEMP || call->bus != BK_BUS_I2C ||
	    call->channel > 1 || call->pc != !!s->operations || call->saved)
		return -EPROTO;
	if (bk_match(req, BK_OP_SMBUS_READ_WORD, BK_ROLE_I2C, 1, 0x29))
		return ++s->operations;
	if (req->op == BK_OP_FINISH && s->operations == 7 && !bk_value(req))
		return 0;
	return -EPROTO;
}

static u64 count_step(u64 event, u64 reply)
{
	if ((u8)(event >> 32) && (u32)reply == 7)
		return FINISH_ZERO;
	return READ_WORD;
}

BK_DEFINE_RUNNER(count_run, count_step, count_dispatch, struct sensor)

static void bk_budget_test(struct kunit *test)
{
	struct sensor s = {};
	s32 value = UNTOUCHED;

	KUNIT_EXPECT_EQ(test, BK_MAX_STEPS, 8);
	KUNIT_EXPECT_EQ(test, count_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 0, &value), -ELOOP);
	KUNIT_EXPECT_EQ(test, s.operations, 7);
	KUNIT_EXPECT_EQ(test, s.dispatches, 7);
	KUNIT_EXPECT_EQ(test, value, UNTOUCHED);

	s = (struct sensor){};
	KUNIT_EXPECT_EQ(test, count_run(&s, BK_ENTRY_READ_TEMP, BK_BUS_I2C, 1, &value), 0);
	KUNIT_EXPECT_EQ(test, s.operations, 7);
	KUNIT_EXPECT_EQ(test, s.dispatches, 8);
	KUNIT_EXPECT_EQ(test, value, 0);
}

static struct kunit_case bk_cases[] = {
	KUNIT_CASE(bk_wire_test),
	KUNIT_CASE(bk_temperature_test),
	KUNIT_CASE(bk_interleave_test),
	KUNIT_CASE(bk_probe_test),
	KUNIT_CASE(bk_error_test),
	KUNIT_CASE(bk_forbidden_test),
	KUNIT_CASE(bk_malformed_test),
	KUNIT_CASE(bk_ignored_error_test),
	KUNIT_CASE(bk_budget_test),
	{}
};

static struct kunit_suite bk_suite = {
	.name = "blood-v1",
	.test_cases = bk_cases,
};
kunit_test_suite(bk_suite);

MODULE_LICENSE("GPL");
