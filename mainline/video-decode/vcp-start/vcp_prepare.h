/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Before the co-processor may start: check that all looks as it did when it was read on the tablet, give it its shared buffer, and connect it to
 * memory. Used by pad_vcp.c (one test start) and vdec/pad_vdec_mt6835.c (the decoder); each includes it once.
 *
 * How it reaches memory (all of this found on the tablet, 2026-12-26): its traffic goes through bank 1 of the display IOMMU. That bank belongs to
 * the hypervisor; Linux cannot write it. The hypervisor's table already shows the firmware at VCP_FW_IOVA, in the area the bootloader filled. But
 * the bank loses its pointer to that table when the display block loses power, and reads then give zeros without any error. Lenovo's kernel has the
 * secure firmware restore it after every power-on; so does this. Buffers get in through "shared windows": address ranges registered once with the
 * hypervisor, for which it follows Linux's own table.
 */
#ifndef VCP_PREPARE_H
#define VCP_PREPARE_H
#include <linux/arm-smccc.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include "vcp_mem.h"

#define RSTN_CLR	0x00
#define GPR1		0x44
#define GPR2		0x48
#define GPR5		0x54
#define READY_TO_STOP	0x34
#define GIPC_SET	0x98		/* in the general registers */
#define GIPC_CLR	0x9c
#define GIPC_HALT	BIT(17)		/* stays set until cleared or powered off */
#define STATUS		0x70
#define PC		0x80
#define HALTED		0x3		/* clock off, thread halted */

static char *mapdev = "14002000.ovl";
module_param(mapdev, charp, 0444);
MODULE_PARM_DESC(mapdev, "a display device whose IOMMU page table to use (all regions share one)");

static phys_addr_t share;		/* VCP_SHARE_SIZE inside its window; 0: none */
static bool blind;
module_param(blind, bool, 0444);
MODULE_PARM_DESC(blind, "tests only: start even if the co-processor cannot see the shared buffer");
static struct platform_device *pdev;
static struct iommu_domain *dom;
static struct device *iommu_held;		/* the display IOMMU, kept awake from relink_bank() to give_back() */
static void __iomem *sram, *core0, *cfg, *mbox[VCP_MBOXES];
static bool mapped;
static u32 rstn_before;

static int map_regs(void)
{
	int i;

	sram = ioremap(VCP_SRAM, VCP_TCM_SIZE);	/* trace mode reads all of it */
	core0 = ioremap(VCP_CORE0, SZ_4K);
	cfg = ioremap(VCP_CFG, SZ_4K);
	if (!sram || !core0 || !cfg)
		return -ENOMEM;
	for (i = 0; i < VCP_MBOXES; i++) {
		mbox[i] = ioremap(vcp_mbox_base[i], SZ_4K);
		if (!mbox[i])
			return -ENOMEM;
	}
	return 0;
}

static void unmap_regs(void)
{
	int i;

	for (i = 0; i < VCP_MBOXES; i++)
		if (mbox[i])
			iounmap(mbox[i]);
	if (cfg)
		iounmap(cfg);
	if (core0)
		iounmap(core0);
	if (sram)
		iounmap(sram);
}

static unsigned long smc3(unsigned long fn, unsigned long a, unsigned long b, unsigned long c)
{
	struct arm_smccc_res res;

	arm_smccc_smc(fn, a, b, c, 0, 0, 0, 0, &res);
	dsb(sy);
	return res.a0;
}

static unsigned long smc(unsigned long fn, unsigned long a, unsigned long b)
{
	return smc3(fn, a, b, 0);
}

/*
 * Opens the co-processor's registers to Linux. Closed (0, as the vendor does after a stop) every read of them is a fatal bus error: that took the
 * tablet down once. So open before the first read, and never close: open is also how the bootloader leaves them.
 */
static void open_registers(void)
{
	pr_info("pad-vcp: opening the registers returned %ld\n", (long)smc(MTK_SIP_SMC_CMD(0x52E), 1, 0));
}

/* Known header, and the same loader in both places. The SRAM may lose it when the tablet sleeps. */
static int check_loader(void)
{
	void __iomem *img;
	int i, bad = 0;

	for (i = 0; i < ARRAY_SIZE(vcp_region); i++)
		if (readl(sram + 4 + 4 * i) != vcp_region[i]) {
			pr_err("pad-vcp: header word %d is %#x, not %#x\n", i + 1, readl(sram + 4 + 4 * i), vcp_region[i]);
			return -EINVAL;
		}
	if (readl(sram + VCP_HEADER_IMAGE) != VCP_IMAGE) {
		pr_err("pad-vcp: header names %#x as its area\n", readl(sram + VCP_HEADER_IMAGE));
		return -EINVAL;
	}
	img = ioremap_wc(VCP_IMAGE, VCP_LOADER_SIZE);
	if (!img)
		return -ENOMEM;
	for (i = 0; i < VCP_LOADER_SIZE; i += 4)
		if ((i < 4 || i >= VCP_HEADER_END) && readl(sram + i) != readl(img + i))
			bad++;
	iounmap(img);
	if (bad)
		pr_err("pad-vcp: loader in SRAM and in memory differ in %d words\n", bad);
	return bad ? -EINVAL : 0;
}

/* Everything must look exactly like the state read on 2026-12-26, and be in reset. */
static int check_state(void)
{
	u32 pc;

	open_registers();
	rstn_before = readl(core0 + RSTN_CLR);
	pc = readl(core0 + PC);
	pr_info("pad-vcp: reset %#x status %#x pc %#x\n", rstn_before, readl(core0 + STATUS), pc);
	if ((rstn_before & 1) || pc) {
		pr_err("pad-vcp: already running, hands off\n");
		return -EBUSY;
	}
	return check_loader();
}

#define HYP_ADD_WINDOW	0xbb00ffa5	/* first page, pages, table */
#define HYP_LOOK_UP	0xbb00ffa6	/* address low, high, table */
#define HYP_FLUSH	0xbb00ffa7	/* first and last address, packed; table */
#define SIP_IOMMU	MTK_SIP_SMC_CMD(0x514)
#define BANKS_BACKUP	0x402
#define BANKS_RESTORE	0x403

/* What the hypervisor's table (what the co-processor sees) and Linux's have at an address. 0: nothing. */
static u64 hyp_look_up(u64 iova, bool linux_table)
{
	u64 v = smc3(HYP_LOOK_UP, lower_32_bits(iova), upper_32_bits(iova), 0);

	v = linux_table ? lower_32_bits(v) : upper_32_bits(v);
	return (v & 7) << 32 | (v & GENMASK(31, 12));
}

static long hyp_flush(u64 iova, size_t size)
{
	u64 e = iova + size - 1;

	return smc3(HYP_FLUSH, (lower_32_bits(iova) & GENMASK(31, 12)) | upper_32_bits(iova), (lower_32_bits(e) & GENMASK(31, 12)) | upper_32_bits(e), 0);
}

static void add_windows(void)
{
	static const struct { u64 base; u32 size; } w[] = {	/* domains 5 to 8; Lenovo's kernel registers the same */
		{ 0x1a0000000, SZ_512M }, { 0x1c0000000, SZ_512M }, { 0x1e0000000, SZ_256M }, { 0x1f0000000, SZ_256M } };
	int i;

	for (i = 0; i < ARRAY_SIZE(w); i++)
		pr_info("pad-vcp: window %#llx registered: %ld\n", w[i].base, (long)smc3(HYP_ADD_WINDOW, PHYS_PFN(w[i].base), w[i].size >> PAGE_SHIFT, 0));
}

static int take_memory(void)
{
	phys_addr_t a;
	int ret = -ENOMEM;

	for (a = VCP_SHARE_LO; a + VCP_SHARE_SIZE <= VCP_SHARE_HI; a += VCP_SHARE_SIZE) {
		ret = vcp_take_range(a, VCP_SHARE_SIZE);
		if (!ret) {
			share = a;
			break;
		}
	}
	pr_info("pad-vcp: shared buffer at %pa (%d)\n", &share, ret);
	return ret;
}

static void let_iommu_sleep(void)
{
	if (iommu_held) {
		pm_runtime_put(iommu_held);
		put_device(iommu_held);
		iommu_held = NULL;
	}
}

static struct device *find_iommu(void) { return bus_find_device_by_name(&platform_bus_type, NULL, "1e802000.iommu"); }

static void give_back(void)
{
	if (mapped && !iommu_held) {		/* unmapping needs it awake */
		iommu_held = find_iommu();
		if (iommu_held)
			pm_runtime_get_sync(iommu_held);
	}
	if (mapped) {
		iommu_unmap(dom, share, VCP_SHARE_SIZE);
		hyp_flush(share, VCP_SHARE_SIZE);
		mapped = false;
	}
	if (share)
		free_contig_range(PHYS_PFN(share), VCP_SHARE_SIZE >> PAGE_SHIFT);
	share = 0;
	let_iommu_sleep();
}

/*
 * Brings bank 1 back. The secure firmware's copy of it dates from before Linux wrote its table's address, and the hypervisor only fills in bank 1's
 * own table at that write: restored alone, the bank reads zeros. So: restore, then have the IOMMU driver write its registers again (its own
 * resume function, all the same values), then save the result, as Lenovo's driver does before each power-off. The clock count stays balanced and
 * never reaches 0: the device is held, and each resume comes before its suspend. Two rounds, as the first resume of all writes nothing.
 * It stays held until let_iommu_sleep(): asleep, the bank would lose its table again while the firmware runs.
 */
static int relink_bank(void)
{
	struct device *m = find_iommu();
	const struct dev_pm_ops *pm = m && m->driver ? m->driver->pm : NULL;
	long restored, saved;
	int i, ret = -ENODEV;

	if (!pm || !pm->runtime_resume || !pm->runtime_suspend)
		goto out;
	ret = pm_runtime_resume_and_get(m);
	if (ret < 0)
		goto out;
	restored = (long)smc(SIP_IOMMU, BANKS_RESTORE, 0);
	for (i = 0; i < 2 && !ret; i++)
		ret = pm->runtime_resume(m) ?: pm->runtime_suspend(m);
	saved = ret ? -1 : (long)smc(SIP_IOMMU, BANKS_BACKUP, 0);
	pr_info_once("pad-vcp: banks restored %ld, table address written again %d, saved %ld\n", restored, ret, saved);
	iommu_held = m;				/* also after an error: let_iommu_sleep() lets go */
	return ret;
out:
	put_device(m);
	return ret;
}

/* Before every start: the co-processor's way to memory, and proof that it leads where it should. Undone by let_iommu_sleep(). */
static int connect_bus(void)
{
	u64 fw, sh;
	int ret = relink_bank();

	if (ret)
		return ret;
	fw = hyp_look_up(VCP_FW_IOVA, false);
	sh = hyp_look_up(share, false) ?: hyp_look_up(share, true);
	pr_info_once("pad-vcp: the co-processor sees its firmware at %#llx, the shared buffer at %#llx\n", fw, sh);
	if (fw == VCP_IMAGE && sh == share)
		return 0;
	if (sh != share)
		pr_err("pad-vcp: the hypervisor does not follow Linux's table. It only does if /aliases had mtksmmu0 at power-on\n");
	return fw == VCP_IMAGE && blind ? 0 : -EXDEV;
}

/* Once. */
static int prepare(void)
{
	struct device *d;
	u64 o;
	int ret;

	memset(phys_to_virt(share), 0, VCP_SHARE_SIZE);
	dma_sync_single_for_device(&pdev->dev, share, VCP_SHARE_SIZE, DMA_BIDIRECTIONAL);

	d = bus_find_device_by_name(&platform_bus_type, NULL, mapdev);
	if (!d)
		return -ENODEV;
	dom = iommu_get_domain_for_dev(d);
	put_device(d);		/* the display never goes away while this runs */
	if (!dom || !(dom->type & __IOMMU_DOMAIN_PAGING)) {
		pr_err("pad-vcp: %s has no IOMMU page table\n", mapdev);
		return -ENODEV;
	}
	for (o = 0; o < VCP_SHARE_SIZE; o += PAGE_SIZE)
		if (iommu_iova_to_phys(dom, share + o)) {
			pr_err("pad-vcp: IOMMU address %#llx is taken\n", share + o);
			return -EBUSY;
		}
	add_windows();
	ret = iommu_map(dom, share, share, VCP_SHARE_SIZE, IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
	if (ret)
		return ret;
	mapped = true;
	ret = hyp_flush(share, VCP_SHARE_SIZE);
	pr_info("pad-vcp: hypervisor flush %d\n", ret);
	return ret;
}
#endif
