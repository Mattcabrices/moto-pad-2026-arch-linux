// SPDX-License-Identifier: GPL-2.0
/*
 * Memory for the decoder. The firmware expects each kind of buffer in its own address window. Every buffer is physical memory at the very address
 * the firmware is given, also mapped one to one in the IOMMU. Taken from Linux in chunks when the driver starts, handed out from pools.
 * The decoder hardware uses Linux's table; the firmware itself sees only what the hypervisor copies from it (vcp-start/vcp_prepare.h), and that
 * needs an IOMMU driver that tells the hypervisor about every mapping. Without it the start is refused.
 */
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/genalloc.h>
#include <linux/iommu.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <media/videobuf2-memops.h>
#include "pad_vdec.h"
#include "pad_vdec_hw.h"
#include "vcp_mem.h"

#define CHUNKS 32

struct pad_pools {
	struct kref ref;			/* the driver, and one for every buffer */
	struct device *dev;
	struct iommu_domain *dom;
	struct gen_pool *pool[WINS];
	struct { u64 phys; size_t size; bool mapped; } chunk[CHUNKS];
	int chunks;
};

struct buf {
	struct pad_pools *p;
	int win;
	dma_addr_t addr;			/* physical and for the decoder */
	size_t size;
	void *va;
	refcount_t ref;
	struct vb2_vmarea_handler handler;
};

struct attach { struct sg_table sgt; enum dma_data_direction dir; };

void *pad_uncached(u64 phys, size_t size)
{
	unsigned int i, n = PAGE_ALIGN(size) >> PAGE_SHIFT;
	struct page **pages = kvmalloc_array(n, sizeof(*pages), GFP_KERNEL);
	void *va;

	if (!pages)
		return NULL;
	for (i = 0; i < n; i++)
		pages[i] = pfn_to_page(PHYS_PFN(phys) + i);
	va = vmap(pages, n, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	kvfree(pages);
	return va;
}

/* Zero it, and leave nothing of it in the CPU's caches. */
int pad_clean(struct device *dev, u64 phys, size_t size)
{
	dma_addr_t a;

	memset(phys_to_virt(phys), 0, size);
	a = dma_map_single(dev, phys_to_virt(phys), size, DMA_BIDIRECTIONAL);
	if (dma_mapping_error(dev, a))
		return -ENOMEM;
	dma_unmap_single(dev, a, size, DMA_BIDIRECTIONAL);
	return a == phys ? 0 : -EIO;
}

static void release(struct kref *ref)
{
	struct pad_pools *p = container_of(ref, struct pad_pools, ref);
	int i;

	for (i = 0; i < WINS; i++)
		if (p->pool[i])
			gen_pool_destroy(p->pool[i]);
	for (i = 0; i < p->chunks; i++) {
		if (p->chunk[i].mapped)
			iommu_unmap(p->dom, p->chunk[i].phys, p->chunk[i].size);
		free_contig_range(PHYS_PFN(p->chunk[i].phys), p->chunk[i].size >> PAGE_SHIFT);
	}
	put_device(p->dev);
	kfree(p);
}

void pad_pools_put(struct pad_pools *p)
{
	kref_put(&p->ref, release);
}

static int add_chunk(struct pad_pools *p, int win, u64 a, size_t size)
{
	int ret = vcp_take_range(a, size), n = p->chunks;
	u64 o;

	if (ret)
		return ret;
	p->chunk[n].phys = a;
	p->chunk[n].size = size;
	p->chunks++;				/* release() gives it back from here on */
	if (p->dom) {
		for (o = 0; o < size; o += PAGE_SIZE)
			if (iommu_iova_to_phys(p->dom, a + o))
				return -EEXIST;
		ret = iommu_map(p->dom, a, a, size, IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
		if (ret)
			return ret;
		p->chunk[n].mapped = true;
	}
	return gen_pool_add_virt(p->pool[win], a, a, size, -1);
}

struct pad_pools *pad_pools_create(struct device *dev, struct iommu_domain *dom, const struct pad_win *win)
{
	struct pad_pools *p = kzalloc(sizeof(*p), GFP_KERNEL);
	int i, ret = -ENOMEM;

	if (!p)
		return ERR_PTR(-ENOMEM);
	kref_init(&p->ref);
	p->dev = get_device(dev);
	p->dom = dom;
	for (i = 0; i < WINS; i++) {
		size_t got = 0;
		u64 a;

		p->pool[i] = gen_pool_create(PAGE_SHIFT, -1);
		if (!p->pool[i])
			goto err;
		gen_pool_set_algo(p->pool[i], gen_pool_best_fit, NULL);
		for (a = win[i].lo; a + win[i].chunk <= win[i].hi && got < win[i].want && p->chunks < CHUNKS; a += win[i].chunk) {
			ret = add_chunk(p, i, a, win[i].chunk);
			if (!ret)
				got += win[i].chunk;
			else if (ret != -EBUSY && ret != -ENXIO && ret != -ENOMEM && ret != -EINTR)
				goto err;
			if (fatal_signal_pending(current)) {
				ret = -EINTR;
				goto err;
			}
		}
		pr_info("pad-vdec: buffer area %d: %zu of %zu MiB\n", i, got >> 20, win[i].want >> 20);
		ret = -ENOMEM;
		if (got < win[i].want)
			goto err;
	}
	return p;
err:
	pad_pools_put(p);
	return ERR_PTR(ret);
}

int pad_pools_alloc(struct pad_pools *p, struct pad_vdec_buf *b)
{
	struct gen_pool *g = p->pool[b->type == VDEC_MEM_SW ? WIN_WORK : WIN_FRAMES];

	b->iova = gen_pool_alloc(g, b->size);
	if (!b->iova)
		return -ENOMEM;
	if (pad_clean(p->dev, b->iova, b->size)) {
		gen_pool_free(g, b->iova, b->size);
		return -ENOMEM;
	}
	kref_get(&p->ref);
	return 0;
}

void pad_pools_free(struct pad_pools *p, struct pad_vdec_buf *b)
{
	gen_pool_free(p->pool[b->type == VDEC_MEM_SW ? WIN_WORK : WIN_FRAMES], b->iova, b->size);
	pad_pools_put(p);
}

/* ---- buffers of the video queues; as videobuf2-dma-contig, but from the pools ---- */

static void buf_put(void *priv)
{
	struct buf *b = priv;

	if (!refcount_dec_and_test(&b->ref))
		return;
	vunmap(b->va);
	gen_pool_free(b->p->pool[b->win], b->addr, b->size);
	pad_pools_put(b->p);
	kfree(b);
}

static void *buf_alloc(struct vb2_buffer *vb, struct device *dev, unsigned long size)
{
	struct pad_pools *p = dev_get_drvdata(dev);
	struct buf *b = kzalloc(sizeof(*b), GFP_KERNEL);

	if (!b)
		return ERR_PTR(-ENOMEM);
	b->p = p;
	b->win = V4L2_TYPE_IS_OUTPUT(vb->type) ? WIN_BITSTREAM : WIN_FRAMES;
	b->size = PAGE_ALIGN(size);
	b->addr = gen_pool_alloc(p->pool[b->win], b->size);
	if (!b->addr) {
		kfree(b);
		return ERR_PTR(-ENOMEM);
	}
	if (pad_clean(p->dev, b->addr, b->size)) {
		gen_pool_free(p->pool[b->win], b->addr, b->size);
		kfree(b);
		return ERR_PTR(-ENOMEM);
	}
	kref_get(&p->ref);
	refcount_set(&b->ref, 1);
	b->handler = (struct vb2_vmarea_handler){ &b->ref, buf_put, b };
	return b;
}

static void *buf_vaddr(struct vb2_buffer *vb, void *priv)
{
	struct buf *b = priv;

	if (!b->va)
		b->va = pad_uncached(b->addr, b->size);
	return b->va;
}

static void *buf_cookie(struct vb2_buffer *vb, void *priv) { return &((struct buf *)priv)->addr; }
static unsigned int buf_users(void *priv) { return refcount_read(&((struct buf *)priv)->ref); }

static int buf_mmap(void *priv, struct vm_area_struct *vma)
{
	unsigned long len = vma->vm_end - vma->vm_start, off = vma->vm_pgoff << PAGE_SHIFT;
	struct buf *b = priv;
	int ret;

	if (vma->vm_pgoff > b->size >> PAGE_SHIFT || len > b->size - off)
		return -EINVAL;
	ret = remap_pfn_range(vma, vma->vm_start, PHYS_PFN(b->addr) + vma->vm_pgoff, len, pgprot_writecombine(vma->vm_page_prot));
	if (ret)
		return ret;
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_private_data = &b->handler;
	vma->vm_ops = &vb2_common_vm_ops;
	vma->vm_ops->open(vma);
	return 0;
}

static int dbuf_attach(struct dma_buf *d, struct dma_buf_attachment *att)
{
	struct attach *a = kzalloc(sizeof(*a), GFP_KERNEL);
	struct buf *b = d->priv;

	if (!a)
		return -ENOMEM;
	if (sg_alloc_table(&a->sgt, 1, GFP_KERNEL)) {
		kfree(a);
		return -ENOMEM;
	}
	sg_set_page(a->sgt.sgl, pfn_to_page(PHYS_PFN(b->addr)), b->size, 0);
	a->dir = DMA_NONE;
	att->priv = a;
	return 0;
}

static void dbuf_unmap_now(struct dma_buf_attachment *att, struct attach *a)
{
	if (a->dir != DMA_NONE)
		dma_unmap_sgtable(att->dev, &a->sgt, a->dir, DMA_ATTR_SKIP_CPU_SYNC);
	a->dir = DMA_NONE;
}

static void dbuf_detach(struct dma_buf *d, struct dma_buf_attachment *att)
{
	struct attach *a = att->priv;

	dbuf_unmap_now(att, a);
	sg_free_table(&a->sgt);
	kfree(a);
}

static struct sg_table *dbuf_map(struct dma_buf_attachment *att, enum dma_data_direction dir)
{
	struct attach *a = att->priv;

	if (a->dir == dir)
		return &a->sgt;
	dbuf_unmap_now(att, a);
	if (dma_map_sgtable(att->dev, &a->sgt, dir, DMA_ATTR_SKIP_CPU_SYNC))	/* never in a cache */
		return ERR_PTR(-EIO);
	a->dir = dir;
	return &a->sgt;
}

static void dbuf_unmap(struct dma_buf_attachment *att, struct sg_table *t, enum dma_data_direction dir) { }
static void dbuf_release(struct dma_buf *d) { buf_put(d->priv); }
static int dbuf_mmap(struct dma_buf *d, struct vm_area_struct *vma) { return buf_mmap(d->priv, vma); }

static int dbuf_vmap(struct dma_buf *d, struct iosys_map *map)
{
	void *va = buf_vaddr(NULL, d->priv);

	if (!va)
		return -ENOMEM;
	iosys_map_set_vaddr(map, va);
	return 0;
}

static const struct dma_buf_ops dbuf_ops = {
	.attach = dbuf_attach, .detach = dbuf_detach, .map_dma_buf = dbuf_map, .unmap_dma_buf = dbuf_unmap,
	.release = dbuf_release, .mmap = dbuf_mmap, .vmap = dbuf_vmap,
};

static struct dma_buf *buf_export(struct vb2_buffer *vb, void *priv, unsigned long flags)
{
	DEFINE_DMA_BUF_EXPORT_INFO(e);
	struct buf *b = priv;
	struct dma_buf *d;

	e.ops = &dbuf_ops;
	e.size = b->size;
	e.flags = flags;
	e.priv = b;
	d = dma_buf_export(&e);
	if (IS_ERR(d))
		return NULL;
	refcount_inc(&b->ref);
	return d;
}

const struct vb2_mem_ops pad_pool_ops = {
	.alloc = buf_alloc, .put = buf_put, .get_dmabuf = buf_export, .vaddr = buf_vaddr, .cookie = buf_cookie,
	.num_users = buf_users, .mmap = buf_mmap,
};
