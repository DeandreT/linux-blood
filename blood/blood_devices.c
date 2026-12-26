// SPDX-License-Identifier: GPL-2.0-only
/* Private software-only source and monitor families. */
#include <linux/auxiliary_bus.h>
#include <linux/array_size.h>
#include <linux/blood/devices.h>
#include <linux/device/faux.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/kref.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/slab.h>

static DEFINE_IDA(bk_device_ids);

struct bk_child {
	struct auxiliary_device aux;
	struct bk_devices *owner;
	struct device *supplier;
	enum bk_device_slot slot;
	u32 value;
	int probe_status;
	bool detached;
};

struct bk_devices {
	struct kref refs;
	/* Serialize whole transactions. No bus callback takes this mutex. */
	struct mutex lock;
	int id;
	u8 channel;
	u8 count;
	u8 entry;
	u8 pc;
	u64 reply;
	bool live;
	bool closed;
	struct faux_device *parent;
	struct bk_child *source;
	struct bk_child *monitor;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_DEVICES_KUNIT_TEST)
	bool bad_property;
	atomic_t probes[3];
	atomic_t removed;
	atomic_t released[3];
#endif
};

static void bk_record_remove(struct bk_devices *set, enum bk_device_slot slot)
{
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_DEVICES_KUNIT_TEST)
	int old;

	do {
		old = atomic_read(&set->removed);
	} while (atomic_cmpxchg(&set->removed, old, old * 10 + slot + 1) != old);
#endif
}

static void bk_owner_release(struct kref *refs)
{
	struct bk_devices *set = container_of(refs, struct bk_devices, refs);

	ida_free(&bk_device_ids, set->id);
	kfree(set);
}

struct bk_devices *bk_devices_alloc(u8 channel)
{
	struct bk_devices *set;
	int id;

	set = kzalloc_obj(*set);
	if (!set)
		return ERR_PTR(-ENOMEM);
	id = ida_alloc(&bk_device_ids, GFP_KERNEL);
	if (id < 0) {
		kfree(set);
		return ERR_PTR(id);
	}
	kref_init(&set->refs);
	mutex_init(&set->lock);
	set->id = id;
	set->channel = channel;
	return set;
}

void bk_devices_put(struct bk_devices *set)
{
	bk_devices_close(set);
	kref_put(&set->refs, bk_owner_release);
}

/* Only immutable registration data is borrowed while the child is bound. */
struct bk_parent_data {
	struct bk_devices *owner;
};

static int bk_parent_probe(struct faux_device *parent)
{
	struct bk_parent_data *data;

	data = devm_kzalloc(&parent->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	faux_device_set_drvdata(parent, data);
	return 0;
}

static void bk_parent_remove(struct faux_device *parent)
{
	struct bk_parent_data *data = faux_device_get_drvdata(parent);

	if (data->owner)
		bk_record_remove(data->owner, BK_DEVICE_PARENT);
}

static const struct faux_device_ops bk_parent_ops = {
	.probe = bk_parent_probe,
	.remove = bk_parent_remove,
};

static int bk_create_parent(struct bk_devices *set, u8 count)
{
	struct bk_parent_data *data;
	char name[48];

	snprintf(name, sizeof(name), "blood-software-%d", set->id);
	set->parent = faux_device_create(name, NULL, &bk_parent_ops);
	if (!set->parent)
		return -ENODEV;
	data = faux_device_get_drvdata(set->parent);
	data->owner = set;
	set->count = count;
	return 0;
}

static void bk_child_release(struct device *dev)
{
	struct bk_child *child = container_of(dev, struct bk_child, aux.dev);
	struct bk_devices *set = child->owner;

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_DEVICES_KUNIT_TEST)
	atomic_inc(&set->released[child->slot]);
#endif
	/* The node, parent and creator may all outlive device_del(). */
	if (dev->fwnode)
		fwnode_remove_software_node(dev->fwnode);
	put_device(dev->parent);
	kref_put(&set->refs, bk_owner_release);
	kfree(child);
}

static int bk_child_probe(struct auxiliary_device *aux, enum bk_device_slot slot)
{
	struct device *dev = &aux->dev;
	struct bk_parent_data *data;
	struct bk_child *child;
	struct bk_devices *set;
	u32 value, instance;
	int ret;

	/* The match name alone does not establish the enclosing storage. */
	if (dev->release != bk_child_release)
		return -ENODEV;
	child = container_of(aux, struct bk_child, aux);
	set = child->owner;
	if (child->slot != slot || child->detached || !set->parent ||
	    dev->parent != &set->parent->dev)
		return -ENODEV;
	data = dev_get_drvdata(dev->parent);
	if (!data || data->owner != set)
		return -ENODEV;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_DEVICES_KUNIT_TEST)
	atomic_inc(&set->probes[slot]);
#endif
	ret = device_property_read_u32(dev, "blood,instance", &instance);
	if (!ret)
		ret = device_property_read_u32(dev, "blood,value", &value);
	if (!ret && (instance != set->id || value != (slot == BK_DEVICE_SOURCE ? 17 : 33)))
		ret = -EINVAL;
	if (!ret) {
		if (slot == BK_DEVICE_MONITOR)
			child->supplier = get_device(&set->source->aux.dev);
		child->value = value;
		auxiliary_set_drvdata(aux, child);
	}
	child->probe_status = ret;
	return ret;
}

static int bk_source_probe(struct auxiliary_device *aux, const struct auxiliary_device_id *id)
{
	return bk_child_probe(aux, BK_DEVICE_SOURCE);
}

static int bk_monitor_probe(struct auxiliary_device *aux, const struct auxiliary_device_id *id)
{
	return bk_child_probe(aux, BK_DEVICE_MONITOR);
}

static void bk_child_remove(struct auxiliary_device *aux)
{
	struct bk_child *child = auxiliary_get_drvdata(aux);

	child->detached = true;
	auxiliary_set_drvdata(aux, NULL);
	put_device(child->supplier);
	child->supplier = NULL;
	bk_record_remove(child->owner, child->slot);
}

static const struct auxiliary_device_id bk_source_ids[] = {
	{ .name = KBUILD_MODNAME ".source" },
	{}
};
MODULE_DEVICE_TABLE(auxiliary, bk_source_ids);

static const struct auxiliary_device_id bk_monitor_ids[] = {
	{ .name = KBUILD_MODNAME ".monitor" },
	{}
};
MODULE_DEVICE_TABLE(auxiliary, bk_monitor_ids);

static struct auxiliary_driver bk_source_driver = {
	.name = "source",
	.id_table = bk_source_ids,
	.probe = bk_source_probe,
	.remove = bk_child_remove,
	.driver = {
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
		.suppress_bind_attrs = true,
	},
};

static struct auxiliary_driver bk_monitor_driver = {
	.name = "monitor",
	.id_table = bk_monitor_ids,
	.probe = bk_monitor_probe,
	.remove = bk_child_remove,
	.driver = {
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
		.suppress_bind_attrs = true,
	},
};

static int __init bk_devices_init(void)
{
	int ret;

	ret = auxiliary_driver_register(&bk_source_driver);
	if (ret)
		return ret;
	ret = auxiliary_driver_register(&bk_monitor_driver);
	if (ret)
		auxiliary_driver_unregister(&bk_source_driver);
	return ret;
}
device_initcall(bk_devices_init);

static int bk_child_value(struct bk_child *child)
{
	struct device *dev = &child->aux.dev;

	guard(device)(dev);
	if (!device_is_bound(dev) || auxiliary_get_drvdata(&child->aux) != child)
		return child->probe_status ?: -ENODEV;
	return child->value;
}

static int bk_add_child(struct bk_devices *set, enum bk_device_slot slot)
{
	bool source = slot == BK_DEVICE_SOURCE;
	struct property_entry props[] = {
		PROPERTY_ENTRY_U32("blood,instance", set->id),
		PROPERTY_ENTRY_U32("blood,value", source ? 17 : 33),
		{}
	};
	struct fwnode_handle *node;
	struct bk_child *child;
	struct device *dev;
	int ret;

	if (!source && bk_child_value(set->source) < 0)
		return -ENODEV;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_DEVICES_KUNIT_TEST)
	if (!source && set->bad_property)
		props[1] = PROPERTY_ENTRY_U32("blood,value", 0);
#endif
	child = kzalloc_obj(*child);
	if (!child)
		return -ENOMEM;
	child->owner = set;
	child->slot = slot;
	child->probe_status = -ENODEV;
	child->aux.name = source ? "source" : "monitor";
	child->aux.id = set->id;
	dev = &child->aux.dev;
	dev->parent = &set->parent->dev;
	dev->release = bk_child_release;
	ret = auxiliary_device_init(&child->aux);
	if (ret) {
		kfree(child);
		return ret;
	}
	kref_get(&set->refs);
	get_device(dev->parent);
	node = fwnode_create_software_node(props, NULL);
	if (IS_ERR(node)) {
		ret = PTR_ERR(node);
		goto uninit;
	}
	device_set_node(dev, node);
	ret = auxiliary_device_add(&child->aux);
	if (ret)
		goto uninit;

	/* A successful device_add does not imply that the probe succeeded. */
	ret = bk_child_value(child);
	if (ret < 0) {
		auxiliary_device_delete(&child->aux);
		goto uninit;
	}
	if (source)
		set->source = child;
	else
		set->monitor = child;
	return 0;
uninit:
	auxiliary_device_uninit(&child->aux);
	return ret;
}

static void bk_drop_child(struct bk_child **slot)
{
	struct bk_child *child = *slot;

	if (!child)
		return;
	*slot = NULL;
	auxiliary_device_delete(&child->aux);
	auxiliary_device_uninit(&child->aux);
}

static void bk_close_locked(struct bk_devices *set)
{
	set->closed = true;
	set->live = false;
	bk_drop_child(&set->monitor);
	bk_drop_child(&set->source);
	if (set->parent) {
		faux_device_destroy(set->parent);
		set->parent = NULL;
	}
}

void bk_devices_close(struct bk_devices *set)
{
	guard(mutex)(&set->lock);
	bk_close_locked(set);
}

struct device *bk_devices_get(struct bk_devices *set, enum bk_device_slot slot)
{
	guard(mutex)(&set->lock);
	if (!set->live)
		return NULL;
	switch (slot) {
	case BK_DEVICE_PARENT:
		return get_device(&set->parent->dev);
	case BK_DEVICE_SOURCE:
		return get_device(&set->source->aux.dev);
	case BK_DEVICE_MONITOR:
		return set->monitor ? get_device(&set->monitor->aux.dev) : NULL;
	default:
		return NULL;
	}
}

int bk_devices_begin(struct bk_devices *set, u8 entry, u8 *channel)
{
	int ret = -ENODEV;

	mutex_lock(&set->lock);
	if (set->closed)
		goto out;
	switch (entry) {
	case BK_ENTRY_PROBE:
		if (set->live) {
			ret = -EALREADY;
			goto out;
		}
		break;
	case BK_ENTRY_DEVICES_DETACH:
		if (!set->monitor || bk_child_value(set->monitor) < 0)
			goto out;
		fallthrough;
	case BK_ENTRY_DEVICES_READ:
		if (!set->live)
			goto out;
		break;
	default:
		ret = -EINVAL;
		goto out;
	}
	set->entry = entry;
	set->pc = 0;
	set->reply = 0;
	*channel = set->channel;
	return 0;
out:
	mutex_unlock(&set->lock);
	return ret;
}

static int bk_probe_edge(struct bk_devices *set, const struct bk_request *req)
{
	switch (set->pc) {
	case 0:
		if (!set->parent && (req->arg == 1 || req->arg == 2) &&
		    bk_match(req, BK_OP_DEVICES_CREATE, BK_ROLE_DEVICES, 1, req->arg))
			return bk_create_parent(set, req->arg);
		break;
	case 1:
		if (set->parent && !set->source &&
		    bk_match(req, BK_OP_DEVICES_SOURCE, BK_ROLE_DEVICES, 2, 0))
			return bk_add_child(set, BK_DEVICE_SOURCE);
		break;
	case 2:
		if (set->count == 2 && set->source && !set->monitor &&
		    bk_match(req, BK_OP_DEVICES_MONITOR, BK_ROLE_DEVICES, 3, 0))
			return bk_add_child(set, BK_DEVICE_MONITOR);
		break;
	}
	if (set->source && set->pc == set->count + 1 &&
	    (set->count == 1 || set->monitor) && bk_match(req, BK_OP_FINISH, 0, 0, 0))
		return 0;
	return -EPROTO;
}

static int bk_bound_state(struct bk_devices *set)
{
	int source = bk_child_value(set->source);
	int monitor;

	if (source < 0 || !set->monitor)
		return source;
	monitor = bk_child_value(set->monitor);
	if (monitor == -ENODEV)
		return source;
	if (monitor < 0)
		return monitor;
	return source | monitor << 8;
}

static int bk_live_edge(struct bk_devices *set, const struct bk_request *req)
{
	if (set->entry == BK_ENTRY_DEVICES_READ) {
		if (!set->pc && bk_match(req, BK_OP_DEVICES_BOUND, BK_ROLE_DEVICES, 1, 0))
			return bk_bound_state(set);
		if (set->pc == 1 && bk_match(req, BK_OP_FINISH, 0, 0, (u16)req->arg))
			return 0;
	} else if (set->entry == BK_ENTRY_DEVICES_DETACH) {
		if (!set->pc && bk_match(req, BK_OP_DEVICES_DETACH, BK_ROLE_DEVICES, 1, 0))
			return 0;
		/* Commit only after a valid terminal decision. Keep the device registered. */
		if (set->pc == 1 && bk_match(req, BK_OP_FINISH, 0, 0, 0)) {
			device_release_driver(&set->monitor->aux.dev);
			return bk_child_value(set->monitor) == -ENODEV ? 0 : -EBUSY;
		}
	}
	return -EPROTO;
}

int bk_devices_dispatch(struct bk_devices *set, const struct bk_call *call,
			const struct bk_request *req)
{
	int ret;

	lockdep_assert_held(&set->lock);
	if (call->bus != BK_BUS_DEVICES || call->channel != set->channel ||
	    call->entry != set->entry || call->saved || call->pc != set->pc ||
	    call->reply != set->reply)
		return -EPROTO;
	ret = set->entry == BK_ENTRY_PROBE ? bk_probe_edge(set, req) : bk_live_edge(set, req);
	if (ret >= 0 && req->op != BK_OP_FINISH) {
		set->pc = req->resume;
		set->reply = (u64)req->op << 56 | (u64)req->role << 48 | (u32)ret;
	}
	return ret;
}

void bk_devices_end(struct bk_devices *set, u8 entry, int status)
{
	lockdep_assert_held(&set->lock);
	if (entry == BK_ENTRY_PROBE) {
		if (status)
			bk_close_locked(set);
		else
			set->live = true;
	}
	set->entry = 0;
	mutex_unlock(&set->lock);
}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_DEVICES_KUNIT_TEST)
void bk_devices_test_bad_property(struct bk_devices *set)
{
	set->bad_property = true;
}

void bk_devices_test_stats(struct bk_devices *set, struct bk_devices_stats *stats)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(stats->released); i++) {
		stats->probes[i] = atomic_read(&set->probes[i]);
		stats->released[i] = atomic_read(&set->released[i]);
	}
	stats->removed = atomic_read(&set->removed);
}
#endif

MODULE_DESCRIPTION("Blood synthetic software device ownership");
MODULE_LICENSE("GPL");
