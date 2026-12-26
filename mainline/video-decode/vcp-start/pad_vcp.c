// SPDX-License-Identifier: GPL-2.0
/*
 * Moto Pad 2026 (MT6835): start the video co-processor (VCP) once, wait for its "ready" message, stop it again.
 *
 * The firmware is where the bootloader left it; vcp_prepare.h says how the co-processor gets to see it, and its shared buffer.
 *
 * mode=check (default): look only. mode=memory: also take the memory and give it back. mode=start: the real thing.
 * mode=trace: the same, but write down where the program counter goes, and keep copies of the co-processor's registers and of its SRAM in
 * /sys/kernel/debug/pad-vcp until the module is unloaded.
 */
#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_clk.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <dt-bindings/clock/mediatek,mt6835-clock.h>
#include "vcp_prepare.h"

#define SIP_VCP_CONTROL		MTK_SIP_SMC_CMD(0x52C)
#define VCP_RESET_SET		2
#define VCP_RESET_RELEASE	3

static char *mode = "check";
module_param(mode, charp, 0444);

#define BANK_LAST_FAULT		5	/* Lenovo's iommu_secure.ko: bank << 8 | operation */

static void show_faults(const char *when)
{
	struct arm_smccc_res r;
	int b;

	for (b = 1; b < 5; b++) {
		arm_smccc_smc(SIP_IOMMU, b << 8 | BANK_LAST_FAULT, 0, 0, 0, 0, 0, 0, &r);
		pr_info("pad-vcp: %s, bank %d: %#lx %#lx %#lx %#lx\n", when, b, r.a0, r.a1, r.a2, r.a3);
	}
}

#define STEPS	4096
static struct step { u32 us, pc, lr, sp; } *steps;
static u32 *snap;				/* 0x400 bytes of core registers, then the SRAM */
static u32 *live;				/* the same while it is still released: see trace_live() */
static struct debugfs_blob_wrapper steps_blob, snap_blob, live_blob, share_blob, fw_blob;
static struct dentry *dir;
static bool trace;

static void trace_run(void)			/* the first moments, as fast as the bus goes */
{
	ktime_t t0 = ktime_get();
	u32 n = 0, pc, last = ~0;
	s64 us;

	while ((us = ktime_us_delta(ktime_get(), t0)) < 300000 && n < STEPS) {
		pc = readl(core0 + PC);
		if (pc >= 0x2e8 && pc <= 0x2fc)	/* the loader's copy loop: one entry is enough */
			pc = 0x2e8;
		if (pc != last)
			steps[n++] = (struct step){ us, pc, readl(core0 + PC + 4), readl(core0 + PC + 8) };
		last = pc;
	}
	steps_blob.size = n * sizeof(*steps);
}

/*
 * What the core left behind, read before the stop call, which may clear things. Same registers as in Lenovo's crash dump. In 32-bit words:
 * 0x000 core registers, 0x080 the last 32 jumps (from, to), 0x100 0x1ec50000, 0x200 0x1ec52000, 0x300 0x1eca5000, 0x380 the display IOMMU,
 * 0x400 the SRAM.
 */
static void trace_live(void)
{
	static const struct { u32 at; phys_addr_t pa; u32 len; } r[] = {
		{ 0x100, 0x1ec50000, 0x330 }, { 0x200, 0x1ec52000, 0x340 }, { 0x300, 0x1eca5000, 0x110 }, { 0x380, 0x1e802000, 0x200 },
	};
	u32 i, j, w, dbg;
	void __iomem *p;

	for (i = 0; i < 0x80; i++)
		live[i] = readl(core0 + 4 * i);
	w = live[0x8c / 4] & 0x1f;
	dbg = readl(core0 + 0x10);
	for (i = 0; i < 32; i++) {
		j = ((w + i) / 4) & 7;
		writel((dbg & 0xfff0ff0f) | j << 4 | j << 16, core0 + 0x10);
		live[0x80 + 2 * i] = readl(core0 + 0xe0 + 8 * ((w + i) % 4));
		live[0x81 + 2 * i] = readl(core0 + 0xe4 + 8 * ((w + i) % 4));
	}
	writel(dbg, core0 + 0x10);
	for (i = 0; i < VCP_TCM_SIZE / 4; i++)
		live[0x400 + i] = readl(sram + 4 * i);
	for (i = 0; i < ARRAY_SIZE(r); i++) {
		p = ioremap(r[i].pa, r[i].len);
		for (j = 0; p && j < r[i].len / 4; j++)
			live[r[i].at + j] = readl(p + 4 * j);
		if (p)
			iounmap(p);
	}
}

static void trace_save(void)			/* after the core has stopped, before anything is given back */
{
	void __iomem *img;
	int i;

	for (i = 0; i < 0x400 / 4; i++)
		snap[i] = i < 0x200 / 4 ? readl(core0 + 4 * i) : 0;
	for (i = 0; i < VCP_TCM_SIZE / 4; i++)
		snap[0x100 + i] = readl(sram + 4 * i);
	dma_sync_single_for_cpu(&pdev->dev, share, VCP_SHARE_SIZE, DMA_BIDIRECTIONAL);
	memcpy(share_blob.data, phys_to_virt(share), VCP_SHARE_SIZE);
	img = ioremap_wc(VCP_IMAGE, VCP_COPY_SIZE);
	if (img) {
		memcpy_fromio(fw_blob.data, img, VCP_COPY_SIZE);
		iounmap(img);
	}
}

static void trace_free(void)
{
	debugfs_remove_recursive(dir);
	vfree(steps);
	vfree(snap);
	vfree(live);
	vfree(share_blob.data);
	vfree(fw_blob.data);
}

static int trace_alloc(void)
{
	steps_blob.data = steps = vzalloc(STEPS * sizeof(*steps));
	snap_blob.size = 0x400 + VCP_TCM_SIZE;
	snap_blob.data = snap = vzalloc(snap_blob.size);
	live_blob.size = 0x1000 + VCP_TCM_SIZE;
	live_blob.data = live = vzalloc(live_blob.size);
	share_blob.data = vzalloc(share_blob.size = VCP_SHARE_SIZE);
	fw_blob.data = vzalloc(fw_blob.size = VCP_COPY_SIZE);
	if (!steps || !snap || !live || !share_blob.data || !fw_blob.data)
		return -ENOMEM;
	dir = debugfs_create_dir("pad-vcp", NULL);
	debugfs_create_blob("steps", 0400, dir, &steps_blob);
	debugfs_create_blob("snap", 0400, dir, &snap_blob);
	debugfs_create_blob("live", 0400, dir, &live_blob);
	debugfs_create_blob("share", 0400, dir, &share_blob);
	debugfs_create_blob("fw", 0400, dir, &fw_blob);
	return 0;
}

static int stop(void)
{
	int i;
	u32 r;

	writel(GIPC_HALT, cfg + GIPC_SET);	/* asks it to finish and to wait, as the vendor does */
	for (i = 0; i < 200 && readl(core0 + GPR5) != READY_TO_STOP; i++)
		usleep_range(1000, 1500);
	for (i = 0; i < 100 && (readl(core0 + STATUS) & HALTED) != HALTED; i++)
		usleep_range(1000, 1500);
	pr_info("pad-vcp: status before stop %#x\n", readl(core0 + STATUS));
	pr_info("pad-vcp: stop returned %ld\n", (long)smc(SIP_VCP_CONTROL, VCP_RESET_SET, 1));
	msleep(20);
	r = readl(core0 + RSTN_CLR);
	pr_info("pad-vcp: reset now %#x, was %#x\n", r, rstn_before);
	if (trace)
		trace_save();
	return r == rstn_before ? 0 : -EIO;
}

/* The co-processor's clock: to 26 MHz, then to the PLL, as the vendor does right before the start. */
static int set_clock(void)
{
	static const u32 ids[] = { CLK_TOP_MMUP_SEL, CLK_TOP_TCK_26M_MX9, CLK_TOP_MAINPLL_D5_D2 };
	struct of_phandle_args a = { .np = of_find_compatible_node(NULL, NULL, "mediatek,mt6835-topckgen"), .args_count = 1 };
	struct clk *c[3] = { };
	int i, ret = a.np ? 0 : -ENODEV;

	for (i = 0; i < 3 && !ret; i++) {
		a.args[0] = ids[i];
		c[i] = of_clk_get_from_provider(&a);
		if (IS_ERR(c[i])) {
			ret = PTR_ERR(c[i]);
			c[i] = NULL;
		}
	}
	if (!ret) {
		pr_info("pad-vcp: clock was %lu Hz\n", clk_get_rate(c[0]));
		ret = clk_set_parent(c[0], c[1]) ?: clk_set_parent(c[0], c[2]);
		pr_info("pad-vcp: clock now %lu Hz (%d)\n", clk_get_rate(c[0]), ret);
	}
	for (i = 0; i < 3; i++)
		clk_put(c[i]);
	return ret;
}

static int run(void)
{
	int m0 = 0, m1 = 0, b0 = vcp_pin_bit(VCP_READY_0, 0, &m0), b1 = vcp_pin_bit(VCP_READY_1, 0, &m1), i, ret = -ETIMEDOUT;
	u32 pend, seen[VCP_MBOXES] = { }, pc, last = 0, moves = 0;
	ktime_t t0;

	for (i = 0; i < VCP_MBOXES; i++) {	/* nothing may be left over from before */
		pend = readl(mbox[i] + VCP_MBOX_CLR);
		if (pend)
			writel(pend, mbox[i] + VCP_MBOX_CLR);
	}
	pend = readl(cfg + GIPC_SET);		/* the last stop request: with it the firmware halts right after "ready" */
	if (pend)
		writel(pend, cfg + GIPC_CLR);
	pr_info("pad-vcp: old stop request %#x, now %#x\n", pend, readl(cfg + GIPC_SET));
	writel(0, core0 + GPR5);
	writel(vcp_pack(share), core0 + GPR1);
	writel(VCP_SHARE_SIZE, core0 + GPR2);
	if (readl(core0 + GPR1) != vcp_pack(share) || readl(core0 + GPR2) != VCP_SHARE_SIZE) {
		pr_err("pad-vcp: address registers do not hold, not starting\n");
		return -EIO;
	}
	if (trace)
		show_faults("before");
	t0 = ktime_get();
	pr_info("pad-vcp: start returned %ld\n", (long)smc(SIP_VCP_CONTROL, VCP_RESET_RELEASE, 1));
	if (trace)
		trace_run();
	while (ktime_ms_delta(ktime_get(), t0) < 4000) {
		pc = readl(core0 + PC);
		moves += pc != last;
		last = pc;
		for (i = 0; i < VCP_MBOXES; i++) {
			pend = readl(mbox[i] + VCP_MBOX_CLR);
			if (pend & ~seen[i])
				pr_info("pad-vcp: %lld ms, mailbox %d pending %#x\n", ktime_ms_delta(ktime_get(), t0), i, pend);
			seen[i] |= pend;
		}
		if ((seen[m0] & BIT(b0)) || (seen[m1] & BIT(b1))) {
			bool one = !(seen[m0] & BIT(b0));
			u32 size = readl(mbox[one ? m1 : m0] + 8 * (one ? b1 : b0));

			writel(BIT(one ? b1 : b0), mbox[one ? m1 : m0] + VCP_MBOX_CLR);
			pr_info("pad-vcp: READY after %lld ms, image size %#x (%s)\n", ktime_ms_delta(ktime_get(), t0), size,
				size == VCP_TCM_SIZE ? "as expected" : "UNEXPECTED");
			ret = size == VCP_TCM_SIZE ? 0 : -EPROTO;
			break;
		}
		usleep_range(500, 1000);
	}
	pr_info("pad-vcp: pc %#x, moved %u times, status %#x\n", last, moves, readl(core0 + STATUS));
	if (trace) {
		show_faults("after");
		trace_live();
	}
	if (ret == -ETIMEDOUT)
		pr_err("pad-vcp: no ready message within 4 s\n");
	return ret;
}

static int __init pad_vcp_init(void)
{
	bool memory = !strcmp(mode, "memory"), start = !strcmp(mode, "start");
	int ret;

	trace = !strcmp(mode, "trace");
	start |= trace;
	if (!memory && !start && strcmp(mode, "check"))
		return -EINVAL;
	if (memory && !of_machine_is_compatible("mediatek,mt6835")) {	/* emulator test of the memory part only */
		ret = take_memory();
		give_back();
		return ret ?: -ECANCELED;
	}
	if (!of_machine_is_compatible("mediatek,mt6835"))
		return -ENODEV;
	ret = trace ? trace_alloc() : 0;
	if (ret) {
		trace_free();
		return ret;
	}
	pdev = platform_device_register_simple("pad-vcp", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev)) {
		trace_free();
		return PTR_ERR(pdev);
	}
	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (!ret)
		ret = map_regs();
	if (!ret)
		ret = check_state();
	if (!ret && (memory || start))
		ret = take_memory();
	if (!ret && (memory || start))
		ret = prepare() ?: connect_bus();
	if (!ret && start)
		ret = set_clock();
	if (!ret && start) {
		ret = run();
		if (stop()) {
			/* It may still write to its memory: never hand that back to Linux. */
			pr_err("pad-vcp: NOT STOPPED, keeping its memory until the next restart\n");
			__module_get(THIS_MODULE);
			return 0;
		}
	}
	give_back();
	unmap_regs();
	platform_device_unregister(pdev);
	pr_info("pad-vcp: %s finished: %d\n", mode, ret);
	if (trace && steps_blob.size)
		return 0;		/* stays for its copies, holds nothing else */
	trace_free();
	return ret ?: -ECANCELED;	/* one-shot: nothing stays loaded. ECANCELED means success. */
}
module_init(pad_vcp_init);

static void __exit pad_vcp_exit(void)
{
	trace_free();
}
module_exit(pad_vcp_exit);

MODULE_DESCRIPTION("Moto Pad 2026: start the video co-processor once");
MODULE_LICENSE("GPL");
