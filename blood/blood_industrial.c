// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/industrial.h>
#include <linux/blood/tcg_guest.h>
#include <linux/device.h>
#include <linux/hardirq.h>
#include <linux/iio/consumer.h>
#include <linux/iio/iio.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/slab.h>

MODULE_IMPORT_NS("IIO_CONSUMER");

struct bk_ind_owner {
	struct mutex lock;
	const void *key;
	struct iio_channel channel;
	struct bk_ind_stats stats;
	struct bk_call expected;
	bool active, finished, converting;
	int error, provider_error;
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
	struct bk_rm *source;
#endif
};

struct ram_sensor {
	struct iio_chan_spec spec;
	enum bk_ind_profile profile;
	struct bk_ind_owner *owner;
};

static bool admitted(void)
{
	return in_task() && !in_atomic() && !irqs_disabled() &&
	       (current->flags & PF_KTHREAD) && !current->mm && bk_tcg_guest();
}

static int ram_value(struct ram_sensor *ram, int *val, int *val2, long mask)
{
	struct bk_ind_owner *owner = ram->owner;

	*val2 = 0;
	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		owner->stats.raw_calls++;
		if (ram->profile == BK_IND_RAW_ERROR)
			return -EIO;
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
		if (owner->source) {
			*val = owner->stats.frozen.raw;
			return IIO_VAL_INT;
		}
#endif
		*val = ram->profile == BK_IND_LOW ? 10 : 12;
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_OFFSET:
		owner->stats.offset_calls++;
		*val = 2;
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		owner->stats.scale_calls++;
		if (ram->profile == BK_IND_SCALE_ERROR && owner->converting)
			return -EIO;
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
		if (owner->source) {
			*val = 2 + owner->stats.frozen.gain;
			*val2 = 2;
			return IIO_VAL_FRACTIONAL;
		}
#endif
		*val = ram->profile == BK_IND_ALT_GAIN ? 2 : 3;
		*val2 = ram->profile == BK_IND_ALT_GAIN ? 1 : 2;
		return ram->profile == BK_IND_BAD_FORMAT ? IIO_VAL_INT : IIO_VAL_FRACTIONAL;
	default:
		return -EINVAL;
	}
}

static int ram_read(struct iio_dev *dev, const struct iio_chan_spec *spec,
		    int *val, int *val2, long mask)
{
	struct ram_sensor *ram = iio_priv(dev);
	struct bk_ind_owner *owner = ram->owner;
	int ret;

	lockdep_assert_held(&owner->lock);
	ret = spec == &ram->spec ? ram_value(ram, val, val2, mask) : -EINVAL;
	/* Linux can ignore either metadata error inside its conversion. */
	if (ret < 0 && !owner->provider_error)
		owner->provider_error = ret;
	return ret;
}

static const struct iio_info ram_info = {
	.read_raw = ram_read,
};

struct bk_ind_owner *bk_ind_create(const void *key, enum bk_ind_profile profile)
{
	struct bk_ind_owner *owner;
	struct iio_dev *dev;
	struct ram_sensor *ram;

	if (!key || (unsigned int)profile > BK_IND_BAD_FORMAT)
		return ERR_PTR(-EINVAL);
	if (!admitted())
		return ERR_PTR(-EPERM);
	owner = kzalloc(sizeof(*owner), GFP_KERNEL);
	if (!owner)
		return ERR_PTR(-ENOMEM);
	dev = iio_device_alloc(NULL, sizeof(*ram));
	if (!dev) {
		kfree(owner);
		return ERR_PTR(-ENOMEM);
	}
	mutex_init(&owner->lock);
	owner->key = key;
	ram = iio_priv(dev);
	ram->owner = owner;
	ram->profile = profile;
	ram->spec = (struct iio_chan_spec) {
		.type = IIO_VOLTAGE, .indexed = 1, .channel = 0, .scan_index = -1,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
			BIT(IIO_CHAN_INFO_OFFSET) | BIT(IIO_CHAN_INFO_SCALE),
	};
	if (profile == BK_IND_NO_RAW)
		ram->spec.info_mask_separate &= ~BIT(IIO_CHAN_INFO_RAW);
	if (profile == BK_IND_NO_OFFSET)
		ram->spec.info_mask_separate &= ~BIT(IIO_CHAN_INFO_OFFSET);
	if (profile == BK_IND_NO_SCALE)
		ram->spec.info_mask_separate &= ~BIT(IIO_CHAN_INFO_SCALE);
	dev->info = &ram_info;
	dev->name = "blood-ram-sensor";
	dev->modes = INDIO_DIRECT_MODE;
	dev->channels = &ram->spec;
	dev->num_channels = 1;
	owner->channel.indio_dev = dev;
	owner->channel.channel = &ram->spec;
	return owner;
}

#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
/* The caller keeps the map and key alive through close. No lookup or transfer. */
struct bk_ind_owner *bk_ind_from_map(const void *key, struct bk_rm *map,
				     enum bk_ind_profile profile)
{
	struct bk_ind_owner *owner;

	if (IS_ERR_OR_NULL(map) ||
	    (profile != BK_IND_NORMAL && profile != BK_IND_SCALE_ERROR))
		return ERR_PTR(-EINVAL);
	owner = bk_ind_create(key, profile);
	if (!IS_ERR(owner))
		owner->source = map;
	return owner;
}
#endif
int bk_ind_begin(struct bk_ind_owner *owner, const void *key, u64 generation)
{
	int ret;

	if (!owner)
		return -EINVAL;
	if (!admitted())
		return -EPERM;
	mutex_lock(&owner->lock);
	if (key != owner->key)
		ret = -EACCES;
	else if (owner->stats.closed)
		ret = -ESHUTDOWN;
	else if (owner->stats.generation == U64_MAX)
		ret = -EOVERFLOW;
	else if (generation != owner->stats.generation + 1)
		ret = -ESTALE;
	else {
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
		/* Capture before taking the extra reference or consuming a generation. */
		if (owner->source) {
			ret = bk_rm_sample(owner->source, key, &owner->stats.frozen);
			if (ret)
				goto out;
		}
#endif
		iio_device_get(owner->channel.indio_dev);
		owner->stats.generation = generation;
		owner->stats.borrows++;
		owner->active = true;
		owner->finished = false;
		owner->error = 0;
		owner->provider_error = 0;
		owner->expected = (struct bk_call) {
			.entry = BK_IND_SCOPE, .bus = BK_IND_SCOPE,
		};
		return 0;
	}
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
out:
#endif
	mutex_unlock(&owner->lock);
	return ret;
}

static int read_offset(struct bk_ind_owner *owner)
{
	struct bk_ind_stats *s = &owner->stats;
	int unused, ret;

	ret = iio_read_channel_offset(&owner->channel, &s->offset, &unused);
	s->offset_format = ret;
	if (ret < 0)
		return ret;
	if (ret != IIO_VAL_INT || s->offset < 0 || s->offset > 255)
		return -ERANGE;
	return s->offset;
}

static int read_scale(struct bk_ind_owner *owner)
{
	struct bk_ind_stats *s = &owner->stats;
	int ret;

	ret = iio_read_channel_scale(&owner->channel, &s->numerator, &s->denominator);
	s->scale_format = ret;
	if (ret < 0)
		return ret;
	if (ret != IIO_VAL_FRACTIONAL || s->numerator < 1 || s->numerator > 255 ||
	    s->denominator < 1 || s->denominator > 255)
		return -ERANGE;
	return (s->numerator << 8) | s->denominator;
}

static int measure(struct bk_ind_owner *owner, bool direct)
{
	struct iio_channel *ch = &owner->channel;
	struct bk_ind_stats *s = &owner->stats;
	int ret, value;

	/* The explicit path already validated both attributes on this borrow. */
	if (direct) {
		ret = read_offset(owner);
		if (ret < 0)
			return ret;
		ret = read_scale(owner);
		if (ret < 0)
			return ret;
	}
	owner->converting = true;
	if (direct) {
		s->processed++;
		ret = iio_read_channel_processed(ch, &value);
	} else {
		s->conversions++;
		ret = iio_convert_raw_to_processed(ch, s->raw, &value, 1);
	}
	owner->converting = false;
	s->status = ret;
	if (owner->provider_error)
		return owner->provider_error;
	if (ret)
		return ret < 0 ? ret : -EPROTO;
	if (value < 0 || value > 0x7fffff)
		return -ERANGE;
	s->value = value;
	return value;
}

static int edge(struct bk_ind_owner *owner, const struct bk_request *r)
{
	struct bk_ind_stats *s = &owner->stats;
	struct bk_call *x = &owner->expected;
	u8 prev = x->reply >> 56;
	int ret;

	if (r->op == BK_OP_FINISH) {
		if ((prev != BK_IND_PROCESSED && prev != BK_IND_CONVERT) ||
		    !bk_match(r, BK_OP_FINISH, 0, 0, (u32)x->reply))
			return -EPROTO;
		owner->finished = true;
		return 0;
	}
	if (!bk_match(r, r->op, BK_IND_ROLE, x->pc + 1, 0))
		return -EPROTO;
	switch (r->op) {
	case BK_IND_PROCESSED:
		return !x->pc ? measure(owner, true) : -EPROTO;
	case BK_IND_RAW:
		if (x->pc)
			return -EPROTO;
		ret = iio_read_channel_raw(&owner->channel, &s->raw);
		s->raw_format = ret;
		if (ret < 0)
			return ret;
		if (ret != IIO_VAL_INT || s->raw < 0 || s->raw > 4095)
			return -ERANGE;
		return s->raw;
	case BK_IND_OFFSET:
		return prev == BK_IND_RAW ? read_offset(owner) : -EPROTO;
	case BK_IND_SCALE:
		return prev == BK_IND_OFFSET ? read_scale(owner) : -EPROTO;
	case BK_IND_CONVERT:
		return prev == BK_IND_SCALE ? measure(owner, false) : -EPROTO;
	default:
		return -EPROTO;
	}
}

int bk_ind_dispatch(struct bk_ind_owner *owner, const struct bk_call *call,
		    const struct bk_request *req)
{
	struct bk_call *x = &owner->expected;
	int ret;

	lockdep_assert_held(&owner->lock);
	if (owner->error)
		return owner->error;
	if (!owner->active || owner->finished || call->entry != x->entry ||
	    call->bus != x->bus || call->channel || call->pc != x->pc ||
	    call->saved || call->reply != x->reply)
		ret = -EPROTO;
	else
		ret = edge(owner, req);
	if (ret < 0)
		owner->error = ret;
	else if (!owner->finished)
		bk_resume(x, req, ret);
	return ret;
}

int bk_ind_end(struct bk_ind_owner *owner, int ret, s32 value, s32 *out)
{
	lockdep_assert_held(&owner->lock);
	if (owner->error)
		ret = owner->error;
	if (!ret && (!owner->finished || value != owner->stats.value))
		ret = -EPROTO;
	owner->active = false;
	iio_device_put(owner->channel.indio_dev);
	owner->stats.returns++;
	if (!ret) {
		*out = value;
		owner->stats.published++;
	}
	mutex_unlock(&owner->lock);
	return ret;
}

void bk_ind_stats(struct bk_ind_owner *owner, struct bk_ind_stats *stats)
{
	guard(mutex)(&owner->lock);
	*stats = owner->stats;
}

int bk_ind_close(struct bk_ind_owner *owner, const void *key)
{
	struct bk_ind_stats *s = &owner->stats;
	struct iio_dev *dev;

	guard(mutex)(&owner->lock);
	if (owner->key != key)
		return -EACCES;
	if (s->closed)
		return 0;
	s->closed = true;
	s->drained = !owner->active && s->borrows == s->returns;
	dev = owner->channel.indio_dev;
	s->hidden_at_free = !device_is_registered(&dev->dev);
	owner->channel = (struct iio_channel){};
#ifdef CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST
	owner->source = NULL;
#endif
	iio_device_free(dev);
	s->frees++;
	return 0;
}

void bk_ind_destroy(struct bk_ind_owner *owner)
{
	bk_ind_close(owner, owner->key);
	mutex_destroy(&owner->lock);
	kfree(owner);
}
