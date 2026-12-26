// SPDX-License-Identifier: GPL-2.0-only
/* Bounded platform register offsets. No address conversion or MMIO. */
#include <linux/blood/resources.h>
#include <linux/device.h>
#include <linux/ioport.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/string.h>

struct bk_reg_slot {
	struct bk_reg_spec spec;
	struct resource claim;
};

struct bk_regs {
	struct mutex lock;
	struct platform_device *owner;
	enum { REG_NEW, REG_LIVE, REG_DEAD } phase;
	unsigned int count;
	struct resource root;
	struct bk_reg_slot slot[BK_REG_MAX];
#ifdef CONFIG_BLOOD_REG_KUNIT_TEST
	u8 shadow[256];
	struct bk_regs_witness *witness;
#endif
};

/* Link once built-in. This counter stores no device references or rights. */
static DEFINE_MUTEX(bk_serial_lock);
static u32 bk_last_serial;

static int bk_next_key(struct bk_reg_key *key)
{
	int ret = -EOVERFLOW;

	mutex_lock(&bk_serial_lock);
	if (bk_last_serial < 0x7fffff) {
		key->serial = ++bk_last_serial;
		ret = 0;
	}
	mutex_unlock(&bk_serial_lock);
	return ret;
}

static int bk_release_slot(struct bk_regs *regs, unsigned int n)
{
	struct resource *claim = &regs->slot[n].claim;
	int ret;

	if (claim->parent != &regs->root)
		return -ESTALE;
	ret = release_resource(claim);
	if (ret)
		return ret;
#ifdef CONFIG_BLOOD_REG_KUNIT_TEST
	memset(&regs->shadow[claim->start], 0, resource_size(claim));
#endif
	return 0;
}

static int bk_close_locked(struct bk_regs *regs)
{
	unsigned int n = regs->count;
	int err = 0;

	lockdep_assert_held(&regs->lock);
	regs->phase = REG_DEAD;
	while (n--) {
		int ret;

		if (!regs->slot[n].claim.parent)
			continue;
		ret = bk_release_slot(regs, n);
		if (!err)
			err = ret;
	}
	return err;
}

int bk_regs_revoke(struct bk_regs *regs, struct platform_device *pdev)
{
	int ret;

	if (!regs || regs->owner != pdev)
		return -ENODEV;
	mutex_lock(&regs->lock);
	ret = bk_close_locked(regs);
	mutex_unlock(&regs->lock);
	return ret;
}

static void bk_regs_dispose(struct device *dev, void *data)
{
	struct bk_regs *regs = data;
	int ret = bk_regs_revoke(regs, to_platform_device(dev));

#ifdef CONFIG_BLOOD_REG_KUNIT_TEST
	if (regs->witness) {
		regs->witness->calls++;
		regs->witness->revoke_status = ret;
		regs->witness->remaining = bk_regs_test_claims(regs);
	}
#endif
	WARN_ON_ONCE(ret);
	mutex_destroy(&regs->lock);
}

static int bk_check_window(struct platform_device *pdev,
			   const struct bk_reg_spec *spec, unsigned int n)
{
	const struct resource *r;

	if (!spec->name[0] || !memchr(spec->name, '\0', sizeof(spec->name)))
		return -EINVAL;
	if (!spec->size || spec->start + spec->size > 256)
		return -ERANGE;
#ifndef CONFIG_BLOOD_REG_KUNIT_TEST
	if (spec->test_write)
		return -EOPNOTSUPP;
#endif
	r = platform_get_resource(pdev, IORESOURCE_REG, n);
	if (!r || r != platform_get_resource_byname(pdev, IORESOURCE_REG, spec->name))
		return -ENOENT;
	if (r->flags != IORESOURCE_REG || r->parent || r->child ||
	    r->start != spec->start || r->end != spec->start + spec->size - 1)
		return -EINVAL;
	return 0;
}

struct bk_regs *bk_regs_create(struct platform_device *pdev,
			       const struct bk_reg_spec *spec, unsigned int count)
{
	struct bk_regs *regs;
	unsigned int i;
	int ret;

	if (!pdev || !spec || !count || count > BK_REG_MAX ||
	    count != pdev->num_resources || !pdev->resource)
		return ERR_PTR(-EINVAL);
	for (i = 0; i < count; i++) {
		ret = bk_check_window(pdev, &spec[i], i);
		if (ret)
			return ERR_PTR(ret);
	}
	regs = devres_alloc(bk_regs_dispose, sizeof(*regs), GFP_KERNEL | __GFP_ZERO);
	if (!regs)
		return ERR_PTR(-ENOMEM);
	regs->owner = pdev;
	regs->root.name = "blood-register-offsets";
	regs->root.end = 255;
	regs->root.flags = IORESOURCE_REG;
	regs->count = count;
	for (i = 0; i < count; i++)
		regs->slot[i].spec = spec[i];
	mutex_init(&regs->lock);
	/* devres_get frees the proposed object on an existing match. */
	if (devres_get(&pdev->dev, regs, NULL, NULL) != regs)
		return ERR_PTR(-EEXIST);
	return regs;
}

int bk_regs_begin(struct bk_reg_scope *s, struct bk_regs *regs,
		  struct platform_device *owner, u8 entry, u8 channel)
{
	int ret = -EPROTO;

	if (!regs || regs->owner != owner)
		return -ENODEV;
	mutex_lock(&regs->lock);
	if (regs->phase == REG_DEAD) {
		ret = -ENODEV;
		goto fail;
	}
	if (entry == BK_ENTRY_PROBE) {
		if (channel || regs->phase != REG_NEW)
			goto fail;
	} else {
		if (entry != BK_ENTRY_WORK && entry != BK_REG_DROP)
			goto fail;
		if (regs->phase != REG_LIVE || channel >= regs->count ||
		    !regs->slot[channel].claim.parent) {
			ret = -ENODEV;
			goto fail;
		}
	}
	*s = (struct bk_reg_scope) {
		.regs = regs, .owner = owner, .entry = entry, .channel = channel,
		.selected = BK_REG_MAX,
	};
	return 0;
fail:
	mutex_unlock(&regs->lock);
	return ret;
}

static int bk_select(struct bk_reg_scope *s, const struct bk_request *req)
{
	struct bk_regs *regs = s->regs;
	unsigned int n = req->arg;
	struct bk_reg_slot *slot;
	const struct resource *r;
	int ret;

	if (req->saved || n >= regs->count)
		return -EPROTO;
	if (s->entry != BK_ENTRY_PROBE && (s->pc || n != s->channel))
		return -EACCES;
	slot = &regs->slot[n];
	if (req->op == BK_REG_NAME)
		r = platform_get_resource_byname(s->owner, IORESOURCE_REG, slot->spec.name);
	else
		r = platform_get_resource(s->owner, IORESOURCE_REG, n);
	if (r != &s->owner->resource[n] || r->flags != IORESOURCE_REG ||
	    r->start != slot->spec.start || r->end != slot->spec.start + slot->spec.size - 1)
		return -ENODEV;
	if (s->entry == BK_ENTRY_PROBE) {
		if (slot->claim.parent)
			return -EBUSY;
		slot->claim = (struct resource) {
			.start = r->start, .end = r->end, .name = slot->spec.name,
			.flags = IORESOURCE_REG | IORESOURCE_BUSY,
		};
		ret = request_resource(&regs->root, &slot->claim);
		if (ret)
			return ret;
	} else if (slot->claim.parent != &regs->root) {
		return -ESTALE;
	}
	ret = bk_next_key(&s->key);
	if (ret)
		return ret;
	s->selected = n;
	return s->key.serial << 8;
}

static int bk_use(struct bk_reg_scope *s, const struct bk_request *req)
{
	struct bk_regs *regs = s->regs;
	struct resource *claim;
	u32 key = ((u32)req->saved << 8) | (req->arg >> 16);
	u32 payload = req->arg & 0xffff;
	u8 value = 0;

	if (s->selected >= regs->count || !key || key != s->key.serial)
		return -ESTALE;
	claim = &regs->slot[s->selected].claim;
	if (claim->parent != &regs->root)
		return -ESTALE;
	if (s->entry == BK_REG_DROP) {
		if (req->op != BK_REG_RELEASE || payload)
			return -EPROTO;
		s->dropping = true;
		return 0;
	}
	switch (req->op) {
	case BK_REG_START:
	case BK_REG_SIZE:
		if (payload)
			return -EPROTO;
		value = req->op == BK_REG_START ? claim->start : resource_size(claim);
		break;
#ifdef CONFIG_BLOOD_REG_KUNIT_TEST
	case BK_REG_TEST_READ:
	case BK_REG_TEST_WRITE: {
		unsigned int offset = payload >> 8;
		u8 *cell;

		if (s->entry != BK_ENTRY_WORK)
			return -EACCES;
		if (offset >= resource_size(claim))
			return -ERANGE;
		cell = &regs->shadow[claim->start + offset];
		if (req->op == BK_REG_TEST_WRITE) {
			if (!regs->slot[s->selected].spec.test_write)
				return -EACCES;
			*cell = (u8)payload;
		} else {
			if (payload & 0xff)
				return -EPROTO;
			value = *cell;
		}
		break;
	}
#endif
	default:
		return -EPROTO;
	}
	return (key << 8) | value;
}

int bk_regs_dispatch(struct bk_reg_scope *s, const struct bk_call *call,
		     const struct bk_request *req)
{
	struct bk_regs *regs = s->regs;
	unsigned int i;
	int ret;

	lockdep_assert_held(&regs->lock);
	if (s->owner != regs->owner || regs->phase == REG_DEAD)
		return -ENODEV;
	if (s->finished || call->entry != s->entry || call->bus != BK_BUS_PLATFORM ||
	    call->channel != s->channel || call->pc != s->pc)
		return -EPROTO;
	if (req->op == BK_OP_FINISH) {
		if (!s->pc || req->role || req->resume || req->saved ||
		    req->arg > (s->entry == BK_ENTRY_WORK ? 255 : 0))
			return -EPROTO;
		if (s->entry == BK_ENTRY_PROBE)
			for (i = 0; i < regs->count; i++)
				if (regs->slot[i].claim.parent != &regs->root)
					return -EPROTO;
		if (s->entry == BK_REG_DROP && !s->dropping)
			return -EPROTO;
		s->finished = true;
		return 0;
	}
	if (s->dropping || req->role != BK_REG_ROLE || req->resume != s->pc + 1 ||
	    req->arg > 0xffffff || s->pc >= BK_MAX_STEPS - 1)
		return -EPROTO;
	if (req->op == BK_REG_INDEX || req->op == BK_REG_NAME)
		ret = bk_select(s, req);
	else
		ret = bk_use(s, req);
	if (ret >= 0)
		s->pc++;
	return ret;
}

int bk_regs_end(struct bk_reg_scope *s, int status)
{
	struct bk_regs *regs = s->regs;

	lockdep_assert_held(&regs->lock);
	if (!status && !s->finished)
		status = -EPROTO;
	if (s->entry == BK_ENTRY_PROBE) {
		if (status)
			WARN_ON_ONCE(bk_close_locked(regs));
		else
			regs->phase = REG_LIVE;
	} else if (!status && s->dropping) {
		status = bk_release_slot(regs, s->selected);
	}
	*s = (struct bk_reg_scope) {};
	mutex_unlock(&regs->lock);
	return status;
}

#ifdef CONFIG_BLOOD_REG_KUNIT_TEST
int bk_regs_test_watch(struct bk_regs *regs, struct bk_regs_witness *witness)
{
	int ret = -EBUSY;

	mutex_lock(&regs->lock);
	if (regs->phase == REG_NEW && !regs->witness && witness) {
		regs->witness = witness;
		ret = 0;
	}
	mutex_unlock(&regs->lock);
	return ret;
}

unsigned int bk_regs_test_claims(struct bk_regs *regs)
{
	struct resource *child;
	unsigned int count = 0;

	mutex_lock(&regs->lock);
	for (child = regs->root.child; child; child = child->sibling)
		count++;
	mutex_unlock(&regs->lock);
	return count;
}
#endif
