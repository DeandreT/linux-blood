/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_IRQ_H
#define _LINUX_BLOOD_IRQ_H

#include <linux/blood/abi.h>
#include <linux/interrupt.h>

#define BK_IRQ_BUS	0x98
#define BK_IRQ_ENTRY	0x98
#define BK_IRQ_ROLE	24
#define BK_IRQ_HANDLED	0xf0
#define BK_IRQ_WAKE	0xf1
#define BK_IRQ_DONE	0xf2

struct bk_irq;

/* A stack-local decision. The primary and thread never share a runner. */
struct bk_irq_decision {
	u8 channel;
	u8 op;
};

int bk_irq_dispatch(struct bk_irq_decision *d, const struct bk_call *call,
		    const struct bk_request *req);
struct bk_irq *bk_irq_register(irq_handler_t primary, irq_handler_t thread);
u8 bk_irq_channel(struct bk_irq *line);
irqreturn_t bk_irq_primary_result(struct bk_irq *line, int status, u8 op);
irqreturn_t bk_irq_thread_result(struct bk_irq *line, int status);
int bk_irq_fire(struct bk_irq *line, bool urgent);
int bk_irq_drain(struct bk_irq *line);
void bk_irq_close(struct bk_irq *line);
void bk_irq_destroy(struct bk_irq *line);

/* Only the kernel IRQ core receives callback pointers. */
#define BK_DEFINE_IRQ_SERVICE(name, policy)					\
	BK_DEFINE_RUNNER(name##_run, policy, bk_irq_dispatch, struct bk_irq_decision) \
	static irqreturn_t name##_primary(int irq, void *data)			\
	{									\
		struct bk_irq_decision d = { .channel = bk_irq_channel(data) };	\
		s32 value;							\
		int ret = name##_run(&d, BK_IRQ_ENTRY, BK_IRQ_BUS, d.channel, &value); \
		return bk_irq_primary_result(data, ret, d.op);			\
	}									\
	static irqreturn_t name##_thread(int irq, void *data)			\
	{									\
		struct bk_irq_decision d = { .channel = 3 };			\
		s32 value;							\
		int ret = name##_run(&d, BK_IRQ_ENTRY, BK_IRQ_BUS, d.channel, &value); \
		return bk_irq_thread_result(data, ret);				\
	}									\
	static struct bk_irq *name##_open(bool threaded)				\
	{									\
		return bk_irq_register(name##_primary, threaded ? name##_thread : NULL); \
	}

struct bk_irq_stats {
	unsigned int hard, wakes, threads, holds, releases;
	int error;
};

/* Guest fixture controls; arm before the single outstanding event. */
void bk_irq_hold_thread(struct bk_irq *line);
int bk_irq_wait_thread(struct bk_irq *line);
void bk_irq_stats(struct bk_irq *line, struct bk_irq_stats *stats);
#endif
