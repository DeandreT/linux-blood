/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_BINARY_NOTICE_H
#define _LINUX_BLOOD_BINARY_NOTICE_H

#include <linux/blood/notice.h>

/* Bind both leaves by name. A signed result is never a truthy selector.
 * The caller owns serialization and must release producer locks first.
 */
#define BK_DEFINE_BINARY_NOTICE(tag, zero_policy, one_policy)		\
BK_DEFINE_NOTICE(tag##_zero, zero_policy)				\
BK_DEFINE_NOTICE(tag##_one, one_policy)					\
static int tag(struct bk_notice *owner, s32 sample, s32 *out)		\
{									\
	if (!owner || !out)						\
		return -EINVAL;						\
	switch (sample) {						\
	case 0:								\
		return tag##_zero(owner, BK_NOTICE_IF_PRESENT, out);	\
	case 1:								\
		return tag##_one(owner, BK_NOTICE_IF_PRESENT, out);	\
	default:							\
		return -EPROTO;						\
	}								\
}
#endif
