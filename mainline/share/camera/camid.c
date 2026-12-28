// SPDX-License-Identifier: GPL-2.0
/* One-shot: which camera sensors does this tablet have? Reads only. */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/machine.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <dt-bindings/clock/mediatek,mt6835-clock.h>
#include "internal.h"

static bool power;
module_param(power, bool, 0);
MODULE_PARM_DESC(power, "0: only switch VIO28 off at 1.2 V; 1: also power and identify");

#define P "camid: "
#define PC "10005000.pinctrl"
#define DEV "camid"
#ifndef VIO28_NAME
#define VIO28_NAME "VIO28"	/* "vio28" once the device tree describes it */
#endif

struct rail { const char *name; int uv; struct regulator *r; int old; };
static struct rail io = { "VAUD18", 1800000 }, dig = { VIO28_NAME, 1200000 },
		   ana = { "VFP", 2800000 };

static const struct pinctrl_map maps[] = {
	PIN_MAP_MUX_GROUP(DEV, "run", PC, "GPIO89", "func1"),
	PIN_MAP_MUX_GROUP(DEV, "run", PC, "GPIO90", "func1"),
	PIN_MAP_MUX_GROUP(DEV, "idle", PC, "GPIO89", "func0"),
	PIN_MAP_MUX_GROUP(DEV, "idle", PC, "GPIO90", "func1"),
	PIN_MAP_MUX_GROUP(DEV, "idle", PC, "GPIO135", "func1"),
	PIN_MAP_MUX_GROUP(DEV, "idle", PC, "GPIO136", "func1"),
	PIN_MAP_MUX_GROUP(DEV, "idle", PC, "GPIO143", "func1"),
	PIN_MAP_MUX_GROUP(DEV, "idle", PC, "GPIO144", "func1"),
};

static struct gpio_desc *rst[2], *scl, *sda;

static int rail_get(struct rail *l)
{
	struct regulator_dev *rd;

	l->r = regulator_get_optional(NULL, l->name);
	if (IS_ERR(l->r)) {
		int e = PTR_ERR(l->r);

		l->r = NULL;
		return e;
	}
	rd = l->r->rdev;
	if (strcmp(rdev_get_name(rd), l->name) || rd->use_count) {
		pr_err(P "%s: got %s, %u users\n", l->name, rdev_get_name(rd), rd->use_count);
		return -EBUSY;
	}
	if (!rd->desc->ops->is_enabled || !rd->desc->ops->enable || !rd->desc->ops->disable ||
	    !rd->desc->ops->set_voltage_sel || !rd->desc->ops->get_voltage_sel ||
	    !rd->desc->ops->list_voltage)
		return -EOPNOTSUPP;
	l->old = rd->desc->ops->get_voltage_sel(rd);
	return l->old < 0 ? l->old : 0;
}

static int rail_uv(struct rail *l)
{
	const struct regulator_ops *o = l->r->rdev->desc->ops;
	int s = o->get_voltage_sel(l->r->rdev);

	return s < 0 ? s : o->list_voltage(l->r->rdev, s);
}

static int rail_on(struct rail *l)
{
	return l->r->rdev->desc->ops->is_enabled(l->r->rdev);
}

static void show(const char *when)
{
	pr_info(P "%s: VAUD18 on=%d %d uV, VIO28 on=%d %d uV, VFP on=%d %d uV\n", when,
		rail_on(&io), rail_uv(&io), rail_on(&dig), rail_uv(&dig),
		rail_on(&ana), rail_uv(&ana));
}

/* The voltage is only ever changed while the rail is off. */
static int rail_off_set(struct rail *l)
{
	struct regulator_dev *rd = l->r->rdev;
	const struct regulator_ops *o = rd->desc->ops;
	unsigned int i;
	int ret = o->disable(rd);

	if (ret)
		return ret;
	msleep(30);
	if (rail_on(l))
		return -EIO;
	for (i = 0; i < rd->desc->n_voltages; i++)
		if (o->list_voltage(rd, i) == l->uv)
			break;
	if (i == rd->desc->n_voltages)
		return -EINVAL;
	ret = o->set_voltage_sel(rd, i);
	if (ret)
		return ret;
	return rail_uv(l) == l->uv ? 0 : -EIO;
}

static int rail_enable(struct rail *l)
{
	int ret;

	if (rail_uv(l) != l->uv)
		return -EIO;
	ret = l->r->rdev->desc->ops->enable(l->r->rdev);
	usleep_range(2000, 3000);
	return ret;
}

/* --- slow two-wire bus on GPIOs, lines only pulled low or released --- */
static void hi(struct gpio_desc *d) { gpiod_direction_input(d); udelay(8); }
static void lo(struct gpio_desc *d) { gpiod_direction_output_raw(d, 0); udelay(8); }

static void bus_start(void) { hi(sda); hi(scl); lo(sda); lo(scl); }
static void bus_stop(void) { lo(sda); hi(scl); hi(sda); udelay(20); }

static bool wr(u8 b)
{
	bool ack;
	int i;

	for (i = 7; i >= 0; i--) {
		if (b & BIT(i))
			hi(sda);
		else
			lo(sda);
		hi(scl);
		lo(scl);
	}
	hi(sda);
	hi(scl);
	ack = !gpiod_get_raw_value_cansleep(sda);
	lo(scl);
	return ack;
}

static u8 rd(void)
{
	u8 v = 0;
	int i;

	hi(sda);
	for (i = 0; i < 8; i++) {
		hi(scl);
		v = v << 1 | !!gpiod_get_raw_value_cansleep(sda);
		lo(scl);
	}
	hi(sda);	/* no acknowledge: last byte */
	hi(scl);
	lo(scl);
	return v;
}

static int reg8(u8 a, u16 reg)
{
	bool ok;
	int v = -EIO;

	bus_start();
	ok = wr(a << 1) && wr(reg >> 8) && wr(reg & 0xff);
	bus_stop();
	if (!ok)
		return v;
	bus_start();
	if (wr(a << 1 | 1))
		v = rd();
	bus_stop();
	return v;
}

static void scan(struct gpio_chip *gc, const char *who, int c, int d)
{
	static const u16 regs[] = { 0x03f0, 0x03f1, 0x300a, 0x300b, 0x300c, 0x3107, 0x3108,
				    0x0000, 0x0001 };
	unsigned int i;
	int a;

	scl = gpiochip_request_own_desc(gc, c, "camid-scl", GPIO_ACTIVE_HIGH, GPIOD_IN);
	sda = gpiochip_request_own_desc(gc, d, "camid-sda", GPIO_ACTIVE_HIGH, GPIOD_IN);
	if (IS_ERR(scl) || IS_ERR(sda)) {
		pr_err(P "%s: no pins\n", who);
		goto out;
	}
	udelay(50);
	i = gpiod_get_raw_value_cansleep(scl) << 1 | gpiod_get_raw_value_cansleep(sda);
	pr_info(P "%s bus: SCL=%u SDA=%u at rest\n", who, i >> 1, i & 1);
	if (i != 3)
		goto out;
	for (a = 0x08; a < 0x78; a++) {
		bool ack;

		bus_start();
		ack = wr(a << 1);
		bus_stop();
		if (!ack)
			continue;
		pr_info(P "%s: something answers at 0x%02x\n", who, a);
		if (a >= 0x50)	/* calibration memory */
			continue;
		for (i = 0; i < ARRAY_SIZE(regs); i++) {
			int v = reg8(a, regs[i]);

			if (v >= 0)
				pr_info(P "%s:   0x%02x [%04x] = %02x\n", who, a, regs[i], v);
		}
		cond_resched();
	}
out:
	if (!IS_ERR(scl))
		gpiochip_free_own_desc(scl);
	if (!IS_ERR(sda))
		gpiochip_free_own_desc(sda);
}

static void toggles(void __iomem *pio, int pin)
{
	int i, n = 0;

	for (i = 0; i < 2000; i++)
		n += !!(readl(pio + 0x200 + 0x10 * (pin / 32)) & BIT(pin % 32));
	pr_info(P "clock pin %d: high in %d of 2000 looks\n", pin, n);
}

static int identify(struct platform_device *pd)
{
	static const int ids[] = { CLK_TOP_CAMTG_SEL, CLK_TOP_CAMTG2_SEL, CLK_TOP_CAMTG3_SEL,
				   CLK_TOP_CAMTG4_SEL };
	struct of_phandle_args cs = { .args_count = 1 };
	struct pinctrl_state *run, *idle;
	struct gpio_device *gd;
	struct clk *clk[4] = {};
	struct gpio_chip *gc;
	struct pinctrl *pc;
	void __iomem *pio;
	int ret, i, nclk = 0;

	pio = ioremap(0x10005000, 0x1000);
	if (!pio)
		return -ENOMEM;
	gd = gpio_device_find_by_label("pinctrl_paris");
	if (!gd) {
		ret = -ENODEV;
		goto unmap;
	}
	gc = gpio_device_get_chip(gd);
	pc = pinctrl_get(&pd->dev);
	if (IS_ERR(pc)) {
		ret = PTR_ERR(pc);
		goto put_gd;
	}
	run = pinctrl_lookup_state(pc, "run");
	idle = pinctrl_lookup_state(pc, "idle");
	if (IS_ERR(run) || IS_ERR(idle)) {
		ret = -EINVAL;
		goto put_pc;
	}
	cs.np = of_find_node_by_path("/soc/clock-controller@10000000");
	if (!cs.np)
		cs.np = of_find_compatible_node(NULL, NULL, "mediatek,mt6835-topckgen");
	if (!cs.np) {
		ret = -ENOENT;
		goto put_pc;
	}
	for (i = 0; i < 2; i++) {
		rst[i] = gpiochip_request_own_desc(gc, 26 + i, "camid-reset", GPIO_ACTIVE_HIGH,
						   GPIOD_OUT_LOW);
		if (IS_ERR(rst[i])) {
			ret = PTR_ERR(rst[i]);
			rst[i] = NULL;
			goto pins;
		}
	}
	for (i = 0; i < 4; i++) {
		cs.args[0] = ids[i];
		clk[i] = of_clk_get_from_provider(&cs);
		ret = PTR_ERR_OR_ZERO(clk[i]);
		if (!ret && clk_get_rate(clk[i]) != 24000000)
			ret = -ERANGE;
		if (!ret)
			ret = clk_prepare_enable(clk[i]);
		if (ret) {
			pr_err(P "clock %d: %d\n", i, ret);
			if (!IS_ERR(clk[i]))
				clk_put(clk[i]);
			goto clocks;
		}
		nclk++;
	}

	ret = rail_off_set(&io) ?: rail_off_set(&ana);
	if (ret)
		goto rails;
	ret = rail_enable(&io) ?: rail_enable(&dig) ?: rail_enable(&ana);
	show("powered");
	if (ret)
		goto rails;
	ret = pinctrl_select_state(pc, run);
	if (ret)
		goto rails;
	msleep(15);
	toggles(pio, 89);
	toggles(pio, 90);
	gpiod_set_raw_value_cansleep(rst[0], 1);
	gpiod_set_raw_value_cansleep(rst[1], 1);
	msleep(20);
	scan(gc, "rear", 143, 144);
	scan(gc, "front", 135, 136);
	gpiod_set_raw_value_cansleep(rst[0], 0);
	gpiod_set_raw_value_cansleep(rst[1], 0);
	usleep_range(1000, 2000);
rails:
	pinctrl_select_state(pc, idle);
	ana.r->rdev->desc->ops->disable(ana.r->rdev);
	dig.r->rdev->desc->ops->disable(dig.r->rdev);
	io.r->rdev->desc->ops->disable(io.r->rdev);
	msleep(30);
	ana.r->rdev->desc->ops->set_voltage_sel(ana.r->rdev, ana.old);
	io.r->rdev->desc->ops->set_voltage_sel(io.r->rdev, io.old);
clocks:
	while (nclk--) {
		clk_disable_unprepare(clk[nclk]);
		clk_put(clk[nclk]);
	}
pins:
	for (i = 0; i < 2; i++)
		if (rst[i])
			gpiochip_free_own_desc(rst[i]);
	of_node_put(cs.np);
put_pc:
	pinctrl_put(pc);
put_gd:
	gpio_device_put(gd);
unmap:
	iounmap(pio);
	return ret;
}

static int __init camid_init(void)
{
	struct platform_device *pd = NULL;
	int ret;

	ret = rail_get(&io) ?: rail_get(&dig) ?: rail_get(&ana);
	if (ret) {
		pr_err(P "supplies: %d\n", ret);
		goto out;
	}
	show("before");
	ret = rail_off_set(&dig);	/* off, then 1.2 V; stays off */
	show("VIO28 switched off");
	if (ret || !power)
		goto out;
	ret = pinctrl_register_mappings(maps, ARRAY_SIZE(maps));
	if (ret)
		goto out;
	pd = platform_device_register_simple(DEV, PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pd)) {
		ret = PTR_ERR(pd);
	} else {
		ret = identify(pd);
		platform_device_unregister(pd);
	}
	pinctrl_unregister_mappings(maps);
	show("end");
out:
	pr_info(P "result %d\n", ret);
	if (io.r)
		regulator_put(io.r);
	if (dig.r)
		regulator_put(dig.r);
	if (ana.r)
		regulator_put(ana.r);
	return ret ?: -ECANCELED;	/* one shot: never stays loaded */
}
module_init(camid_init);
MODULE_DESCRIPTION("Identify the camera sensors, one shot");
MODULE_LICENSE("GPL");
