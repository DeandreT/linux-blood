// SPDX-License-Identifier: GPL-2.0-only
/* A single synchronous Blood invocation over a device-owned byte array. */
#include <linux/build_bug.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/preempt.h>
#include <linux/property.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "resource.h"

static_assert(sizeof(u64) == 8 && sizeof(s64) == 8 && sizeof(u32) == 4);
static_assert(__same_type(&bk_resource_invoke_v2, int (*)(struct bk_resource *, u32 *)));
static_assert(__same_type(&bk_resource_policy_v2, s64 (*)(u64)));
static_assert(__same_type(&bk_resource_size_v2, s64 (*)(u64)));
static_assert(__same_type(&bk_resource_read32_v2, s64 (*)(u64, u32)));

enum bk_step {
	BK_NEED_SIZE,
	BK_NEED_READ,
	BK_READING,
	BK_DONE,
	BK_FAILED,
};

struct bk_scope {
	struct task_struct *owner;
	struct bk_resource *resource;
	const struct bk_resource_config *provider;
	u64 token;
	enum bk_step step;
	int first;
	u32 observed;
};

/*
 * The direct ABI allows one invocation across all devices. The registry
 * protects publication, operation admission and closing. The device's use
 * mutex spans the actual call; never block on it under the registry lock.
 */
struct bk_slot {
	struct bk_scope *published;
	u64 generation;
};

static DEFINE_MUTEX(registry);
static struct bk_slot direct_slot;

static struct bk_scope *lookup_scope(const struct bk_slot *slot, u64 token)
{
	struct bk_scope *s = slot->published;

	lockdep_assert_held(&registry);
	if (!s || s->token != token || s->owner != current)
		return NULL;
	return s;
}

/* Read-only credential check. It cannot mint, consume or transfer a right. */
int bk_resource_check_token(struct bk_resource *resource, u64 token)
{
	struct bk_scope *s;

	if (!in_task())
		return -ESTALE;
	guard(mutex)(&registry);
	s = lookup_scope(&direct_slot, token);
	if (!s || s->resource != resource)
		return -ESTALE;
	return resource->closed ? -ENODEV : 0;
}

static int fail_scope(struct bk_scope *s, int error)
{
	if (!s->first)
		s->first = error;
	s->step = BK_FAILED;
	return s->first;
}

static int authorize(struct bk_scope *s, enum bk_step expected, u32 right)
{
	if (s->first)
		return s->first;
	if (s->resource->closed || s->resource->provider != s->provider)
		return fail_scope(s, -ENODEV);
	if (s->step != expected)
		return fail_scope(s, -EPROTO);
	if (!(s->provider->rights & right))
		return fail_scope(s, -EACCES);
	return 0;
}

static s64 checked_size(const struct bk_slot *slot, u64 invocation)
{
	const struct bk_resource_config *p;
	struct bk_scope *s;
	int ret;

	if (!in_task())
		return -ESTALE;
	guard(mutex)(&registry);
	s = lookup_scope(slot, invocation);
	if (!s)
		return -ESTALE;
	ret = authorize(s, BK_NEED_SIZE, BK_RESOURCE_SIZE);
	if (ret)
		return ret;

	s->step = BK_NEED_READ;
	s->resource->trace.sizes++;
	p = s->provider;
	if (p->size_error)
		return fail_scope(s, p->size_error);
	if (p->length > S64_MAX)
		return fail_scope(s, -EOVERFLOW);
	if (p->length > sizeof(p->bytes))
		return fail_scope(s, -ERANGE);
	return p->length;
}

noinline s64 bk_resource_size_v2(u64 invocation)
{
	return checked_size(&direct_slot, invocation);
}

static s64 read_provider(struct bk_scope *s, u32 offset)
{
	const struct bk_resource_config *p = s->provider;
	struct bk_resource *r = s->resource;
	unsigned long left;

	lockdep_assert_held(&registry);
	lockdep_assert_held(&r->use);
	s->step = BK_READING;
	if (offset != 4)
		return fail_scope(s, -EACCES);
	if (p->length < sizeof(u32) || offset > p->length - sizeof(u32) ||
	    offset > sizeof(p->bytes) - sizeof(u32))
		return fail_scope(s, -ERANGE);

	r->trace.reads++;
	if (p->read_error)
		fail_scope(s, p->read_error);
	if (p->pause_read) {
		/* Hold only the lifetime pin while the synthetic provider sleeps. */
		complete(&r->reading);
		mutex_unlock(&registry);
		left = wait_for_completion_timeout(&r->resume, msecs_to_jiffies(10000));
		mutex_lock(&registry);
		if (!left) {
			r->trace.timed_out = true;
			return fail_scope(s, -ETIMEDOUT);
		}
	}
	if (s->first)
		return s->first;
	if (r->closed)
		return fail_scope(s, -ENODEV);
	s->observed = get_unaligned_le32(p->bytes + offset);
	r->trace.observed = s->observed;
	r->trace.accesses++;
	s->step = BK_DONE;
	return s->observed;
}

static s64 checked_read(const struct bk_slot *slot, u64 invocation, u32 offset)
{
	struct bk_scope *s;
	int ret;

	if (!in_task())
		return -ESTALE;
	guard(mutex)(&registry);
	s = lookup_scope(slot, invocation);
	if (!s)
		return -ESTALE;
	ret = authorize(s, BK_NEED_READ, BK_RESOURCE_READ);
	if (ret)
		return ret;
	return read_provider(s, offset);
}

noinline s64 bk_resource_read32_v2(u64 invocation, u32 offset)
{
	return checked_read(&direct_slot, invocation, offset);
}

static int publish_scope(struct bk_slot *slot, struct bk_resource *r, struct bk_scope *s)
{
	guard(mutex)(&registry);
	if (r->closed)
		return -ENODEV;
	if (slot->published)
		return -EBUSY;
	if (slot->generation == U64_MAX)
		return -EOVERFLOW;
	if (!mutex_trylock(&r->use))
		return -EBUSY;
	s->resource = r;
	s->provider = r->provider;
	s->owner = current;
	s->token = ++slot->generation;
	s->step = BK_NEED_SIZE;
	slot->published = s;
	return 0;
}

static int finish_scope(struct bk_slot *slot, struct bk_scope *s, s64 result, u32 *output)
{
	struct bk_resource *r = s->resource;
	int ret = 0;

	guard(mutex)(&registry);
	if (s->first)
		ret = s->first;
	else if (r->closed)
		ret = -ENODEV;
	else if (s->step == BK_NEED_READ && s->provider->length < 8 && result == -ERANGE)
		ret = -ERANGE;
	else if (s->step != BK_DONE || result != (s->observed & U16_MAX))
		ret = -EPROTO;
	else
		*output = result;

	slot->published = NULL;
	r->trace.revokes++;
	mutex_unlock(&r->use);
	return ret;
}

/* The caller owns a reference for the entire sleepable operation. */
noinline int bk_resource_invoke_v2(struct bk_resource *resource, u32 *output)
{
	struct bk_scope scope = { };
	s64 result;
	int ret;

	if (!resource || !output || !in_task())
		return -EINVAL;
	ret = publish_scope(&direct_slot, resource, &scope);
	if (ret)
		return ret;
	resource->trace.token = scope.token;
	resource->trace.calls++;
	result = bk_resource_policy_v2(scope.token);
	resource->trace.raw = result;
	return finish_scope(&direct_slot, &scope, result, output);
}

#if IS_ENABLED(CONFIG_KUNIT)
/*
 * Exercise malformed C sequences on the fixture's managed bytes. The slot
 * and its last three generations stay on this task's stack. Neither the
 * hidden imports nor an invocation on another device can see these tokens.
 */
int bk_resource_scope_checks(struct bk_resource *r, struct bk_resource *other,
			     struct bk_scope_checks *checks, u32 *output)
{
	struct bk_slot slot = { .generation = U64_MAX - 3 };
	struct bk_scope scope = { }, nested = { };
	u64 stale;
	int ret;

	ret = publish_scope(&slot, r, &scope);
	if (ret)
		return ret;
	stale = scope.token;
	checks->premature = checked_read(&slot, scope.token, 4);
	ret = finish_scope(&slot, &scope, 0, output);
	if (ret != -EPROTO)
		return -EPROTO;

	scope = (struct bk_scope){ };
	ret = publish_scope(&slot, r, &scope);
	if (ret)
		return ret;
	checks->stale = checked_size(&slot, stale);
	/* A distinct, idle device rules out contention on r->use. */
	checks->nested = publish_scope(&slot, other, &nested);
	if (!checks->nested)
		finish_scope(&slot, &nested, 0, output);
	if (checked_size(&slot, scope.token) != 8)
		goto unexpected;
	checks->bad_offset = checked_read(&slot, scope.token, 0);
	ret = finish_scope(&slot, &scope, 0, output);
	if (ret != -EACCES)
		return -EPROTO;

	scope = (struct bk_scope){ };
	ret = publish_scope(&slot, r, &scope);
	if (ret)
		return ret;
	if (checked_size(&slot, scope.token) != 8)
		goto unexpected;
	checks->first_read = checked_read(&slot, scope.token, 4);
	checks->duplicate = checked_read(&slot, scope.token, 4);
	ret = finish_scope(&slot, &scope, 0, output);
	if (ret != -EPROTO)
		return -EPROTO;

	scope = (struct bk_scope){ };
	checks->exhausted = publish_scope(&slot, r, &scope);
	if (!checks->exhausted)
		goto unexpected;
	return 0;

unexpected:
	finish_scope(&slot, &scope, 0, output);
	return -EPROTO;
}
#endif

#define BK_RESOURCE_NAME "bk-direct-resource"

static const struct device_type bk_resource_type = {
	.name = BK_RESOURCE_NAME,
};

static void free_resource(struct kref *ref)
{
	kfree(container_of(ref, struct bk_resource, refs));
}

void bk_resource_put(struct bk_resource *r)
{
	kref_put(&r->refs, free_resource);
}

static void close_resource(struct bk_resource *r)
{
	scoped_guard(mutex, &registry) {
		r->closed = true;
		complete_all(&r->closing);
	}
	/* A worker may need registry to finish. Drain outside that lock. */
	scoped_guard(mutex, &r->use) {
		r->provider = NULL;
		complete_all(&r->drained);
	}
}

static void release_resource_handle(void *data)
{
	struct bk_resource *r = data;

	close_resource(r);
	bk_resource_put(r);
}

static int resource_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct bk_resource_config *config = dev_get_platdata(dev);
	struct bk_resource *r;
	int ret;

	if (dev->type != &bk_resource_type || strcmp(pdev->name, BK_RESOURCE_NAME) ||
	    device_has_driver_override(dev) || dev_fwnode(dev) || pdev->num_resources ||
	    !config)
		return -ENODEV;
	if (config->size_error > 0 || config->size_error < -MAX_ERRNO ||
	    config->read_error > 0 || config->read_error < -MAX_ERRNO)
		return -EINVAL;

	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	kref_init(&r->refs);
	mutex_init(&r->use);
	init_completion(&r->reading);
	init_completion(&r->resume);
	init_completion(&r->closing);
	init_completion(&r->drained);
	r->provider = devm_kmemdup(dev, config, sizeof(*config), GFP_KERNEL);
	if (!r->provider) {
		bk_resource_put(r);
		return -ENOMEM;
	}
	/* The release action runs before devres frees the backing bytes. */
	ret = devm_add_action_or_reset(dev, release_resource_handle, r);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, r);
	return 0;
}

static void resource_shutdown(struct platform_device *pdev)
{
	close_resource(platform_get_drvdata(pdev));
}

static struct platform_driver resource_driver = {
	.probe = resource_probe,
	.shutdown = resource_shutdown,
	.driver.name = BK_RESOURCE_NAME,
	.driver.probe_type = PROBE_FORCE_SYNCHRONOUS,
};
module_platform_driver(resource_driver);

struct platform_device *bk_resource_create(const struct bk_resource_config *config)
{
	struct platform_device *pdev;
	int ret;

	pdev = platform_device_alloc(BK_RESOURCE_NAME, PLATFORM_DEVID_AUTO);
	if (!pdev)
		return ERR_PTR(-ENOMEM);
	pdev->dev.type = &bk_resource_type;
	ret = platform_device_add_data(pdev, config, sizeof(*config));
	if (!ret)
		ret = platform_device_add(pdev);
	if (ret) {
		platform_device_put(pdev);
		return ERR_PTR(ret);
	}
	return pdev;
}

struct bk_resource *bk_resource_get(struct platform_device *pdev)
{
	struct bk_resource *r = NULL;

	device_lock(&pdev->dev);
	if (pdev->dev.driver == &resource_driver.driver) {
		r = platform_get_drvdata(pdev);
		if (r)
			kref_get(&r->refs);
	}
	device_unlock(&pdev->dev);
	return r ?: ERR_PTR(-ENODEV);
}

MODULE_DESCRIPTION("Blood direct synthetic resource fixture");
MODULE_LICENSE("GPL");
