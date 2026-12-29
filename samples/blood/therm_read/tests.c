// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/blood/abi.h>
#include <linux/blood/tcg_guest.h>
#include <linux/limits.h>
#include <linux/module.h>

/* One serialized owner per case. No device pointers or callbacks. */
struct therm {
	bool revoked;
	int ready, word;
	unsigned int polls, reads;
};

static int therm_dispatch(struct therm *t, const struct bk_call *call,
			  const struct bk_request *req);

#include THERM_HEADER

static u64 reply_for(u8 op, u8 role, u16 result)
{
	return (u64)op << 56 | (u64)role << 48 | result;
}

static int therm_dispatch(struct therm *t, const struct bk_call *call,
			  const struct bk_request *req)
{
	if (t->revoked)
		return -ENODEV;
	if (call->entry != BK_ENTRY_READ_TEMP || call->bus != BK_BUS_SPI ||
	    call->channel || call->saved)
		return -EPROTO;

	switch (call->pc) {
	case 0:
		if (call->reply || !bk_match(req, BK_OP_GPIO_GET, BK_ROLE_READY, 1, 0))
			return -EPROTO;
		t->polls++;
		return t->ready > 1 ? -EPROTO : t->ready;
	case 1:
		if (call->reply != reply_for(BK_OP_GPIO_GET, BK_ROLE_READY, 1) ||
		    !bk_match(req, BK_OP_SPI_READ_BE16, BK_ROLE_SPI, 2, THERM_COMMAND))
			return -EPROTO;
		t->reads++;
		return t->word > U16_MAX ? -EPROTO : t->word;
	case 2:
		if (call->reply != reply_for(BK_OP_SPI_READ_BE16, BK_ROLE_SPI,
					     (u16)call->reply) ||
		    !bk_match(req, BK_OP_FINISH, 0, 0, req->arg) ||
		    bk_value(req) < -40000 || bk_value(req) > 125000)
			return -EPROTO;
		return 0;
	default:
		return -EPROTO;
	}
}

/* The only runner call site. Never forward an author-selected entry. */
static int therm_read(struct therm *t, s32 *out)
{
	if (t->revoked)
		return -ENODEV;
	return therm_steps(t, BK_ENTRY_READ_TEMP, BK_BUS_SPI, 0, out);
}

static void expect_read(struct kunit *test, int ready, int word, int err, int value)
{
	struct therm t = { .ready = ready, .word = word };
	s32 out = S32_MAX;

	KUNIT_EXPECT_EQ(test, therm_read(&t, &out), err);
	KUNIT_EXPECT_EQ(test, out, err ? S32_MAX : value);
	KUNIT_EXPECT_EQ(test, t.polls, 1U);
	KUNIT_EXPECT_EQ(test, t.reads, ready == 1 ? 1U : 0U);
}

static void therm_conversion(struct kunit *test)
{
#if THERM_COMMAND == 1
	expect_read(test, 1, 0x09c4, 0, 25000);
	expect_read(test, 1, 0xffff, 0, -10);
	expect_read(test, 1, 0xf060, 0, -40000);
	expect_read(test, 1, 0x30d4, 0, 125000);
	expect_read(test, 1, 0xf05f, -ERANGE, 0);
	expect_read(test, 1, 0x30d5, -ERANGE, 0);
#elif THERM_COMMAND == 2
	expect_read(test, 1, 0x0c80, 0, 25000);
	expect_read(test, 1, 0xfff0, 0, -125);
	expect_read(test, 1, 0xec00, 0, -40000);
	expect_read(test, 1, 0x3e80, 0, 125000);
	expect_read(test, 1, 0xebf0, -ERANGE, 0);
	expect_read(test, 1, 0x3e90, -ERANGE, 0);
	expect_read(test, 1, 0xffff, -EPROTO, 0);
	expect_read(test, 1, 0x8001, -EIO, 0);
#else
#error "Unsupported thermometer command"
#endif
}

static void therm_errors(struct kunit *test)
{
	expect_read(test, 0, -EREMOTEIO, -EAGAIN, 0);
	expect_read(test, -EIO, -EREMOTEIO, -EIO, 0);
	expect_read(test, 2, 0, -EPROTO, 0);
	expect_read(test, 1, -EREMOTEIO, -EREMOTEIO, 0);
	expect_read(test, 1, 65536, -EPROTO, 0);
}

static void therm_revoke(struct kunit *test)
{
	struct therm t = { .ready = 1 };
	s32 out = S32_MAX;

	KUNIT_ASSERT_EQ(test, therm_read(&t, &out), 0);
	KUNIT_EXPECT_EQ(test, out, 0);
	t.revoked = true;
	out = S32_MAX;
	KUNIT_EXPECT_EQ(test, therm_read(&t, &out), -ENODEV);
	KUNIT_EXPECT_EQ(test, out, S32_MAX);
	KUNIT_EXPECT_EQ(test, t.polls, 1U);
	KUNIT_EXPECT_EQ(test, t.reads, 1U);
}

/* Inject malformed edges only into the private dispatcher. */
static void therm_refusals(struct kunit *test)
{
	struct therm t = { .ready = 1 };
	struct bk_call c = { .entry = BK_ENTRY_READ_TEMP, .bus = BK_BUS_SPI, .pc = 1,
			     .reply = reply_for(BK_OP_GPIO_GET, BK_ROLE_READY, 1) };
	struct bk_request r = { .op = BK_OP_SPI_READ_BE16, .role = BK_ROLE_SPI,
				.resume = 2, .arg = THERM_COMMAND };

	r.arg = 3 - THERM_COMMAND;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	r.arg = THERM_COMMAND;
	r.role = BK_ROLE_READY;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	r.role = BK_ROLE_SPI;
	r.resume = 1;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	r.resume = 2;
	r.saved = 1;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	r.saved = 0;
	c.saved = 1;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	c.saved = 0;
	c.entry = BK_ENTRY_WORK;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	c.entry = BK_ENTRY_READ_TEMP;
	c.channel = 1;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	c.channel = 0;
	c.bus = 0;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	c.bus = BK_BUS_SPI;
	c.reply ^= BIT_ULL(32);
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	c.reply ^= BIT_ULL(32);
	c.pc = 0;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	c.pc = 1;
	r = (struct bk_request){ .op = BK_OP_FINISH };
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	c.pc = 2;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	c.reply = reply_for(BK_OP_SPI_READ_BE16, BK_ROLE_SPI, 0);
	r.arg = 125001;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	r.arg = (-40001) & 0xffffff;
	KUNIT_EXPECT_EQ(test, therm_dispatch(&t, &c, &r), -EPROTO);
	KUNIT_EXPECT_EQ(test, t.polls, 0U);
	KUNIT_EXPECT_EQ(test, t.reads, 0U);
}

static int therm_init(struct kunit *test)
{
	return bk_tcg_guest() ? 0 : -EOPNOTSUPP;
}

static struct kunit_case therm_cases[] = {
	KUNIT_CASE(therm_conversion),
	KUNIT_CASE(therm_errors),
	KUNIT_CASE(therm_revoke),
	KUNIT_CASE(therm_refusals),
	{}
};

static struct kunit_suite therm_suite = {
	.name = "blood-therm-read",
	.init = therm_init,
	.test_cases = therm_cases,
};
kunit_test_suite(therm_suite);
MODULE_LICENSE("GPL");
