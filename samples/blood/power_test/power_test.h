/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BK_POWER_TEST_H
#define BK_POWER_TEST_H

#include <kunit/test.h>
#include <linux/blood/power.h>
#include <linux/clk-provider.h>
#include <linux/platform_device.h>

struct bk_wave {
	u32 period;
	u32 duty;
};

struct power_fixture {
	struct kunit *test;
	struct platform_driver source_driver, load_driver;
	struct platform_device *source, *load;
	bool source_registered, load_registered, source_added, load_added;
	bool atomic_chip, fail_provider;
	int source_status, load_status, close_status;
	unsigned int releases, closes, injections, close_attempts;
	struct clk_hw clock;
	unsigned long rate;
	int prepares, unprepares, enables, disables;
	bool fail_enable;
	unsigned int selector;
	bool on, fail_rail, fail_disable_once;
	int ons, offs;
	struct pwm_chip *chip;
	struct bk_wave wave, last_on;
	bool irq_off, fail_write;
	int requests, frees, writes;
	struct bk_power owner;
};

struct power_fixture *bk_power_fixture(struct kunit *test, bool atomic_chip, bool fail);
int bk_power_quiesce(struct power_fixture *f);
void bk_power_drop(struct power_fixture *f);

#endif
