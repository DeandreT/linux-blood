/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_MATCH_PROFILE_OWNER_H
#define BLOOD_MATCH_PROFILE_OWNER_H

#include <linux/blood/abi.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>

#define PROFILE_SERVICE 0xcd
#define PROFILE_ROLE 77

struct profile_info {
	u8 tag, ceiling;
};

static const struct profile_info compact_info = { 1, 24 };
static const struct profile_info extended_info = { 2, 48 };
static const struct profile_info unknown_info = { 1, 24 }; /* Same bytes, wrong identity. */
static const struct of_device_id profile_ids[] = {
	{ .compatible = "test,compact", .data = &compact_info },
	{ .compatible = "test,extended", .data = &extended_info },
	{ .compatible = "test,unknown", .data = &unknown_info },
	{ .compatible = "test,empty" },
	{}
};

struct profile_state {
	const struct of_device_id *id;
	u8 low, high, chosen;
};

struct profile_owner {
	struct platform_device *pdev;
	struct device_node *node;
	struct profile_state *state;
	struct bk_call expected;
	unsigned int drops, removals, puts;
	bool cleared, closed;
};

static void profile_close(void *data)
{
	struct profile_owner *o = data;

	o->closed = true;
	o->expected = (struct bk_call) {};
	if (o->state) {
		kfree(o->state);
		o->state = NULL;
		o->drops++;
	}
	if (o->node) {
		device_remove_of_node(&o->pdev->dev);
		o->cleared = !o->pdev->dev.of_node && !dev_fwnode(&o->pdev->dev);
		o->node = NULL;
		o->removals++;
	}
	if (o->pdev) {
		platform_device_put(o->pdev);
		o->pdev = NULL;
		o->puts++;
	}
}

/* The private device has neither a driver nor a registered bus presence.
 * Never fall back to an override, a platform ID or a name match.
 */
static const struct of_device_id *profile_match(struct profile_owner *o)
{
	struct platform_driver driver = {
		.driver = { .name = "bk-profile-policy", .of_match_table = profile_ids },
	};
	struct device *dev = &o->pdev->dev;
	const struct of_device_id *id;

	if (!o->node || dev->of_node != o->node || !of_node_check_flag(o->node, OF_DETACHED) ||
	    dev_fwnode(dev) != of_fwnode_handle(o->node) || dev_fwnode(dev)->secondary ||
	    device_is_registered(dev) || dev->driver ||
	    device_match_driver_override(dev, &driver.driver) >= 0)
		return ERR_PTR(-ENODEV);
	id = of_match_device(profile_ids, dev);
	if (!id || platform_bus_type.match(dev, &driver.driver) != 1)
		return ERR_PTR(-ENODEV);
	if ((id == &profile_ids[0] && id->data == &compact_info) ||
	    (id == &profile_ids[1] && id->data == &extended_info))
		return id;
	return ERR_PTR(-ENODATA);
}

static int profile_open(struct profile_owner *o, struct device_node *node)
{
	const struct of_device_id *id;
	int ret;

	if (o->closed || o->pdev)
		return -ESHUTDOWN;
	if (!of_node_check_flag(node, OF_DETACHED))
		return -EINVAL;
	o->pdev = platform_device_alloc("bk-profile-source", PLATFORM_DEVID_NONE);
	if (!o->pdev)
		return -ENOMEM;
	ret = device_add_of_node(&o->pdev->dev, node);
	if (ret)
		goto fail;
	o->node = node;
	id = profile_match(o);
	if (IS_ERR(id)) {
		ret = PTR_ERR(id);
		goto fail;
	}
	o->state = kzalloc(sizeof(*o->state), GFP_KERNEL);
	if (!o->state) {
		ret = -ENOMEM;
		goto fail;
	}
	o->state->id = id;
	o->expected = (struct bk_call) { .entry = PROFILE_SERVICE, .bus = PROFILE_SERVICE };
	return 0;
fail:
	profile_close(o);
	return ret;
}

static int profile_dispatch(struct profile_owner *o, const struct bk_call *call,
			    const struct bk_request *req)
{
	struct profile_state *s = o->state;
	const struct of_device_id *id;
	const struct profile_info *info;
	u32 levels[2];
	int ret;

	if (o->closed || !s || !o->pdev)
		return -ESHUTDOWN;
	if (s->chosen)
		return -EALREADY;
	if (bk_event(call) != bk_event(&o->expected) || call->reply != o->expected.reply)
		return -EPROTO;
	id = profile_match(o);
	if (IS_ERR(id) || id != s->id)
		return -ESTALE;
	info = id->data;
	if (call->pc == 1) {
		if (!s->low || s->low >= s->high || req->arg > info->ceiling ||
		    (!bk_match(req, BK_OP_FINISH, 0, 0, s->low) &&
		     !bk_match(req, BK_OP_FINISH, 0, 0, s->high)))
			return -EPROTO;
		s->chosen = req->arg;
		return 0;
	}
	if (call->pc || !bk_match(req, 0xf0, PROFILE_ROLE, 1, 0))
		return -EPROTO;
	ret = device_property_count_u32(&o->pdev->dev, "levels");
	if (ret != 2)
		return ret < 0 ? ret : -EOVERFLOW;
	ret = device_property_read_u32_array(&o->pdev->dev, "levels", levels, 2);
	if (ret)
		return ret;
	if (levels[0] > 255 || levels[1] > 255)
		return -ERANGE;
	s->low = levels[0];
	s->high = levels[1];
	ret = info->tag | s->low << 8 | s->high << 16 | info->ceiling << 24;
	bk_resume(&o->expected, req, ret);
	return ret;
}

extern u64 bk_profile_rate_v1(u64 event, u64 reply);
extern u64 bk_profile_window_v1(u64 event, u64 reply);
BK_DEFINE_RUNNER(profile_rate_pump, bk_profile_rate_v1, profile_dispatch, struct profile_owner)
BK_DEFINE_RUNNER(profile_window_pump, bk_profile_window_v1, profile_dispatch, struct profile_owner)

/* One synchronous decision. A failed decision retains no partial state. */
static int profile_run(struct profile_owner *o, bool window, s32 *out)
{
	int ret;

	if (!o->state || o->closed)
		return -ESHUTDOWN;
	if (o->state->chosen)
		return -EALREADY;
	if (window)
		ret = profile_window_pump(o, PROFILE_SERVICE, PROFILE_SERVICE, 0, out);
	else
		ret = profile_rate_pump(o, PROFILE_SERVICE, PROFILE_SERVICE, 0, out);
	if (ret)
		profile_close(o);
	return ret;
}

#endif
