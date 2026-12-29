/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_PLATFORM_CLIENT_H
#define _LINUX_BLOOD_PLATFORM_CLIENT_H

#include <linux/blood/abi.h>
#include <linux/i2c.h>
#include <linux/limits.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>

#define BK_PC_ROLE		12
#define BK_PC_INDEX		0xb0
#define BK_PC_GET		0xb1
#define BK_PC_LANE		0xb2
#define BK_PC_ROUTE		0xb3
#define BK_PC_SWAP		0xb4
#define BK_PC_PAIR		0xb5
#define BK_PC_CREATE		0xb6

#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
#define BK_PC_OBSERVE		0xb7

/* Owned by the marked test, outlives failed initialization and devres.
 * live is a non-owning identity witness, cleared before unregister.
 */
struct bk_pc_trial {
	struct i2c_client *live;
	bool reject;
	u16 address;
	int status;
	unsigned int gets, creates, injections, commits, observations;
	unsigned int unregisters, puts, order;
};
#endif

/* Immutable driver-owned names. No firmware string becomes a client ID. */
struct bk_pc_spec {
	char platform[PLATFORM_NAME_SIZE];
	char client[I2C_NAME_SIZE];
	char index[32];
	char lane[32];
	char route[32];
	char choices[2][16];
	char swap[32];
	char addresses[32];
	int (*check_adapter)(struct device *dev, const struct i2c_adapter *adap);
};

/* Only synchronous platform core callbacks use this state. */
struct bk_pc {
	const struct bk_pc_spec *spec;
	struct device *dev;
	struct i2c_adapter *adapter;
	struct i2c_client *client;
	u16 index;
	u32 addresses[2];
	u8 next;
	bool revoked;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	struct bk_pc_trial *trial;
#endif
};

/*
 * Software nodes can serve integer reads by byte length alone. Check the
 * declared type before interpreting equal-width data (especially strings).
 */
static inline int bk_pc_shape(struct device *dev, const char *name,
			      enum dev_prop_type type, size_t bytes)
{
	const struct software_node *node = to_software_node(dev_fwnode(dev));
	const struct property_entry *p;
	bool found = false;

	if (!node || !node->properties)
		return -EINVAL;
	for (p = node->properties; p->name; p++) {
		if (strcmp(p->name, name))
			continue;
		if (found || p->length != bytes || (bytes && p->type != type))
			return -EINVAL;
		found = true;
	}
	return found ? 0 : -ENOENT;
}

static inline int bk_pc_scalar(struct device *dev, const char *name, u32 max)
{
	u32 value;
	int ret;

	ret = bk_pc_shape(dev, name, DEV_PROP_U32, sizeof(value));
	if (ret)
		return ret;
	ret = device_property_read_u32(dev, name, &value);
	if (ret)
		return ret;
	if (value > max)
		return -ERANGE;
	return value;
}

static inline int bk_pc_route(struct bk_pc *ctx)
{
	const struct bk_pc_spec *spec = ctx->spec;
	const char *value;
	int ret;

	ret = bk_pc_shape(ctx->dev, spec->route, DEV_PROP_STRING, sizeof(value));
	if (ret)
		return ret;
	ret = device_property_read_string(ctx->dev, spec->route, &value);
	if (ret)
		return ret;
	if (!value || strnlen(value, sizeof(spec->choices[0])) == sizeof(spec->choices[0]))
		return -EINVAL;
	if (!strcmp(value, spec->choices[0]))
		return 0;
	if (!strcmp(value, spec->choices[1]))
		return 1;
	return -EINVAL;
}

static inline int bk_pc_pair(struct bk_pc *ctx)
{
	const char *name = ctx->spec->addresses;
	u32 *a = ctx->addresses;
	int ret;

	ret = bk_pc_shape(ctx->dev, name, DEV_PROP_U32, sizeof(ctx->addresses));
	if (ret)
		return ret;
	ret = device_property_read_u32_array(ctx->dev, name, a, 2);
	if (ret)
		return ret;
	if (a[0] < 0x08 || a[0] > 0x77 || a[1] < 0x08 || a[1] > 0x77 || a[0] == a[1])
		return -EINVAL;
	return a[0] | (a[1] << 8);
}

static inline int bk_pc_get(struct bk_pc *ctx)
{
	struct i2c_adapter *adap = i2c_get_adapter(ctx->index);
	int ret;

	if (!adap)
		return -EPROBE_DEFER;
	ret = ctx->spec->check_adapter(ctx->dev, adap);
	if (ret) {
		i2c_put_adapter(adap);
		return ret;
	}
	ctx->adapter = adap;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	if (ctx->trial)
		ctx->trial->gets++;
#endif
	return 0;
}

static inline int bk_pc_create(struct bk_pc *ctx, u32 addr)
{
	struct i2c_board_info info = {};
	struct i2c_client *client;

	if (!ctx->adapter || ctx->client ||
	    (addr != ctx->addresses[0] && addr != ctx->addresses[1]))
		return -EPROTO;
	if (strscpy(info.type, ctx->spec->client) < 0)
		return -EINVAL;
	info.addr = addr;
	client = i2c_new_client_device(ctx->adapter, &info);
	if (IS_ERR(client))
		return PTR_ERR(client);
	ctx->client = client;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	if (ctx->trial) {
		ctx->trial->creates++;
		ctx->trial->live = client;
		ctx->trial->address = client->addr;
		if (ctx->trial->reject) {
			ctx->trial->injections++;
			return 1; /* Successful create; ask Blood to reject commit. */
		}
	}
#endif
	return 0;
}

/* Called by devres on failed probe or unbind; shutdown can revoke first. */
static inline void bk_pc_revoke(void *data)
{
	struct bk_pc *ctx = data;

	if (ctx->revoked)
		return;
	ctx->revoked = true;
	if (ctx->client) {
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
		if (ctx->trial)
			ctx->trial->live = NULL;
#endif
		i2c_unregister_device(ctx->client);
		ctx->client = NULL;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
		if (ctx->trial) {
			ctx->trial->unregisters++;
			ctx->trial->order = 10 * ctx->trial->order + 1;
		}
#endif
	}
	if (ctx->adapter) {
		i2c_put_adapter(ctx->adapter);
		ctx->adapter = NULL;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
		if (ctx->trial) {
			ctx->trial->puts++;
			ctx->trial->order = 10 * ctx->trial->order + 2;
		}
#endif
	}
}

static inline struct bk_pc *bk_pc_begin(struct platform_device *pdev,
					const struct bk_pc_spec *spec)
{
	struct device *dev = &pdev->dev;
	struct bk_pc *ctx;
	int ret;

	if (strcmp(pdev->name, spec->platform) || device_has_driver_override(dev) ||
	    pdev->num_resources || !is_software_node(dev_fwnode(dev)) ||
	    !IS_ERR_OR_NULL(dev_fwnode(dev)->secondary))
		return ERR_PTR(-ENODEV);

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	ctx->dev = dev;
	ctx->spec = spec;
	ret = devm_add_action_or_reset(dev, bk_pc_revoke, ctx);
	if (ret)
		return ERR_PTR(ret);
	return ctx;
}

#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
/* Serialized by the platform device lock, after a successful commit only. */
static inline int bk_pc_observe(struct bk_pc *ctx, const struct bk_call *call,
				const struct bk_request *req)
{
	struct i2c_client *client = ctx->client;
	u64 reply;

	if (!ctx->trial || ctx->next != 7 || dev_get_drvdata(ctx->dev) != ctx ||
	    !client || client != ctx->trial->live || !ctx->adapter ||
	    client->adapter != ctx->adapter || !device_is_registered(&client->dev) ||
	    client->addr != ctx->trial->address)
		return -ENODEV;
	if (call->bus != BK_BUS_PLATFORM || call->channel || call->saved)
		return -EPROTO;
	if (!call->pc && !call->reply && bk_match(req, BK_PC_OBSERVE, BK_PC_ROLE, 1, 0)) {
		ctx->trial->observations++;
		return client->addr;
	}
	reply = (u64)BK_PC_OBSERVE << 56 | (u64)BK_PC_ROLE << 48 | client->addr;
	if (call->pc == 1 && call->reply == reply &&
	    bk_match(req, BK_OP_FINISH, 0, 0, client->addr))
		return 0;
	return -EPROTO;
}
#endif

static inline int bk_pc_dispatch(struct bk_pc *ctx, const struct bk_call *call,
				 const struct bk_request *req)
{
	const struct bk_pc_spec *spec = ctx->spec;
	int ret;

	if (ctx->revoked)
		return -ENODEV;
#ifdef CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST
	if (call->entry == BK_PC_OBSERVE)
		return bk_pc_observe(ctx, call, req);
#endif
	if (call->entry != BK_ENTRY_PROBE || call->bus != BK_BUS_PLATFORM ||
	    call->channel || call->pc != ctx->next || call->saved > 1)
		return -EPROTO;
	if (call->pc == 7)
		return ctx->client && bk_match(req, BK_OP_FINISH, 0, 0, 0) ? 0 : -EPROTO;
	if (call->pc > 6 || req->op != BK_PC_INDEX + call->pc ||
	    req->role != BK_PC_ROLE || req->resume != call->pc + 1 ||
	    req->saved > 1 || (req->saved && (call->pc < 3 || call->pc > 5)) ||
	    (req->arg && req->op != BK_PC_GET && req->op != BK_PC_CREATE))
		return -EPROTO;

	switch (req->op) {
	case BK_PC_INDEX:
		ret = bk_pc_scalar(ctx->dev, spec->index, U16_MAX);
		if (ret >= 0)
			ctx->index = ret;
		break;
	case BK_PC_GET:
		if (req->arg != ctx->index)
			return -EPROTO;
		ret = bk_pc_get(ctx);
		break;
	case BK_PC_LANE:
		ret = bk_pc_scalar(ctx->dev, spec->lane, 1);
		if (ret == -ENOENT)
			ret = 2;
		break;
	case BK_PC_ROUTE:
		ret = bk_pc_route(ctx);
		break;
	case BK_PC_SWAP:
		ret = bk_pc_shape(ctx->dev, spec->swap, DEV_PROP_U8, 0);
		if (ret == -ENOENT)
			ret = 0;
		else if (!ret)
			ret = device_property_read_bool(ctx->dev, spec->swap);
		break;
	case BK_PC_PAIR:
		ret = bk_pc_pair(ctx);
		break;
	case BK_PC_CREATE:
		ret = bk_pc_create(ctx, req->arg);
		break;
	default:
		return -EPROTO;
	}
	if (ret >= 0)
		ctx->next++;
	return ret;
}

#endif /* _LINUX_BLOOD_PLATFORM_CLIENT_H */
