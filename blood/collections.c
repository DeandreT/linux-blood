// SPDX-License-Identifier: GPL-2.0-only
/* Small, fallible transactions over private kernel collections. */
#include <linux/bitmap.h>
#include <linux/blood/collections.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/maple_tree.h>
#include <linux/mutex.h>
#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/xarray.h>

#define BK_MAX_RECORDS	32
#define BK_ACCOUNT_RECORDS (IS_ENABLED(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST) || \
			    IS_ENABLED(CONFIG_SAMPLE_BLOOD_MAPLE_OFFER_KUNIT_TEST) || \
			    IS_ENABLED(CONFIG_SAMPLE_BLOOD_RB_PRUNE_KUNIT_TEST))

struct bk_record {
	/* Separate ownership link: never used for list iteration or splicing. */
	struct list_head owned;
	union {
		struct list_head link;
		struct rb_node node;
	};
	u8 first, last, value;
};

/* Roots and nodes never move. Commit swaps one pointer, not embedded locks. */
struct bk_store {
	struct list_head records;
	unsigned int count;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST)
	u8 xa_next_id;
#endif
	union {
		struct {
			unsigned long *bits;
			unsigned int size;
		};
		struct {
			struct list_head main;
			struct list_head pending;
		};
		struct rb_root rb;
		struct maple_tree mt;
		struct xarray xa;
	};
};

struct bk_collection {
	struct mutex lock;
	enum bk_collection_kind kind;
	unsigned int limit;
	struct bk_store *committed;
	struct bk_store *active;
	struct bk_record *cursor;
	unsigned int bit;
	bool positioned;
	bool finished;
	bool closing;
	u32 rights;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST)
	u8 release_length; /* Start is the native channel of this grant. */
#endif
	struct bk_call expected;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_MAPLE_OFFER_KUNIT_TEST)
	struct bk_offer *offer;
#endif
#if BK_ACCOUNT_RECORDS
	int fail_after;
	unsigned int allocated;
#endif
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST)
	struct completion revoked;
#endif
};

/* Fault injection covers owned node and bitmap allocations only. */
static bool bk_fail_alloc(struct bk_collection *owner)
{
#if BK_ACCOUNT_RECORDS
	if (owner->fail_after >= 0)
		return owner->fail_after-- == 0;
#endif
	return false;
}

static void bk_account(struct bk_collection *owner, int delta)
{
#if BK_ACCOUNT_RECORDS
	owner->allocated += delta;
#endif
}

static struct bk_store *bk_store_create(struct bk_collection *owner, unsigned int size)
{
	struct bk_store *s = kzalloc_obj(*s);

	if (!s)
		return NULL;
	INIT_LIST_HEAD(&s->records);
	switch (owner->kind) {
	case BK_BITMAP:
		if (!bk_fail_alloc(owner))
			s->bits = bitmap_zalloc(size, GFP_KERNEL);
		if (!s->bits) {
			kfree(s);
			return NULL;
		}
		bk_account(owner, 1);
		s->size = size;
		break;
	case BK_LIST:
		INIT_LIST_HEAD(&s->main);
		INIT_LIST_HEAD(&s->pending);
		break;
	case BK_RBTREE:
		s->rb = RB_ROOT;
		break;
	case BK_MAPLE:
		mt_init(&s->mt);
		break;
	case BK_XARRAY:
		xa_init(&s->xa);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST)
		s->xa_next_id = 1;
#endif
		break;
	}
	return s;
}

static void bk_free_record(struct bk_collection *owner, struct bk_record *r)
{
	list_del(&r->owned);
	bk_account(owner, -1);
	kfree(r);
}

static void bk_store_free(struct bk_collection *owner, struct bk_store *s)
{
	struct bk_record *r, *next;

	if (!s)
		return;
	switch (owner->kind) {
	case BK_BITMAP:
		bitmap_free(s->bits);
		bk_account(owner, -1);
		break;
	case BK_MAPLE:
		mtree_destroy(&s->mt);
		break;
	case BK_XARRAY:
		xa_destroy(&s->xa);
		break;
	default:
		break;
	}
	/* No remaining readers. Drop each owned record once, including pending. */
	list_for_each_entry_safe(r, next, &s->records, owned)
		bk_free_record(owner, r);
	kfree(s);
}

static int bk_pack(const struct bk_record *r)
{
	return r->first << 16 | r->last << 8 | r->value;
}

static int bk_rb_compare(struct rb_node *left, const struct rb_node *right)
{
	return rb_entry(left, struct bk_record, node)->first -
	       rb_entry(right, struct bk_record, node)->first;
}

static struct bk_record *bk_lower_bound(struct rb_root *root, u8 first)
{
	struct rb_node *node = root->rb_node;
	struct bk_record *best = NULL;

	while (node) {
		struct bk_record *r = rb_entry(node, struct bk_record, node);

		if (r->first < first) {
			node = node->rb_right;
		} else {
			best = r;
			node = node->rb_left;
		}
	}
	return best;
}

static struct bk_record *bk_list_lookup(struct list_head *head, u8 key)
{
	struct bk_record *r;

	list_for_each_entry(r, head, link)
		if (r->first == key)
			return r;
	return NULL;
}

static struct bk_record *bk_lookup(struct bk_collection *owner, struct bk_store *s, u8 key)
{
	struct bk_record *r;

	switch (owner->kind) {
	case BK_LIST:
		return bk_list_lookup(&s->main, key);
	case BK_RBTREE:
		r = bk_lower_bound(&s->rb, key);
		return r && r->first == key ? r : NULL;
	case BK_MAPLE:
		return mtree_load(&s->mt, key);
	case BK_XARRAY:
		return xa_load(&s->xa, key);
	default:
		return NULL;
	}
}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_LIST_DEFER_KUNIT_TEST)
const struct bk_record *bk_list_test_node(struct bk_collection *owner, u8 key)
{
	lockdep_assert_held(&owner->lock);
	if (owner->kind != BK_LIST || !owner->active)
		return NULL;
	return bk_list_lookup(&owner->active->main, key);
}
#endif

/* The candidate belongs to this call until the backing index accepts it. */
static int bk_store_record(struct bk_collection *owner, struct bk_store *s,
			   u8 first, u8 last, u8 value, unsigned int cmd)
{
	struct bk_record *old = NULL, *r;
	int ret = 0;

	if (cmd == BK_REPLACE) {
		old = bk_lookup(owner, s, first);
		if (!old)
			return -ENOENT;
	} else if (s->count >= owner->limit) {
		return -ENOSPC;
	}
	if (bk_fail_alloc(owner))
		return -ENOMEM;
	r = kzalloc_obj(*r);
	if (!r)
		return -ENOMEM;
	bk_account(owner, 1);
	r->first = first;
	r->last = last;
	r->value = value;
	switch (owner->kind) {
	case BK_LIST:
		if (bk_list_lookup(&s->main, first) || bk_list_lookup(&s->pending, first))
			ret = -EEXIST;
		else
			list_add_tail(&r->link, cmd == BK_STAGE ? &s->pending : &s->main);
		break;
	case BK_RBTREE:
		if (old)
			rb_replace_node(&old->node, &r->node, &s->rb);
		else if (rb_find_add(&r->node, &s->rb, bk_rb_compare))
			ret = -EEXIST;
		break;
	case BK_MAPLE:
		ret = mtree_insert_range(&s->mt, first, last, r, GFP_KERNEL);
		break;
	case BK_XARRAY:
		if (old)
			ret = xa_err(xa_store(&s->xa, first, r, GFP_KERNEL));
		else
			ret = xa_insert(&s->xa, first, r, GFP_KERNEL);
		break;
	default:
		ret = -EPROTO;
	}
	if (ret) {
		bk_account(owner, -1);
		kfree(r);
		return ret == -EBUSY ? -EEXIST : ret;
	}
	list_add_tail(&r->owned, &s->records);
	if (old) {
		ret = bk_pack(old);
		bk_free_record(owner, old);
	} else {
		s->count++;
		if (cmd == BK_MAPLE_ALLOCATE)
			ret = bk_pack(r);
	}
	return ret;
}

static int bk_erase(struct bk_collection *owner, struct bk_record *r)
{
	struct bk_store *s = owner->active;
	int ret;

	if (!r)
		return -ENOENT;
	switch (owner->kind) {
	case BK_LIST:
		list_del_init(&r->link);
		break;
	case BK_RBTREE:
		rb_erase(&r->node, &s->rb);
		break;
	case BK_MAPLE:
		/* mtree_erase uses __GFP_NOFAIL. Clear the exact range fallibly. */
		ret = mtree_store_range(&s->mt, r->first, r->last, NULL, GFP_KERNEL);
		if (ret)
			return ret;
		break;
	case BK_XARRAY:
		xa_erase(&s->xa, r->first);
		break;
	default:
		return -EPROTO;
	}
	ret = bk_pack(r);
	bk_free_record(owner, r);
	s->count--;
	return ret;
}

static struct bk_store *bk_copy(struct bk_collection *owner)
{
	struct bk_store *src = owner->committed, *dst;
	struct bk_record *r;
	int ret;

	dst = bk_store_create(owner, owner->kind == BK_BITMAP ? src->size : 0);
	if (!dst)
		return ERR_PTR(-ENOMEM);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST)
	if (owner->kind == BK_XARRAY)
		dst->xa_next_id = src->xa_next_id;
#endif
	if (owner->kind == BK_BITMAP) {
		bitmap_copy(dst->bits, src->bits, src->size);
		dst->count = src->count;
	} else if (owner->kind == BK_LIST) {
		/* Main order can differ from allocation order after a splice. */
		list_for_each_entry(r, &src->main, link) {
			ret = bk_store_record(owner, dst, r->first, r->last, r->value, BK_INSERT);
			if (ret < 0)
				goto fail;
		}
	} else {
		list_for_each_entry(r, &src->records, owned) {
			ret = bk_store_record(owner, dst, r->first, r->last, r->value, BK_INSERT);
			if (ret < 0)
				goto fail;
		}
	}
	return dst;
fail:
	bk_store_free(owner, dst);
	return ERR_PTR(ret);
}

static int bk_bitmap_try_acquire_run(struct bk_store *s, unsigned int start, unsigned int length)
{
	unsigned long id;

	if (!length || start >= s->size)
		return -ERANGE;
	id = bitmap_find_next_zero_area(s->bits, s->size, start, length, 0);
	if (id + length > s->size)
		return BK_BITMAP_NO_FIT;
	bitmap_set(s->bits, id, length);
	s->count += length;
	return id;
}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST)
static int bk_bitmap_release_run(struct bk_store *s, unsigned int first, unsigned int length)
{
	unsigned int end = first + length;

	if (!length || end > s->size)
		return -ERANGE;
	if (find_next_zero_bit(s->bits, end, first) < end)
		return -ENOENT;
	bitmap_clear(s->bits, first, length);
	s->count -= length;
	return (first << 8) | length;
}
#endif

static int bk_bitmap_op(struct bk_collection *owner, unsigned int cmd, unsigned int key)
{
	struct bk_store *s = owner->active;
	unsigned long *bits;

	if (cmd == BK_RESIZE) {
		if (!key || key > owner->limit)
			return -ERANGE;
		if (key < s->size && find_next_bit(s->bits, s->size, key) < s->size)
			return -EBUSY;
		if (bk_fail_alloc(owner))
			return -ENOMEM;
		bits = bitmap_zalloc(key, GFP_KERNEL);
		if (!bits)
			return -ENOMEM;
		bitmap_copy_clear_tail(bits, s->bits, min(s->size, key));
		bitmap_free(s->bits);
		s->bits = bits;
		s->size = key;
		return 0;
	}
	if (key >= s->size)
		return -ERANGE;
	switch (cmd) {
	case BK_ACQUIRE:
		key = find_next_zero_bit(s->bits, s->size, key);
		if (key == s->size)
			return -ENOSPC;
		fallthrough;
	case BK_INSERT:
		if (test_and_set_bit(key, s->bits))
			return -EEXIST;
		s->count++;
		return key;
	case BK_LOOKUP:
		return test_bit(key, s->bits);
	case BK_ERASE:
		if (!test_and_clear_bit(key, s->bits))
			return -ENOENT;
		s->count--;
		return key;
	default:
		return -EPROTO;
	}
}

static int bk_position(struct bk_collection *owner, bool next, unsigned long key)
{
	struct bk_store *s = owner->active;
	struct bk_record *r = owner->cursor;
	struct rb_node *node;

	if (next && !owner->positioned)
		return -ESTALE;
	switch (owner->kind) {
	case BK_BITMAP:
		if (next)
			key = owner->bit + 1;
		owner->bit = find_next_bit(s->bits, s->size, key);
		owner->positioned = owner->bit < s->size;
		return owner->positioned ? owner->bit : BK_COLLECTION_END;
	case BK_LIST:
		if (key)
			return -EPROTO;
		if (!next)
			r = list_first_entry_or_null(&s->main, struct bk_record, link);
		else
			r = list_is_last(&r->link, &s->main) ? NULL : list_next_entry(r, link);
		break;
	case BK_RBTREE:
		if (next) {
			node = rb_next(&r->node);
			r = rb_entry_safe(node, struct bk_record, node);
		} else {
			r = bk_lower_bound(&s->rb, key);
		}
		break;
	case BK_MAPLE:
		if (next)
			key = r->last + 1;
		r = key <= U8_MAX ? mt_find(&s->mt, &key, U8_MAX) : NULL;
		break;
	case BK_XARRAY:
		if (next)
			key = r->first + 1;
		r = key <= U8_MAX ? xa_find(&s->xa, &key, U8_MAX, XA_PRESENT) : NULL;
		break;
	default:
		return -EPROTO;
	}
	owner->cursor = r;
	owner->positioned = !!r;
	return r ? bk_pack(r) : BK_COLLECTION_END;
}

/* Skip entire ranges. A candidate past the last key must still represent 256. */
static int bk_maple_allocate(struct bk_collection *owner, unsigned int first, u8 length, u8 value)
{
	struct bk_store *s = owner->active;

	if (!length)
		return -ERANGE;
	while (first + length <= U8_MAX + 1) {
		unsigned long index = first;
		unsigned int last = first + length - 1;
		struct bk_record *r = mt_find(&s->mt, &index, U8_MAX);

		if (!r || r->first > last)
			return bk_store_record(owner, s, first, last, value, BK_MAPLE_ALLOCATE);
		first = r->last + 1;
	}
	return -ENOSPC;
}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST)
/*
 * The outer mutex covers lookup and insertion. Keep ordinary xa_init()
 * semantics and the full explicit key space, including zero.
 */
static int bk_xa_alloc_cyclic(struct bk_collection *owner, u8 value)
{
	struct bk_store *s = owner->active;
	unsigned int id = s->xa_next_id, i;
	int ret;

	lockdep_assert_held(&owner->lock);
	if (s->count >= owner->limit)
		return -ENOSPC;
	for (i = 0; i < owner->limit; i++) {
		unsigned int next = id == owner->limit ? 1 : id + 1;

		if (!xa_load(&s->xa, id)) {
			ret = bk_store_record(owner, s, id, id, value, BK_INSERT);
			if (ret)
				return ret;
			s->xa_next_id = next;
			return id;
		}
		id = next;
	}
	return -ENOSPC;
}
#endif

static int bk_execute(struct bk_collection *owner, unsigned int cmd, u32 arg)
{
	struct bk_store *s = owner->active;
	struct bk_record *r;
	u8 first = arg >> 16, last = arg >> 8, value = arg;

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST)
	if (cmd == BK_XA_ALLOC_CYCLIC)
		return bk_xa_alloc_cyclic(owner, value);
#endif
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST)
	if (cmd == BK_BITMAP_RELEASE_RUN)
		return bk_bitmap_release_run(s, first, last);
#endif
	if (cmd == BK_BITMAP_TRY_ACQUIRE_RUN)
		return value ? -EPROTO : bk_bitmap_try_acquire_run(s, first, last);
	if (cmd == BK_MAPLE_ALLOCATE)
		return bk_maple_allocate(owner, first, last, value);
	if (cmd == BK_COUNT)
		return arg ? -EPROTO : (int)s->count;
	if (cmd == BK_NEXT)
		return arg ? -EPROTO : bk_position(owner, true, 0);
	if (cmd == BK_SEEK)
		return last || value ? -EPROTO : bk_position(owner, false, first);
	if (owner->kind == BK_BITMAP)
		return last || value ? -EPROTO : bk_bitmap_op(owner, cmd, first);

	switch (cmd) {
	case BK_INSERT:
	case BK_REPLACE:
	case BK_STAGE:
		if (cmd == BK_STAGE && owner->kind != BK_LIST)
			return -EPROTO;
		if (cmd == BK_REPLACE && owner->kind != BK_RBTREE && owner->kind != BK_XARRAY)
			return -EPROTO;
		if (owner->kind == BK_MAPLE) {
			if (last < first)
				return -ERANGE;
		} else {
			if (last)
				return -EPROTO;
			last = first;
		}
		return bk_store_record(owner, s, first, last, value, cmd);
	case BK_LOOKUP:
	case BK_ERASE:
		if (last || value)
			return -EPROTO;
		r = bk_lookup(owner, s, first);
		if (!r)
			return -ENOENT;
		return cmd == BK_ERASE ? bk_erase(owner, r) : bk_pack(r);
	case BK_SPLICE:
		if (arg || owner->kind != BK_LIST)
			return -EPROTO;
		if (list_empty(&s->pending))
			return -ENOENT;
		list_splice_tail_init(&s->pending, &s->main);
		return 0;
	case BK_LIST_MOVE_BACK:
		r = bk_list_lookup(&s->main, first);
		if (!r)
			return -ENOENT;
		/* Keep the ownership link and the staged queue untouched. */
		if (!list_is_last(&r->link, &s->main))
			list_move_tail(&r->link, &s->main);
		return 0;
	case BK_LIST_POP_BACK:
		/* Only the active main queue participates, never the staging list. */
		r = list_last_entry_or_null(&s->main, struct bk_record, link);
		return bk_erase(owner, r);
	case BK_UNLINK:
		if (arg || owner->kind != BK_LIST)
			return -EPROTO;
		return owner->positioned ? bk_erase(owner, owner->cursor) : -ESTALE;
	default:
		return -EPROTO;
	}
}

struct bk_collection *bk_collection_create(enum bk_collection_kind kind, unsigned int limit)
{
	struct bk_collection *owner;

	if (kind < BK_BITMAP || kind > BK_XARRAY || !limit ||
	    limit > (kind == BK_BITMAP ? U8_MAX : BK_MAX_RECORDS))
		return ERR_PTR(-EINVAL);
	owner = kzalloc_obj(*owner);
	if (!owner)
		return ERR_PTR(-ENOMEM);
	mutex_init(&owner->lock);
	owner->kind = kind;
	owner->limit = limit;
#if BK_ACCOUNT_RECORDS
	owner->fail_after = -1;
#endif
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST)
	init_completion(&owner->revoked);
#endif
	owner->committed = bk_store_create(owner, limit);
	if (!owner->committed) {
		mutex_destroy(&owner->lock);
		kfree(owner);
		return ERR_PTR(-ENOMEM);
	}
	return owner;
}

void bk_collection_close(struct bk_collection *owner)
{
	WRITE_ONCE(owner->closing, true);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST)
	complete_all(&owner->revoked);
#endif
	guard(mutex)(&owner->lock);
	bk_store_free(owner, owner->committed);
	owner->committed = NULL;
}

void bk_collection_destroy(struct bk_collection *owner)
{
	bk_collection_close(owner);
	mutex_destroy(&owner->lock);
	kfree(owner);
}

static int bk_begin(struct bk_collection *owner, u8 channel, u32 rights, bool trylock,
		    u8 release_length)
{
	struct bk_store *s;

	if (!rights || (rights & ~(BK_COLLECTION_ALL | BK_COLLECTION_MAPLE_ALLOCATE |
				   BK_COLLECTION_BITMAP_RUN | BK_COLLECTION_RB_PRUNE |
				   BK_COLLECTION_LIST_TAIL | BK_COLLECTION_LIST_DEFER |
				   BK_COLLECTION_XA_CYCLIC | BK_COLLECTION_BITMAP_RELEASE)) ||
	    ((rights & BK_COLLECTION_BITMAP_RELEASE) &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST) ||
	      owner->kind != BK_BITMAP || rights != BK_COLLECTION_BITMAP_RELEASE ||
	      !release_length)) ||
	    ((rights & BK_COLLECTION_XA_CYCLIC) &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST) ||
	      owner->kind != BK_XARRAY || rights != BK_COLLECTION_XA_CYCLIC)) ||
	    ((rights & BK_COLLECTION_LIST_DEFER) &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_LIST_DEFER_KUNIT_TEST) || owner->kind != BK_LIST)) ||
	    ((rights & BK_COLLECTION_LIST_TAIL) &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_LIST_TAIL_KUNIT_TEST) || owner->kind != BK_LIST)) ||
	    ((rights & BK_COLLECTION_RB_PRUNE) &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_RB_PRUNE_KUNIT_TEST) || owner->kind != BK_RBTREE)) ||
	    ((rights & BK_COLLECTION_BITMAP_RUN) && owner->kind != BK_BITMAP) ||
	    ((rights & BK_COLLECTION_MAPLE_ALLOCATE) && owner->kind != BK_MAPLE))
		return -EINVAL;
	if (READ_ONCE(owner->closing))
		return -ENODEV;
	if (trylock) {
		if (!mutex_trylock(&owner->lock))
			return -EBUSY;
	} else {
		mutex_lock(&owner->lock);
	}
	if (READ_ONCE(owner->closing) || !owner->committed) {
		mutex_unlock(&owner->lock);
		return -ENODEV;
	}
	if (release_length && (unsigned int)channel + release_length > owner->committed->size) {
		mutex_unlock(&owner->lock);
		return -ERANGE;
	}
	s = rights & ~BK_COLLECTION_READ ? bk_copy(owner) : owner->committed;
	if (IS_ERR(s)) {
		mutex_unlock(&owner->lock);
		return PTR_ERR(s);
	}
	owner->active = s;
	owner->rights = rights;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST)
	owner->release_length = release_length;
#endif
	owner->finished = false;
	owner->expected = (struct bk_call) {
		.entry = BK_COLLECTION_ENTRY, .bus = BK_COLLECTION_BUS, .channel = channel,
	};
	return 0;
}

int bk_collection_begin(struct bk_collection *owner, u8 channel, u32 rights, bool trylock)
{
	return bk_begin(owner, channel, rights, trylock, 0);
}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST)
int bk_bitmap_release_begin(struct bk_collection *owner, u8 first, u8 length)
{
	if (!length)
		return -ERANGE;
	return bk_begin(owner, first, BK_COLLECTION_BITMAP_RELEASE, false, length);
}
#endif

int bk_collection_dispatch(struct bk_collection *owner, const struct bk_call *call,
			   const struct bk_request *req)
{
	struct bk_call *expected = &owner->expected;
	unsigned int cmd = req->saved;
	int ret;

	lockdep_assert_held(&owner->lock);
	if (!owner->active || owner->finished || call->entry != expected->entry ||
	    call->bus != expected->bus || call->channel != expected->channel ||
	    call->pc != expected->pc || call->saved != expected->saved ||
	    call->reply != expected->reply)
		return -EPROTO;
	/* These single-operation grants require the exact result at Finish. */
	if ((call->saved == BK_XA_ALLOC_CYCLIC || call->saved == BK_BITMAP_RELEASE_RUN) &&
	    !bk_match(req, BK_OP_FINISH, 0, 0, (u32)call->reply))
		return -EPROTO;
	if (req->op == BK_OP_FINISH) {
		if (!call->pc || !bk_match(req, BK_OP_FINISH, 0, 0, (u16)req->arg))
			return -EPROTO;
		if (owner->kind == BK_LIST && !list_empty(&owner->active->pending))
			return -EPROTO;
		owner->finished = true;
		return 0;
	}
	if (req->op != owner->kind || req->role != BK_COLLECTION_ROLE ||
	    req->resume != call->pc + 1 || req->resume >= BK_MAX_STEPS ||
	    cmd < BK_INSERT || (cmd > BK_BITMAP_TRY_ACQUIRE_RUN &&
				cmd != BK_RB_ERASE_ADVANCE && cmd != BK_LIST_POP_BACK &&
				cmd != BK_LIST_MOVE_BACK && cmd != BK_XA_ALLOC_CYCLIC &&
				cmd != BK_BITMAP_RELEASE_RUN) ||
	    (cmd == BK_BITMAP_RELEASE_RUN &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST) ||
	      owner->kind != BK_BITMAP || call->pc || (req->arg & 0xff))) ||
	    (cmd == BK_XA_ALLOC_CYCLIC &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST) ||
	      owner->kind != BK_XARRAY || call->pc || req->arg > U8_MAX)) ||
	    (cmd == BK_LIST_MOVE_BACK &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_LIST_DEFER_KUNIT_TEST) ||
	      owner->kind != BK_LIST || (req->arg & 0xffff))) ||
	    (cmd == BK_LIST_POP_BACK &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_LIST_TAIL_KUNIT_TEST) ||
	      owner->kind != BK_LIST || req->arg)) ||
	    req->arg > 0xffffff ||
	    (cmd == BK_RB_ERASE_ADVANCE &&
	     (!IS_ENABLED(CONFIG_SAMPLE_BLOOD_RB_PRUNE_KUNIT_TEST) ||
	      owner->kind != BK_RBTREE || req->arg)) ||
	    (cmd == BK_BITMAP_TRY_ACQUIRE_RUN && owner->kind != BK_BITMAP) ||
	    (cmd == BK_MAPLE_ALLOCATE && owner->kind != BK_MAPLE))
		return -EPROTO;
	if (!(owner->rights & BIT(cmd)))
		return -EACCES;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST)
	if (cmd == BK_BITMAP_RELEASE_RUN) {
		unsigned int first = req->arg >> 16;
		unsigned int length = (req->arg >> 8) & 0xff;

		if (!length || first + length > owner->active->size)
			return -ERANGE;
		if (first != expected->channel || length != owner->release_length)
			return -EACCES;
	}
#endif
	if (cmd == BK_RB_ERASE_ADVANCE) {
		struct bk_record *victim = owner->cursor;
		int erased;

		if (!owner->positioned || !victim ||
		    (call->saved != BK_SEEK && call->saved != BK_NEXT &&
		     call->saved != BK_RB_ERASE_ADVANCE))
			return -ESTALE;
		/* Advance while linked. Rebalancing preserves the successor's address. */
		ret = bk_position(owner, true, 0);
		if (ret < 0)
			return ret;
		erased = bk_erase(owner, victim);
		if (erased < 0)
			return erased;
		bk_resume(expected, req, ret);
		return ret;
	}
	ret = bk_execute(owner, cmd, req->arg);
	if (!(BK_COLLECTION_READ & BIT(cmd))) {
		owner->cursor = NULL;
		owner->positioned = false;
	}
	if (ret >= 0)
		bk_resume(expected, req, ret);
	return ret;
}

void bk_collection_end(struct bk_collection *owner, int status)
{
	lockdep_assert_held(&owner->lock);
	owner->cursor = NULL;
	owner->positioned = false;
	if (owner->active != owner->committed) {
		if (!status && owner->finished)
			swap(owner->committed, owner->active);
		bk_store_free(owner, owner->active);
	}
	owner->active = NULL;
	owner->rights = 0;
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST)
	owner->release_length = 0;
#endif
	mutex_unlock(&owner->lock);
}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST)
bool bk_collection_wait_revoked(struct bk_collection *owner)
{
	return wait_for_completion_timeout(&owner->revoked, 2 * HZ) != 0;
}
#endif

#if BK_ACCOUNT_RECORDS
void bk_collection_fail_after(struct bk_collection *owner, int successes)
{
	guard(mutex)(&owner->lock);
	owner->fail_after = successes;
}

unsigned int bk_collection_allocated(struct bk_collection *owner)
{
	guard(mutex)(&owner->lock);
	return owner->allocated;
}
#endif

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_MAPLE_OFFER_KUNIT_TEST)
/* A zero-initialized stack transaction stays at one address until end. */
int bk_offer_begin(struct bk_offer *tx, struct bk_collection *owner, bool allow_retry)
{
	int ret;

	if (tx->owner)
		return -EBUSY;
	if (owner->kind != BK_MAPLE)
		return -EINVAL;
	ret = bk_collection_begin(owner, 0, BIT(BK_INSERT), false);
	if (ret)
		return ret;
	*tx = (struct bk_offer) { .owner = owner, .allow_retry = allow_retry };
	owner->offer = tx;
	return 0;
}

/* Pending records are not on any store list. Only a successful insert
 * transfers ownership to the active copy; retry supplies no value byte.
 */
static int bk_place_offer(struct bk_offer *tx, u8 first, u8 last)
{
	struct bk_store *s = tx->owner->active;
	struct bk_record *r = tx->pending;
	int ret;

	ret = mtree_insert_range(&s->mt, first, last, r, GFP_KERNEL);
	if (ret)
		return ret == -EEXIST ? BK_OCCUPIED : ret;
	r->first = first;
	r->last = last;
	list_add_tail(&r->owned, &s->records);
	s->count++;
	tx->pending = NULL;
	return BK_INSERTED;
}

static void bk_drop_offer(struct bk_offer *tx)
{
	if (tx->pending) {
		bk_account(tx->owner, -1);
		kfree(tx->pending);
		tx->pending = NULL;
	}
}

static int bk_offer_step(struct bk_offer *tx, const struct bk_request *req)
{
	struct bk_collection *owner = tx->owner;
	u8 first = req->arg >> 16, last = req->arg >> 8;

	if (req->saved == BK_ABANDON) {
		if (req->arg || !tx->pending)
			return -EPROTO;
		bk_drop_offer(tx);
		return 0;
	}
	if (last < first)
		return -ERANGE;
	if (req->saved == BK_OFFER) {
		if (owner->expected.pc)
			return -EALREADY;
		if (owner->active->count >= owner->limit)
			return -ENOSPC;
		if (bk_fail_alloc(owner))
			return -ENOMEM;
		tx->pending = kzalloc_obj(*tx->pending);
		if (!tx->pending)
			return -ENOMEM;
		bk_account(owner, 1);
		tx->pending->value = req->arg & 0xff;
	} else if (req->saved == BK_RELOCATE) {
		if (!tx->pending || (req->arg & 0xff))
			return -EPROTO;
		if (!tx->allow_retry)
			return -EACCES;
		if (tx->retried)
			return -EALREADY;
		tx->retried = true;
	} else {
		return -EPROTO;
	}
	return bk_place_offer(tx, first, last);
}

int bk_offer_dispatch(struct bk_offer *tx, const struct bk_call *call,
		      const struct bk_request *req)
{
	struct bk_collection *owner = tx->owner;
	struct bk_call *want;
	int ret;

	if (!owner)
		return -ESTALE;
	lockdep_assert_held(&owner->lock);
	if (owner->offer != tx)
		return -EACCES;
	want = &owner->expected;
	if (owner->finished || bk_event(call) != bk_event(want) || call->reply != want->reply)
		return -EPROTO;
	if (req->op == BK_OP_FINISH) {
		if (!want->pc || tx->pending || !bk_match(req, BK_OP_FINISH, 0, 0,
							 (u32)want->reply))
			return -EPROTO;
		owner->finished = true;
		return 0;
	}
	if (req->op != BK_MAPLE || req->role != BK_COLLECTION_ROLE ||
	    req->resume != want->pc + 1 || req->resume >= BK_MAX_STEPS ||
	    req->arg > 0xffffff)
		return -EPROTO;
	ret = bk_offer_step(tx, req);
	if (ret >= 0)
		bk_resume(want, req, ret);
	return ret;
}

/* Native identity oracle while the transaction still owns the mutex. */
bool bk_offer_stored(struct bk_offer *tx, u8 index, const struct bk_record *record)
{
	struct bk_collection *owner = tx->owner;

	if (!owner || !record)
		return false;
	lockdep_assert_held(&owner->lock);
	return owner->offer == tx && bk_lookup(owner, owner->active, index) == record;
}

int bk_offer_end(struct bk_offer *tx, int status)
{
	struct bk_collection *owner = tx->owner;

	if (!owner)
		return -ESTALE;
	lockdep_assert_held(&owner->lock);
	if (owner->offer != tx)
		return -EACCES;
	if (!status && !owner->finished)
		status = -EPROTO;
	bk_drop_offer(tx);
	owner->offer = NULL;
	*tx = (struct bk_offer) {};
	bk_collection_end(owner, status);
	return status;
}
#endif
