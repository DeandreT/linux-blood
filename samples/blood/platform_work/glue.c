// SPDX-License-Identifier: GPL-2.0-only
/*
 * Fixture contract: explicitly register a resource-free platform device
 * named "bk-work-fixture". Optional synthetic providers: a "bk-work-clk"
 * clkdev mapping and an initially asserted "bk-work-rst" software-node
 * level reset. The fixture owns the device and providers throughout binding.
 */
#include <linux/blood/clock.h>
#include <linux/blood/reset.h>
#include <linux/blood/work.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>

#define FIXTURE_NAME	"bk-work-fixture"

extern u64 bk_platform_work_step_v1(u64 event, u64 reply);

struct fixture {
	struct device *dev;
	struct bk_clock clock;
	struct bk_reset reset;
	struct delayed_work sample;
	struct mutex lock;
	bool live;
};

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK_KUNIT_TEST)
static struct platform_driver fixture_driver;
#include "kunit.c"
#endif

static bool replied(const struct bk_call *call, u8 op, u8 role, u32 result)
{
	return call->reply == ((u64)op << 56 | (u64)role << 48 | result);
}

static int fixture_probe_step(struct fixture *f, const struct bk_call *call,
			      const struct bk_request *req)
{
	if (f->live || call->channel)
		return -EPROTO;

	switch (call->pc) {
	case 0:
		if (!call->reply &&
		    bk_match(req, BK_OP_CLOCK_GET, BK_ROLE_CLOCK, 1, 1))
			return bk_clock_get(&f->clock, f->dev, "bk-work-clk", true);
		break;
	case 1:
		if (!replied(call, BK_OP_CLOCK_GET, BK_ROLE_CLOCK, !!f->clock.clk))
			break;
		if (f->clock.clk) {
			if (bk_match(req, BK_OP_CLOCK_ENABLE, BK_ROLE_CLOCK, 2, 0))
				return bk_clock_enable(&f->clock);
			break;
		}
		fallthrough;
	case 2:
		if (call->pc == 2 &&
		    !replied(call, BK_OP_CLOCK_ENABLE, BK_ROLE_CLOCK, 0))
			break;
		if (bk_match(req, BK_OP_RESET_GET_EXCLUSIVE, BK_ROLE_RESET, 3, 1))
			return bk_reset_get_exclusive(&f->reset, f->dev, "bk-work-rst", true);
		break;
	case 3:
		if (!replied(call, BK_OP_RESET_GET_EXCLUSIVE, BK_ROLE_RESET, !!f->reset.rst))
			break;
		if (f->reset.rst) {
			if (bk_match(req, BK_OP_RESET_DEASSERT, BK_ROLE_RESET, 4, 0))
				return bk_reset_deassert(&f->reset);
			break;
		}
		fallthrough;
	case 4:
		if (call->pc == 4 &&
		    !replied(call, BK_OP_RESET_DEASSERT, BK_ROLE_RESET, 0))
			break;
		if (bk_match(req, BK_OP_QUEUE_DELAYED_WORK, BK_ROLE_WORK, 5,
			     f->reset.deasserted ? 20 : 0)) {
			u16 delay = req->arg;

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK_KUNIT_TEST)
			delay = fixture_test_delay(f, delay);
#endif
			return bk_queue_delayed_work(&f->sample, delay);
		}
		break;
	case 5:
		if (replied(call, BK_OP_QUEUE_DELAYED_WORK, BK_ROLE_WORK, 0) &&
		    req->op == BK_OP_FINISH && !req->arg)
			return 0;
		break;
	}
	return -EPROTO;
}

static int fixture_dispatch(struct fixture *f, const struct bk_call *call,
			    const struct bk_request *req)
{
	lockdep_assert_held(&f->lock);
	if (call->bus != BK_BUS_PLATFORM || call->saved)
		return -EPROTO;
	if (call->entry == BK_ENTRY_PROBE)
		return fixture_probe_step(f, call, req);
	if (call->entry != BK_ENTRY_WORK || !f->live ||
	    call->channel != f->clock.enabled)
		return -EPROTO;

	if (!call->pc && !call->reply) {
		if (!call->channel)
			return req->op == BK_OP_FINISH && !req->arg ? 0 : -EPROTO;
		if (bk_match(req, BK_OP_CLOCK_RATE, BK_ROLE_CLOCK, 1, 0))
			return bk_clock_rate(&f->clock);
	}
	if (call->channel && call->pc == 1 &&
	    replied(call, BK_OP_CLOCK_RATE, BK_ROLE_CLOCK, (u32)call->reply) &&
	    (s32)call->reply >= 1000 && req->op == BK_OP_FINISH &&
	    bk_value(req) > 0 && bk_value(req) <= INT_MAX / 1000)
		return 0;
	return -EPROTO;
}

BK_DEFINE_RUNNER(fixture_run, bk_platform_work_step_v1, fixture_dispatch, struct fixture)

static void fixture_sample(struct work_struct *work)
{
	struct fixture *f = container_of(to_delayed_work(work), struct fixture, sample);
	s32 khz;
	int ret;

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK_KUNIT_TEST)
	fixture_test_enter(f);
#endif
	guard(mutex)(&f->lock);
	if (!f->live)
		return;
	ret = fixture_run(f, BK_ENTRY_WORK, BK_BUS_PLATFORM, f->clock.enabled, &khz);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK_KUNIT_TEST)
	fixture_test_result(f, ret, ret ? 0 : khz);
#endif
	if (ret)
		dev_err(f->dev, "sample failed: %d\n", ret);
	else if (khz)
		dev_info(f->dev, "sample: %d kHz\n", khz);
	else
		dev_info(f->dev, "sample: no clock\n");
}

/* The driver core serializes probe, remove and shutdown. Only probe queues. */
static void fixture_stop(struct fixture *f)
{
	int ret;

	scoped_guard(mutex, &f->lock)
		f->live = false;

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK_KUNIT_TEST)
	fixture_test_closing(f);
#endif
	bk_cancel_delayed_work_sync(&f->sample);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK_KUNIT_TEST)
	fixture_test_drained(f);
#endif
	ret = bk_reset_restore(&f->reset);
	if (ret)
		dev_err(f->dev, "failed to restore reset: %d\n", ret);
	bk_clock_disable(&f->clock);
}

static int fixture_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fixture *f;
	s32 value;
	int ret;

	/* A driver_override alone must never authorize a different device. */
	if (strcmp(pdev->name, FIXTURE_NAME) || pdev->num_resources ||
	    (dev_fwnode(dev) && !is_software_node(dev_fwnode(dev))))
		return -ENODEV;

	f = devm_kzalloc(dev, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->dev = dev;
	mutex_init(&f->lock);
	INIT_DELAYED_WORK(&f->sample, fixture_sample);

	/* An immediate worker cannot enter until Finish commits the probe. */
	scoped_guard(mutex, &f->lock) {
		ret = fixture_run(f, BK_ENTRY_PROBE, BK_BUS_PLATFORM, 0, &value);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK_KUNIT_TEST)
		fixture_test_probe_result(f, ret);
#endif
		if (!ret) {
			platform_set_drvdata(pdev, f);
			f->live = true;
		}
	}
	if (ret) {
		fixture_stop(f);
		return dev_err_probe(dev, ret, "fixture setup failed\n");
	}
	return 0;
}

static void fixture_remove(struct platform_device *pdev)
{
	fixture_stop(platform_get_drvdata(pdev));
}

static struct platform_driver fixture_driver = {
	.probe = fixture_probe,
	.remove = fixture_remove,
	.shutdown = fixture_remove,
	.driver.name = FIXTURE_NAME,
};
module_platform_driver(fixture_driver);

MODULE_ALIAS("platform:" FIXTURE_NAME);
MODULE_DESCRIPTION("Blood one-shot platform clock sample");
MODULE_LICENSE("GPL");
