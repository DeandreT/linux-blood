/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_FIRMWARE_H
#define _LINUX_BLOOD_FIRMWARE_H

#include <linux/blood/abi.h>
#include <linux/firmware.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/sys_soc.h>

#define BK_FW_ID 0x99
#define BK_FW_ROLE 25
#define BK_FW_IMAGE "blood-kunit-v1.bin"
#define BK_FW_RIGHT(op) BIT((op) - BK_FW_ENABLED)

enum bk_fw_op {
	BK_FW_ENABLED = 0xf0, BK_FW_MODEL, BK_FW_RATE, BK_FW_COUNT,
	BK_FW_LEVEL, BK_FW_CHILD, BK_FW_LINK, BK_FW_NORMAL,
	BK_FW_QUIET, BK_FW_INTO, BK_FW_BYTE, BK_FW_SOC,
};

/* One stable instance per binding. The device owner joins callers before free. */
struct bk_fw {
	struct mutex lock;
	struct device *dev;
	struct fwnode_handle *root;
	struct soc_device *soc;
	u16 grants;
	bool live;
#ifdef CONFIG_SAMPLE_BLOOD_FW_KUNIT_TEST
	bool fail_soc;
	unsigned int soc_injections;
	unsigned int soc_denials;
#endif
};

struct bk_fw_edge {
	u8 op;
	u8 arg;
};

struct bk_fw_plan {
	u8 channel;
	u8 count;
	struct bk_fw_edge edges[BK_MAX_STEPS - 1];
};

struct bk_fw_call {
	struct bk_fw *owner;
	const struct bk_fw_plan *plan;
	struct bk_call expected;
	const struct firmware *image;
	const u8 *bytes;
	u8 buffer[16];
	bool publish;
};

int bk_fw_bind(struct bk_fw *s, struct device *dev, const struct software_node *root,
	       u16 grants);
void bk_fw_close(struct bk_fw *s);
int bk_fw_dispatch(struct bk_fw_call *tx, const struct bk_call *call,
		   const struct bk_request *req);
int bk_fw_commit(struct bk_fw_call *tx);
int bk_fw_preflight(const char *name, size_t capacity);
int bk_fw_soc_ready(void);

/* The C binding supplies a static plan; the policy supplies each actual edge. */
#define BK_DEFINE_FW_RUNNER(name, policy)						\
	BK_DEFINE_RUNNER(name##_pump, policy, bk_fw_dispatch, struct bk_fw_call)	\
	static int name(struct bk_fw *s, struct device *dev,				\
			const struct bk_fw_plan *plan, s32 *out)				\
	{										\
		struct bk_fw_call tx = { .owner = s, .plan = plan };			\
		s32 value;								\
		int ret;								\
											\
		if (!out || !plan || !plan->count || plan->count >= BK_MAX_STEPS)	\
			return -EINVAL;							\
		guard(mutex)(&s->lock);							\
		if (!s->live)								\
			return -ENODEV;							\
		if (dev != s->dev || dev_fwnode(dev) != s->root)			\
			return -EACCES;							\
		tx.expected = (struct bk_call){ .entry = BK_FW_ID, .bus = BK_FW_ID,	\
						.channel = plan->channel };			\
		ret = name##_pump(&tx, BK_FW_ID, BK_FW_ID, plan->channel, &value);	\
		if (!ret && tx.publish)							\
			ret = bk_fw_commit(&tx);					\
		release_firmware(tx.image);						\
		if (!ret)								\
			*out = value;							\
		return ret;								\
	}

#endif
