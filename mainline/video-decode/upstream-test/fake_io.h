/* SPDX-License-Identifier: GPL-2.0 */
/* Emulator only: compiled into the unchanged drivers with -include. Their registers and secure calls go to the model in fake_vcp.c. */
#ifndef FAKE_IO_H
#define FAKE_IO_H
#include <linux/arm-smccc.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/platform_device.h>
u32 fake_readl(unsigned long a);
void fake_writel(u32 v, unsigned long a);
void fake_smc(unsigned long fn, unsigned long a, unsigned long b, struct arm_smccc_res *res);
static inline void fake_copy_in(u32 *to, unsigned long a, size_t n) { while (n--) { *to++ = fake_readl(a); a += 4; } }
static inline void fake_copy_out(unsigned long a, const u32 *from, size_t n) { while (n--) { fake_writel(*from++, a); a += 4; } }
#undef readl
#undef writel
#undef readl_relaxed
#undef writel_relaxed
#define readl_relaxed(a) fake_readl((unsigned long)(a))
#define writel_relaxed(v, a) fake_writel(v, (unsigned long)(a))
#define devm_ioremap_resource(d, r) ((void __iomem *)(unsigned long)(r)->start)
#undef arm_smccc_smc
#undef __iowrite32_copy
#define readl(a) fake_readl((unsigned long)(a))
#define writel(v, a) fake_writel(v, (unsigned long)(a))
#define __ioread32_copy(t, a, n) fake_copy_in(t, (unsigned long)(a), n)
#define __iowrite32_copy(a, f, n) fake_copy_out((unsigned long)(a), f, n)
#define arm_smccc_smc(fn, a, b, c, d, e, f, g, res) fake_smc(fn, a, b, res)
#define devm_platform_ioremap_resource(p, i) ((void __iomem *)(unsigned long)platform_get_resource(p, IORESOURCE_MEM, i)->start)
#define devm_platform_ioremap_resource_byname(p, n) ((void __iomem *)(unsigned long)platform_get_resource_byname(p, IORESOURCE_MEM, n)->start)
#ifndef REAL_IOMMU
#define device_iommu_mapped(d) true
#endif
#endif
