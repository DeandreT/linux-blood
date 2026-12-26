/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_FOUNDATIONS_H
#define _LINUX_BLOOD_FOUNDATIONS_H

#include <linux/blood/abi.h>
#include <linux/build_bug.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/string.h>

#define BK_F_SCOPE	0x96
#define BK_F_ROLE	22
#define BK_F_TEXT	24

/* All byte views have a specified endian and cover only initialized fields. */
struct bk_f_record {
	__le16 value;
	__le16 slot;
};
static_assert(sizeof(struct bk_f_record) == 4);
static_assert(offsetof(struct bk_f_record, slot) == 2);

static inline int bk_f_size(u64 n, size_t *out)
{
	if (n > SIZE_MAX)
		return -EOVERFLOW;
	*out = n;
	return 0;
}

static inline int bk_f_align(size_t n, size_t alignment, size_t *out)
{
	size_t end;

	if (!is_power_of_2(alignment))
		return -EINVAL;
	if (check_add_overflow(n, alignment - 1, &end))
		return -EOVERFLOW;
	*out = end & ~(alignment - 1);
	return 0;
}

static inline int bk_f_field(u32 original, unsigned int low, unsigned int width,
			     u32 value, u32 *out)
{
	u32 mask;

	if (low >= 32 || !width || width > 32 - low)
		return -EINVAL;
	mask = U32_MAX >> (32 - width);
	if (value > mask)
		return -ERANGE;
	*out = (original & ~(mask << low)) | (value << low);
	return 0;
}

/* Source extents and output storage are supplied by the trusted owner. */
static inline int bk_f_cstring(char *dst, size_t cap, const u8 *bytes, size_t len)
{
	if (len >= cap || len >= BK_F_TEXT)
		return -ENOSPC;
	if (memchr(bytes, 0, len))
		return -EINVAL;
	memcpy(dst, bytes, len);
	dst[len] = '\0';
	return 0;
}

static inline int bk_f_parameter(char dst[BK_F_TEXT], const char *src, size_t extent)
{
	size_t bound = min_t(size_t, extent, BK_F_TEXT);
	size_t len = strnlen(src, bound);

	if (len == bound)
		return -ENAMETOOLONG;
	return bk_f_cstring(dst, BK_F_TEXT, (const u8 *)src, len);
}

static inline int bk_f_bool(const u8 *bytes, size_t len, bool *out)
{
	char text[BK_F_TEXT];
	int ret = bk_f_cstring(text, sizeof(text), bytes, len);

	if (ret)
		return ret;
	/* kstrtobool accepts prefixes; constrain full tokens before calling it. */
	if (strcmp(text, "1") && strcmp(text, "0") &&
	    strcmp(text, "on") && strcmp(text, "off"))
		return -EINVAL;
	return kstrtobool(text, out);
}

static inline int bk_f_parse(const u8 *bytes, size_t len, u8 radix, u16 *out)
{
	char text[BK_F_TEXT];
	int ret;

	if (radix != 10 && radix != 16)
		return -EINVAL;
	ret = bk_f_cstring(text, sizeof(text), bytes, len);
	return ret ?: kstrtou16(text, radix, out);
}

static inline int bk_f_format(char *dst, size_t cap, u16 value)
{
	char tmp[BK_F_TEXT];
	int len = snprintf(tmp, sizeof(tmp), "value=%u", (unsigned int)value);

	if (len < 0 || len >= sizeof(tmp))
		return -EOVERFLOW;
	return bk_f_cstring(dst, cap, (const u8 *)tmp, len);
}

struct bk_f_state {
	struct bk_f_state *anchor;
	struct bk_f_record *records;
	size_t count;
	size_t capacity;
	u16 seed;
	u16 selected;
	char input[BK_F_TEXT];
	char summary[BK_F_TEXT];
};

static inline int bk_f_append(struct bk_f_state *s, u16 value)
{
	if (s->count >= s->capacity)
		return -ENOSPC;
	s->records[s->count] = (struct bk_f_record) {
		.value = cpu_to_le16(value),
		.slot = cpu_to_le16(s->count),
	};
	s->count++;
	return 0;
}

static inline int bk_f_project(const struct bk_f_state *s, size_t index,
			       void *dst, size_t size)
{
	if (size != sizeof(struct bk_f_record))
		return -EINVAL;
	if (index >= s->count)
		return -ERANGE;
	memcpy(dst, &s->records[index], size);
	return 0;
}

static inline int bk_f_inspect(const struct bk_f_state *s, size_t index, u16 *out)
{
	struct bk_f_record record;
	int ret = bk_f_project(s, index, &record, sizeof(record));

	if (ret)
		return ret;
	if (le16_to_cpu(record.slot) != index)
		return -EPROTO;
	*out = le16_to_cpu(record.value);
	return 0;
}

struct bk_f_params {
	unsigned int seed;
	unsigned int capacity;
	const char *amount;
	size_t extent;
};

enum bk_f_fault { BK_F_NONE, BK_F_PIN, BK_F_ARRAY, BK_F_COMMIT };

struct bk_f_counts {
	unsigned int pins, arrays, transfers, releases, array_drops, pin_drops;
};

struct bk_f_owner {
	struct bk_f_state *state;
	struct bk_f_counts counts;
};

struct bk_f_init {
	struct bk_f_owner *owner;
	struct bk_f_state *pending;
	struct bk_f_params params;
	enum bk_f_fault fault;
	u32 declaration;
	u8 radix;
};

static inline void bk_f_drop(struct bk_f_state **slot, struct bk_f_counts *counts)
{
	struct bk_f_state *s = *slot;

	if (!s)
		return;
	*slot = NULL;
	if (s->records) {
		kfree(s->records);
		counts->array_drops++;
	}
	kfree(s);
	counts->pin_drops++;
}

static inline void bk_f_release(struct bk_f_owner *owner)
{
	if (owner->state) {
		owner->counts.releases++;
		bk_f_drop(&owner->state, &owner->counts);
	}
}

/* No allocation moves after anchor installation. Only the pointer transfers. */
static inline struct bk_f_state *bk_f_pin(const struct bk_f_init *tx)
{
	struct bk_f_state *s;

	if (tx->params.seed > U16_MAX || !tx->params.capacity || tx->params.capacity > 32)
		return ERR_PTR(-ERANGE);
	if (tx->fault == BK_F_PIN)
		return ERR_PTR(-ENOMEM);
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return ERR_PTR(-ENOMEM);
	s->anchor = s;
	s->seed = tx->params.seed;
	s->capacity = tx->params.capacity;
	return s;
}

static inline int bk_f_prepare(struct bk_f_init *tx)
{
	struct bk_f_state *s = tx->pending;
	u16 amount, first;
	int ret;

	ret = bk_f_parameter(s->input, tx->params.amount, tx->params.extent);
	if (ret)
		return ret;
	ret = bk_f_parse((const u8 *)s->input, strlen(s->input), tx->radix, &amount);
	if (ret)
		return ret;
	if (check_add_overflow(s->seed, amount, &first))
		return -EOVERFLOW;
	if (tx->fault == BK_F_ARRAY)
		return -ENOMEM;
	s->records = kcalloc(s->capacity, sizeof(*s->records), GFP_KERNEL);
	if (!s->records)
		return -ENOMEM;
	tx->owner->counts.arrays++;
	return first;
}

static inline int bk_f_dispatch(struct bk_f_init *tx, const struct bk_call *call,
				const struct bk_request *req)
{
	struct bk_f_state *s = tx->pending;
	int ret;

	if (call->entry != BK_F_SCOPE || call->bus != BK_F_SCOPE ||
	    call->channel || call->saved || call->pc > 7)
		return -EPROTO;
	if (call->pc && (!s || s->anchor != s))
		return -EPROTO;
	if (call->pc >= 2 && !s->records)
		return -EPROTO;
	if (call->pc == 7) {
		if (!bk_match(req, BK_OP_FINISH, 0, 0, 0) || !s->summary[0])
			return -EPROTO;
		return tx->fault == BK_F_COMMIT ? -ECANCELED : 0;
	}
	if (!bk_match(req, 0xf0 + call->pc, BK_F_ROLE, call->pc + 1, req->arg))
		return -EPROTO;
	switch (call->pc) {
	case 0:
		if (s || req->arg != tx->declaration)
			return -EPROTO;
		s = bk_f_pin(tx);
		if (IS_ERR(s))
			return PTR_ERR(s);
		tx->pending = s;
		tx->owner->counts.pins++;
		return s->seed;
	case 1:
		if (s->records || req->arg != ((u32)tx->radix << 16 | s->seed))
			return -EPROTO;
		return bk_f_prepare(tx);
	case 2 ... 4:
		if (s->count != call->pc - 2 || req->arg > U16_MAX)
			return -EPROTO;
		ret = bk_f_append(s, req->arg);
		return ret ? ret : (int)req->arg;
	case 5:
		if (s->count != 3)
			return -EPROTO;
		ret = bk_f_inspect(s, req->arg, &s->selected);
		return ret ? ret : s->selected;
	case 6:
		if (req->arg != s->selected)
			return -EPROTO;
		return bk_f_format(s->summary, sizeof(s->summary), s->selected);
	default:
		return -EPROTO;
	}
}

#endif
