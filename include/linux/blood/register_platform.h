/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_REGISTER_PLATFORM_H
#define _LINUX_BLOOD_REGISTER_PLATFORM_H

#include <linux/blood/registration.h>
#include <linux/blood/work.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>

struct bk_platform {
	struct bk_binding binding;
	struct delayed_work work;
	struct platform_device *pdev;
	int status;
	u16 result;
};

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_REGISTRATION_PLATFORM_KUNIT_TEST) && !defined(MODULE)
enum bk_platform_event {
	BK_PLATFORM_QUEUED,
	BK_PLATFORM_COMMITTED,
	BK_PLATFORM_ENTERED,
	BK_PLATFORM_ADMITTED,
	BK_PLATFORM_RESULT,
	BK_PLATFORM_REVOKED,
	BK_PLATFORM_CANCELLED,
	BK_PLATFORM_PROBED,
};

extern const struct device_type bk_platform_test_type;

struct bk_platform_test {
	void (*notify)(struct platform_device *, enum bk_platform_event, int);
	void *data;
	int queue_error;
	bool malformed_queue;
};

static inline const struct bk_platform_test *bk_platform_fixture(struct bk_platform *ctx)
{
	struct device *dev = &ctx->pdev->dev;

	return dev->type == &bk_platform_test_type ? dev_get_platdata(dev) : NULL;
}

static inline void bk_platform_notify(struct bk_platform *ctx,
				      enum bk_platform_event event, int value)
{
	const struct bk_platform_test *test = bk_platform_fixture(ctx);

	if (test && test->notify)
		test->notify(ctx->pdev, event, value);
}
#else
#define bk_platform_notify(ctx, event, value) do { } while (0)
#endif

/* Each generated translation unit instantiates one private driver. */
#ifdef BK_DRIVER_NAME
static const struct platform_device_id bk_platform_ids[] = {
	{ .name = BK_DRIVER_NAME },
	{ }
};
MODULE_DEVICE_TABLE(platform, bk_platform_ids);

static int bk_platform_queue(struct bk_platform *ctx, const struct bk_request *req)
{
	int ret;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_REGISTRATION_PLATFORM_KUNIT_TEST) && !defined(MODULE)
	const struct bk_platform_test *test = bk_platform_fixture(ctx);
	struct bk_request malformed;

	if (test && test->malformed_queue) {
		malformed = *req;
		malformed.resume = 1;
		req = &malformed;
	}
#endif
	if (!bk_match(req, BK_OP_QUEUE_DELAYED_WORK, BK_ROLE_WORK, 2, BK_DRIVER_DELAY_MS))
		return -EPROTO;
	ret = bk_queue_delayed_work(&ctx->work, BK_DRIVER_DELAY_MS);
	if (ret)
		return ret;
	bk_platform_notify(ctx, BK_PLATFORM_QUEUED, BK_DRIVER_DELAY_MS);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_REGISTRATION_PLATFORM_KUNIT_TEST) && !defined(MODULE)
	if (test && test->queue_error < 0)
		return test->queue_error;
#endif
	return 0;
}

static bool bk_platform_reply(const struct bk_call *call, u8 op, u8 role, u16 value)
{
	return call->reply == ((u64)op << 56 | (u64)role << 48 | value);
}

static int bk_platform_dispatch(struct bk_platform *ctx, const struct bk_call *call,
				const struct bk_request *req)
{
	struct bk_binding *b = &ctx->binding;

	lockdep_assert_held(&b->lock);
	if (b->phase == BK_REVOKED)
		return -ENODEV;
	if (call->bus != BK_BUS_PLATFORM || call->channel || call->saved)
		return -EPROTO;

	if (call->entry == BK_ENTRY_PROBE) {
		if (b->phase != BK_PROBING)
			return -EPROTO;
		if (!call->pc)
			return bk_binding_dispatch(b, call, req);
		if (!b->initialized)
			return -EPROTO;
		if (call->pc == 1 &&
		    bk_platform_reply(call, BK_OP_STORE_STATE, BK_ROLE_STATE, 0))
			return bk_platform_queue(ctx, req);
		if (call->pc == 2 &&
		    bk_platform_reply(call, BK_OP_QUEUE_DELAYED_WORK, BK_ROLE_WORK, 0) &&
		    bk_match(req, BK_OP_FINISH, 0, 0, 0))
			return 0;
	} else if (call->entry == BK_ENTRY_WORK) {
		if (b->phase != BK_LIVE || !b->initialized)
			return -ENODEV;
		if (!call->pc)
			return bk_binding_dispatch(b, call, req);
		if (call->pc == 1 &&
		    bk_platform_reply(call, BK_OP_LOAD_STATE, BK_ROLE_STATE, b->state) &&
		    bk_match(req, BK_OP_FINISH, 0, 0, (u16)req->arg))
			return 0;
	}
	return -EPROTO;
}

BK_DEFINE_RUNNER(bk_platform_run, BK_DRIVER_POLICY, bk_platform_dispatch, struct bk_platform)

static void bk_platform_work(struct work_struct *work)
{
	struct bk_platform *ctx = container_of(to_delayed_work(work), struct bk_platform, work);
	struct bk_binding *b = &ctx->binding;
	s32 value;

	bk_platform_notify(ctx, BK_PLATFORM_ENTERED, 0);
	guard(mutex)(&b->lock);
	if (b->phase != BK_LIVE)
		return;
	bk_platform_notify(ctx, BK_PLATFORM_ADMITTED, b->phase);
	ctx->status = bk_platform_run(ctx, BK_ENTRY_WORK, BK_BUS_PLATFORM, 0, &value);
	if (!ctx->status)
		ctx->result = value;
	bk_platform_notify(ctx, BK_PLATFORM_RESULT, ctx->status ?: ctx->result);
}

static void bk_platform_stop(struct bk_platform *ctx)
{
	if (!bk_binding_revoke(&ctx->binding))
		return;
	bk_platform_notify(ctx, BK_PLATFORM_REVOKED, 0);
	bk_cancel_delayed_work_sync(&ctx->work);
	bk_platform_notify(ctx, BK_PLATFORM_CANCELLED, 0);
}

static int bk_platform_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bk_platform *ctx;
	s32 value;
	int ret;

	if (device_has_driver_override(dev) || platform_get_device_id(pdev) != bk_platform_ids ||
	    strcmp(pdev->name, BK_DRIVER_NAME) || pdev->num_resources || dev_fwnode(dev))
		return -ENODEV;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->pdev = pdev;
	ctx->status = -EINPROGRESS;
	bk_binding_init(&ctx->binding);
	INIT_DELAYED_WORK(&ctx->work, bk_platform_work);

	/* A zero-delay worker can start during probe. Only commit admits it. */
	scoped_guard(mutex, &ctx->binding.lock) {
		ret = bk_platform_run(ctx, BK_ENTRY_PROBE, BK_BUS_PLATFORM, 0, &value);
		if (!ret)
			ret = bk_binding_commit_locked(&ctx->binding);
		if (!ret) {
			platform_set_drvdata(pdev, ctx);
			bk_platform_notify(ctx, BK_PLATFORM_COMMITTED, 0);
		}
	}
	if (ret)
		bk_platform_stop(ctx);
	bk_platform_notify(ctx, BK_PLATFORM_PROBED, ret);
	return ret;
}

static void bk_platform_remove(struct platform_device *pdev)
{
	bk_platform_stop(platform_get_drvdata(pdev));
}

static struct platform_driver bk_platform_driver = {
	.probe = bk_platform_probe,
	.remove = bk_platform_remove,
	.shutdown = bk_platform_remove,
	.id_table = bk_platform_ids,
	.driver.name = BK_DRIVER_NAME,
};
module_platform_driver(bk_platform_driver);
#endif /* BK_DRIVER_NAME */

#undef bk_platform_notify
#endif /* _LINUX_BLOOD_REGISTER_PLATFORM_H */
