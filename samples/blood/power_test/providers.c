// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/tcg_guest.h>
#include <linux/clkdev.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include "power_test.h"

#define SOURCE "bk-pwr-source"
#define LOAD "bk-pwr-load"
#define CLOCK_ID "bk-drive"
#define SUPPLY "bk-vdd"

static struct power_fixture *clock_fixture(struct clk_hw *hw)
{
	return container_of(hw, struct power_fixture, clock);
}

static int drive_prepare(struct clk_hw *hw)
{
	clock_fixture(hw)->prepares++;
	return 0;
}

static void drive_unprepare(struct clk_hw *hw)
{
	clock_fixture(hw)->unprepares++;
}

static int drive_enable(struct clk_hw *hw)
{
	struct power_fixture *f = clock_fixture(hw);

	if (f->fail_enable)
		return -EIO;
	f->enables++;
	return 0;
}

static void drive_disable(struct clk_hw *hw)
{
	clock_fixture(hw)->disables++;
}

static unsigned long drive_rate(struct clk_hw *hw, unsigned long parent)
{
	return clock_fixture(hw)->rate;
}

static int drive_determine(struct clk_hw *hw, struct clk_rate_request *req)
{
	if (req->rate < 1000000 || req->rate > 3000000 || req->rate % 1000000)
		return -ERANGE;
	return 0;
}

static int drive_set(struct clk_hw *hw, unsigned long hz, unsigned long parent)
{
	clock_fixture(hw)->rate = hz;
	return 0;
}

static const struct clk_ops drive_ops = {
	.prepare = drive_prepare,
	.unprepare = drive_unprepare,
	.enable = drive_enable,
	.disable = drive_disable,
	.recalc_rate = drive_rate,
	.determine_rate = drive_determine,
	.set_rate = drive_set,
};

static int rail_enable(struct regulator_dev *rdev)
{
	struct power_fixture *f = rdev_get_drvdata(rdev);

	if (f->fail_rail)
		return -EIO;
	f->on = true;
	f->ons++;
	return 0;
}

static int rail_disable(struct regulator_dev *rdev)
{
	struct power_fixture *f = rdev_get_drvdata(rdev);

	if (f->fail_disable_once) {
		f->fail_disable_once = false;
		return -EIO;
	}
	f->on = false;
	f->offs++;
	return 0;
}

static int rail_enabled(struct regulator_dev *rdev)
{
	struct power_fixture *f = rdev_get_drvdata(rdev);

	return f->on;
}

static int rail_get_sel(struct regulator_dev *rdev)
{
	struct power_fixture *f = rdev_get_drvdata(rdev);

	return f->selector;
}

static int rail_set_sel(struct regulator_dev *rdev, unsigned int sel)
{
	struct power_fixture *f = rdev_get_drvdata(rdev);

	if (sel >= 3)
		return -ERANGE;
	f->selector = sel;
	return 0;
}

static const struct regulator_ops rail_ops = {
	.enable = rail_enable,
	.disable = rail_disable,
	.is_enabled = rail_enabled,
	.get_voltage_sel = rail_get_sel,
	.set_voltage_sel = rail_set_sel,
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
};

static const struct regulator_desc rail_desc = {
	.name = "bk-pwr-rail",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &rail_ops,
	.n_voltages = 3,
	.min_uV = 800000,
	.uV_step = 100000,
};

static int wave_request(struct pwm_chip *chip, struct pwm_device *pwm)
{
	struct power_fixture *f = pwmchip_get_drvdata(chip);

	if (!(current->flags & PF_KTHREAD) || current->mm || pwm->hwpwm)
		return -EACCES;
	f->requests++;
	return 0;
}

static void wave_free(struct pwm_chip *chip, struct pwm_device *pwm)
{
	struct power_fixture *f = pwmchip_get_drvdata(chip);

	f->frees++;
}

/* The core supplies a byte buffer. Do not assume alignment or store pointers. */
static int wave_encode(struct pwm_chip *chip, struct pwm_device *pwm,
		       const struct pwm_waveform *wf, void *buf)
{
	struct bk_wave w = {};

	if (wf->duty_offset_ns || wf->period_length_ns > 4095 ||
	    wf->duty_length_ns > wf->period_length_ns ||
	    (wf->period_length_ns && wf->period_length_ns < 100))
		return -ERANGE;
	w.period = rounddown((u32)wf->period_length_ns, 100U);
	w.duty = rounddown((u32)wf->duty_length_ns, 100U);
	memcpy(buf, &w, sizeof(w));
	return 0;
}

static int wave_decode(struct pwm_chip *chip, struct pwm_device *pwm,
		       const void *buf, struct pwm_waveform *wf)
{
	struct bk_wave w;

	memcpy(&w, buf, sizeof(w));
	*wf = (struct pwm_waveform){ .period_length_ns = w.period, .duty_length_ns = w.duty };
	return 0;
}

static int wave_read(struct pwm_chip *chip, struct pwm_device *pwm, void *buf)
{
	struct power_fixture *f = pwmchip_get_drvdata(chip);

	memcpy(buf, &f->wave, sizeof(f->wave));
	return 0;
}

static int wave_write(struct pwm_chip *chip, struct pwm_device *pwm, const void *buf)
{
	struct power_fixture *f = pwmchip_get_drvdata(chip);
	struct bk_wave w;

	memcpy(&w, buf, sizeof(w));
	if (w.period) {
		if (f->fail_write)
			return -EIO;
		f->last_on = w;
		f->irq_off = irqs_disabled();
	}
	f->wave = w;
	f->writes++;
	return 0;
}

static_assert(sizeof(struct bk_wave) <= PWM_WFHWSIZE);
static const struct pwm_ops wave_ops = {
	.request = wave_request,
	.free = wave_free,
	.sizeof_wfhw = sizeof(struct bk_wave),
	.round_waveform_tohw = wave_encode,
	.round_waveform_fromhw = wave_decode,
	.read_waveform = wave_read,
	.write_waveform = wave_write,
};

static void source_released(void *data)
{
	struct power_fixture *f = data;

	f->releases++;
}

static int register_sources(struct power_fixture *f, struct device *dev)
{
	struct regulator_consumer_supply mapping = REGULATOR_SUPPLY(SUPPLY, LOAD);
	struct regulator_init_data init = {
		.constraints = {
			.min_uV = 800000, .max_uV = 1000000,
			.valid_ops_mask = REGULATOR_CHANGE_VOLTAGE | REGULATOR_CHANGE_STATUS,
		},
		.num_consumer_supplies = 1,
		.consumer_supplies = &mapping,
	};
	struct regulator_config config = { .dev = dev, .init_data = &init, .driver_data = f };
	const struct clk_init_data clk_init = { .name = "bk-pwr-clock", .ops = &drive_ops };
	struct regulator_dev *rdev;
	int ret;

	ret = devm_add_action_or_reset(dev, source_released, f);
	if (ret)
		return ret;
	f->rate = 1000000;
	f->clock.init = &clk_init;
	ret = devm_clk_hw_register(dev, &f->clock);
	if (ret)
		return ret;
	ret = devm_clk_hw_register_clkdev(dev, &f->clock, CLOCK_ID, LOAD);
	if (ret)
		return ret;
	rdev = devm_regulator_register(dev, &rail_desc, &config);
	if (IS_ERR(rdev))
		return PTR_ERR(rdev);
	if (f->fail_provider) {
		f->injections++;
		return -EIO;
	}
	f->chip = devm_pwmchip_alloc(dev, 1, 0);
	if (IS_ERR(f->chip))
		return PTR_ERR(f->chip);
	f->chip->ops = &wave_ops;
	f->chip->atomic = f->atomic_chip;
	pwmchip_set_drvdata(f->chip, f);
	return devm_pwmchip_add(dev, f->chip);
}

static bool synthetic(struct platform_device *pdev)
{
	return bk_tcg_guest() && !pdev->num_resources && !dev_fwnode(&pdev->dev) &&
	       !device_has_driver_override(&pdev->dev);
}

static int source_probe(struct platform_device *pdev)
{
	struct power_fixture *f = container_of(to_platform_driver(pdev->dev.driver),
					       struct power_fixture, source_driver);

	if (pdev != f->source || !synthetic(pdev))
		return -ENODEV;
	f->source_status = register_sources(f, &pdev->dev);
	if (!f->source_status)
		platform_set_drvdata(pdev, f);
	return f->source_status;
}

static int load_probe(struct platform_device *pdev)
{
	struct power_fixture *f = container_of(to_platform_driver(pdev->dev.driver),
					       struct power_fixture, load_driver);
	struct bk_power_binding binding = {
		.dev = &pdev->dev, .clock_id = CLOCK_ID, .supply = SUPPLY,
		.hw = &f->clock, .rail_data = f, .chip = f->chip,
	};

	if (pdev != f->load || !synthetic(pdev) || pdev->dev.parent != &f->source->dev ||
	    platform_get_drvdata(f->source) != f)
		return -ENODEV;
	bk_power_init(&f->owner, &binding);
	platform_set_drvdata(pdev, f);
	f->load_status = 0;
	return 0;
}

static void load_remove(struct platform_device *pdev)
{
	struct power_fixture *f = platform_get_drvdata(pdev);

	f->close_status = bk_power_close(&f->owner);
	f->closes++;
}

/* All calls are synchronous. No further submissions once teardown begins. */
int bk_power_quiesce(struct power_fixture *f)
{
	int ret, i;

	if (platform_get_drvdata(f->load) != f || platform_get_drvdata(f->source) != f)
		return -ENODEV;
	for (i = 0; i < 2; i++) {
		f->close_attempts++;
		ret = bk_power_close(&f->owner);
		if (!ret)
			return 0;
		/* Only the synthetic one-shot disable error is retryable here. */
		if (ret != -EIO)
			break;
	}
	return ret;
}

static void drop_fixture(void *data)
{
	struct power_fixture *f = data;
	struct kunit *test = f->test;
	int ret;

	if (f->load_added && platform_get_drvdata(f->load) == f) {
		ret = bk_power_quiesce(f);
		KUNIT_EXPECT_EQ(test, ret, 0);
		if (ret) {
			/* Outside the recoverable fixture contract. Never free a live binding. */
			f->test = NULL;
			return;
		}
	}
	if (f->load_added)
		platform_device_unregister(f->load);
	else if (!IS_ERR_OR_NULL(f->load))
		platform_device_put(f->load);
	if (f->load_registered)
		platform_driver_unregister(&f->load_driver);
	if (!f->load_status) {
		KUNIT_EXPECT_EQ(test, f->closes, 1U);
		KUNIT_EXPECT_EQ(test, f->close_status, 0);
		KUNIT_EXPECT_EQ(test, f->owner.cleanup_error, 0);
	}
	if (f->source_added)
		platform_device_unregister(f->source);
	else if (!IS_ERR_OR_NULL(f->source))
		platform_device_put(f->source);
	if (f->source_registered)
		platform_driver_unregister(&f->source_driver);
	kfree(f);
}

void bk_power_drop(struct power_fixture *f)
{
	kunit_release_action(f->test, drop_fixture, f);
}

struct power_fixture *bk_power_fixture(struct kunit *test, bool atomic_chip, bool fail)
{
	struct power_fixture *f;
	int ret;

	if (!bk_tcg_guest())
		return ERR_PTR(-EPERM);
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return ERR_PTR(-ENOMEM);
	f->test = test;
	f->source_status = f->load_status = -ENODEV;
	ret = kunit_add_action_or_reset(test, drop_fixture, f);
	if (ret)
		return ERR_PTR(ret);
	f->atomic_chip = atomic_chip;
	f->fail_provider = fail;
	f->source_driver.driver.name = SOURCE;
	f->source_driver.driver.probe_type = PROBE_FORCE_SYNCHRONOUS;
	f->source_driver.driver.suppress_bind_attrs = true;
	f->source_driver.probe = source_probe;
	f->source = platform_device_alloc(SOURCE, PLATFORM_DEVID_NONE);
	if (!f->source)
		return ERR_PTR(-ENOMEM);
	ret = platform_driver_register(&f->source_driver);
	if (ret)
		return ERR_PTR(ret);
	f->source_registered = true;
	ret = platform_device_add(f->source);
	if (ret)
		return ERR_PTR(ret);
	f->source_added = true;
	if (fail)
		return f;
	if (f->source_status || platform_get_drvdata(f->source) != f)
		return ERR_PTR(f->source_status ?: -ENODEV);

	f->load_driver.driver.name = LOAD;
	f->load_driver.driver.probe_type = PROBE_FORCE_SYNCHRONOUS;
	f->load_driver.driver.suppress_bind_attrs = true;
	f->load_driver.probe = load_probe;
	f->load_driver.remove = load_remove;
	f->load = platform_device_alloc(LOAD, PLATFORM_DEVID_NONE);
	if (!f->load)
		return ERR_PTR(-ENOMEM);
	f->load->dev.parent = &f->source->dev;
	ret = platform_driver_register(&f->load_driver);
	if (ret)
		return ERR_PTR(ret);
	f->load_registered = true;
	ret = platform_device_add(f->load);
	if (ret)
		return ERR_PTR(ret);
	f->load_added = true;
	if (f->load_status || platform_get_drvdata(f->load) != f)
		return ERR_PTR(f->load_status ?: -ENODEV);
	return f;
}
