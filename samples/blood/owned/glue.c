// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/owned.h>
#include <linux/module.h>

#define OWN_BUS		0xc0
#define OWN_INIT	0xc0
#define OWN_SAMPLE	0xc1
#define OWN_EXIT	0xc2

static struct bk_owned numbers;
static unsigned int selection = 1;
static bool reverse;
module_param(selection, uint, 0444);
module_param(reverse, bool, 0444);
MODULE_PARM_DESC(selection, "Select the first (0) or last (1) element");
MODULE_PARM_DESC(reverse, "Invert the selected end");

extern u64 bk_owned_step_v1(u64 event, u64 reply);

static int numbers_dispatch(struct bk_grant *grant, const struct bk_call *call,
			    const struct bk_request *req)
{
	static const u8 setup[] = {
		BK_OWN_VECTOR, BK_OWN_APPEND, BK_OWN_RESERVE, BK_OWN_APPEND, BK_OWN_APPEND,
	};
	u8 op;

	if (call->bus != OWN_BUS || call->saved || call->channel > 1)
		return -EPROTO;
	switch (call->entry) {
	case OWN_INIT:
		if (call->channel)
			return -EPROTO;
		if (call->pc == ARRAY_SIZE(setup))
			return req->op == BK_OP_FINISH && !req->arg ? 0 : -EPROTO;
		if (call->pc > ARRAY_SIZE(setup))
			return -EPROTO;
		op = setup[call->pc];
		if ((op == BK_OWN_VECTOR || op == BK_OWN_RESERVE) && req->arg > 3)
			return -ERANGE;
		break;
	case OWN_SAMPLE:
		if (call->pc == 1)
			return req->op == BK_OP_FINISH && req->arg == (u32)call->reply ?
				0 : -EPROTO;
		if (call->pc || (req->arg != 0 && req->arg != 2))
			return -EPROTO;
		op = BK_OWN_READ;
		break;
	case OWN_EXIT:
		if (call->channel)
			return -EPROTO;
		if (call->pc == 1)
			return req->op == BK_OP_FINISH && !req->arg ? 0 : -EPROTO;
		if (call->pc)
			return -EPROTO;
		op = BK_OWN_RELEASE;
		break;
	default:
		return -EPROTO;
	}
	if (!bk_match(req, op, BK_ROLE_OWNED, call->pc + 1, req->arg))
		return -EPROTO;
	return bk_owned_apply(&numbers, grant, req);
}

BK_DEFINE_RUNNER(numbers_run, bk_owned_step_v1, numbers_dispatch, struct bk_grant)

static int numbers_call(u8 entry, u8 channel, unsigned long rights, s32 *value)
{
	struct bk_grant grant;
	int ret;

	guard(mutex)(&numbers.lock);
	ret = bk_owned_begin(&numbers, &grant, rights);
	if (ret)
		return ret;
	ret = numbers_run(&grant, entry, OWN_BUS, channel, value);
	return bk_owned_end(&numbers, &grant, ret);
}

static int __init numbers_init(void)
{
	s32 value;
	int ret;

	if (selection > 1)
		return -EINVAL;
	bk_owned_init(&numbers);
	ret = numbers_call(OWN_INIT, 0, BK_OWN_ALLOW(BK_OWN_VECTOR) |
			   BK_OWN_ALLOW(BK_OWN_APPEND) | BK_OWN_ALLOW(BK_OWN_RESERVE), &value);
	if (!ret)
		ret = numbers_call(OWN_SAMPLE, selection ^ reverse,
				   BK_OWN_ALLOW(BK_OWN_READ), &value);
	if (ret)
		bk_owned_close(&numbers);
	else
		pr_info("blood_owned: selected %d\n", value);
	return ret;
}
module_init(numbers_init);

static void __exit numbers_exit(void)
{
	s32 value;
	int ret;

	ret = numbers_call(OWN_EXIT, 0, BK_OWN_ALLOW(BK_OWN_RELEASE), &value);
	if (ret)
		pr_err("blood_owned: release failed: %d\n", ret);
	bk_owned_close(&numbers);
}
module_exit(numbers_exit);

MODULE_DESCRIPTION("Blood bounded vector lifecycle");
MODULE_LICENSE("GPL");
