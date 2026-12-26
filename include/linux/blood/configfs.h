/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_CONFIGFS_H
#define _LINUX_BLOOD_CONFIGFS_H

#define BK_CONTROL_DEBUG 0
#include <linux/blood/controlfs.h>
#include <linux/configfs.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>

/* Two kernel-owned children. Only the lifetime owner changes membership. */
struct bk_config_root {
	struct configfs_subsystem subsys;
	struct config_group *children[2];
	bool registered;
	bool creating;
#ifdef BK_CONTROL_TEST
	bool fail_publish;
	bool fail_attach;
	unsigned int releases;
#endif
};

struct bk_config_child {
	struct config_group group;
	struct config_item_type type;
	struct configfs_attribute period;
	struct configfs_attribute *attrs[2];
	struct bk_control control;
#ifdef BK_CONTROL_TEST
	struct config_group invalid;
	unsigned int *releases;
#endif
};

static inline struct bk_config_child *bk_config_from_item(struct config_item *item)
{
	return container_of(to_config_group(item), struct bk_config_child, group);
}

static ssize_t bk_period_show(struct config_item *item, char *page)
{
	struct bk_config_child *child = bk_config_from_item(item);
	int value;

	if (!bk_control_caller())
		return -EACCES;
	value = bk_control_apply(&child->control, BK_ATTR_READ, 0);
	if (value < 0)
		return value;
	return scnprintf(page, 8, "%d\n", value);
}

static ssize_t bk_period_store(struct config_item *item, const char *buf, size_t count)
{
	struct bk_config_child *child = bk_config_from_item(item);
	u16 value;
	int ret;

	if (!bk_control_caller())
		return -EACCES;
	ret = bk_control_parse(buf, count, &value);
	if (ret)
		return ret;
	ret = bk_control_apply(&child->control, BK_ATTR_INPUT, value);
	if (ret < 0)
		return ret;
	return count;
}

static void bk_config_release(struct config_item *item)
{
	struct bk_config_child *child = bk_config_from_item(item);

#ifdef BK_CONTROL_TEST
	/* The fixture joins removal and drops all held items before exit. */
	configfs_remove_default_groups(&child->group);
	(*child->releases)++;
#endif
	kfree(child);
}

static const struct configfs_item_operations bk_child_ops = {
	.release = bk_config_release,
};

static struct config_group *bk_config_make(struct config_group *parent, const char *name)
{
	struct bk_config_root *root = container_of(to_configfs_subsystem(parent),
						  struct bk_config_root, subsys);
	struct bk_config_child *child;
	bool slow;
	int ret;

	lockdep_assert_held(&root->subsys.su_mutex);
	/* A normal mkdir never holds the owner's creation window. */
	if (!root->creating || !bk_control_caller())
		return ERR_PTR(-EACCES);
	slow = !strcmp(name, "slow");
	if (!slow && strcmp(name, "fast"))
		return ERR_PTR(-EINVAL);
	child = kzalloc(sizeof(*child), GFP_KERNEL);
	if (!child)
		return ERR_PTR(-ENOMEM);
	ret = bk_control_init(&child->control, slow);
	if (ret < 0) {
		kfree(child);
		return ERR_PTR(ret);
	}
	child->period = (struct configfs_attribute) {
		.ca_name = slow ? "slow_ms" : "fast_ms",
		.ca_owner = THIS_MODULE,
		.ca_mode = 0600,
		.show = bk_period_show,
		.store = bk_period_store,
	};
	child->attrs[0] = &child->period;
	child->type.ct_attrs = child->attrs;
	child->type.ct_item_ops = &bk_child_ops;
	child->type.ct_owner = THIS_MODULE;
	config_group_init_type_name(&child->group, name, &child->type);
#ifdef BK_CONTROL_TEST
	child->releases = &root->releases;
	if (root->fail_attach) {
		/* populate_attrs() rejects this group after the outer attribute. */
		config_group_init_type_name(&child->invalid, "invalid", NULL);
		configfs_add_default_group(&child->invalid, &child->group);
	}
#endif
	return &child->group;
}

static void bk_config_drop(struct config_group *parent, struct config_item *item)
{
	config_item_put(item);
}

static const struct configfs_group_operations bk_root_ops = {
	.make_group = bk_config_make,
	.drop_item = bk_config_drop,
};

static const struct config_item_type bk_root_type = {
	.ct_owner = THIS_MODULE,
	.ct_group_ops = &bk_root_ops,
};

/* Zeroed storage must outlive unregister. Use only short, fixed root names. */
static inline int bk_config_register(struct bk_config_root *root, const char *name)
{
	struct config_group *parent = &root->subsys.su_group;
	int ret;

	if (root->registered)
		return -EALREADY;
	if (!*name || strlen(name) >= CONFIGFS_ITEM_NAME_LEN || strchr(name, '/') ||
	    !strcmp(name, ".") || !strcmp(name, ".."))
		return -EINVAL;
	mutex_init(&root->subsys.su_mutex);
	config_group_init_type_name(parent, name, &bk_root_type);
	ret = configfs_register_subsystem(&root->subsys);
	if (ret)
		config_group_put(parent);
	else
		root->registered = true;
	return ret;
}

static inline int bk_config_add(struct bk_config_root *root, unsigned int slot)
{
	struct config_group *parent = &root->subsys.su_group;
	struct config_group *child;
	int ret;

	if (!root->registered)
		return -ENODEV;
	if (slot >= ARRAY_SIZE(root->children))
		return -EINVAL;
	if (root->children[slot])
		return -EEXIST;
	mutex_lock(&root->subsys.su_mutex);
	root->creating = true;
	child = bk_root_ops.make_group(parent, slot ? "slow" : "fast");
	root->creating = false;
	mutex_unlock(&root->subsys.su_mutex);
	if (IS_ERR(child))
		return PTR_ERR(child);

	/* Registration links the group and takes its own references. */
#ifdef BK_CONTROL_TEST
	if (root->fail_publish)
		ret = -ENOMEM;
	else
#endif
		ret = configfs_register_group(parent, child);
	if (ret) {
		bk_control_close(&bk_config_from_item(&child->cg_item)->control);
		bk_root_ops.drop_item(parent, &child->cg_item);
		return ret;
	}
	root->children[slot] = child;
	return 0;
}

static inline void bk_config_remove(struct bk_config_root *root, unsigned int slot)
{
	struct config_group *child;

	if (slot >= ARRAY_SIZE(root->children))
		return;
	child = root->children[slot];
	if (!child)
		return;
	root->children[slot] = NULL;
	bk_control_close(&bk_config_from_item(&child->cg_item)->control);
	/* The configfs fragment drains show/store outside both client locks. */
	configfs_unregister_group(child);
	bk_root_ops.drop_item(&root->subsys.su_group, &child->cg_item);
}

static inline void bk_config_unregister(struct bk_config_root *root)
{
	int i;

	if (!root->registered)
		return;
	root->registered = false;
	for (i = ARRAY_SIZE(root->children) - 1; i >= 0; i--)
		bk_config_remove(root, i);
	configfs_unregister_subsystem(&root->subsys);
	config_group_put(&root->subsys.su_group);
}

#endif /* _LINUX_BLOOD_CONFIGFS_H */
