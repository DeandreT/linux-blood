// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/devices.h>
#include <linux/init.h>
#include <linux/module.h>

extern u64 bk_devices_step_v1(u64 event, u64 reply);

BK_DEFINE_DEVICES_RUNNER(bk_run_devices, bk_devices_step_v1)

static int __init bk_example(u8 channel)
{
	struct bk_devices *set = bk_devices_alloc(channel);
	s32 value;
	int ret;

	if (IS_ERR(set))
		return PTR_ERR(set);
	ret = bk_run_devices(set, BK_ENTRY_PROBE, &value);
	if (!ret)
		ret = bk_run_devices(set, BK_ENTRY_DEVICES_READ, &value);
	if (!ret && value != (channel ? 50 : 17))
		ret = -EPROTO;
	if (!ret && channel)
		ret = bk_run_devices(set, BK_ENTRY_DEVICES_DETACH, &value);
	bk_devices_put(set);
	return ret;
}

static int __init bk_devices_example_init(void)
{
	int ret = bk_example(0);

	return ret ?: bk_example(1);
}
late_initcall(bk_devices_example_init);

#if IS_ENABLED(CONFIG_SAMPLE_BLOOD_DEVICES_KUNIT_TEST)
#include "kunit.c"
#endif

MODULE_DESCRIPTION("Blood standalone and monitored software sources");
MODULE_LICENSE("GPL");
