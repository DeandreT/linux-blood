// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/firmware.h>
#include <linux/module.h>
#include <linux/string.h>

MODULE_FIRMWARE(BK_FW_IMAGE);
MODULE_IMPORT_NS("TEST_FIRMWARE");

extern const u8 bk_fw_payload[8];

/* swnode integer reads count bytes and can reinterpret equal-sized types. */
static const struct property_entry *field(struct fwnode_handle *node,
					  const char *name, enum dev_prop_type type)
{
	const struct software_node *sw = to_software_node(node);
	const struct property_entry *p;

	if (!sw || !sw->properties || !fwnode_property_present(node, name))
		return ERR_PTR(-ENOENT);
	for (p = sw->properties; p->name; p++) {
		if (strcmp(p->name, name))
			continue;
		if (p->type != type || (p->is_inline && p->length > sizeof(p->value)) ||
		    (!p->is_inline && !p->pointer))
			return ERR_PTR(-EINVAL);
		return p;
	}
	return ERR_PTR(-ENOENT);
}

static int words(struct fwnode_handle *node, const char *key, u32 *values, int max)
{
	const struct property_entry *p = field(node, key, DEV_PROP_U32);
	int n, ret, i;

	if (IS_ERR(p))
		return PTR_ERR(p);
	if (!p->length || p->length % sizeof(u32) || p->length > max * sizeof(u32))
		return -EINVAL;
	n = fwnode_property_count_u32(node, key);
	if (n < 0)
		return n;
	if (n != p->length / sizeof(u32))
		return -EINVAL;
	ret = fwnode_property_read_u32_array(node, key, values, n);
	if (ret)
		return ret;
	for (i = 0; i < n; i++)
		if (values[i] > 0x7fffff)
			return -EOVERFLOW;
	return n;
}

static int scalar(struct fwnode_handle *node, const char *key)
{
	u32 value;
	int ret = words(node, key, &value, 1);

	if (ret < 0)
		return ret;
	return value;
}

static int link_arg(struct fwnode_handle *root, struct fwnode_handle *child, u32 index)
{
	const struct property_entry *p = field(root, "link", DEV_PROP_REF);
	const struct software_node_ref_args *ref;
	struct fwnode_reference_args args = {};
	int ret;

	if (IS_ERR(p))
		return PTR_ERR(p);
	if (index >= 2 || p->is_inline || p->length != sizeof(*ref))
		return -EINVAL;
	/* The backend copies the requested nargs even for a shorter declaration. */
	ref = p->pointer;
	if (ref->nargs != 2 || ref->swnode != to_software_node(child) || ref->fwnode)
		return -EINVAL;
	ret = scalar(child, "#link-cells");
	if (ret != 2)
		return ret < 0 ? ret : -EINVAL;
	ret = fwnode_property_get_reference_args(root, "link", "#link-cells", 0, 0, &args);
	if (ret)
		return ret;
	if (args.fwnode != child || args.nargs != 2)
		ret = -EINVAL;
	else if (args.args[0] > 0xffff || args.args[1] > 0xffff)
		ret = -ERANGE;
	else
		ret = args.args[index];
	fwnode_handle_put(args.fwnode);
	return ret;
}

static int property(struct fwnode_handle *root, u8 op, u32 index)
{
	const struct property_entry *p;
	struct fwnode_handle *child;
	const char *model = NULL;
	u32 levels[4];
	int ret;

	switch (op) {
	case BK_FW_ENABLED:
		p = field(root, "enabled", DEV_PROP_U8);
		if (IS_ERR(p))
			return PTR_ERR(p);
		if (!p->is_inline || p->length)
			return -EINVAL;
		return fwnode_property_read_bool(root, "enabled");
	case BK_FW_MODEL:
		p = field(root, "model", DEV_PROP_STRING);
		if (IS_ERR(p))
			return PTR_ERR(p);
		if (p->length != sizeof(model))
			return -EINVAL;
		ret = fwnode_property_string_array_count(root, "model");
		if (ret != 1)
			return ret < 0 ? ret : -EINVAL;
		ret = fwnode_property_read_string(root, "model", &model);
		if (ret || !model)
			return ret ?: -EINVAL;
		return !strcmp(model, "lab-v2");
	case BK_FW_RATE:
		return scalar(root, "rate");
	case BK_FW_COUNT:
	case BK_FW_LEVEL:
		ret = words(root, "levels", levels, ARRAY_SIZE(levels));
		if (ret < 0 || op == BK_FW_COUNT)
			return ret;
		if (index >= ret)
			return -ERANGE;
		return levels[index];
	case BK_FW_CHILD:
	case BK_FW_LINK:
		child = fwnode_get_named_child_node(root, "port");
		if (!child)
			return -ENOENT;
		ret = op == BK_FW_CHILD ? scalar(child, "id") : link_arg(root, child, index);
		fwnode_handle_put(child);
		return ret;
	default:
		return -EPROTO;
	}
}

/* Missing or short-buffer built-ins otherwise fall through to filesystem I/O. */
int bk_fw_preflight(const char *name, size_t capacity)
{
	struct firmware found = {};

	if (!firmware_request_builtin(&found, name))
		return -ENOENT;
	if (found.data != bk_fw_payload || found.size != sizeof(bk_fw_payload))
		return -EBADMSG;
	return capacity < found.size ? -EFBIG : 0;
}

static int load(struct bk_fw_call *tx, u8 op, u32 arg)
{
	struct device *dev = tx->owner->dev;
	const struct firmware *image = NULL;
	int ret;

	if (tx->image || (op == BK_FW_INTO && (!arg || arg > sizeof(tx->buffer))))
		return -EINVAL;
	ret = bk_fw_preflight(BK_FW_IMAGE, op == BK_FW_INTO ? arg : sizeof(tx->buffer));
	if (ret)
		return ret;
	switch (op) {
	case BK_FW_NORMAL:
		ret = request_firmware(&image, BK_FW_IMAGE, dev);
		break;
	case BK_FW_QUIET:
		ret = firmware_request_nowarn(&image, BK_FW_IMAGE, dev);
		break;
	case BK_FW_INTO:
		ret = request_firmware_into_buf(&image, BK_FW_IMAGE, dev, tx->buffer, arg);
		break;
	default:
		return -EPROTO;
	}
	if (ret)
		return ret;
	tx->image = image;
	if (!image || image->size != sizeof(bk_fw_payload) || image->data != bk_fw_payload)
		return -EBADMSG;
	/* The built-in loader copies the bytes but leaves data pointing at .rodata. */
	tx->bytes = op == BK_FW_INTO ? tx->buffer : image->data;
	if (memcmp(tx->bytes, bk_fw_payload, image->size))
		return -EBADMSG;
	return image->size;
}

int bk_fw_dispatch(struct bk_fw_call *tx, const struct bk_call *call,
		   const struct bk_request *req)
{
	const struct bk_fw_edge *edge;
	const struct bk_call *want = &tx->expected;
	int ret;

	lockdep_assert_held(&tx->owner->lock);
	if (!tx->owner->live)
		return -ENODEV;
	if (call->bus != BK_FW_ID || call->entry != BK_FW_ID ||
	    call->channel != tx->plan->channel || call->saved ||
	    call->pc != want->pc || call->reply != want->reply)
		return -EPROTO;
	if (call->pc == tx->plan->count)
		return req->op == BK_OP_FINISH && bk_value(req) == (s32)want->reply ?
			0 : -EPROTO;
	if (call->pc >= ARRAY_SIZE(tx->plan->edges) || tx->publish)
		return -EPROTO;
	edge = &tx->plan->edges[call->pc];
	if (!bk_match(req, edge->op, BK_FW_ROLE, call->pc + 1, edge->arg) ||
	    req->op < BK_FW_ENABLED || req->op > BK_FW_SOC)
		return -EPROTO;
	if (!(tx->owner->grants & BK_FW_RIGHT(req->op))) {
		if (req->op == BK_FW_SOC)
			tx->owner->soc_denials++;
		return -EACCES;
	}
	switch (req->op) {
	case BK_FW_NORMAL:
	case BK_FW_QUIET:
	case BK_FW_INTO:
		ret = load(tx, req->op, req->arg);
		break;
	case BK_FW_BYTE:
		if (!tx->image || req->arg >= tx->image->size)
			return -ERANGE;
		ret = tx->bytes[req->arg];
		break;
	case BK_FW_SOC:
		if (tx->owner->soc)
			return -EALREADY;
		tx->publish = true;
		ret = 0;
		break;
	default:
		ret = property(tx->owner->root, req->op, req->arg);
	}
	if (ret >= 0)
		bk_resume(&tx->expected, req, ret);
	return ret;
}

int bk_fw_commit(struct bk_fw_call *tx)
{
	static struct soc_device_attribute attrs = {
		.machine = "Blood KUnit guest", .family = "Blood synthetic",
		.revision = "2", .soc_id = "bk-99-test",
	};
	struct soc_device *soc;
	int ret;

	lockdep_assert_held(&tx->owner->lock);
	if (!tx->publish || !tx->owner->live || tx->owner->soc ||
	    !(tx->owner->grants & BK_FW_RIGHT(BK_FW_SOC)))
		return -EACCES;
	ret = bk_fw_soc_ready();
	if (ret)
		return ret;
	/* Exercise the error-pointer path without global fault injection. */
	if (tx->owner->fail_soc) {
		tx->owner->soc_injections++;
		soc = ERR_PTR(-ENOMEM);
	} else {
		soc = soc_device_register(&attrs);
	}
	if (IS_ERR_OR_NULL(soc))
		return soc ? PTR_ERR(soc) : -ENODEV;
	tx->owner->soc = soc;
	return 0;
}

int bk_fw_bind(struct bk_fw *s, struct device *dev, const struct software_node *root,
	       u16 grants)
{
	struct fwnode_handle *node = dev_fwnode(dev);

	if (!root || to_software_node(node) != root || grants & ~GENMASK(11, 0))
		return -EINVAL;
	if (s->live)
		return -EALREADY;
	mutex_init(&s->lock);
	s->root = fwnode_handle_get(node);
	if (!s->root)
		return -ENODEV;
	s->dev = get_device(dev);
	s->grants = grants;
	s->live = true;
	return 0;
}

void bk_fw_close(struct bk_fw *s)
{
	guard(mutex)(&s->lock);
	if (!s->live)
		return;
	s->live = false;
	if (s->soc)
		soc_device_unregister(s->soc);
	s->soc = NULL;
	fwnode_handle_put(s->root);
	s->root = NULL;
	put_device(s->dev);
	s->dev = NULL;
}
