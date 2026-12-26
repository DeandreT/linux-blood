// SPDX-License-Identifier: GPL-2.0-only
#include <linux/blood/power.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/of.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>

static const unsigned long rates[] = { 1000000, 2000000, 3000000 };
static const unsigned int volts[] = { 800000, 900000, 1000000 };

void bk_power_init(struct bk_power *p, const struct bk_power_binding *binding)
{
	*p = (struct bk_power){ .bind = *binding };
	mutex_init(&p->lock);
}

static int get_clock(struct bk_power *p, bool optional)
{
	struct clk *clk;

	if (p->clk)
		return -EALREADY;
#ifdef CONFIG_SAMPLE_BLOOD_POWER_KUNIT_TEST
	if (p->clock_error)
		clk = ERR_PTR(p->clock_error);
	else
#endif
		clk = clk_get(p->bind.dev, p->bind.clock_id);
	if (IS_ERR(clk))
		return optional && PTR_ERR(clk) == -ENOENT ? 0 : PTR_ERR(clk);
	if (!clk)
		return optional ? 0 : -ENOENT;
	if (__clk_get_hw(clk) != p->bind.hw) {
		clk_put(clk);
		return -EXDEV;
	}
	p->clk = clk;
	p->old_rate = clk_get_rate(clk);
	return 1;
}

static void stop_clock(struct bk_power *p)
{
	if (p->combined)
		clk_disable_unprepare(p->clk);
	else {
		if (p->enabled)
			clk_disable(p->clk);
		if (p->prepared)
			clk_unprepare(p->clk);
	}
	p->combined = p->enabled = p->prepared = false;
}

static int put_clock(struct bk_power *p)
{
	int ret;

	stop_clock(p);
	if (p->rate_changed) {
		ret = clk_set_rate(p->clk, p->old_rate);
		if (ret || clk_get_rate(p->clk) != p->old_rate)
			return ret ?: -EIO;
		p->rate_changed = false;
	}
	clk_put(p->clk);
	p->clk = NULL;
	return 0;
}

static int clock_op(struct bk_power *p, u8 op, u16 sub, u32 arg)
{
	int ret;

	if (op == 0xf0)
		return get_clock(p, sub);
	if (!p->clk)
		return -ENODEV;
	if (op == 0xf3)
		return put_clock(p);
	if (op == 0xf2) {
		unsigned long rate;

		if (sub == 2) {
			if (!p->enabled || p->combined)
				return -EPROTO;
			clk_disable(p->clk);
			p->enabled = false;
			return 0;
		}
		if (sub == 3) {
			if (!p->prepared || p->enabled)
				return -EPROTO;
			clk_unprepare(p->clk);
			p->prepared = false;
			return 0;
		}
		if (sub == 1) {
			if (p->prepared || p->rate_changed)
				return -EBUSY;
			if (!p->old_rate || arg < 1000000 || arg > 3000000 ||
			    arg % 1000000 || clk_round_rate(p->clk, arg) != arg)
				return -ERANGE;
			p->rate_changed = true;
			ret = clk_set_rate(p->clk, arg);
			if (ret)
				return ret;
			if (clk_get_rate(p->clk) != arg)
				return -EIO;
		}
		rate = clk_get_rate(p->clk);
		if (rate > 0x7fffff)
			return -ERANGE;
		return rate;
	}
	switch (sub) {
	case 0:
		if (p->prepared)
			return -EALREADY;
		ret = clk_prepare(p->clk);
		if (!ret)
			p->prepared = true;
		return ret;
	case 1:
		if (!p->prepared || p->enabled)
			return -EPROTO;
		ret = clk_enable(p->clk);
		if (!ret)
			p->enabled = true;
		return ret;
	case 2:
		if (p->prepared)
			return -EALREADY;
		ret = clk_prepare_enable(p->clk);
		if (!ret)
			p->combined = p->prepared = p->enabled = true;
		return ret;
	case 3:
		if (!p->prepared)
			return -EPROTO;
		stop_clock(p);
		return 0;
	}
	return -EPROTO;
}

static void release_rail(struct bk_power *p, struct regulator *rail, bool managed)
{
	if (managed)
		devm_regulator_put(rail);
	else
		regulator_put(rail);
}

static int get_rail(struct bk_power *p, u16 sub)
{
	struct regulator *rail;
	bool managed = sub == 2;
	int uv, ret;

	if (p->rail)
		return -EALREADY;
	/* The non-optional Linux getter may manufacture a dummy supply. */
#ifdef CONFIG_SAMPLE_BLOOD_POWER_KUNIT_TEST
	if (p->rail_error)
		rail = ERR_PTR(p->rail_error);
	else
#endif
		rail = managed ? devm_regulator_get_optional(p->bind.dev, p->bind.supply) :
				 regulator_get_optional(p->bind.dev, p->bind.supply);
	if (IS_ERR(rail))
		return sub && PTR_ERR(rail) == -ENODEV ? 0 : PTR_ERR(rail);
	if (regulator_get_drvdata(rail) != p->bind.rail_data) {
		release_rail(p, rail, managed);
		return -EXDEV;
	}
	uv = regulator_get_voltage(rail);
	if (uv < 800000 || uv > 1000000 || uv % 100000) {
		release_rail(p, rail, managed);
		return uv < 0 ? uv : -ERANGE;
	}
	if (managed) {
		ret = regulator_enable(rail);
		if (ret) {
			release_rail(p, rail, managed);
			return ret;
		}
		p->powered = true;
	}
	p->managed = managed;
	p->old_uv = uv;
	p->rail = rail;
	return 1;
}

static int put_rail(struct bk_power *p)
{
	int ret;

	if (p->powered) {
		ret = regulator_disable(p->rail);
		if (ret)
			return ret;
		p->powered = false;
	}
	if (p->voltage_changed) {
		ret = regulator_set_voltage(p->rail, p->old_uv, p->old_uv);
		if (ret || regulator_get_voltage(p->rail) != p->old_uv)
			return ret ?: -EIO;
		p->voltage_changed = false;
	}
	release_rail(p, p->rail, p->managed);
	p->managed = false;
	p->rail = NULL;
	return 0;
}

static int rail_op(struct bk_power *p, u8 op, u16 sub, u32 arg)
{
	int ret;

	if (op == 0xf4)
		return get_rail(p, sub);
	if (!p->rail)
		return -ENODEV;
	if (op == 0xf7)
		return put_rail(p);
	if (op == 0xf6) {
		if (p->powered == !sub)
			return -EALREADY;
		ret = sub ? regulator_disable(p->rail) : regulator_enable(p->rail);
		if (!ret)
			p->powered = !sub;
		return ret;
	}
	if (sub) {
		if (p->powered || p->voltage_changed)
			return -EBUSY;
		if (arg < 800000 || arg > 1000000 || arg % 100000)
			return -ERANGE;
		p->voltage_changed = true;
		ret = regulator_set_voltage(p->rail, arg, arg);
		if (ret)
			return ret;
	}
	ret = regulator_get_voltage(p->rail);
	if (ret < 0)
		return ret;
	if (ret < 800000 || ret > 1000000 || ret % 100000 || (sub && ret != arg))
		return -ERANGE;
	return ret;
}

static void clear_opps(struct bk_power *p)
{
	while (p->added)
		dev_pm_opp_remove(p->bind.dev, rates[--p->added]);
	dev_pm_opp_clear_config(p->token);
	p->token = 0;
}

static int configure_opps(struct bk_power *p)
{
	const char *clocks[] = { p->bind.clock_id, NULL };
	const char *supplies[] = { p->bind.supply, NULL };
	const unsigned int hw = 1;
	struct dev_pm_opp_config config = {
		.clk_names = clocks, .regulator_names = supplies,
		.supported_hw = &hw, .supported_hw_count = 1,
	};
	struct opp_table *table;
	int ret;

	if (p->token)
		return -EALREADY;
	table = dev_pm_opp_get_opp_table(p->bind.dev);
	if (!IS_ERR(table)) {
		dev_pm_opp_put_opp_table(table);
		return -EBUSY;
	}
	if (PTR_ERR(table) != -ENODEV)
		return PTR_ERR(table);
	/* Verify both fixed mappings before the OPP core takes its own handles.
	 * The owner keeps mappings immutable throughout the grant.
	 */
	ret = get_clock(p, false);
	if (ret < 0)
		return ret;
	put_clock(p);
	ret = get_rail(p, 0);
	if (ret < 0)
		return ret;
	put_rail(p);
	ret = dev_pm_opp_set_config(p->bind.dev, &config);
	if (ret < 0)
		return ret;
	p->token = ret;
	return 0;
}

static int opp_op(struct bk_power *p, u8 op, u16 sub, u32 arg)
{
	unsigned long freq = arg, uv;
	struct dev_pm_opp *opp;
	int ret;

	if (op == 0xf8)
		return configure_opps(p);
	if (!p->token)
		return -ENODEV;
	if (op == 0xfb) {
		clear_opps(p);
		return 0;
	}
	if (op == 0xf9) {
		if (arg >= ARRAY_SIZE(rates) || arg != p->added)
			return -ERANGE;
		ret = dev_pm_opp_add(p->bind.dev, rates[arg], volts[arg]);
		if (!ret)
			p->added++;
		return ret;
	}
	if (!p->added || !freq || freq > 4000000)
		return -ERANGE;
	if (!sub)
		opp = dev_pm_opp_find_freq_exact(p->bind.dev, freq, true);
	else if (sub == 1)
		opp = dev_pm_opp_find_freq_floor(p->bind.dev, &freq);
	else
		opp = dev_pm_opp_find_freq_ceil(p->bind.dev, &freq);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	uv = dev_pm_opp_get_voltage(opp);
	ret = -EIO;
	if (freq == dev_pm_opp_get_freq(opp) && freq >= 1000000 &&
	    freq <= rates[p->added - 1] && !(freq % 1000000) &&
	    uv == volts[freq / 1000000 - 1])
		ret = freq;
	dev_pm_opp_put(opp);
	return ret;
}

static int put_pwm(struct bk_power *p)
{
	struct pwm_waveform off = {};
	int ret;

	if (p->applied) {
		ret = pwm_set_waveform_might_sleep(p->pwm, &off, true);
		if (ret)
			return ret;
		p->applied = false;
	}
	pwm_put(p->pwm);
	p->pwm = NULL;
	p->rounded = off;
	return 0;
}

static int pwm_op(struct bk_power *p, u8 op, u16 sub, u32 arg)
{
	struct of_phandle_args channel = { .args_count = 1, .args = { 0 } };
	struct pwm_waveform wf = {};
	struct pwm_device *pwm;
	unsigned long flags;
	int ret;

	if (op == 0xfc) {
		if (p->pwm)
			return -EALREADY;
		pwm = of_pwm_xlate_with_flags(p->bind.chip, &channel);
		if (IS_ERR(pwm))
			return PTR_ERR(pwm);
		p->pwm = pwm;
		ret = pwm_get_waveform_might_sleep(pwm, &wf);
		if (ret || wf.period_length_ns)
			return ret ?: -EBUSY;
		return pwm_might_sleep(pwm) ? 1 : 0;
	}
	if (!p->pwm)
		return -ENODEV;
	if (op == 0xff)
		return put_pwm(p);
	if (op == 0xfd) {
		wf.period_length_ns = arg >> 12;
		wf.duty_length_ns = arg & 4095;
		if (wf.period_length_ns < 100 || wf.duty_length_ns > wf.period_length_ns)
			return -ERANGE;
		ret = pwm_round_waveform_might_sleep(p->pwm, &wf);
		if (ret)
			return ret < 0 ? ret : -ERANGE;
		if (wf.period_length_ns < 100 || wf.period_length_ns > (arg >> 12) ||
		    wf.duty_length_ns > (arg & 4095) || wf.duty_length_ns > wf.period_length_ns ||
		    wf.duty_offset_ns)
			return -ERANGE;
		p->rounded = wf;
		return wf.period_length_ns;
	}
	if (!p->rounded.period_length_ns)
		return -EPROTO;
	if (sub == 2) {
		ret = pwm_get_waveform_might_sleep(p->pwm, &wf);
		if (ret)
			return ret;
		if (!p->applied || wf.period_length_ns != p->rounded.period_length_ns ||
		    wf.duty_length_ns != p->rounded.duty_length_ns || wf.duty_offset_ns)
			return -EIO;
		return wf.duty_length_ns;
	}
	if (sub) {
		struct pwm_state state = {
			.period = p->rounded.period_length_ns,
			.duty_cycle = p->rounded.duty_length_ns,
			.enabled = true,
		};

		if (pwm_might_sleep(p->pwm))
			return -EOPNOTSUPP;
		p->applied = true;
		local_irq_save(flags);
		ret = pwm_apply_atomic(p->pwm, &state);
		local_irq_restore(flags);
		return ret;
	}
	p->applied = true;
	return pwm_set_waveform_might_sleep(p->pwm, &p->rounded, true);
}

int bk_power_unwind(struct bk_power *p)
{
	int ret = 0;

	lockdep_assert_held(&p->lock);
	if (p->pwm)
		ret = put_pwm(p);
	if (p->token)
		clear_opps(p);
	if (p->clk)
		ret = put_clock(p) ?: ret;
	if (p->rail)
		ret = put_rail(p) ?: ret;
	p->cleanup_error = ret;
	return ret;
}

int bk_power_close(struct bk_power *p)
{
	guard(mutex)(&p->lock);
	p->closed = true;
	return bk_power_unwind(p);
}

int bk_power_dispatch(struct bk_power_call *ctx, const struct bk_call *call,
		      const struct bk_request *req)
{
	static const u8 max_sub[] = { 1, 3, 3, 0, 2, 1, 1, 0, 0, 0, 2, 0, 0, 0, 2, 0 };
	struct bk_call *e = &ctx->expected;
	struct bk_power *p = ctx->owner;
	u16 sub = req->saved;
	u8 op = req->op;
	int ret;

	lockdep_assert_held(&p->lock);
	if (call->entry != e->entry || call->bus != e->bus || call->channel != e->channel ||
	    call->pc != e->pc || call->saved != e->saved || call->reply != e->reply)
		return -EPROTO;
	if (op == BK_OP_FINISH)
		return call->pc && bk_value(req) == (s32)call->reply ? 0 : -EPROTO;
	if (op < 0xf0 || sub > max_sub[op - 0xf0] || req->role != BK_POWER_ROLE ||
	    req->resume != call->pc + 1 || req->arg > 0xffffff)
		return -EPROTO;
	if (!(ctx->rights & BK_PWR_BIT(op, sub)))
		return -EACCES;
	if ((p->token && op < 0xf8) || (op == 0xf8 && (p->clk || p->rail)))
		return -EBUSY;
	if (req->arg && op != 0xf9 && op != 0xfa && op != 0xfd &&
	    !((op == 0xf2 || op == 0xf5) && sub == 1))
		return -EPROTO;
	if (op < 0xf4)
		ret = clock_op(p, op, sub, req->arg);
	else if (op < 0xf8)
		ret = rail_op(p, op, sub, req->arg);
	else if (op < 0xfc)
		ret = opp_op(p, op, sub, req->arg);
	else
		ret = pwm_op(p, op, sub, req->arg);
	if (ret >= 0)
		bk_resume(e, req, ret);
	return ret;
}
