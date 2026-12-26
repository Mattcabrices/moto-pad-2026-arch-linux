/* SPDX-License-Identifier: GPL-2.0 */
/* Take memory at given physical addresses from Linux. Movable pages are moved away; anything else makes it fail. */
#ifndef VCP_MEM_H
#define VCP_MEM_H
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/pfn.h>
#include "vcp_layout.h"

static inline int vcp_take_range(phys_addr_t base, size_t size)
{
	phys_addr_t a;

	for (a = base; a < base + size; a += PAGE_SIZE)
		if (!pfn_valid(PHYS_PFN(a)))
			return -ENXIO;
	return alloc_contig_range(PHYS_PFN(base), PHYS_PFN(base + size), ACR_FLAGS_NONE, GFP_KERNEL | __GFP_NOWARN);
}
#endif
