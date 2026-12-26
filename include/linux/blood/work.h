/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_WORK_H
#define _LINUX_BLOOD_WORK_H

#include <linux/blood/abi.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>

#define BK_OP_QUEUE_DELAYED_WORK	BK_OP_WORK_BASE

/*
 * INIT_DELAYED_WORK once in stable driver storage. Authorize the delay
 * and queue under the producer lock. Even on -EBUSY the owner must drain.
 */
static inline int bk_queue_delayed_work(struct delayed_work *work, u16 delay_ms)
{
	return schedule_delayed_work(work, msecs_to_jiffies(delay_ms)) ? 0 : -EBUSY;
}

/* After closing all producers, outside callback locks and the work itself. */
static inline void bk_cancel_delayed_work_sync(struct delayed_work *work)
{
	cancel_delayed_work_sync(work);
}

#endif /* _LINUX_BLOOD_WORK_H */
