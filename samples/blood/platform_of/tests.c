// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <kunit/resource.h>
#include <linux/blood/abi.h>
#include <linux/blood/tcg_guest.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_device.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>

extern u64 bk_of_rate_v1(u64 event, u64 reply);

static const struct of_device_id rate_ids[] = {
	{ .compatible = "test,rate-pair" }, {}
};
static const struct of_device_id other_ids[] = {
	{ .compatible = "test,other-pair" }, {}
};

/* Static backing for a single detached, immutable node, even on rerun. */
static __be32 rates[] = { cpu_to_be32(24000), cpu_to_be32(12000) };
static __be32 truncated[] = { cpu_to_be32(24000) };
static struct property short_prop = {
	.name = "short-khz", .value = truncated, .length = sizeof(truncated),
};
static struct property pair_prop = {
	.name = "rates-khz", .value = rates, .length = sizeof(rates),
	.next = &short_prop,
};
static struct property compatible = {
	.name = "compatible", .value = "test,rate-pair",
	.length = sizeof("test,rate-pair"), .next = &pair_prop,
};
static struct device_node rate_node = {
	.name = "rate-pair", .full_name = "/rate-pair", .properties = &compatible,
};
static DEFINE_MUTEX(node_lock);

struct rate_state {
	u32 pair[2];
	bool read;
};

struct rate_owner {
	struct platform_device *pdev;
	struct rate_state *state;
	const char *property;
	unsigned int drops;
	unsigned int removals;
	unsigned int puts;
	bool attached;
	bool cleared;
};

static void rate_close(void *data)
{
	struct rate_owner *o = data;

	if (o->state) {
		kfree(o->state);
		o->state = NULL;
		o->drops++;
	}
	if (o->attached) {
		device_remove_of_node(&o->pdev->dev);
		o->cleared = !o->pdev->dev.of_node && !dev_fwnode(&o->pdev->dev);
		o->attached = false;
		o->removals++;
	}
	if (o->pdev) {
		platform_device_put(o->pdev);
		o->pdev = NULL;
		o->puts++;
	}
}

static int rate_dispatch(struct rate_owner *o, const struct bk_call *call,
			 const struct bk_request *req)
{
	struct rate_state *s = o->state;
	struct device *dev;
	int count, ret;

	if (!s || !o->attached || !o->pdev)
		return -ESHUTDOWN;
	if (call->entry != 0xc6 || call->bus != 0xc6 || call->channel > 1 ||
	    call->saved)
		return -EPROTO;
	if (call->pc == 1 && s->read && req->op == BK_OP_FINISH)
		return req->arg == s->pair[0] || req->arg == s->pair[1] ? 0 : -EPROTO;
	if (call->pc || call->reply || s->read || !bk_match(req, 0xf0, 70, 1, 0))
		return -EPROTO;

	dev = &o->pdev->dev;
	count = device_property_count_u32(dev, o->property);
	if (count < 0)
		return count;
	if (count != 2)
		return -EOVERFLOW;
	ret = device_property_read_u32_array(dev, o->property, s->pair, 2);
	if (ret)
		return ret;
	if (s->pair[0] > 32767 || s->pair[1] > 32767)
		return -ERANGE;
	s->read = true;
	return s->pair[0] | (s->pair[1] << 16);
}

BK_DEFINE_RUNNER(choose_rate, bk_of_rate_v1, rate_dispatch, struct rate_owner)

static int rate_init(struct kunit *test)
{
	if (!bk_tcg_guest())
		return -EPERM;
	mutex_lock(&node_lock);
	if (!rate_node.fwnode.ops) {
		of_node_init(&rate_node);
		of_node_set_flag(&rate_node, OF_DETACHED);
	}
	mutex_unlock(&node_lock);
	return 0;
}

static void matched_rates(struct kunit *test)
{
	struct bk_call call = { .entry = 0xc6, .bus = 0xc6 };
	struct bk_request req = { .op = 0xf0, .role = 70, .resume = 1, .arg = 1 };
	struct platform_driver driver = {
		.driver = { .name = "bk-rate-policy", .of_match_table = other_ids },
	};
	struct rate_owner *o;
	struct device *dev;
	u32 untouched[] = { 0xfeed, 0xbeef };
	s32 chosen = -1;

	o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, o);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rate_close, o), 0);
	o->pdev = platform_device_alloc("bk-rate-source", PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, o->pdev);
	dev = &o->pdev->dev;
	KUNIT_ASSERT_TRUE(test, of_node_check_flag(&rate_node, OF_DETACHED));
	KUNIT_ASSERT_EQ(test, device_add_of_node(dev, &rate_node), 0);
	o->attached = true;
	KUNIT_ASSERT_PTR_EQ(test, dev_fwnode(dev), of_fwnode_handle(&rate_node));
	KUNIT_ASSERT_FALSE(test, device_is_registered(dev));
	KUNIT_ASSERT_PTR_EQ(test, dev->driver, NULL);
	KUNIT_ASSERT_PTR_EQ(test, driver.id_table, NULL);
	KUNIT_ASSERT_STRNEQ(test, o->pdev->name, driver.driver.name);
	KUNIT_ASSERT_LT(test, device_match_driver_override(dev, &driver.driver), 0);
	KUNIT_ASSERT_EQ(test, platform_bus_type.match(dev, &driver.driver), 0);
	driver.driver.of_match_table = rate_ids;
	KUNIT_ASSERT_PTR_EQ(test, of_match_device(rate_ids, dev), &rate_ids[0]);
	KUNIT_ASSERT_EQ(test, platform_bus_type.match(dev, &driver.driver), 1);

	o->state = kzalloc(sizeof(*o->state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, o->state);
	o->property = "short-khz";
	KUNIT_EXPECT_EQ(test, rate_dispatch(o, &call, &req), -EPROTO);
	KUNIT_EXPECT_FALSE(test, o->state->read);
	KUNIT_ASSERT_EQ(test, device_property_count_u32(dev, o->property), 1);
	KUNIT_EXPECT_EQ(test, device_property_read_u32_array(dev, o->property,
							    untouched, 2), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, untouched[0], 0xfeedU);
	KUNIT_EXPECT_EQ(test, untouched[1], 0xbeefU);
	KUNIT_EXPECT_EQ(test, choose_rate(o, 0xc6, 0xc6, 0, &chosen), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, chosen, -1);
	KUNIT_EXPECT_FALSE(test, o->state->read);
	o->property = "rates-khz";
	KUNIT_ASSERT_EQ(test, choose_rate(o, 0xc6, 0xc6, 0, &chosen), 0);
	KUNIT_EXPECT_EQ(test, o->state->pair[0], 24000U);
	KUNIT_EXPECT_EQ(test, o->state->pair[1], 12000U);
	KUNIT_EXPECT_EQ(test, chosen, 12000);
	call.pc = 1;
	req = (struct bk_request) { .op = BK_OP_FINISH, .arg = 18000 };
	KUNIT_EXPECT_EQ(test, rate_dispatch(o, &call, &req), -EPROTO);
	KUNIT_EXPECT_EQ(test, choose_rate(o, 0xc6, 0xc6, 0, &chosen), -EPROTO);
	KUNIT_EXPECT_EQ(test, chosen, 12000);

	kunit_release_action(test, rate_close, o);
	rate_close(o);
	KUNIT_EXPECT_PTR_EQ(test, o->state, NULL);
	KUNIT_EXPECT_PTR_EQ(test, o->pdev, NULL);
	KUNIT_EXPECT_TRUE(test, o->cleared);
	KUNIT_EXPECT_EQ(test, o->drops, 1U);
	KUNIT_EXPECT_EQ(test, o->removals, 1U);
	KUNIT_EXPECT_EQ(test, o->puts, 1U);
	KUNIT_EXPECT_EQ(test, choose_rate(o, 0xc6, 0xc6, 0, &chosen), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, chosen, 12000);
}

static void rate_controls(struct kunit *test)
{
	struct bk_call c = { .entry = 0xc6, .bus = 0xc6, .channel = 1 };
	struct bk_request req;
	u64 event, reply;

	KUNIT_ASSERT_EQ(test, bk_decode(bk_of_rate_v1(bk_event(&c), 0), &req), 0);
	KUNIT_ASSERT_TRUE(test, bk_match(&req, 0xf0, 70, 1, 0));
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(bk_event(&c), 1), 0ULL);
	bk_resume(&c, &req, 12000 | (24000 << 16));
	event = bk_event(&c);
	reply = c.reply;
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event, reply), (1ULL << 56) | 24000);
	c.channel = 0;
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(bk_event(&c), reply), (1ULL << 56) | 12000);
	bk_resume(&c, &req, 12000);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(bk_event(&c), c.reply), (2ULL << 56) | EINVAL);
	bk_resume(&c, &req, 12000 | (12000 << 16));
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(bk_event(&c), c.reply), (2ULL << 56) | EINVAL);
	bk_resume(&c, &req, -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(bk_event(&c), c.reply), (2ULL << 56) | EOVERFLOW);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event ^ BIT_ULL(40), reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event ^ BIT_ULL(48), reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event | BIT_ULL(33), reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event | BIT_ULL(25), reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event | BIT_ULL(8), reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event | 1, reply), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event, reply ^ BIT_ULL(56)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event, reply ^ BIT_ULL(48)), 0ULL);
	KUNIT_EXPECT_EQ(test, bk_of_rate_v1(event, reply | BIT_ULL(32)), 0ULL);
}

static struct kunit_case rate_cases[] = {
	KUNIT_CASE(matched_rates),
	KUNIT_CASE(rate_controls),
	{}
};

static struct kunit_suite rate_suite = {
	.name = "blood-platform-of",
	.init = rate_init,
	.test_cases = rate_cases,
};
kunit_test_suite(rate_suite);
MODULE_LICENSE("GPL");
