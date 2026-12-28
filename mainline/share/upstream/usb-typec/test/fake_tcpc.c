// SPDX-License-Identifier: GPL-2.0-only
/* Test only: a pretend USB-C port controller, a sink without PD, with a source that changes its Rp. */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/usb/pd.h>
#include <linux/usb/tcpm.h>

static struct { struct tcpc_dev tcpc; struct tcpm_port *port; enum typec_cc_status cc, cc2; bool vbus; atomic_t calls; u32 ma; ktime_t at; u32 max; bool trick, autodis; ktime_t dip, first, answered; int slow; atomic_t asked; bool late; } f;

static int f_ok(struct tcpc_dev *d) { return 0; }
static int f_get_vbus(struct tcpc_dev *d) { return f.vbus; }
static int f_set_cc(struct tcpc_dev *d, enum typec_cc_status cc) { return 0; }
static void rp(enum typec_cc_status cc);
static int f_get_cc(struct tcpc_dev *d, enum typec_cc_status *a, enum typec_cc_status *b) {
	*a = f.cc; *b = f.cc2;
	if (f.late) { f.late = false; msleep(10); f.answered = ktime_get(); }	/* the timer runs out in here, before the change is seen */
	if (f.trick) { f.trick = false; msleep(8); *a = TYPEC_CC_RP_3_0; f.cc = TYPEC_CC_RP_1_5; f.first = 0; tcpm_cc_change(f.port); WRITE_ONCE(f.dip, ktime_get()); }	/* the timer runs out in here; then two changes at once */
	return 0;
}
/* like fusb302 with extcon: slow, whatever it finds */
static int f_get_limit(struct tcpc_dev *d) { atomic_inc(&f.asked); if (f.slow) msleep(f.slow); return f.slow ? 500 : 0; }
static int f_auto(struct tcpc_dev *d, bool on) { return f.autodis ? 0 : -EOPNOTSUPP; }
static int f_pol(struct tcpc_dev *d, enum typec_cc_polarity p) { return 0; }
static int f_bool(struct tcpc_dev *d, bool on) { return 0; }
static int f_vbus(struct tcpc_dev *d, bool on, bool charge) { return 0; }
static int f_roles(struct tcpc_dev *d, bool att, enum typec_role r, enum typec_data_role dr) { return 0; }
static int f_tx(struct tcpc_dev *d, enum tcpm_transmit_type t, const struct pd_message *m, unsigned int rev) { return 0; }
static int f_limit(struct tcpc_dev *d, u32 ma, u32 mv) { atomic_inc(&f.calls); f.ma = ma; f.max = max(f.max, ma); f.at = ktime_get(); if (!f.first) f.first = f.at; return 0; }

static void rp(enum typec_cc_status cc) { f.cc = cc; tcpm_cc_change(f.port); }
static void check(const char *what, bool ok) { pr_info("tcpm-test: %s %s: %u mA, %d calls\n", ok ? "PASS" : "FAIL", what, f.ma, atomic_read(&f.calls)); atomic_set(&f.calls, 0); }
static void attach(void) { f.vbus = true; rp(TYPEC_CC_RP_3_0); tcpm_vbus_change(f.port); msleep(900); }

static const struct property_entry props[] = {
	PROPERTY_ENTRY_STRING("compatible", "usb-c-connector"), PROPERTY_ENTRY_STRING("data-role", "device"),
	PROPERTY_ENTRY_STRING("power-role", "sink"), PROPERTY_ENTRY_BOOL("pd-disable"), PROPERTY_ENTRY_STRING("typec-power-opmode", "default"), { } };
static struct platform_device *pdev;

#ifdef WITH_BC12
/* a BC1.2 detector: the answer is there after 300 ms */
static int bc_type; static ktime_t bc_at; static atomic_t bc_stops;
static int f_bc_start(struct tcpc_dev *d) { WRITE_ONCE(bc_at, ktime_get()); return 300; }
static int f_bc_stop(struct tcpc_dev *d) { atomic_inc(&bc_stops); return bc_type; }
static void bc_attach(int type) { f.vbus = false; rp(TYPEC_CC_OPEN); tcpm_vbus_change(f.port); msleep(500); bc_type = type; WRITE_ONCE(bc_at, 0); atomic_set(&bc_stops, 0);
	f.vbus = true; rp(TYPEC_CC_RP_DEF); tcpm_vbus_change(f.port); for (int i = 0; i < 2000 && !READ_ONCE(bc_at); i++) usleep_range(900, 1000); }
static void bc_wait(int at) { s64 us = at * 1000 - ktime_us_delta(ktime_get(), bc_at); if (us > 0) usleep_range(us, us + 50); }
static void bc_tests(void)
{
	int bad = 0, i;

	bc_attach(POWER_SUPPLY_USB_TYPE_DCP); msleep(700); check("BC1.2: dedicated charger, 1.5 A", f.ma == 1500 && atomic_read(&bc_stops) == 1);
	rp(TYPEC_CC_RP_3_0); msleep(100); check("BC1.2: then 3 A", f.ma == 3000);
	rp(TYPEC_CC_RP_DEF); msleep(100); check("BC1.2: back to the charger's 1.5 A", f.ma == 1500);
	bc_attach(POWER_SUPPLY_USB_TYPE_SDP); msleep(700); check("BC1.2: PC port, 500 mA", f.ma == 500);
	for (i = 0; i < 5; i++) { bc_attach(POWER_SUPPLY_USB_TYPE_DCP); bc_wait(292); rp(TYPEC_CC_RP_3_0); msleep(200); bad += f.ma != 3000; }
	pr_info("tcpm-test: %d of 5 wrong\n", bad); check("BC1.2: answer during a rise that lasts", !bad); bad = 0;
	for (i = 0; i < 5; i++) { bc_attach(POWER_SUPPLY_USB_TYPE_DCP); bc_wait(294); rp(TYPEC_CC_RP_3_0); bc_wait(305); rp(TYPEC_CC_RP_DEF); msleep(200); bad += f.ma != 1500; }
	pr_info("tcpm-test: %d of 5 wrong\n", bad); check("BC1.2: answer during a short rise", !bad); bad = 0;
	for (i = 0; i < 5; i++) { bc_attach(POWER_SUPPLY_USB_TYPE_DCP); bc_wait(285 + 5 * i); f.vbus = false; rp(TYPEC_CC_OPEN); tcpm_vbus_change(f.port); msleep(500); bad += f.ma != 0; }
	pr_info("tcpm-test: %d of 5 wrong\n", bad); check("BC1.2: unplugged around the answer", !bad);
}
#endif

static bool bc; module_param(bc, bool, 0);
static int __init t_init(void)
{
	ktime_t t; s64 ms; int i;

	pdev = platform_device_register_simple("fake-tcpc", -1, NULL, 0);
	f.tcpc = (struct tcpc_dev) { .init = f_ok, .get_vbus = f_get_vbus, .set_cc = f_set_cc, .get_cc = f_get_cc, .set_polarity = f_pol,
		.set_vconn = f_bool, .set_vbus = f_vbus, .set_pd_rx = f_bool, .set_roles = f_roles, .pd_transmit = f_tx, .set_current_limit = f_limit, .get_current_limit = f_get_limit, .enable_auto_vbus_discharge = f_auto };
#ifdef WITH_BC12
	f.tcpc.start_bc12 = f_bc_start; f.tcpc.stop_bc12 = f_bc_stop;
#endif
	f.tcpc.fwnode = fwnode_create_software_node(props, NULL);
	f.port = tcpm_register_port(&pdev->dev, &f.tcpc);
	if (IS_ERR(f.port)) { pr_info("tcpm-test: FAIL register %pe\n", f.port); return PTR_ERR(f.port); }
	msleep(300); attach();
	check("attached at 3 A", f.ma == 3000);
#ifdef WITH_BC12
	if (bc) { bc_tests(); goto out; }
#endif
	for (i = 0; i < 20; i++) { rp(TYPEC_CC_RP_1_5); usleep_range(1000, 1200); rp(TYPEC_CC_RP_3_0); msleep(50); }
	check("20 dips of 1 ms are ignored", f.ma == 3000 && !atomic_read(&f.calls));
	t = ktime_get(); rp(TYPEC_CC_RP_1_5); msleep(100); ms = ktime_ms_delta(f.at, t);
	pr_info("tcpm-test: %s drop seen after %lld ms\n", ms >= 10 && ms < 30 ? "PASS" : "FAIL", ms); check("lasting drop to 1.5 A", f.ma == 1500 && atomic_read(&f.calls) == 1);
	rp(TYPEC_CC_RP_3_0); msleep(100); check("lasting rise to 3 A", f.ma == 3000 && atomic_read(&f.calls) == 1);
	for (i = 0; i < 101; i++) { rp(i & 1 ? TYPEC_CC_RP_3_0 : TYPEC_CC_RP_1_5); usleep_range(3000, 3300); }
	msleep(100); check("300 ms of flapping, then 1.5 A", f.ma == 1500 && atomic_read(&f.calls) == 1);
	/* the source leaves 3 A for good, but does not settle on one of the lower values; then the same with changes on the unused pin */
	rp(TYPEC_CC_RP_3_0); msleep(100); t = ktime_get(); ms = -1;
	for (i = 0; i < 100; i++) { rp(i & 1 ? TYPEC_CC_RP_DEF : TYPEC_CC_RP_1_5); usleep_range(3000, 3300); if (ms < 0 && f.ma < 3000) ms = ktime_ms_delta(ktime_get(), t); }
	pr_info("tcpm-test: below 3 A after %lld ms\n", ms); check("flapping between lower values", ms >= 10 && ms < 30);
	rp(TYPEC_CC_RP_3_0); msleep(100); t = ktime_get(); ms = -1;
	for (i = 0; i < 100; i++) { f.cc2 = i & 1 ? TYPEC_CC_RP_DEF : TYPEC_CC_OPEN; rp(TYPEC_CC_RP_1_5); usleep_range(3000, 3300); if (ms < 0 && f.ma < 3000) ms = ktime_ms_delta(ktime_get(), t); }
	f.cc2 = TYPEC_CC_OPEN; rp(TYPEC_CC_RP_1_5); msleep(50); pr_info("tcpm-test: below 3 A after %lld ms\n", ms); check("drop with changes on the unused pin", ms >= 10 && ms < 30 && f.ma == 1500);
	atomic_set(&f.calls, 0);
	{ int missed = 0; for (i = 0; i < 200; i++) { enum typec_cc_status c = i & 1 ? TYPEC_CC_RP_1_5 : TYPEC_CC_RP_3_0; rp(c); msleep(30); missed += f.ma != (i & 1 ? 1500 : 3000); }
	msleep(50); pr_info("tcpm-test: %d missed\n", missed); check("200 lasting changes, none missed", !missed && atomic_read(&f.calls) == 200); }
	rp(TYPEC_CC_RP_3_0); usleep_range(3000, 3300); f.vbus = false; rp(TYPEC_CC_OPEN); tcpm_vbus_change(f.port); msleep(500); check("unplugged right after a change", f.ma == 0);
	attach(); check("plugged in again", f.ma == 3000);
	/* a rise has to last by itself: from the lowest value to 1.5 A, with 3 A for 4 ms just when the time is over */
	{ int bad = 0; for (i = 0; i < 10; i++) { rp(TYPEC_CC_RP_DEF); msleep(60); f.max = 0; rp(TYPEC_CC_RP_1_5); usleep_range(13000, 13100); rp(TYPEC_CC_RP_3_0); usleep_range(4000, 4100); rp(TYPEC_CC_RP_1_5); msleep(60); bad += f.max != 1500 || f.ma != 1500; }
	pr_info("tcpm-test: %d of 10 wrong\n", bad); check("a short 3 A is not taken", !bad); }
	/* the timer runs out while the source is back at 3 A, and then it dips again */
	{ int bad = 0; for (i = 0; i < 10; i++) { rp(TYPEC_CC_RP_3_0); msleep(60); atomic_set(&f.calls, 0); rp(TYPEC_CC_RP_1_5); usleep_range(10000, 10100); f.trick = true; f.dip = 0; tcpm_cc_change(f.port); while (!READ_ONCE(f.dip)) usleep_range(100, 200); msleep(2); rp(TYPEC_CC_RP_3_0); msleep(60); bad += f.first && ktime_ms_delta(f.first, f.dip) < 10; }	/* this thread may be late, then 1.5 A is right */
	pr_info("tcpm-test: %d of 10 wrong\n", bad); check("a dip after a late timer is ignored", !bad && f.ma == 3000); }
	/* from here on: what the review of version 1 on the list asked about */
	rp(TYPEC_CC_RP_1_5); msleep(60); t = ktime_get(); ms = -1; f.ma = 0;	/* a rise, while the unused pin keeps changing */
	for (i = 0; i < 100; i++) { f.cc2 = i & 1 ? TYPEC_CC_RP_DEF : TYPEC_CC_OPEN; rp(TYPEC_CC_RP_3_0); usleep_range(3000, 3300); if (ms < 0 && f.ma == 3000) ms = ktime_ms_delta(ktime_get(), t); }
	f.cc2 = TYPEC_CC_OPEN; rp(TYPEC_CC_RP_3_0); msleep(60); pr_info("tcpm-test: 3 A after %lld ms\n", ms); check("rise with changes on the unused pin", ms >= 10 && ms < 30 && f.ma == 3000);
	/* 3 A for 12 ms, then the lowest value for 8 ms: neither lasted */
	{ int bad = 0; for (i = 0; i < 10; i++) { rp(TYPEC_CC_RP_1_5); msleep(60); atomic_set(&f.calls, 0); rp(TYPEC_CC_RP_3_0); usleep_range(12000, 12100); rp(TYPEC_CC_RP_DEF); usleep_range(8000, 8100); rp(TYPEC_CC_RP_1_5); msleep(60); bad += !!atomic_read(&f.calls); }
	pr_info("tcpm-test: %d of 10 wrong\n", bad); check("a short low value after a short high one", !bad); }
	/* a second drop is handled just when the wait of the first one ends */
	{ int bad = 0; s64 worst = 0; for (i = 0; i < 10; i++) { rp(TYPEC_CC_RP_3_0); msleep(60); f.first = 0; t = ktime_get(); rp(TYPEC_CC_RP_1_5); usleep_range(9000, 9100); f.late = true; rp(TYPEC_CC_RP_DEF); msleep(80); ms = ktime_us_delta(f.first, max(f.answered, ktime_add_ms(t, 15))); worst = max(worst, ms); bad += ms > 4000 || ktime_ms_delta(f.first, t) < 10; }	/* counted from the late answer: how late that is depends on the tick */
	pr_info("tcpm-test: %d of 10 late, slowest %lld us after the answer\n", bad, worst); check("a second drop at the end of the wait", !bad); }
	/* a controller that needs 60 ms to find the limit of the lowest value */
	f.slow = 60; rp(TYPEC_CC_RP_3_0); msleep(100); atomic_set(&f.asked, 0); f.first = 0; t = ktime_get(); rp(TYPEC_CC_RP_DEF); msleep(300); ms = ktime_ms_delta(f.first, t);
	pr_info("tcpm-test: asked %d times, 500 mA after %lld ms\n", atomic_read(&f.asked), ms); check("slow controller asked once", f.ma == 500 && atomic_read(&f.asked) == 1);
	atomic_set(&f.asked, 0); for (i = 0; i < 5; i++) { rp(TYPEC_CC_RP_3_0); usleep_range(3000, 3100); rp(TYPEC_CC_RP_DEF); msleep(200); }
	pr_info("tcpm-test: asked %d times\n", atomic_read(&f.asked)); check("slow controller not asked for dips", f.ma == 500 && !atomic_read(&f.asked)); f.slow = 0; rp(TYPEC_CC_RP_3_0); msleep(200); atomic_set(&f.calls, 0);
	/* with automatic VBUS discharge, CC goes away before VBUS */
	f.vbus = false; rp(TYPEC_CC_OPEN); tcpm_vbus_change(f.port); msleep(500); f.autodis = true; attach(); check("attached with automatic discharge", f.ma == 3000);
	rp(TYPEC_CC_OPEN); msleep(5); check("no current without CC", f.ma == 0); rp(TYPEC_CC_RP_3_0); msleep(100); check("CC is back", f.ma == 3000);
out:	__maybe_unused;
	rp(TYPEC_CC_RP_1_5); tcpm_unregister_port(f.port); msleep(100); pr_info("tcpm-test: PASS removed right after a change\n");
	fwnode_remove_software_node(f.tcpc.fwnode); platform_device_unregister(pdev);
	return -ENODEV;
}
module_init(t_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("test");
