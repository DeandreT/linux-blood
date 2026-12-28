// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/regmap.h>
#include <linux/blood/regmap_test.h>
#include <linux/blood/tcg_guest.h>
#include <linux/hardirq.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/sched.h>
#include <linux/slab.h>

enum { CONTROL, SAMPLE, NR_REGS };
enum { GAIN, ALARM, NR_FIELDS };

static const struct reg_default defaults[] = { { CONTROL, 0xa9 } };
static const struct reg_field fields[] = {
	[GAIN] = REG_FIELD(CONTROL, 0, 2),
	[ALARM] = REG_FIELD(CONTROL, 4, 6),
};

struct rm_ram {
	u8 bytes[NR_REGS];
#ifdef BK_RM_TEST_CONTROLS
	bool fail_read, fail_write;
	struct bk_rm_stats stats;
#endif
};

struct bk_rm {
	struct mutex gate;
	const void *key;
	struct rm_ram ram;
	struct regmap *map;
	struct regmap_field *field[NR_FIELDS];
	struct bk_rm_tx *active;
	bool stopping, cache_only, pending, retry_write;
};

static bool admitted_context(void)
{
	return in_task() && preemptible() && (current->flags & PF_KTHREAD) &&
	       !current->mm && bk_tcg_guest();
}

/* Fixed callbacks. The map never refers to a device or external bus. */
static int ram_read(void *context, unsigned int reg, unsigned int *value)
{
	struct rm_ram *ram = context;

	if (reg >= NR_REGS)
		return -ERANGE;
#ifdef BK_RM_TEST_CONTROLS
	ram->stats.reads++;
	if (ram->fail_read) {
		ram->fail_read = false;
		ram->stats.errors++;
		return -EIO;
	}
#endif
	*value = ram->bytes[reg];
	return 0;
}

static int ram_write(void *context, unsigned int reg, unsigned int value)
{
	struct rm_ram *ram = context;

	if (reg != CONTROL || value > U8_MAX)
		return -ERANGE;
#ifdef BK_RM_TEST_CONTROLS
	ram->stats.writes++;
	if (ram->fail_write) {
		ram->fail_write = false;
		ram->stats.errors++;
		return -EIO;
	}
	ram->stats.stored++;
#endif
	ram->bytes[reg] = value;
	return 0;
}

static bool ram_volatile(struct device *dev, unsigned int reg)
{
	return reg == SAMPLE;
}

static bool ram_writeable(struct device *dev, unsigned int reg)
{
	return reg == CONTROL;
}

static const struct regmap_config ram_config = {
	.name = "blood-private-ram",
	.reg_bits = 8, .val_bits = 8, .reg_stride = 1, .max_register = NR_REGS - 1,
	.reg_read = ram_read, .reg_write = ram_write,
	.volatile_reg = ram_volatile, .writeable_reg = ram_writeable,
	.reg_defaults = defaults, .num_reg_defaults = ARRAY_SIZE(defaults),
	.cache_type = REGCACHE_FLAT,
};

/* Called only on unpublished setup failure or with excluded admissions. */
static void release_map(struct bk_rm *o)
{
	unsigned int i;

	for (i = NR_FIELDS; i--;) {
		if (!o->field[i])
			continue;
		regmap_field_free(o->field[i]);
		o->field[i] = NULL;
#ifdef BK_RM_TEST_CONTROLS
		o->ram.stats.frees++;
#endif
	}
	if (o->map) {
#ifdef BK_RM_TEST_CONTROLS
		o->ram.stats.freed_at_exit = o->ram.stats.frees;
		o->ram.stats.exits++;
#endif
		regmap_exit(o->map);
		o->map = NULL;
	}
}

static int setup_map(struct bk_rm *o, bool partial)
{
	struct regmap *map;
	unsigned int i;

	o->ram.bytes[CONTROL] = defaults[0].def;
	o->ram.bytes[SAMPLE] = 42;
	map = regmap_init(NULL, NULL, &o->ram, &ram_config);
	if (IS_ERR(map))
		return PTR_ERR(map);
	o->map = map;
#ifdef BK_RM_TEST_CONTROLS
	o->ram.stats.maps++;
#endif
	if (regmap_get_device(map) || regmap_get_max_register(map) != SAMPLE ||
	    regmap_get_reg_stride(map) != 1 || regmap_get_val_bytes(map) != 1)
		return -EINVAL;
	for (i = 0; i < NR_FIELDS; i++) {
		struct regmap_field *f;

		if (partial && i == ALARM)
			return -ECANCELED;
		f = regmap_field_alloc(map, fields[i]);
		if (IS_ERR(f))
			return PTR_ERR(f);
		o->field[i] = f;
#ifdef BK_RM_TEST_CONTROLS
		o->ram.stats.fields++;
#endif
	}
#ifdef BK_RM_TEST_CONTROLS
	o->ram.stats.configured = true;
#endif
	return 0;
}

struct bk_rm *bk_rm_create(const void *key)
{
	struct bk_rm *o;
	int ret;

	if (!admitted_context())
		return ERR_PTR(-EOPNOTSUPP);
	if (!key)
		return ERR_PTR(-EINVAL);
	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (!o)
		return ERR_PTR(-ENOMEM);
	ret = setup_map(o, false);
	if (ret) {
		release_map(o);
		kfree(o);
		return ERR_PTR(ret);
	}
	mutex_init(&o->gate);
	o->key = key;
	return o;
}

static int enter(struct bk_rm *o, const void *key, bool recovery)
{
	int ret;

	if (!o || !key)
		return -EINVAL;
	if (!admitted_context())
		return -EOPNOTSUPP;
	if (READ_ONCE(o->stopping))
		return -ENODEV;
	mutex_lock(&o->gate);
	if (READ_ONCE(o->stopping))
		ret = -ENODEV;
	else if (o->key != key)
		ret = -EACCES;
	else if (o->pending && !recovery)
		ret = -EAGAIN;
	else
		return 0;
	mutex_unlock(&o->gate);
	return ret;
}

/* Adapter seam for a future IIO read_raw: one coherent, copied snapshot. */
int bk_rm_sample(struct bk_rm *o, const void *key, struct bk_rm_sample *out)
{
	unsigned int gain, mask, raw;
	int ret;

	if (!out)
		return -EINVAL;
	ret = enter(o, key, false);
	if (ret)
		return ret;
	ret = regmap_field_read(o->field[GAIN], &gain);
	if (!ret)
		ret = regmap_field_read(o->field[ALARM], &mask);
	if (!ret)
		ret = regmap_read(o->map, SAMPLE, &raw);
	if (!ret)
		*out = (struct bk_rm_sample){ .raw = raw, .gain = gain, .alarm_mask = mask };
	mutex_unlock(&o->gate);
	return ret;
}

static void cache_mode(struct bk_rm *o, bool enable)
{
	regcache_cache_only(o->map, enable);
	o->cache_only = enable;
}

static int sync_locked(struct bk_rm *o)
{
	unsigned int value;
	int ret;

	/*
	 * A direct callback failure can leave the cache ahead without marking
	 * it dirty. Stage its entire cached byte again, including default values.
	 */
	if (o->retry_write) {
		ret = regmap_read(o->map, CONTROL, &value);
		if (ret)
			return ret;
		cache_mode(o, true);
		ret = regmap_write(o->map, CONTROL, value);
		cache_mode(o, false);
		if (ret)
			return ret;
		o->retry_write = false;
	}
	if (o->cache_only)
		cache_mode(o, false);
#ifdef BK_RM_TEST_CONTROLS
	o->ram.stats.syncs++;
#endif
	ret = regcache_sync(o->map);
	o->pending = !!ret;
	return ret;
}

int bk_rm_sync(struct bk_rm *o, const void *key)
{
	int ret = enter(o, key, true);

	if (ret)
		return ret;
	ret = sync_locked(o);
	mutex_unlock(&o->gate);
	return ret;
}

int bk_rm_reset(struct bk_rm *o, const void *key)
{
	int ret = enter(o, key, false);

	if (ret)
		return ret;
	/* mark_dirty may skip defaults, so first really reset the provider. */
	o->ram.bytes[CONTROL] = defaults[0].def;
	regcache_mark_dirty(o->map);
	o->pending = true;
#ifdef BK_RM_TEST_CONTROLS
	o->ram.stats.resets++;
#endif
	mutex_unlock(&o->gate);
	return 0;
}

static int field_op(struct bk_rm *o, unsigned int index, u8 action, u32 arg)
{
	const struct reg_field *f = &fields[index];
	unsigned int value, mask = GENMASK(f->msb, f->lsb);
	bool changed = false;
	int ret;

	if (!action) {
		if (arg)
			return -EPROTO;
		ret = regmap_field_read(o->field[index], &value);
		return ret ? ret : (int)value;
	}
	if (arg > (mask >> f->lsb))
		return -ERANGE;
	if (action == 1)
		ret = regmap_field_write(o->field[index], arg);
	else
		ret = regmap_update_bits_check(o->map, f->reg, mask, arg << f->lsb, &changed);
	if (ret) {
		o->pending = true;
		o->retry_write = !o->cache_only;
		return ret;
	}
	if (o->cache_only)
		o->pending = true;
#ifdef BK_RM_TEST_CONTROLS
	if (action == 2) {
		if (changed)
			o->ram.stats.changes++;
		else
			o->ram.stats.unchanged++;
	}
	if (o->cache_only) {
		o->ram.stats.staged++;
		o->ram.stats.writes_at_stage = o->ram.stats.writes;
		o->ram.stats.ram_at_stage = o->ram.bytes[CONTROL];
		ret = regmap_read(o->map, CONTROL, &value);
		if (ret)
			return ret;
		o->ram.stats.cache_at_stage = value;
	}
#endif
	return changed;
}

int bk_rm_begin(struct bk_rm_tx *tx, struct bk_rm *o, const void *key, unsigned int rights)
{
	int ret;

	if (!tx || !rights || (rights & ~BK_RM_ALL))
		return -EINVAL;
	ret = enter(o, key, false);
	if (ret)
		return ret;
	*tx = (struct bk_rm_tx){
		.owner = o, .rights = rights,
		.expected = { .entry = BK_RM_ID, .bus = BK_RM_ID },
	};
	o->active = tx;
	return 0;
}

int bk_rm_dispatch(struct bk_rm_tx *tx, const struct bk_call *call, const struct bk_request *r)
{
	struct bk_rm *o = tx->owner;
	struct bk_call *x = &tx->expected;
	unsigned int value;
	u8 op = r->op;
	int ret;

	if (!o || o->active != tx || tx->finished)
		return -ESTALE;
	lockdep_assert_held(&o->gate);
	if (READ_ONCE(o->stopping))
		return -ENODEV;
	if (call->entry != BK_RM_ID || call->bus != BK_RM_ID || call->channel ||
	    call->saved || call->pc != x->pc || call->reply != x->reply)
		return -EPROTO;
	if (op == BK_OP_FINISH) {
		if (!x->pc || o->cache_only || o->pending ||
		    !bk_match(r, op, 0, 0, (u32)x->reply))
			return -EPROTO;
		tx->finished = true;
		return 0;
	}
	if (x->pc >= BK_MAX_STEPS - 1 || op < BK_RM_GAIN_READ || op > BK_RM_SYNC ||
	    !bk_match(r, op, BK_RM_ROLE, x->pc + 1, r->arg) ||
	    (op >= BK_RM_RAW && r->arg))
		return -EPROTO;
	if (!(tx->rights & BK_RM_RIGHT(op)))
		return -EACCES;
	if (op <= BK_RM_GAIN_UPDATE) {
		ret = field_op(o, GAIN, op - BK_RM_GAIN_READ, r->arg);
	} else if (op <= BK_RM_ALARM_UPDATE) {
		ret = field_op(o, ALARM, op - BK_RM_ALARM_READ, r->arg);
	} else if (op == BK_RM_RAW) {
		if (o->cache_only)
			return -EBUSY;
		ret = regmap_read(o->map, SAMPLE, &value);
		if (!ret)
			ret = value;
	} else if (op == BK_RM_CACHE_ONLY) {
		if (!(tx->rights & BK_RM_RIGHT(BK_RM_SYNC)))
			return -EACCES;
		if (o->cache_only)
			return -EALREADY;
		cache_mode(o, true);
		ret = 0;
	} else {
		ret = sync_locked(o);
	}
	if (ret >= 0)
		bk_resume(x, r, ret);
	return ret;
}

int bk_rm_end(struct bk_rm_tx *tx, int status)
{
	struct bk_rm *o = tx->owner;

	if (!o || o->active != tx)
		return -ESTALE;
	if (!status && !tx->finished)
		status = -EPROTO;
	if (o->cache_only)
		cache_mode(o, false);
	o->active = NULL;
	tx->owner = NULL;
	mutex_unlock(&o->gate);
	return status;
}

void bk_rm_stop(struct bk_rm *o)
{
	WRITE_ONCE(o->stopping, true);
}

void bk_rm_close(struct bk_rm *o)
{
	bk_rm_stop(o);
	guard(mutex)(&o->gate);
	if (!o->map)
		return;
	release_map(o);
	o->key = NULL;
}

void bk_rm_destroy(struct bk_rm *o)
{
	/* External references and all callers, including closers, have joined. */
	bk_rm_close(o);
	mutex_destroy(&o->gate);
	kfree(o);
}

#ifdef BK_RM_TEST_CONTROLS
int bk_rm_test_partial(struct bk_rm_stats *s)
{
	struct bk_rm o = {};
	int ret;

	if (!admitted_context())
		return -EOPNOTSUPP;
	ret = setup_map(&o, true);
	release_map(&o);
	*s = o.ram.stats;
	return ret;
}

int bk_rm_test_input(struct bk_rm *o, u8 raw)
{
	guard(mutex)(&o->gate);
	if (!o->map)
		return -ENODEV;
	o->ram.bytes[SAMPLE] = raw;
	return 0;
}

int bk_rm_test_fail_next(struct bk_rm *o, bool write)
{
	guard(mutex)(&o->gate);
	if (!o->map)
		return -ENODEV;
	if (write)
		o->ram.fail_write = true;
	else
		o->ram.fail_read = true;
	return 0;
}

int bk_rm_test_views(struct bk_rm *o, unsigned int *cached, unsigned int *ram)
{
	int ret;

	guard(mutex)(&o->gate);
	if (!o->map)
		return -ENODEV;
	ret = regmap_read(o->map, CONTROL, cached);
	return ret ?: regmap_read_bypassed(o->map, CONTROL, ram);
}

void bk_rm_test_stats(struct bk_rm *o, struct bk_rm_stats *s)
{
	guard(mutex)(&o->gate);
	*s = o->ram.stats;
	s->pending = o->pending;
	s->closed = !o->map;
}
#endif
