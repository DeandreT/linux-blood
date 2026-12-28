/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_NETWORK_H
#define _LINUX_BLOOD_NETWORK_H

#include <linux/blood/abi.h>
#include <linux/limits.h>

#define BK_NETWORK_DOMAIN 0x9e
#define BK_NETWORK_ROLE 30

static inline bool bk_network_edge(const struct bk_call *call,
				    const struct bk_request *req, u8 op,
				    u8 resume, u32 arg)
{
	return call->bus == BK_NETWORK_DOMAIN && call->entry == BK_NETWORK_DOMAIN &&
	       !call->saved && bk_match(req, op, BK_NETWORK_ROLE, resume, arg);
}

static inline int bk_network_finish(const struct bk_call *call,
				    const struct bk_request *req, u8 pc, u32 value)
{
	return call->bus == BK_NETWORK_DOMAIN && call->entry == BK_NETWORK_DOMAIN &&
	       !call->saved && call->pc == pc &&
	       bk_match(req, BK_OP_FINISH, 0, 0, value) ? 0 : -EPROTO;
}
#endif
