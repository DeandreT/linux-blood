/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_ABI_H
#define _LINUX_BLOOD_ABI_H

#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/types.h>

#define BK_VERSION		1
#define BK_MAX_STEPS		8

#define BK_ENTRY_PROBE		1
#define BK_ENTRY_READ_TEMP	2
#define BK_ENTRY_WORK		3

#define BK_BUS_SPI		1
#define BK_BUS_I2C		2
#define BK_BUS_USB		3
#define BK_BUS_PLATFORM		4

#define BK_ROLE_READY		1
#define BK_ROLE_ENABLE		2
#define BK_ROLE_SPI		3
#define BK_ROLE_I2C		4
#define BK_ROLE_TEMP		5
#define BK_ROLE_USB		6
#define BK_ROLE_CLOCK		7
#define BK_ROLE_RESET		8
#define BK_ROLE_WORK		9

#define BK_OP_FINISH		0x01
#define BK_OP_FAIL		0x02
#define BK_OP_ACQUIRE		0x10
#define BK_OP_GPIO_GET		0x11
#define BK_OP_GPIO_SET		0x12
#define BK_OP_SPI_READ_BE16	0x20
#define BK_OP_SMBUS_READ_WORD	0x30
#define BK_OP_SMBUS_READ_BYTE	0x31
#define BK_OP_I2C_READ_BE16	0x32
#define BK_OP_PUBLISH_TEMP	0x40
#define BK_OP_USB_BASE		0x50
#define BK_OP_CLOCK_BASE	0x60
#define BK_OP_RESET_BASE	0x70
#define BK_OP_WORK_BASE		0x80

/* Stack-local to one invocation. Only event and reply cross into Blood. */
struct bk_call {
	u8 entry;
	u8 bus;
	u8 channel;
	u8 pc;
	u16 saved;
	u64 reply;
};

struct bk_request {
	u8 op;
	u8 role;
	u8 resume;
	u16 saved;
	u32 arg;
};

static inline u64 bk_event(const struct bk_call *call)
{
	return (u64)BK_VERSION << 56 | (u64)call->entry << 48 |
	       (u64)call->bus << 40 | (u64)call->channel << 32 |
	       (u64)call->pc << 24 | (u64)call->saved << 8;
}

static inline s32 bk_value(const struct bk_request *req)
{
	return sign_extend32(req->arg, 23);
}

/* Check common wire invariants before the driver checks its allowed edges. */
static inline int bk_decode(u64 word, struct bk_request *req)
{
	req->op = word >> 56;
	req->role = word >> 48;
	req->resume = word >> 40;
	req->saved = word >> 24;
	req->arg = word & 0xffffff;

	if (req->op == BK_OP_FINISH || req->op == BK_OP_FAIL) {
		if (req->role || req->resume || req->saved)
			return -EPROTO;
		if (req->op == BK_OP_FAIL && (!req->arg || req->arg > MAX_ERRNO))
			return -EPROTO;
		return 0;
	}
	if (req->op < BK_OP_ACQUIRE || !req->role || !req->resume)
		return -EPROTO;
	return 0;
}

/* Match a simple edge with no continuation data. */
static inline bool bk_match(const struct bk_request *req, u8 op, u8 role,
			    u8 resume, u32 arg)
{
	return req->op == op && req->role == role && req->resume == resume &&
	       !req->saved && req->arg == arg;
}

static inline void bk_resume(struct bk_call *call, const struct bk_request *req,
			     int result)
{
	call->pc = req->resume;
	call->saved = req->saved;
	call->reply = (u64)req->op << 56 | (u64)req->role << 48 | (u32)result;
}

/*
 * policy: u64 (u64 event, u64 reply), a named Blood export.
 * dispatch: int (type *, const struct bk_call *, const struct bk_request *).
 * Authorize each edge before I/O, including Finish (return zero to accept).
 * Return a checked nonnegative payload or negative errno. An error gets one
 * final notification; its response cannot start I/O or replace the errno.
 */
#define BK_DEFINE_RUNNER(name, policy, dispatch, type)				\
static int name(type *ctx, u8 entry, u8 bus, u8 channel, s32 *value)		\
{										\
	struct bk_call call = { .entry = entry, .bus = bus, .channel = channel }; \
	struct bk_request req;							\
	int ret, left;								\
										\
	if (!entry || !bus || !value)						\
		return -EINVAL;							\
	for (left = BK_MAX_STEPS; left; left--) {				\
		ret = bk_decode(policy(bk_event(&call), call.reply), &req);	\
		if (ret)							\
			return ret;						\
		if (req.op == BK_OP_FAIL)					\
			return -(int)req.arg;					\
		if (req.op != BK_OP_FINISH && left == 1)			\
			return -ELOOP;						\
		ret = dispatch(ctx, &call, &req);				\
		if (ret < -MAX_ERRNO)						\
			return -EPROTO;						\
		if (req.op == BK_OP_FINISH) {					\
			if (ret || (entry == BK_ENTRY_PROBE && req.arg))	\
				return ret < 0 ? ret : -EPROTO;			\
			*value = bk_value(&req);				\
			return 0;						\
		}								\
		bk_resume(&call, &req, ret);					\
		if (ret < 0) {							\
			(void)policy(bk_event(&call), call.reply);		\
			return ret;						\
		}								\
	}									\
	return -ELOOP;								\
}

#endif /* _LINUX_BLOOD_ABI_H */
