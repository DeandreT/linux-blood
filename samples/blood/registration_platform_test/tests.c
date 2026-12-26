// SPDX-License-Identifier: GPL-2.0-only
/* Exercise both generated platform drivers through the platform bus. */
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/blood/register_platform.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

extern u64 bk_tick_step_v1(u64 event, u64 reply);
extern u64 bk_now_step_v1(u64 event, u64 reply);

const struct device_type bk_platform_test_type = {
	.name = "bk-platform-test",
};

/* Fixed v1 words keep the expected values independent of generated helpers. */
static void bk_platform_policy_test(struct kunit *test)
{
	const u64 probe = 0x0101040000000000ULL;
	const u64 work = 0x0103040000000000ULL;
	const u64 pc1 = 1ULL << 24;
	const u64 stored = 0x900a000000000000ULL;
	const u64 loaded = 0x910a000000000000ULL;
	const u64 finish = 0x0100000000000000ULL;
	const u64 range = 0x0200000000000022ULL;

	KUNIT_EXPECT_EQ(test, bk_tick_step_v1(probe, 0), 0x900a010000000014ULL);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(probe, 0), 0x900a010000000005ULL);
	KUNIT_EXPECT_EQ(test, bk_tick_step_v1(probe | pc1, stored), 0x8009020000000014ULL);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(probe | pc1, stored), 0x8009020000000000ULL);
	KUNIT_EXPECT_EQ(test, bk_tick_step_v1(work, 0), 0x910a010000000000ULL);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work, 0), 0x910a010000000000ULL);

	KUNIT_EXPECT_EQ(test, bk_tick_step_v1(work | pc1, loaded), range);
	KUNIT_EXPECT_EQ(test, bk_tick_step_v1(work | pc1, loaded | 1), finish | 50);
	KUNIT_EXPECT_EQ(test, bk_tick_step_v1(work | pc1, loaded | 1310), finish | 65500);
	KUNIT_EXPECT_EQ(test, bk_tick_step_v1(work | pc1, loaded | 1311), range);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work | pc1, loaded), finish);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work | pc1, loaded | 1), finish | 1);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work | pc1, loaded | 3), finish | 2);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work | pc1, loaded | 4), finish | 3);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work | pc1, loaded | 7), finish | 3);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work | pc1, loaded | 8), range);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work | pc1, loaded | (u32)-EPROBE_DEFER),
			0x0200000000000205ULL);
	KUNIT_EXPECT_EQ(test, bk_tick_step_v1(work | pc1, stored), 0x0200000000000047ULL);
	KUNIT_EXPECT_EQ(test, bk_now_step_v1(work | 1, 0), 0);
}

KUNIT_DEFINE_ACTION_WRAPPER(bk_unregister, platform_device_unregister, struct platform_device *)

/* The platform data owns no driver pointers. Keep observations across unbind. */
struct observation {
	struct platform_device *pdev;
	struct completion entered;
	struct completion released;
	struct completion finished;
	bool wait_for_entry;
	bool hold_until_revoke;
	bool entry_timeout;
	bool release_timeout;
	bool entered_before_commit;
	bool committed_at_admission;
	bool cancelled_after_revoke;
	bool drained_at_probe_failure;
	unsigned int queued;
	unsigned int committed;
	unsigned int admitted;
	unsigned int results;
	unsigned int revoked;
	unsigned int cancelled;
	unsigned int probes;
	int delay;
	int phase;
	int result;
	int status;
};

#define BK_WAIT	msecs_to_jiffies(5000)

/* Queue and commit run under the binding lock. Enter runs before taking it. */
static void bk_observe(struct platform_device *pdev, enum bk_platform_event event, int arg)
{
	struct bk_platform_test *hooks = dev_get_platdata(&pdev->dev);
	struct observation *o = hooks->data;

	switch (event) {
	case BK_PLATFORM_QUEUED:
		o->queued++;
		o->delay = arg;
		if (o->wait_for_entry && !wait_for_completion_timeout(&o->entered, BK_WAIT))
			o->entry_timeout = true;
		break;
	case BK_PLATFORM_ENTERED:
		complete_all(&o->entered);
		if (o->hold_until_revoke && !wait_for_completion_timeout(&o->released, BK_WAIT))
			o->release_timeout = true;
		break;
	case BK_PLATFORM_COMMITTED:
		o->committed++;
		o->entered_before_commit = completion_done(&o->entered);
		break;
	case BK_PLATFORM_ADMITTED:
		o->admitted++;
		o->phase = arg;
		o->committed_at_admission = o->committed == 1;
		break;
	case BK_PLATFORM_RESULT:
		o->results++;
		o->result = arg;
		complete_all(&o->finished);
		break;
	case BK_PLATFORM_REVOKED:
		o->revoked++;
		complete_all(&o->released);
		break;
	case BK_PLATFORM_CANCELLED:
		o->cancelled++;
		o->cancelled_after_revoke = o->revoked == 1;
		break;
	case BK_PLATFORM_PROBED:
		o->probes++;
		o->status = arg;
		if (arg)
			o->drained_at_probe_failure = o->cancelled == 1;
		break;
	}
}

enum scenario {
	NORMAL,
	BAD_QUEUE,
	FAIL_QUEUED,
	EARLY_WORK,
	HOLD_WORK,
};

static void bk_init_observation(struct observation *o, struct platform_device *pdev,
				enum scenario mode)
{
	*o = (struct observation){ .pdev = pdev };
	init_completion(&o->entered);
	init_completion(&o->released);
	init_completion(&o->finished);
	o->wait_for_entry = mode == EARLY_WORK || mode == FAIL_QUEUED || mode == HOLD_WORK;
	o->hold_until_revoke = mode == HOLD_WORK;
}

static struct observation *bk_add(struct kunit *test, const char *name, enum scenario mode)
{
	struct bk_platform_test hooks = {
		.notify = bk_observe,
		.malformed_queue = mode == BAD_QUEUE,
		.queue_error = mode == FAIL_QUEUED ? -EIO : 0,
	};
	struct platform_device *pdev;
	struct observation *o;
	int ret;

	o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	if (!o)
		return ERR_PTR(-ENOMEM);
	pdev = platform_device_alloc(name, PLATFORM_DEVID_AUTO);
	if (!pdev)
		return ERR_PTR(-ENOMEM);
	bk_init_observation(o, pdev, mode);
	hooks.data = o;
	pdev->dev.type = &bk_platform_test_type;
	ret = platform_device_add_data(pdev, &hooks, sizeof(hooks));
	if (!ret)
		ret = platform_device_add(pdev);
	if (ret) {
		platform_device_put(pdev);
		return ERR_PTR(ret);
	}
	/* KUnit runs this before freeing the observation, even on assertion failure. */
	ret = kunit_add_action_or_reset(test, bk_unregister, pdev);
	if (ret)
		return ERR_PTR(ret);
	return o;
}

static void bk_expect_sample(struct kunit *test, struct observation *o, int delay,
			     u16 state, u16 result)
{
	struct bk_platform *instance;

	KUNIT_ASSERT_EQ(test, o->probes, 1U);
	KUNIT_ASSERT_EQ(test, o->status, 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&o->finished, BK_WAIT), 0UL);
	KUNIT_EXPECT_EQ(test, o->queued, 1U);
	KUNIT_EXPECT_EQ(test, o->delay, delay);
	KUNIT_EXPECT_EQ(test, o->committed, 1U);
	KUNIT_EXPECT_EQ(test, o->admitted, 1U);
	KUNIT_EXPECT_TRUE(test, o->committed_at_admission);
	KUNIT_EXPECT_EQ(test, o->phase, BK_LIVE);
	KUNIT_EXPECT_EQ(test, o->results, 1U);
	KUNIT_EXPECT_EQ(test, o->result, result);

	guard(device)(&o->pdev->dev);
	instance = platform_get_drvdata(o->pdev);
	KUNIT_EXPECT_NOT_NULL(test, instance);
	if (!instance)
		return;
	guard(mutex)(&instance->binding.lock);
	KUNIT_EXPECT_EQ(test, instance->binding.phase, BK_LIVE);
	KUNIT_EXPECT_TRUE(test, instance->binding.initialized);
	KUNIT_EXPECT_EQ(test, instance->binding.state, state);
	KUNIT_EXPECT_EQ(test, instance->status, 0);
	KUNIT_EXPECT_EQ(test, instance->result, result);
}

static void bk_expect_detached(struct kunit *test, struct observation *o)
{
	KUNIT_EXPECT_NULL(test, o->pdev->dev.driver);
	KUNIT_EXPECT_NULL(test, platform_get_drvdata(o->pdev));
	KUNIT_EXPECT_EQ(test, o->revoked, 1U);
	KUNIT_EXPECT_EQ(test, o->cancelled, 1U);
	KUNIT_EXPECT_TRUE(test, o->cancelled_after_revoke);
	if (o->status)
		KUNIT_EXPECT_TRUE(test, o->drained_at_probe_failure);
	KUNIT_EXPECT_FALSE(test, o->entry_timeout);
	KUNIT_EXPECT_FALSE(test, o->release_timeout);
}

static void bk_platform_instances_test(struct kunit *test)
{
	struct observation *a, *b, *c;

	a = bk_add(test, "bk_tick", NORMAL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	b = bk_add(test, "bk_tick", NORMAL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	c = bk_add(test, "bk_now", NORMAL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c);
	bk_expect_sample(test, a, 20, 20, 1000);
	KUNIT_EXPECT_PTR_NE(test, platform_get_drvdata(a->pdev), platform_get_drvdata(b->pdev));
	device_release_driver(&a->pdev->dev);
	bk_expect_detached(test, a);
	bk_expect_sample(test, b, 20, 20, 1000);
	bk_expect_sample(test, c, 0, 5, 3);

	/* A direct attach bypasses bus matching. The template must still reject it. */
	KUNIT_ASSERT_NOT_NULL(test, c->pdev->dev.driver);
	KUNIT_EXPECT_EQ(test, device_driver_attach(c->pdev->dev.driver, &a->pdev->dev), -ENODEV);
	KUNIT_EXPECT_EQ(test, a->probes, 1U);
	bk_expect_detached(test, a);
}

static void bk_platform_commit_test(struct kunit *test)
{
	struct observation *o = bk_add(test, "bk_now", EARLY_WORK);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, o);
	bk_expect_sample(test, o, 0, 5, 3);
	KUNIT_EXPECT_TRUE(test, o->entered_before_commit);
	device_release_driver(&o->pdev->dev);
	bk_expect_detached(test, o);
}

static void bk_platform_rollback_test(struct kunit *test)
{
	struct observation *o = bk_add(test, "bk_now", FAIL_QUEUED);
	struct bk_platform_test *hooks;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, o);
	KUNIT_ASSERT_EQ(test, o->probes, 1U);
	KUNIT_EXPECT_EQ(test, o->status, -EIO);
	KUNIT_EXPECT_EQ(test, o->queued, 1U);
	KUNIT_EXPECT_TRUE(test, completion_done(&o->entered));
	KUNIT_EXPECT_EQ(test, o->committed, 0U);
	KUNIT_EXPECT_EQ(test, o->admitted, 0U);
	KUNIT_EXPECT_EQ(test, o->results, 0U);
	bk_expect_detached(test, o);

	/* Retry the same device after the fault has cleared. */
	KUNIT_ASSERT_NULL(test, o->pdev->dev.driver);
	hooks = dev_get_platdata(&o->pdev->dev);
	hooks->queue_error = 0;
	bk_init_observation(o, o->pdev, NORMAL);
	KUNIT_ASSERT_EQ(test, device_attach(&o->pdev->dev), 1);
	bk_expect_sample(test, o, 0, 5, 3);
}

static void bk_platform_revoke_test(struct kunit *test)
{
	struct observation *o = bk_add(test, "bk_now", HOLD_WORK);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, o);
	KUNIT_ASSERT_EQ(test, o->status, 0);
	KUNIT_ASSERT_EQ(test, o->committed, 1U);
	KUNIT_EXPECT_TRUE(test, o->entered_before_commit);
	/* The running worker resumes only after revoke, before synchronous cancel. */
	device_release_driver(&o->pdev->dev);
	bk_expect_detached(test, o);
	KUNIT_EXPECT_EQ(test, o->admitted, 0U);
	KUNIT_EXPECT_EQ(test, o->results, 0U);
}

static void bk_platform_bad_queue_test(struct kunit *test)
{
	struct observation *o = bk_add(test, "bk_tick", BAD_QUEUE);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, o);
	KUNIT_ASSERT_EQ(test, o->probes, 1U);
	KUNIT_EXPECT_EQ(test, o->status, -EPROTO);
	KUNIT_EXPECT_EQ(test, o->queued, 0U);
	KUNIT_EXPECT_FALSE(test, completion_done(&o->entered));
	KUNIT_EXPECT_EQ(test, o->committed, 0U);
	KUNIT_EXPECT_EQ(test, o->admitted, 0U);
	KUNIT_EXPECT_EQ(test, o->results, 0U);
	bk_expect_detached(test, o);
}

static int bk_shutdown(struct platform_device *pdev)
{
	struct platform_driver *driver;
	struct bk_platform *ctx;

	guard(device)(&pdev->dev);
	ctx = platform_get_drvdata(pdev);
	if (!pdev->dev.driver || !ctx)
		return -ENODEV;
	driver = to_platform_driver(pdev->dev.driver);
	if (!driver->shutdown)
		return -EOPNOTSUPP;
	driver->shutdown(pdev);
	if (delayed_work_pending(&ctx->work) || work_busy(&ctx->work.work))
		return -EBUSY;
	guard(mutex)(&ctx->binding.lock);
	if (ctx->binding.phase != BK_REVOKED || ctx->binding.initialized || ctx->binding.state)
		return -EPROTO;
	if (ctx->status != -EINPROGRESS || ctx->result)
		return -EPROTO;
	/* This worker was gated before admission, so it cannot publish output. */
	if (ctx->status != -EINPROGRESS || ctx->result)
		return -EPROTO;
	return 0;
}

static void bk_platform_shutdown_test(struct kunit *test)
{
	struct observation *o = bk_add(test, "bk_now", HOLD_WORK);
	struct platform_device *pdev;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, o);
	pdev = o->pdev;
	KUNIT_ASSERT_TRUE(test, o->entered_before_commit);
	KUNIT_ASSERT_EQ(test, bk_shutdown(pdev), 0);
	KUNIT_EXPECT_EQ(test, o->cancelled, 1U);
	KUNIT_EXPECT_EQ(test, o->admitted, 0U);
	KUNIT_EXPECT_EQ(test, o->results, 0U);
	device_release_driver(&pdev->dev);
	bk_expect_detached(test, o);

	/* All callbacks have drained. Reuse the fixture with the gate open. */
	KUNIT_ASSERT_NULL(test, pdev->dev.driver);
	bk_init_observation(o, pdev, NORMAL);
	KUNIT_ASSERT_EQ(test, device_attach(&pdev->dev), 1);
	bk_expect_sample(test, o, 0, 5, 3);
	device_release_driver(&pdev->dev);
	bk_expect_detached(test, o);
}

static struct kunit_case bk_platform_cases[] = {
	KUNIT_CASE(bk_platform_policy_test),
	KUNIT_CASE(bk_platform_instances_test),
	KUNIT_CASE(bk_platform_commit_test),
	KUNIT_CASE(bk_platform_bad_queue_test),
	KUNIT_CASE(bk_platform_rollback_test),
	KUNIT_CASE(bk_platform_revoke_test),
	KUNIT_CASE(bk_platform_shutdown_test),
	{}
};

static struct kunit_suite bk_platform_suite = {
	.name = "blood-registration-platform",
	.test_cases = bk_platform_cases,
};
kunit_test_suite(bk_platform_suite);

MODULE_LICENSE("GPL");
