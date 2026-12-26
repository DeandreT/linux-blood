/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_SERDEV_H
#define _LINUX_BLOOD_SERDEV_H

#include <linux/blood/abi.h>
#include <linux/jiffies.h>
#include <linux/serdev.h>

#define BK_SD_BUS	0x92
#define BK_SD_ENTRY	0x92
#define BK_SD_ROLE	18
#define BK_SD_SETUP	0
#define BK_SD_RX	1
#define BK_SD_WINDOW	8
#define BK_SD_TIMEOUT	msecs_to_jiffies(20)

/* One stack frame, scoped to one serialized call on a trusted open port. */
struct bk_sd_call {
	struct serdev_device *sdev;
	const u8 *rx;
	size_t len;
	u8 frame[3];
	u8 accepted;
};

static inline int bk_sd_setup(struct bk_sd_call *io, const struct bk_call *call,
			      const struct bk_request *req)
{
	struct serdev_device *sdev = io->sdev;
	size_t left;
	ssize_t ret;

	if (call->pc == 7)
		return bk_match(req, BK_OP_FINISH, 0, 0, 0) ? 0 : -EPROTO;
	if (call->pc > 6 || !bk_match(req, 0xf0 + call->pc, BK_SD_ROLE,
				       call->pc + 1, req->arg))
		return -EPROTO;

	switch (req->op) {
	case 0xf0:
		if (req->arg != 57600 && req->arg != 115200)
			return -EPROTO;
		return serdev_device_set_baudrate(sdev, req->arg) == req->arg ? 0 : -ERANGE;
	case 0xf1:
		if (req->arg > SERDEV_PARITY_ODD)
			return -EPROTO;
		return serdev_device_set_parity(sdev, req->arg);
	case 0xf2:
		if (req->arg > 1)
			return -EPROTO;
		serdev_device_set_flow_control(sdev, req->arg);
		return 0;
	case 0xf3:
		io->frame[0] = req->arg >> 16;
		io->frame[1] = req->arg >> 8;
		io->frame[2] = req->arg;
		ret = serdev_device_write_buf(sdev, io->frame, sizeof(io->frame));
		if (ret < 0)
			return ret;
		if (ret > sizeof(io->frame))
			return -EPROTO;
		io->accepted = ret;
		return ret;
	case 0xf4:
		if (req->arg != io->accepted)
			return -EPROTO;
		left = sizeof(io->frame) - io->accepted;
		if (!left)
			return 0;
		ret = serdev_device_write(sdev, io->frame + io->accepted, left,
					  BK_SD_TIMEOUT);
		if (ret < 0)
			return ret;
		return ret == left ? 0 : -EIO;
	case 0xf5:
		if (req->arg)
			return -EPROTO;
		serdev_device_wait_until_sent(sdev, BK_SD_TIMEOUT);
		return 0;
	case 0xf6:
		if (req->arg)
			return -EPROTO;
		serdev_device_write_flush(sdev);
		return 0;
	default:
		return -EPROTO;
	}
}

static inline int bk_sd_receive(struct bk_sd_call *io, const struct bk_call *call,
				const struct bk_request *req)
{
	int ret;

	if (!io->rx || !io->len || io->len > BK_SD_WINDOW)
		return -EPROTO;
	switch (call->pc) {
	case 0:
		if (!bk_match(req, 0xf7, BK_SD_ROLE, 1, 0))
			return -EPROTO;
		return (io->len << 8) | io->rx[0];
	case 1:
		/* Consume a rejected prefix without writing it back. */
		if (req->op == BK_OP_FINISH)
			return req->arg <= io->len ? 0 : -EPROTO;
		if (!bk_match(req, 0xf8, BK_SD_ROLE, 2, req->arg) ||
		    !req->arg || req->arg > io->len)
			return -EPROTO;
		ret = serdev_device_write_buf(io->sdev, io->rx, req->arg);
		if (ret < 0)
			return ret;
		if (ret > req->arg)
			return -EPROTO;
		io->accepted = ret;
		return ret;
	case 2:
		return bk_match(req, BK_OP_FINISH, 0, 0, io->accepted) ? 0 : -EPROTO;
	default:
		return -EPROTO;
	}
}

static inline int bk_sd_dispatch(struct bk_sd_call *io, const struct bk_call *call,
				 const struct bk_request *req)
{
	if (call->entry != BK_SD_ENTRY || call->bus != BK_SD_BUS || call->saved)
		return -EPROTO;
	if (call->channel == BK_SD_SETUP && !io->rx)
		return bk_sd_setup(io, call, req);
	if (call->channel == BK_SD_RX && io->rx)
		return bk_sd_receive(io, call, req);
	return -EPROTO;
}

#define BK_DEFINE_SERIAL_RUNNER(name, policy) \
	BK_DEFINE_RUNNER(name, policy, bk_sd_dispatch, struct bk_sd_call)

#endif /* _LINUX_BLOOD_SERDEV_H */
