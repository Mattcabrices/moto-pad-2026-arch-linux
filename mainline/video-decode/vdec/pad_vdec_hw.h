/* SPDX-License-Identifier: GPL-2.0 */
/* The decoder's hardware side. The registers come in through pad_hw_io: the real ones (pad_vdec_mt6835.c) or a model (pad_vdec_fake.c). */
#ifndef PAD_VDEC_HW_H
#define PAD_VDEC_HW_H
#include <linux/types.h>
#include "vcp_layout.h"

struct iommu_domain;
struct module;
struct pad_hw;
struct pad_pools;
struct pad_vdec_buf;
struct vb2_mem_ops;
struct device;

enum { HW_CORE0, HW_CFG, HW_MBOX0, HW_VDECSYS = HW_MBOX0 + VCP_MBOXES, HW_LARB4, HW_BLOCKS };
enum { WIN_BITSTREAM, WIN_WORK, WIN_FRAMES, WINS };

/* Where a kind of buffer may live. Physical and IOMMU address are always the same, so it does not matter who translates. */
struct pad_win { u64 lo, hi; size_t want, chunk; };

struct pad_hw_io {
	u32 (*rd)(void *priv, int block, u32 off);
	void (*wr)(void *priv, int block, u32 off, u32 val);
	long (*smc)(void *priv, u32 fn, u32 a, u32 b);
	int (*bus)(void *priv, bool on);		/* may be NULL. on: before each start, its way to memory. off: after each stop */
	void (*irqs)(void *priv, const int *virq);	/* may be NULL: tells the model which interrupts to raise */
	void *priv;
	struct iommu_domain *dom;			/* NULL: no IOMMU */
	struct pad_win win[WINS];			/* all in the same 4 GiB */
	u64 share;					/* VCP_SHARE_SIZE, taken and mapped by the caller */
	unsigned int timeout_ms;
};

#define VCP_SMC_CONTROL		0x52c
#define VCP_SMC_DAPC		0x52e
#define VCP_RESET_SET		2
#define VCP_RESET_RELEASE	3
/* HW_CORE0 */
#define VCP_RSTN		0x00
#define VCP_GPR1		0x44
#define VCP_GPR2		0x48
#define VCP_GPR5		0x54
#define VCP_READY_TO_STOP	0x34
#define VCP_STATUS		0x70
#define VCP_HALTED		0x3		/* clock off, thread halted; the vendor also waits for a second thread, which this one lacks */
#define VCP_PC			0x80
/* HW_CFG */
#define VCP_GIPC_SET		0x98
#define VCP_GIPC_CLR		0x9c
#define VCP_GIPC_HALT		(1u << 17)	/* stays set until cleared or powered off */
/* mailboxes; VCP_MBOX_CLR is in vcp_layout.h */
#define VCP_MBOX_SET		0x100

struct pad_hw *pad_hw_start(const struct pad_hw_io *io, struct module *owner);
int pad_hw_stop(struct pad_hw *h);	/* < 0: the firmware still runs. Everything it can reach must stay as it is until a restart */

/* pad_vdec_mem.c */
struct pad_pools *pad_pools_create(struct device *dev, struct iommu_domain *dom, const struct pad_win *win);
void pad_pools_put(struct pad_pools *p);	/* freed with the last buffer */
int pad_pools_alloc(struct pad_pools *p, struct pad_vdec_buf *b);
void pad_pools_free(struct pad_pools *p, struct pad_vdec_buf *b);
void *pad_uncached(u64 phys, size_t size);	/* vunmap() it */
int pad_clean(struct device *dev, u64 phys, size_t size);
extern const struct vb2_mem_ops pad_pool_ops;	/* needs dev_get_drvdata(queue->dev) to be the pools */
#endif
