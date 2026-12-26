/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_DEVICES_H
#define _LINUX_BLOOD_DEVICES_H

#include <linux/blood/abi.h>
#include <linux/device.h>

#define BK_BUS_DEVICES			0xe0
#define BK_ENTRY_DEVICES_READ		0xe0
#define BK_ENTRY_DEVICES_DETACH		0xe1
#define BK_ROLE_DEVICES			15
#define BK_OP_DEVICES_CREATE		0xe0
#define BK_OP_DEVICES_SOURCE		0xe1
#define BK_OP_DEVICES_MONITOR		0xe2
#define BK_OP_DEVICES_BOUND		0xe3
#define BK_OP_DEVICES_DETACH		0xe4

enum bk_device_slot {
	BK_DEVICE_PARENT,
	BK_DEVICE_SOURCE,
	BK_DEVICE_MONITOR,
};

struct bk_devices;

/* One owner reference. Stop callers before put, which also closes. May sleep. */
struct bk_devices *bk_devices_alloc(u8 channel);
void bk_devices_close(struct bk_devices *set);
void bk_devices_put(struct bk_devices *set);
/* Returns a retained device or NULL. A reference does not pin a binding. */
struct device *bk_devices_get(struct bk_devices *set, enum bk_device_slot slot);

int bk_devices_begin(struct bk_devices *set, u8 entry, u8 *channel);
int bk_devices_dispatch(struct bk_devices *set, const struct bk_call *call,
			const struct bk_request *req);
void bk_devices_end(struct bk_devices *set, u8 entry, int status);

/* Only the trusted caller selects the owner, policy and entry. */
#define BK_DEFINE_DEVICES_RUNNER(name, policy)					\
	BK_DEFINE_RUNNER(name##_pump, policy, bk_devices_dispatch, struct bk_devices) \
	static int name(struct bk_devices *set, u8 entry, s32 *value)		\
	{									\
		u8 channel;							\
		int ret;							\
										\
		if (!value)							\
			return -EINVAL;						\
		ret = bk_devices_begin(set, entry, &channel);			\
		if (ret)							\
			return ret;						\
		ret = name##_pump(set, entry, BK_BUS_DEVICES, channel, value);	\
		bk_devices_end(set, entry, ret);				\
		return ret;							\
	}

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_DEVICES_KUNIT_TEST)
struct bk_devices_stats {
	unsigned int probes[3];
	unsigned int removed;
	unsigned int released[3];
};

void bk_devices_test_bad_property(struct bk_devices *set);
void bk_devices_test_stats(struct bk_devices *set, struct bk_devices_stats *stats);
#endif
#endif /* _LINUX_BLOOD_DEVICES_H */
