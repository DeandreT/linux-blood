/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_DMA_H
#define _LINUX_BLOOD_DMA_H

#include <linux/blood/abi.h>

#define BK_DMA_BUS	0x98
#define BK_DMA_ENTRY	0x98
#define BK_DMA_ROLE	24
#define BK_DMA_ALLOC	0xf3
#define BK_DMA_WRITE	0xf4
#define BK_DMA_MAP	0xf5
#define BK_DMA_CPU	0xf6
#define BK_DMA_DEVICE	0xf7
#define BK_DMA_READ	0xf8
#define BK_DMA_SEGMENT	0xf9

enum bk_dma_access {
	BK_DMA_OUT = 1,
	BK_DMA_BOTH = 2,
};

struct bk_dma;
struct bk_dma *bk_dma_create(enum bk_dma_access access, unsigned int limit);
void bk_dma_close(struct bk_dma *owner);
void bk_dma_destroy(struct bk_dma *owner);
int bk_dma_begin(struct bk_dma *owner, u8 channel);
int bk_dma_dispatch(struct bk_dma *owner, const struct bk_call *call,
		    const struct bk_request *req);
int bk_dma_end(struct bk_dma *owner, int status);

#define BK_DEFINE_DMA_SERVICE(name, policy)					\
	BK_DEFINE_RUNNER(name##_run, policy, bk_dma_dispatch, struct bk_dma)	\
	static int name(struct bk_dma *owner, u8 channel, s32 *result)		\
	{									\
		s32 value;							\
		int ret;							\
		if (!result)							\
			return -EINVAL;						\
		ret = bk_dma_begin(owner, channel);				\
		if (ret)							\
			return ret;						\
		ret = name##_run(owner, BK_DMA_ENTRY, BK_DMA_BUS, channel, &value); \
		ret = bk_dma_end(owner, ret);					\
		if (!ret)							\
			*result = value;					\
		return ret;							\
	}

enum bk_dma_fault {
	BK_DMA_NORMAL, BK_DMA_SECOND_PAGE, BK_DMA_BEFORE_MAP, BK_DMA_AFTER_MAP,
	BK_DMA_HOLD,
};

struct bk_dma_stats {
	unsigned int allocations, frees, pages, drops, maps, unmaps;
	unsigned int cpu_syncs, device_syncs, segments, removals;
};

void bk_dma_fault(struct bk_dma *owner, enum bk_dma_fault fault);
int bk_dma_wait_mapped(struct bk_dma *owner);
void bk_dma_stats(struct bk_dma *owner, struct bk_dma_stats *stats);
#endif
