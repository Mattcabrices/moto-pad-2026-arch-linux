// SPDX-License-Identifier: GPL-2.0
/*
 * Moto Pad 2026 (MT6835): the video decoder on the real tablet. Registers, secure calls and the firmware's memory; the rest is pad_vdec_hw.c.
 * Needs a kernel with the patch in ../iommu: without it connect_bus() refuses. See ../README.md.
 *
 * mode=check (default): look only. mode=run: make /dev/videoN. The firmware runs while a video is open and a little longer (idle_ms of
 * pad_vdec_core); the tablet can sleep when it does not.
 */
#include <linux/of.h>
#include "pad_vdec_hw.h"
#include "vcp_prepare.h"

static char *mode = "check";
module_param(mode, charp, 0444);
static uint frames_mb = 192;
module_param(frames_mb, uint, 0444);
MODULE_PARM_DESC(frames_mb, "memory for decoded frames and the decoder's own data, MiB");

static struct pad_hw *hw;
static void __iomem *regs[HW_BLOCKS];

static u32 rd(void *p, int block, u32 off) { return readl(regs[block] + off); }
static void wr(void *p, int block, u32 off, u32 v) { writel(v, regs[block] + off); }	/* writel: earlier memory writes are out first */
static long sip(void *p, u32 fn, u32 a, u32 b) { return smc(MTK_SIP_SMC_CMD(fn), a, b); }

static int bus(void *p, bool on)
{
	int ret = on ? check_loader() ?: connect_bus() : 0;

	if (!on || ret)
		let_iommu_sleep();
	return ret;
}

static void cleanup(void)
{
	if (regs[HW_VDECSYS])
		iounmap(regs[HW_VDECSYS]);
	if (regs[HW_LARB4])
		iounmap(regs[HW_LARB4]);
	give_back();
	unmap_regs();
	platform_device_unregister(pdev);
}

static int __init mt6835_init(void)
{
	struct pad_hw_io io = { .rd = rd, .wr = wr, .smc = sip, .bus = bus, .timeout_ms = 5000, .win = {
		[WIN_BITSTREAM] = { 0x1a0000000ULL, 0x1c0000000ULL, SZ_32M + SZ_16M, SZ_16M },	/* IOMMU domains 5, 8 and 4 */
		[WIN_WORK] = { 0x1f0000000ULL, 0x200000000ULL, SZ_32M, SZ_32M },
		[WIN_FRAMES] = { 0x110000000ULL, 0x1a0000000ULL, 0, SZ_32M } } };
	bool go = !strcmp(mode, "run");
	int ret, i;

	if ((!go && strcmp(mode, "check")) || frames_mb < 32 || frames_mb > 640)
		return -EINVAL;
	if (!of_machine_is_compatible("mediatek,mt6835"))
		return -ENODEV;
	io.win[WIN_FRAMES].want = ALIGN((size_t)frames_mb << 20, SZ_32M);
	pdev = platform_device_register_simple("pad-vcp", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (!ret)
		ret = map_regs();
	if (!ret)
		ret = check_state();
	if (!ret && !go) {
		pr_info("pad-vdec: check passed, nothing started\n");
		ret = -ECANCELED;		/* nothing stays loaded */
	}
	if (!ret)
		ret = take_memory();
	if (!ret)
		ret = prepare();
	if (!ret) {
		regs[HW_CORE0] = core0;
		regs[HW_CFG] = cfg;
		for (i = 0; i < VCP_MBOXES; i++)
			regs[HW_MBOX0 + i] = mbox[i];
		regs[HW_VDECSYS] = ioremap(0x1602f000, SZ_4K);
		regs[HW_LARB4] = ioremap(0x1602e000, SZ_4K);
		if (!regs[HW_VDECSYS] || !regs[HW_LARB4])
			ret = -ENOMEM;
	}
	if (!ret) {
		io.dom = dom;
		io.share = share;
		hw = pad_hw_start(&io, THIS_MODULE);
		if (hw == ERR_PTR(-EUCLEAN)) {
			pr_err("pad-vdec: the firmware does not stop. Its memory stays taken, this module stays loaded: restart the tablet\n");
			__module_get(THIS_MODULE);
			return 0;
		}
		ret = PTR_ERR_OR_ZERO(hw);
	}
	if (ret)
		cleanup();
	return ret;
}
module_init(mt6835_init);

static void __exit mt6835_exit(void)
{
	if (pad_hw_stop(hw)) {
		pr_err("pad-vdec: the firmware does not stop. Its memory stays taken: restart the tablet\n");
		return;				/* gives nothing back on purpose */
	}
	cleanup();
}
module_exit(mt6835_exit);

MODULE_DESCRIPTION("Moto Pad 2026: video decoder");
MODULE_LICENSE("GPL");
