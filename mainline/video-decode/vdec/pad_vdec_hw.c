// SPDX-License-Identifier: GPL-2.0
/*
 * Moto Pad 2026 (MT6835): run the video co-processor (VCP) and the decoder's power, for pad_vdec_core.c. Order of steps from MediaTek's
 * vcp_helper.c and mtk_vcodec_dec_pm.c. The flashed device tree knows neither the VCP nor the decoder, and overlays are off. The
 * power domain, clocks and interrupts it does have are looked up through a small device tree node that exists only in here.
 */
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_clk.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/vmalloc.h>
#include <media/videobuf2-v4l2.h>
#include <dt-bindings/clock/mediatek,mt6835-clock.h>
#include <dt-bindings/power/mediatek,mt6835-power.h>
#include "pad_vdec.h"
#include "pad_vdec_hw.h"

#ifdef CONFIG_OF_DYNAMIC
#error "nodes are reference counted then, struct hw_node below is not enough"
#endif

#define IPI_VDEC_OUT	0
#define IPI_VDEC_IN	1
#define SPI_MBOX0	202
#define LARB_PORTS	0x3fd				/* decoder: 0, 2 to 9 */
#define LARB_THRT	0x24
#define LARB_SW_FLAG	0x40
#define LARB_PORT(i)	(0x380 + 4 * (i))		/* bit 0: through the IOMMU; from bit 8 on: address bits 32 and 33, four times */
#define VDEC_CORE_SET	0x0				/* writing a bit opens the gate, reading shows the open ones */
#define VDEC_CORE_CLR	0x4
#define VDEC_LARB_SET	0x8

struct pad_hw {
	struct pad_hw_io io;
	struct platform_device *pdev;
	struct pad_pools *pools;
	struct clk *clk[4];
	struct pad_vdec *d;
	struct pad_vdec_node *node;
	void *shm;
	int virq[VCP_MBOXES];
	bool irq_ok[VCP_MBOXES], domain, notifiers;
	struct mutex send, lock;			/* lock: power and stopping */
	struct completion ready;
	u32 ready_size, rstn, others;
	bool started, powered, stopped, bus;		/* stopped: for good */
	int stop_ret;
	struct notifier_block reboot, suspend;
};

static u32 rd(struct pad_hw *h, int block, u32 off) { return h->io.rd(h->io.priv, block, off); }
static void wr(struct pad_hw *h, int block, u32 off, u32 v) { h->io.wr(h->io.priv, block, off, v); }

/* ---- mailboxes ---- */

static irqreturn_t mbox_irq(int irq, void *priv)
{
	struct pad_hw *h = priv;
	u32 pend, bits = 0;
	int m, i, k, bit;

	for (m = 0; m < VCP_MBOXES && h->virq[m] != irq; m++)
		;
	if (m == VCP_MBOXES)
		return IRQ_NONE;
	pend = rd(h, HW_MBOX0 + m, VCP_MBOX_CLR);
	if (!pend)
		return IRQ_NONE;
	for (i = 0; i < ARRAY_SIZE(vcp_pins); i++) {
		int id = vcp_pins[i].id;

		if (vcp_pins[i].mbox != m || vcp_pins[i].send)
			continue;
		bit = vcp_pin_bit(id, 0, &k);
		if (!(pend & BIT(bit)))
			continue;
		bits |= BIT(bit);
		if (id == IPI_VDEC_IN) {
			struct vdec_obj o;

			for (k = 0; k < sizeof(o) / 4; k++)
				((u32 *)&o)[k] = rd(h, HW_MBOX0 + m, 4 * (2 * bit + k));
			pad_vdec_rx(h->d, &o);
		} else if (id == VCP_READY_0 || id == VCP_READY_1) {
			h->ready_size = rd(h, HW_MBOX0 + m, 4 * 2 * bit);
			complete(&h->ready);
		} else if (!(h->others & BIT(id))) {
			h->others |= BIT(id);
			pr_info("pad-vdec: message %d from the firmware, %#x, ignored\n", id, rd(h, HW_MBOX0 + m, 4 * 2 * bit));
		}
	}
	if (pend & ~bits)
		pr_warn_ratelimited("pad-vdec: mailbox %d: unknown bits %#x\n", m, pend & ~bits);
	wr(h, HW_MBOX0 + m, VCP_MBOX_CLR, pend);	/* only now may the firmware write there again */
	return IRQ_HANDLED;
}

static int hw_send(void *priv, const struct vdec_obj *o, unsigned int words)
{
	struct pad_hw *h = priv;
	unsigned long end = jiffies + msecs_to_jiffies(h->io.timeout_ms);
	int m = 0, bit = vcp_pin_bit(IPI_VDEC_OUT, 1, &m), i, n;

	if (words > VDEC_OBJ_WORDS)
		return -EINVAL;
	guard(mutex)(&h->send);
	for (n = 0; rd(h, HW_MBOX0 + m, VCP_MBOX_SET) & BIT(bit); n++) {	/* it has not read the last one yet */
		if (READ_ONCE(h->stopped))
			return -EIO;
		if (time_after(jiffies, end))
			return -ETIMEDOUT;
		if (n < 20)
			udelay(5);
		else
			usleep_range(50, 100);
	}
	if (READ_ONCE(h->stopped))
		return -EIO;
	for (i = 0; i < words; i++)
		wr(h, HW_MBOX0 + m, 4 * (2 * bit + i), ((const u32 *)o)[i]);
	wr(h, HW_MBOX0 + m, VCP_MBOX_SET, BIT(bit));
	return 0;
}

/* ---- the decoder core ---- */

static int hw_power(void *priv, bool on)
{
	struct pad_hw *h = priv;
	struct device *dev = &h->pdev->dev;
	u32 bank = (h->io.win[WIN_FRAMES].lo >> 32) & 3, v;
	int ret, i;

	guard(mutex)(&h->lock);
	if (h->stopped)
		return on ? -EIO : 0;
	if (on == h->powered)
		return 0;
	if (!on) {
		wr(h, HW_VDECSYS, VDEC_CORE_CLR, BIT(0));
		h->powered = false;
		pm_runtime_mark_last_busy(dev);
		pm_runtime_put_autosuspend(dev);
		return 0;
	}
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;
	/* The larb's gate stays open until the domain is off: switching that off needs an answer from the larb. */
	wr(h, HW_VDECSYS, VDEC_LARB_SET, BIT(0));
	wr(h, HW_VDECSYS, VDEC_CORE_SET, BIT(0));
	if (!(rd(h, HW_VDECSYS, VDEC_LARB_SET) & BIT(0)) || !(rd(h, HW_VDECSYS, VDEC_CORE_SET) & BIT(0))) {
		pr_err("pad-vdec: the decoder's clock gates do not open\n");
		pm_runtime_put_sync(dev);
		return -EIO;
	}
	wr(h, HW_LARB4, LARB_THRT, (rd(h, HW_LARB4, LARB_THRT) & ~GENMASK(7, 4)) | (5 << 4));	/* as mtk-smi.c does */
	wr(h, HW_LARB4, LARB_SW_FLAG, 1);
	for (i = 0; i < 10; i++) {
		if (!(LARB_PORTS & BIT(i)))
			continue;
		v = rd(h, HW_LARB4, LARB_PORT(i)) & ~(GENMASK(15, 8) | BIT(0));
		wr(h, HW_LARB4, LARB_PORT(i), v | bank * 0x5500 | !!h->io.dom);
	}
	h->powered = true;
	return 0;
}

/* ---- start and stop ---- */

static int vcp_release(struct pad_hw *h)
{
	u32 pend;
	int i, ret;

	guard(mutex)(&h->lock);			/* a restart of the tablet may want to stop it right now */
	if (h->stopped)
		return -EIO;
	reinit_completion(&h->ready);
	h->ready_size = 0;
	memset(h->shm, 0, VCP_SHARE_SIZE);
	h->io.smc(h->io.priv, VCP_SMC_DAPC, 1, 0);	/* before the first read, and never closed again: see open_registers() in vcp_prepare.h */
	h->rstn = rd(h, HW_CORE0, VCP_RSTN);
	if (h->rstn & 1)
		return -EBUSY;
	if (h->io.bus) {
		ret = h->io.bus(h->io.priv, true);
		if (ret)
			return ret;
		h->bus = true;
	}
	for (i = 0; i < VCP_MBOXES; i++) {	/* left over from before */
		pend = rd(h, HW_MBOX0 + i, VCP_MBOX_CLR);
		if (pend)
			wr(h, HW_MBOX0 + i, VCP_MBOX_CLR, pend);
	}
	pend = rd(h, HW_CFG, VCP_GIPC_SET);	/* the request that stopped it last time: it would halt right after "ready" */
	if (pend)
		wr(h, HW_CFG, VCP_GIPC_CLR, pend);
	if (rd(h, HW_CFG, VCP_GIPC_SET)) {
		pr_err("pad-vdec: old stop request %#x does not clear, not starting\n", pend);
		return -EIO;
	}
	h->started = true;			/* from here on vcp_halt() has something to undo */
	for (i = 0; i < VCP_MBOXES; i++)
		enable_irq(h->virq[i]);
	wr(h, HW_CORE0, VCP_GPR5, 0);		/* so that "ready to stop" is not an old one */
	wr(h, HW_CORE0, VCP_GPR1, vcp_pack(h->io.share));
	wr(h, HW_CORE0, VCP_GPR2, VCP_SHARE_SIZE);
	if (rd(h, HW_CORE0, VCP_GPR1) != vcp_pack(h->io.share) || rd(h, HW_CORE0, VCP_GPR2) != VCP_SHARE_SIZE) {
		pr_err("pad-vdec: address registers do not hold, not starting\n");
		return -EIO;
	}
	h->io.smc(h->io.priv, VCP_SMC_CONTROL, VCP_RESET_RELEASE, 1);
	return 0;
}

static int vcp_start(struct pad_hw *h)
{
	int ret = vcp_release(h);

	if (ret)
		return ret;
	if (!wait_for_completion_timeout(&h->ready, msecs_to_jiffies(h->io.timeout_ms))) {
		pr_err("pad-vdec: firmware does not start, pc %#x status %#x\n", rd(h, HW_CORE0, VCP_PC), rd(h, HW_CORE0, VCP_STATUS));
		return -ETIMEDOUT;
	}
	if (h->ready_size != VCP_TCM_SIZE) {
		pr_err("pad-vdec: unexpected firmware, says %#x\n", h->ready_size);
		return -EPROTO;
	}
	pr_info_once("pad-vdec: firmware runs\n");
	return 0;
}

/* Safe to call when it is stopped already. 0: the firmware and the decoder are off for certain; if not, that stays the answer. */
static int vcp_halt(struct pad_hw *h)
{
	u32 r, status = 0;
	int i;

	guard(mutex)(&h->lock);
	if (!h->started)
		goto out;
	h->started = false;
	for (i = 0; i < VCP_MBOXES; i++)
		disable_irq(h->virq[i]);
	wr(h, HW_CFG, VCP_GIPC_SET, VCP_GIPC_HALT);	/* asks it to finish what it does and to wait */
	for (i = 0; i < 200 && rd(h, HW_CORE0, VCP_GPR5) != VCP_READY_TO_STOP; i++)
		usleep_range(1000, 1200);
	for (i = 0; i < 100 && ((status = rd(h, HW_CORE0, VCP_STATUS)) & VCP_HALTED) != VCP_HALTED; i++)
		usleep_range(1000, 1200);
	if ((status & VCP_HALTED) != VCP_HALTED)
		pr_warn("pad-vdec: firmware does not wait (%#x), reset it all the same\n", status);
	h->io.smc(h->io.priv, VCP_SMC_CONTROL, VCP_RESET_SET, 1);
	msleep(50);				/* longer than any frame: a decode that was started is over */
	r = rd(h, HW_CORE0, VCP_RSTN);
	if (h->powered) {
		wr(h, HW_VDECSYS, VDEC_CORE_CLR, BIT(0));
		h->powered = false;
		pm_runtime_put_sync_suspend(&h->pdev->dev);
	} else {
		pm_runtime_suspend(&h->pdev->dev);	/* now, not after the delay */
	}
	if (r != h->rstn) {
		pr_err("pad-vdec: firmware NOT stopped, reset is %#x and was %#x\n", r, h->rstn);
		h->stop_ret = -EIO;
	}
out:
	if (h->bus && !h->stop_ret) {		/* one that still runs keeps its way to memory */
		h->io.bus(h->io.priv, false);
		h->bus = false;
	}
	return h->stop_ret;
}

static int hw_dead(void *priv)
{
	struct pad_hw *h = priv;

	WRITE_ONCE(h->stopped, true);		/* before the lock: ends a waiting hw_send(). Never started again */
	return vcp_halt(h);
}

static int hw_run(void *priv, bool on)
{
	struct pad_hw *h = priv;

	if (!on)
		return vcp_halt(h);
	return vcp_start(h);			/* if this fails, hw_dead() is next */
}

static int hw_alloc(void *priv, struct pad_vdec_buf *b) { return pad_pools_alloc(((struct pad_hw *)priv)->pools, b); }
static void hw_free(void *priv, struct pad_vdec_buf *b) { pad_pools_free(((struct pad_hw *)priv)->pools, b); }
static const struct pad_vdec_ops ops = { hw_send, hw_alloc, hw_free, hw_power, hw_dead, hw_run };

static int on_reboot(struct notifier_block *nb, unsigned long what, void *p)
{
	hw_dead(container_of(nb, struct pad_hw, reboot));
	return NOTIFY_DONE;
}

static int on_suspend(struct notifier_block *nb, unsigned long what, void *p)
{
	struct pad_hw *h = container_of(nb, struct pad_hw, suspend);

	/* The firmware cannot be paused, only stopped, and that ends its videos. So: not while one is open. */
	if (what == PM_SUSPEND_PREPARE && pad_vdec_sleep(h->d)) {
		pr_info("pad-vdec: no sleep now, a video is open\n");
		return NOTIFY_BAD;
	}
	if (what == PM_HIBERNATION_PREPARE)	/* the co-processor's memory would not come back */
		return NOTIFY_BAD;
	if (what == PM_POST_SUSPEND)
		pad_vdec_wake(h->d);
	return NOTIFY_DONE;
}

/* ---- what the device tree does have ---- */

struct hw_node { struct device_node np; struct property p[4]; __be32 power[2], clocks[8], irqs[VCP_MBOXES * 5]; };

static void prop(struct hw_node *n, int i, char *name, void *value, int len)
{
	n->p[i] = (struct property){ .name = name, .value = value, .length = len, .next = n->np.properties };
	n->np.properties = &n->p[i];
}

static struct device_node *provider(const char *compatible)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, compatible);

	if (np && np->phandle)
		return np;
	pr_err("pad-vdec: %s: %s\n", compatible, np ? "nothing refers to it" : "not in the device tree");
	return NULL;
}

static int attach(struct device *dev, struct hw_node *n, u32 domain)
{
	int ret;

	n->power[1] = cpu_to_be32(domain);
	dev->of_node = &n->np;			/* only for this call: nothing may remember it */
	ret = dev_pm_domain_attach(dev, 0);
	dev->of_node = NULL;
	if (!ret && !dev->pm_domain)
		ret = -ENODEV;
	if (ret)
		pr_err("pad-vdec: power domain %u: %d\n", domain, ret);
	return ret;
}

/*
 * The co-processor's own domain is on since the bootloader, but only because nobody has switched it off yet. Hold it, for good: with it off,
 * the next look at a register of the co-processor would hang the tablet. So this device outlives the driver, and is found again next time.
 * It stays on while the tablet sleeps, too: that is what "syscore" does here. Once switched off and on again, the firmware's loader hangs at its
 * first read from memory, and only a restart helps (tried on the tablet, 2026-12-26).
 */
static int hold_vcp_power(struct hw_node *n)
{
	static const char name[] = "pad-vcp-power";
	struct device *dev = bus_find_device_by_name(&platform_bus_type, NULL, name);
	struct platform_device *pdev;
	int ret;

	if (dev) {
		dev_pm_syscore_device(dev, true);
		put_device(dev);
		return 0;
	}
	pdev = platform_device_register_simple(name, PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	ret = attach(&pdev->dev, n, MT6835_POWER_DOMAIN_MM_PROC_DORMANT);
	if (ret) {
		platform_device_unregister(pdev);
		return ret;
	}
	dev_pm_syscore_device(&pdev->dev, true);
	pm_runtime_enable(&pdev->dev);
	ret = pm_runtime_resume_and_get(&pdev->dev);
	if (ret)
		pr_err("pad-vdec: co-processor power: %d\n", ret);
	return ret;
}

static int find_resources(struct pad_hw *h)
{
	static const char names[] = "mmup\0vdec\0pll\0osc";
	static const u32 ids[4] = { CLK_TOP_MMUP_SEL, CLK_TOP_VDEC_SEL, CLK_TOP_MAINPLL_D5_D2, CLK_TOP_TCK_26M_MX9 };
	struct device_node *pd = provider("mediatek,mt6835-power-controller"), *ck = provider("mediatek,mt6835-topckgen"), *gic = provider("arm,gic-v3");
	struct hw_node *n __free(kfree) = kzalloc(sizeof(*n), GFP_KERNEL);
	struct device *dev = &h->pdev->dev;
	u32 cells;
	int i, k = 0, ret;

	if (!n)
		return -ENOMEM;
	if (!pd || !ck || !gic || of_property_read_u32(gic, "#interrupt-cells", &cells) || cells < 3 || cells > 4)
		return -ENODEV;
	fwnode_init(&n->np.fwnode, &of_fwnode_ops);	/* all of of_node_init() that matters without OF_DYNAMIC */
	n->np.name = "pad-vdec";
	n->np.full_name = "pad-vdec";
	n->power[0] = cpu_to_be32(pd->phandle);
	for (i = 0; i < 4; i++) {
		n->clocks[2 * i] = cpu_to_be32(ck->phandle);
		n->clocks[2 * i + 1] = cpu_to_be32(ids[i]);
	}
	for (i = 0; i < VCP_MBOXES; i++) {
		n->irqs[k++] = cpu_to_be32(gic->phandle);
		n->irqs[k++] = 0;			/* SPI */
		n->irqs[k++] = cpu_to_be32(SPI_MBOX0 + i);
		n->irqs[k++] = cpu_to_be32(IRQ_TYPE_LEVEL_HIGH);
		k += cells - 3;
	}
	prop(n, 0, "power-domains", n->power, sizeof(n->power));
	prop(n, 1, "clocks", n->clocks, sizeof(n->clocks));
	prop(n, 2, "clock-names", (void *)names, sizeof(names));
	prop(n, 3, "interrupts-extended", n->irqs, 4 * k);

	for (i = 0; i < 4; i++) {
		h->clk[i] = of_clk_get(&n->np, i);
		if (IS_ERR(h->clk[i])) {
			ret = PTR_ERR(h->clk[i]);
			h->clk[i] = NULL;
			pr_err("pad-vdec: clock %d: %d\n", i, ret);
			return ret;
		}
	}
	for (i = 0; i < VCP_MBOXES; i++) {
		ret = of_irq_get(&n->np, i);
		if (ret <= 0) {
			pr_err("pad-vdec: interrupt %d: %d\n", i, ret);
			return ret ?: -ENXIO;
		}
		h->virq[i] = ret;
	}
	ret = hold_vcp_power(n);
	if (!ret)
		ret = attach(dev, n, MT6835_POWER_DOMAIN_VDE0);
	if (ret)
		return ret;
	h->domain = true;
	/*
	 * Not touched when the tablet sleeps or wakes. Waking would switch the decoder on, and off again with its gates closed: see hw_power().
	 * It is off by then anyway: vcp_halt() sees to that.
	 */
	dev_pm_syscore_device(dev, true);
	pm_runtime_set_autosuspend_delay(dev, 50);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	/* attach() has switched the decoder on, with its gates closed. Open them, or it could not be switched off again. */
	ret = hw_power(h, true);
	return ret ?: hw_power(h, false);
}

static int set_clocks(struct pad_hw *h)
{
	int ret;

	/* 218 MHz: the decoder's lowest speed, right at the lowest voltage. Parents only: changing a rate could reach the PLL others use. */
	ret = clk_set_parent(h->clk[1], h->clk[2]);
	if (!ret)
		ret = clk_set_parent(h->clk[0], h->clk[3]);	/* the co-processor's, in the vendor's order */
	if (!ret)
		ret = clk_set_parent(h->clk[0], h->clk[2]);
	if (ret)
		pr_err("pad-vdec: clocks: %d\n", ret);
	else
		pr_info("pad-vdec: decoder clock %lu Hz, firmware clock %lu Hz\n", clk_get_rate(h->clk[1]), clk_get_rate(h->clk[0]));
	return ret;
}

int pad_hw_stop(struct pad_hw *h)
{
	int i, ret;

	if (h->node)
		pad_vdec_v4l2_unregister(h->node);
	if (h->notifiers) {
		unregister_reboot_notifier(&h->reboot);
		unregister_pm_notifier(&h->suspend);
	}
	ret = hw_dead(h);
	for (i = 0; i < VCP_MBOXES; i++)
		if (h->irq_ok[i])
			free_irq(h->virq[i], h);
	if (h->d)
		pad_vdec_destroy(h->d);
	if (ret)
		return ret;			/* h, the pools and the shared memory stay */
	if (h->domain) {
		pm_runtime_dont_use_autosuspend(&h->pdev->dev);
		pm_runtime_suspend(&h->pdev->dev);
		pm_runtime_disable(&h->pdev->dev);
		dev_pm_domain_detach(&h->pdev->dev, true);
	}
	for (i = 0; i < 4; i++)
		clk_put(h->clk[i]);
	vunmap(h->shm);
	if (h->pools)
		pad_pools_put(h->pools);
	platform_device_unregister(h->pdev);
	kfree(h);
	return 0;
}
EXPORT_SYMBOL_GPL(pad_hw_stop);

/* On an error everything is given back. -EUCLEAN: except that the firmware does not stop; then nothing it can reach may be freed. */
struct pad_hw *pad_hw_start(const struct pad_hw_io *io, struct module *owner)
{
	struct pad_hw *h = kzalloc(sizeof(*h), GFP_KERNEL);
	struct pad_vdec_shm shm = { .iova = io->share, .size = VDEC_SHM_SIZE,
		.prop_iova = io->share + 0x200000, .log_iova = io->share + 0x200800 };	/* vcp-mem-tbl, entries 3 and 5 */
	struct device *old = bus_find_device_by_name(&platform_bus_type, NULL, "pad-vdec");
	int ret, i;

	if (old) {
		put_device(old);
		kfree(h);
		pr_err("pad-vdec: already in use, or the firmware could not be stopped before\n");
		return ERR_PTR(-EBUSY);
	}
	if (!h)
		return ERR_PTR(-ENOMEM);
	h->io = *io;
	mutex_init(&h->send);
	mutex_init(&h->lock);
	init_completion(&h->ready);
	h->pdev = platform_device_register_simple("pad-vdec", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(h->pdev)) {
		ret = PTR_ERR(h->pdev);
		kfree(h);
		return ERR_PTR(ret);
	}
	ret = dma_coerce_mask_and_coherent(&h->pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		goto err;
	h->pools = pad_pools_create(&h->pdev->dev, io->dom, io->win);
	if (IS_ERR(h->pools)) {
		ret = PTR_ERR(h->pools);
		h->pools = NULL;
		goto err;
	}
	platform_set_drvdata(h->pdev, h->pools);
	ret = pad_clean(&h->pdev->dev, io->share, VCP_SHARE_SIZE);
	if (ret)
		goto err;
	ret = -ENOMEM;
	h->shm = pad_uncached(io->share, VCP_SHARE_SIZE);
	if (!h->shm)
		goto err;
	shm.va = h->shm;
	ret = find_resources(h);
	if (!ret)
		ret = set_clocks(h);
	if (ret)
		goto err;
	h->d = pad_vdec_create(&ops, h, &shm, io->timeout_ms);
	if (IS_ERR(h->d)) {
		ret = PTR_ERR(h->d);
		h->d = NULL;
		goto err;
	}
	for (i = 0; i < VCP_MBOXES; i++) {
		ret = request_irq(h->virq[i], mbox_irq, IRQF_NO_AUTOEN, "pad-vdec", h);
		if (ret)
			goto err;
		h->irq_ok[i] = true;
	}
	if (io->irqs)
		io->irqs(io->priv, h->virq);
	h->reboot.notifier_call = on_reboot;
	h->suspend.notifier_call = on_suspend;
	register_reboot_notifier(&h->reboot);
	register_pm_notifier(&h->suspend);
	h->notifiers = true;
	h->node = pad_vdec_v4l2_register(&h->pdev->dev, h->d, owner, &pad_pool_ops);
	if (IS_ERR(h->node)) {
		ret = PTR_ERR(h->node);
		h->node = NULL;
		goto err;
	}
	return h;
err:
	if (pad_hw_stop(h))
		ret = -EUCLEAN;			/* it still runs */
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(pad_hw_start);

MODULE_DESCRIPTION("Moto Pad 2026: video decoder, co-processor and power");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
