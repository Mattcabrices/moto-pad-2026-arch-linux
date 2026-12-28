/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Part of fake_vcp.c: registers of the IOMMU, SMI common and larbs 0 and 4, the hypervisor's copy of the page table, and bank 1, which belongs to the
 * co-processor. All of them lose what they hold with their power domain, as on the tablet. The firmware only gets at memory through the copy.
 */
enum { MM_IOMMU, MM_COMMON, MM_LARB0, MM_LARB4, MM_NUM };
static struct {
	u32 reg[MM_NUM][1024], gate[3];			/* clocks: larb 4, common, larb 0 */
	struct generic_pm_domain infra, disp;
	bool infra_on, disp_on;
	bool restored, saved, bank_ok, shared;		/* bank 1 */
	u32 ttbr;
	int windows, naps;
	struct xarray copy;
	struct device *vcp, *display;
	void *shm;
	dma_addr_t fb;
	u64 l1_iova;					/* a walker that keeps a first-level entry until it is told to drop it */
	u32 l1;
	int walks;
} mm;
module_param_named(iommu_naps, mm.naps, int, 0444);
static bool badhyp;		/* the hypervisor refuses full updates */
module_param(badhyp, bool, 0644);

static const struct { u64 base, size; } mm_win[] = {
	[WIN_BITSTREAM] = { 0x1a0000000ULL, SZ_512M },
	[WIN_WORK] = { 0x1f0000000ULL, SZ_256M - SZ_8M },
	[WIN_FRAMES] = { SZ_4G, 0xa0000000ULL },
};

static void mm_reset(int b)
{
	memset(mm.reg[b], 0, sizeof(mm.reg[b]));
	if (b == MM_IOMMU)
		mm.reg[b][0x54 / 4] = 0x1000;		/* never 0 on the tablet */
	else if (b != MM_COMMON)
		mm.reg[b][0x24 / 4] = 0x70;
}

static bool mm_up(int b)		/* power and clock */
{
	switch (b) {
	case MM_IOMMU: return mm.infra_on;
	case MM_COMMON: return mm.infra_on && (mm.gate[1] & 1);
	case MM_LARB0: return mm.disp_on && (mm.gate[2] & 1);
	default: return m.power && (mm.gate[0] & 1);
	}
}

/* with m.lock: the first-level entry for an address; the register holds bits 32 and up of the table's address at the bottom */
static u32 mm_l1(u64 iova)
{
	u32 t = mm.ttbr;

	return READ_ONCE(((u32 *)phys_to_virt((t & 0xffffc000) | (u64)(t & 7) << 32))[iova >> 20]);
}

/* with m.lock: a flush of this range. Up to now the walker may have used its entry, so the table behind it must still be there: KASAN tells. */
static void mm_flush(u64 s, u64 e)
{
	if (!mm.l1 || mm.l1_iova < s || mm.l1_iova > e)
		return;
	READ_ONCE(*(u32 *)phys_to_virt(mm.l1 & 0xfffffc00));
	mm.walks++;
	mm.l1 = 0;
}

/* with m.lock */
static bool mm_reg(unsigned long a, u32 *v, bool write)
{
	static const unsigned long base[MM_NUM] = { 0x1e802000, 0x1e801000, 0x14021000, 0x1602e000 };
	u32 off = a & 0xfff;
	int b;

	for (b = 0; b < MM_NUM && base[b] != (a & ~0xfffUL); b++)
		;
	if (b == MM_NUM)
		return false;
	if (!mm_up(b)) {
		oops("%s of %#lx without power or clock: fatal on the tablet", write ? "write" : "read", a);
		if (!write)
			*v = 0;
		return true;
	}
	if (!write) {
		*v = mm.reg[b][off / 4];
		return true;
	}
	mm.reg[b][off / 4] = *v;
	if (b == MM_IOMMU && off == 0) {
		if (!*v || (mm.ttbr && mm.ttbr != *v))
			oops("another page table: the hypervisor stops the tablet");
		if (!mm.shared)
			oops("page table before the windows are registered");
		mm.ttbr = *v;
		mm.bank_ok = mm.restored || !mm.saved;
	} else if (b == MM_IOMMU && off == 0x20 && *v == 2) {
		mm_flush(0, U64_MAX);
	} else if (b == MM_IOMMU && off == 0x20 && *v == 1) {
		u32 s = mm.reg[b][0x24 / 4], e = mm.reg[b][0x28 / 4];

		mm_flush((s & 0xfffff000) | (u64)(s & 7) << 32, (e & 0xfffff000) | (u64)(e & 7) << 32 | 0xfff);
		mm.reg[b][0x12c / 4] = 1;
	} else if (b == MM_LARB4 && off >= 0x200 && off < 0x280) {
		oops("limit %#x for port %u of larb 4, which nobody knows", *v, (off - 0x200) / 4);
	}
	return true;
}

static phys_addr_t mm_pa(u64 iova)
{
	struct iommu_domain *d = mm.vcp ? iommu_get_domain_for_dev(mm.vcp) : NULL;

	return d && (d->type & __IOMMU_DOMAIN_PAGING) ? iommu_iova_to_phys(d, iova) : 0;
}

static void mm_smc(unsigned long fn, unsigned long a, unsigned long b, struct arm_smccc_res *res)
{
	u64 s = (a & 0xfffff000) | (a & 7) << 32, e = (b & 0xfffff000) | (b & 7) << 32;
	phys_addr_t pa;

	if (fn == 0xbb00ffa4) {
		res->a0 = 1;
	} else if (fn == 0xbb00ffa5) {
		mm.shared = ++mm.windows == 4;
	} else if (fn == 0xbb00ffa7) {
		if (s <= 0x106c00000ULL && e >= 0x106c00000ULL)
			oops("update of the firmware's own mapping: that removes it");
		if (e - s > SZ_64M && badhyp) {
			res->a0 = -1;
			return;
		}
		if (e - s > SZ_64M) {	/* a step of a full update; page by page that takes seconds here */
			if (!xa_empty(&mm.copy))
				oops("full update with mappings, not modelled");
			return;
		}
		for (; s <= e; s += SZ_4K) {
			pa = mm_pa(s);
			if (pa)
				xa_store(&mm.copy, s >> 12, xa_mk_value(pa >> 12), GFP_ATOMIC);
			else
				xa_erase(&mm.copy, s >> 12);
		}
	} else if (fn == MTK_SIP_KERNEL_IOMMU_CONTROL && (a == 0x402 || a == 0x403)) {
		if (!mm.infra_on)
			oops("bank %s without power", a == 0x402 ? "saved" : "restored");
		if (a == 0x403 && !mm.saved)
			oops("bank restored, but never saved");
		if (a == 0x402 && !mm.bank_ok)
			oops("bank saved, but there is nothing in it");
		if (a == 0x402)
			mm.saved = true;
		else
			mm.restored = true;
	} else {
		oops("secure call %#lx %#lx", fn, a);
	}
}

static void mm_check_vcp(void)			/* the core runs: its bank must be there */
{
	if (!mm.infra_on || !mm.bank_ok)
		oops("co-processor runs while its IOMMU bank is off (power %d, bank %d)", mm.infra_on, mm.bank_ok);
}

static void mm_check_decoder(void)
{
	int i;

	mm_check_vcp();
	if (!mm_up(MM_LARB4) || !mm_up(MM_COMMON))
		oops("decoding without larb 4 or SMI common");
	if (!mm.reg[MM_COMMON][0x220 / 4])
		oops("SMI common not set up");
	for (i = 0; i < 10; i++)
		if (i != 1 && (mm.reg[MM_LARB4][0x380 / 4 + i] & 0xff01) != 0x5501)
			oops("larb 4 port %d: %#x", i, mm.reg[MM_LARB4][0x380 / 4 + i]);
}

static phys_addr_t mm_walk(u64 a)
{
	void *e = xa_load(&mm.copy, a >> 12);
	phys_addr_t pa = e ? (phys_addr_t)xa_to_value(e) << 12 : 0;

	if (pa != (mm_pa(a) & PAGE_MASK))
		oops("%#llx: the hypervisor's copy is old, %pa", a, &pa);
	return pa;
}

static void *bus(int win, u64 a)
{
	phys_addr_t pa = 0;

	if (a < mm_win[win].base || a >= mm_win[win].base + mm_win[win].size || (a >= 0x106000000ULL && a < 0x108000000ULL))
		oops("buffer %#llx is in the wrong range for kind %d", a, win);
	else
		pa = mm_walk(a);
	if (!pa) {
		oops("buffer %#llx is not mapped", a);
		return fake.shm + 0x300000;		/* unused */
	}
	return phys_to_virt(pa) + offset_in_page(a);
}

static bool mm_share(u64 iova)
{
	int i, n = VCP_SHARE_SIZE / PAGE_SIZE;
	struct page **p;

	/* not at the very bottom: the firmware protects what lies below */
	if (iova <= 0x1e0000000ULL || iova + VCP_SHARE_SIZE > 0x1f0000000ULL || (iova & (SZ_1M - 1)))
		return false;
	p = kvcalloc(n, sizeof(*p), GFP_KERNEL);
	for (i = 0; p && i < n; i++) {
		phys_addr_t pa = mm_walk(iova + i * PAGE_SIZE);

		if (!pa)
			return false;
		p[i] = phys_to_page(pa);
	}
	vunmap(mm.shm);
	mm.shm = p ? vmap(p, n, VM_MAP, PAGE_KERNEL) : NULL;
	kvfree(p);
	fake.shm = mm.shm;
	return mm.shm;
}

static void mm_off(void)			/* the decoder's domain */
{
	if (mm.gate[0] & 1)
		oops("larb 4 loses power with its clock on");
	mm_reset(MM_LARB4);
}

static int mm_infra(struct generic_pm_domain *d, bool on)
{
	if (!on && !READ_ONCE(fake.stopped))
		oops("IOMMU switched off while the co-processor runs");
	guard(spinlock_irqsave)(&m.lock);
	mm.infra_on = on;
	if (!on) {
		mm.naps++;
		mm.l1 = 0;
		mm.bank_ok = mm.restored = false;
		mm_reset(MM_IOMMU);
		mm_reset(MM_COMMON);
	}
	return 0;
}
static int mm_infra_on(struct generic_pm_domain *d) { return mm_infra(d, true); }
static int mm_infra_off(struct generic_pm_domain *d) { return mm_infra(d, false); }
static int mm_disp_on(struct generic_pm_domain *d) { mm.disp_on = true; return 0; }
static int mm_disp_off(struct generic_pm_domain *d) { mm.disp_on = false; mm_reset(MM_LARB0); return 0; }

/* A stand-in for the display: its own buffer and larb. "display" switches it on (1) and off (0), takes the device away (2) and brings it back (3). */
static int mm_display_set(const char *s, const struct kernel_param *kp)
{
	static struct device_node *np;
	static struct device *parent;
	int ret;

	if (*s == '3')
		return np && of_platform_device_create(np, NULL, parent) && mm.display ? 0 : -ENODEV;
	if (!mm.display)
		return -ENODEV;
	if (*s == '2') {
		struct device *d = mm.display;

		np = of_node_get(d->of_node);
		parent = d->parent;
		mm.display = NULL;
		of_platform_device_destroy(d, NULL);
		return 0;
	}
	if (*s != '1')
		return pm_runtime_put_sync(mm.display), 0;
	ret = pm_runtime_resume_and_get(mm.display);
	if (!ret && ((mm.reg[MM_LARB0][0x380 / 4] & 0xff01) != 1 || mm.reg[MM_LARB0][0x204 / 4] != 0x48 || !mm.reg[MM_IOMMU][0] || !mm.bank_ok))
		oops("display: larb %#x %#x, page table %#x", mm.reg[MM_LARB0][0x380 / 4], mm.reg[MM_LARB0][0x204 / 4], mm.reg[MM_IOMMU][0]);
	if (!ret && mm_walk(mm.fb) == 0)
		oops("display: buffer gone");
	return ret;
}
static const struct kernel_param_ops mm_display_ops = { .set = mm_display_set };
module_param_cb(display, &mm_display_ops, NULL, 0200);

/*
 * A second-level table is freed: by an unmap of the whole MiB (0), and when a 1 MiB block takes the place of an empty one (1). In both cases the
 * walker has looked at the table before. Needs the display switched on, or nothing is flushed. As (0), but the last user of the IOMMU is just gone and
 * it is about to be switched off (2): it may be used again without that, so the flush must not be left out.
 */
static int mm_reuse_set(const char *s, const struct kernel_param *kp)
{
	struct iommu_domain *d = mm.display ? iommu_get_domain_for_dev(mm.display) : NULL;
	const u64 iova = 0x10000000;
	struct page *p = alloc_pages(GFP_KERNEL, get_order(SZ_1M));
	struct device_node *np = of_find_compatible_node(NULL, NULL, "mediatek,mt6835-iommu-mm");
	struct platform_device *iommu = of_find_device_by_node(np);
	bool block = *s == '1', idle = *s == '2';
	int ret, walks = mm.walks;

	if (!d || !p || !iommu || iommu_iova_to_phys(d, iova))
		return -ENODEV;
	ret = iommu_map(d, iova, page_to_phys(p), SZ_512K, IOMMU_READ, GFP_KERNEL) ?:
	      iommu_map(d, iova + SZ_512K, page_to_phys(p) + SZ_512K, SZ_512K, IOMMU_READ, GFP_KERNEL);
	if (ret)
		return ret;
	if (block && (iommu_unmap(d, iova, SZ_512K) != SZ_512K || iommu_unmap(d, iova + SZ_512K, SZ_512K) != SZ_512K))
		return -EIO;
	scoped_guard(spinlock_irqsave, &m.lock) {
		mm.l1_iova = iova;
		mm.l1 = mm_l1(iova);
	}
	if ((mm.l1 & 3) != 1)
		oops("reuse %d: no second-level table, nothing tested", block);
	if (idle) {
		pm_runtime_get_noresume(&iommu->dev);
		pm_runtime_put_sync(mm.display);
		for (int i = 0; i < 200 && atomic_read(&iommu->dev.power.usage_count) != 1; i++)
			msleep(10);			/* others may just be done with it */
		if (atomic_read(&iommu->dev.power.usage_count) != 1 || !pm_runtime_active(&iommu->dev))
			oops("reuse 2: IOMMU has %d users, state %d, nothing tested", atomic_read(&iommu->dev.power.usage_count), iommu->dev.power.runtime_status);
		pm_runtime_barrier(&iommu->dev);	/* no request to switch it off is left */
		pm_runtime_put_noidle(&iommu->dev);
	}
	if (block)
		ret = iommu_map(d, iova, page_to_phys(p), SZ_1M, IOMMU_READ, GFP_KERNEL);
	if (ret || iommu_unmap(d, iova, SZ_1M) != SZ_1M)
		oops("reuse %c: map or unmap failed", *s);
	if (idle) {
		pm_runtime_get_noresume(&iommu->dev);
		if (pm_runtime_resume_and_get(mm.display))
			oops("reuse 2: no display");
		pm_runtime_put(&iommu->dev);
	}
	if (mm.walks == walks)
		oops("reuse %c: never flushed", *s);
	pr_info("fake firmware: reuse %c done\n", *s);
	__free_pages(p, get_order(SZ_1M));
	return 0;
}
static const struct kernel_param_ops mm_reuse_ops = { .set = mm_reuse_set };
module_param_cb(reuse, &mm_reuse_ops, NULL, 0200);

static int mm_display_probe(struct platform_device *pdev)
{
	if (dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32)) || !dmam_alloc_coherent(&pdev->dev, SZ_8M, &mm.fb, GFP_KERNEL))
		return -ENOMEM;
	if (!device_iommu_mapped(&pdev->dev) || !mm.fb || mm.fb + SZ_8M > SZ_4G - SZ_8M)
		oops("display buffer at %pad", &mm.fb);
	pm_runtime_enable(&pdev->dev);
	mm.display = &pdev->dev;
	return 0;
}
static const struct of_device_id mm_display_of[] = { { .compatible = "fake,display" }, { } };
static struct platform_driver mm_display_driver = {
	.probe = mm_display_probe,
	.driver = { .name = "fake-display", .of_match_table = mm_display_of, .suppress_bind_attrs = true },
};

static int mm_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "mediatek,mt6835-vcp");
	struct platform_device *p = of_find_device_by_node(np);
	int i;

	xa_init_flags(&mm.copy, XA_FLAGS_LOCK_IRQ);
	mm.vcp = p ? &p->dev : NULL;
	for (i = 0; i < MM_NUM; i++)
		mm_reset(i);
	for (i = 0; i < 3; i++)
		m.clk[5 + i] = clk_hw_register_gate(NULL, i == 0 ? "fake-larb4" : i == 1 ? "fake-common" : "fake-larb0", "fake-26m", 0,
						    (void __iomem *)&mm.gate[i], 0, 0, NULL);
	mm.infra.name = "fake-mminfra";
	mm.infra.power_on = mm_infra_on;
	mm.infra.power_off = mm_infra_off;
	mm.disp.name = "fake-disp";
	mm.disp.power_on = mm_disp_on;
	mm.disp.power_off = mm_disp_off;
	m.pds[2] = &mm.infra;
	m.pds[3] = &mm.disp;
	m.pdd.num_domains = 4;
	return pm_genpd_init(&mm.infra, NULL, true) ?: pm_genpd_init(&mm.disp, NULL, true) ?: platform_driver_register(&mm_display_driver);
}
