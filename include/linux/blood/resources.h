/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_RESOURCES_H
#define _LINUX_BLOOD_RESOURCES_H

#include <linux/blood/abi.h>

struct platform_device;
struct bk_regs;

#define BK_REG_MAX		4
#define BK_REG_DROP		0x80
#define BK_REG_ROLE		11
#define BK_REG_INDEX		0xa0
#define BK_REG_NAME		0xa1
#define BK_REG_START		0xa2
#define BK_REG_SIZE		0xa3
#define BK_REG_TEST_READ	0xa4
#define BK_REG_TEST_WRITE	0xa5
#define BK_REG_RELEASE		0xa6

struct bk_reg_spec {
	char name[16];
	u8 start;
	u8 size;
	bool test_write;
};

struct bk_regs *bk_regs_create(struct platform_device *pdev,
			       const struct bk_reg_spec *spec, unsigned int count);
int bk_regs_revoke(struct bk_regs *regs, struct platform_device *pdev);

/* Private to a single trusted native invocation, never passed to policy. */
struct bk_reg_key {
	u32 serial;
};

struct bk_reg_scope {
	struct bk_regs *regs;
	struct platform_device *owner;
	struct bk_reg_key key;
	u8 entry;
	u8 channel;
	u8 pc;
	u8 selected;
	bool dropping;
	bool finished;
};

int bk_regs_begin(struct bk_reg_scope *scope, struct bk_regs *regs,
		  struct platform_device *owner, u8 entry, u8 channel);
int bk_regs_dispatch(struct bk_reg_scope *scope, const struct bk_call *call,
		     const struct bk_request *req);
int bk_regs_end(struct bk_reg_scope *scope, int status);

#define BK_DEFINE_REG_RUNNER(name, policy)					\
	BK_DEFINE_RUNNER(name##_pump, policy, bk_regs_dispatch, struct bk_reg_scope) \
	static int name(struct bk_regs *regs, struct platform_device *owner,	\
			u8 entry, u8 channel, s32 *value)			\
	{									\
		struct bk_reg_scope scope;					\
		s32 result;							\
		int ret;							\
										\
		if (!value)							\
			return -EINVAL;						\
		ret = bk_regs_begin(&scope, regs, owner, entry, channel);	\
		if (ret)							\
			return ret;						\
		ret = name##_pump(&scope, entry, BK_BUS_PLATFORM, channel, &result); \
		ret = bk_regs_end(&scope, ret);					\
		if (!ret)							\
			*value = result;						\
		return ret;							\
	}

#ifdef CONFIG_BLOOD_REG_KUNIT_TEST
struct bk_regs_witness {
	unsigned int calls;
	int revoke_status;
	unsigned int remaining;
};

/* Allocate on the same device before the table's devres group. */
int bk_regs_test_watch(struct bk_regs *regs, struct bk_regs_witness *witness);
unsigned int bk_regs_test_claims(struct bk_regs *regs);
#endif

#endif /* _LINUX_BLOOD_RESOURCES_H */
