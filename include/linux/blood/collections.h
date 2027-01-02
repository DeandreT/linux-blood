/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_COLLECTIONS_H
#define _LINUX_BLOOD_COLLECTIONS_H

#include <linux/blood/abi.h>

#define BK_COLLECTION_BUS	0x93
#define BK_COLLECTION_ENTRY	0x93
#define BK_COLLECTION_ROLE	19
#define BK_COLLECTION_END	BIT(24)

enum bk_collection_kind {
	BK_BITMAP = 0xf0,
	BK_LIST,
	BK_RBTREE,
	BK_MAPLE,
	BK_XARRAY,
};

enum bk_collection_command {
	BK_INSERT = 1,
	BK_REPLACE,
	BK_LOOKUP,
	BK_ERASE,
	BK_SEEK,
	BK_NEXT,
	BK_ACQUIRE,
	BK_RESIZE,
	BK_STAGE,
	BK_SPLICE,
	BK_UNLINK,
	BK_COUNT,
	BK_MAPLE_ALLOCATE,
	BK_BITMAP_TRY_ACQUIRE_RUN,
	/* 15..17 belong to the separate Maple offer dispatcher. */
	BK_RB_ERASE_ADVANCE = 18,
	BK_LIST_POP_BACK = 19,
	BK_LIST_MOVE_BACK = 20,
	BK_XA_ALLOC_CYCLIC = 21,
	BK_BITMAP_RELEASE_RUN = 22,
};

#define BK_COLLECTION_READ	(BIT(BK_LOOKUP) | BIT(BK_SEEK) | BIT(BK_NEXT) | BIT(BK_COUNT))
/* Keep the original grant fixed. Range allocation requires explicit opt-in. */
#define BK_COLLECTION_ALL	GENMASK(BK_COUNT, BK_INSERT)
#define BK_COLLECTION_MAPLE_ALLOCATE	BIT(BK_MAPLE_ALLOCATE)

#define BK_COLLECTION_BITMAP_RUN	BIT(BK_BITMAP_TRY_ACQUIRE_RUN)
#define BK_COLLECTION_RB_PRUNE		BIT(BK_RB_ERASE_ADVANCE)
#define BK_COLLECTION_LIST_TAIL		BIT(BK_LIST_POP_BACK)
#define BK_COLLECTION_LIST_DEFER	BIT(BK_LIST_MOVE_BACK)
#define BK_COLLECTION_XA_CYCLIC		BIT(BK_XA_ALLOC_CYCLIC)
#define BK_COLLECTION_BITMAP_RELEASE	BIT(BK_BITMAP_RELEASE_RUN)
#define BK_BITMAP_NO_FIT		256

struct bk_collection;

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_LIST_DEFER_KUNIT_TEST)
/* Test only: compare identities inside a single locked list transaction. */
struct bk_record;
const struct bk_record *bk_list_test_node(struct bk_collection *owner, u8 key);
#endif

/* Each instance owns a single, immutable collection kind. Sleepable context. */
struct bk_collection *bk_collection_create(enum bk_collection_kind kind, unsigned int limit);
void bk_collection_close(struct bk_collection *owner);
void bk_collection_destroy(struct bk_collection *owner);

/* Internal transaction interface for the direct, statically named runner. */
int bk_collection_begin(struct bk_collection *owner, u8 channel, u32 rights, bool trylock);
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST)
/* Trusted private owner supplies one live allocation, never a policy request. */
int bk_bitmap_release_begin(struct bk_collection *owner, u8 first, u8 length);
#endif
int bk_collection_dispatch(struct bk_collection *owner, const struct bk_call *call,
			   const struct bk_request *req);
void bk_collection_end(struct bk_collection *owner, int status);

#define BK_DEFINE_COLLECTION_RUNNER(name, policy)				\
	BK_DEFINE_RUNNER(name##_pump, policy, bk_collection_dispatch, struct bk_collection) \
	static int name(struct bk_collection *owner, u8 channel, u32 rights,	\
			bool trylock, s32 *result)				\
	{									\
		int ret;							\
										\
		if (!result)							\
			return -EINVAL;						\
		ret = bk_collection_begin(owner, channel, rights, trylock);	\
		if (ret)							\
			return ret;						\
		ret = name##_pump(owner, BK_COLLECTION_ENTRY, BK_COLLECTION_BUS,	\
				  channel, result);				\
		bk_collection_end(owner, ret);					\
		return ret;							\
	}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST)
bool bk_collection_wait_revoked(struct bk_collection *owner);
#endif
#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST) || \
	IS_ENABLED(CONFIG_SAMPLE_BLOOD_MAPLE_OFFER_KUNIT_TEST) || \
	IS_ENABLED(CONFIG_SAMPLE_BLOOD_RB_PRUNE_KUNIT_TEST)
void bk_collection_fail_after(struct bk_collection *owner, int successes);
unsigned int bk_collection_allocated(struct bk_collection *owner);
#endif

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_MAPLE_OFFER_KUNIT_TEST)
/* Separate dispatcher. These commands are outside all legacy grants. */
enum bk_offer_command { BK_OFFER = 15, BK_RELOCATE, BK_ABANDON };
enum bk_offer_result { BK_INSERTED = 1, BK_OCCUPIED };

struct bk_offer {
	struct bk_collection *owner;
	struct bk_record *pending;
	bool allow_retry, retried;
};

int bk_offer_begin(struct bk_offer *tx, struct bk_collection *owner, bool allow_retry);
int bk_offer_dispatch(struct bk_offer *tx, const struct bk_call *call,
		      const struct bk_request *req);
int bk_offer_end(struct bk_offer *tx, int status);
bool bk_offer_stored(struct bk_offer *tx, u8 index, const struct bk_record *record);
#endif
#endif /* _LINUX_BLOOD_COLLECTIONS_H */
