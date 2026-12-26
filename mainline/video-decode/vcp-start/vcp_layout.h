/* SPDX-License-Identifier: GPL-2.0 */
/* Fixed facts about the MT6835 video co-processor (VCP). Plain C, so test.c can check it on a PC.
 * Sources: Lenovo's device tree (vcp@1ec00000), MediaTek's vcp_helper.c and vcp.h, and the words read from the tablet. */
#ifndef VCP_LAYOUT_H
#define VCP_LAYOUT_H

#define VCP_SRAM		0x1ea00000UL
#define VCP_CORE0		0x1ec30000UL
#define VCP_CFG			0x1ec24000UL
#define VCP_IMAGE		0xbeb00000UL	/* me_vcp_reserved, filled by the bootloader */
#define VCP_LOADER_SIZE		0x2000
#define VCP_HEADER_IMAGE	0x48		/* the bootloader writes VCP_IMAGE here */
#define VCP_HEADER_END		0x54		/* the first instruction jumps here; the bootloader fills in 0x4 to 0x53 */
#define VCP_COPY_SIZE		0x600000	/* the rest is the secure dump area: not read */
#define VCP_FW_IOVA		0x106c00000ULL	/* where the firmware's own header says it lives */
/* The shared buffer's window: IOMMU domain 7 in Lenovo's mt6835_multi_dom, and in the firmware's own list of windows. Not at its very bottom: the
 * firmware makes a protection region of what lies below the buffer, and switches it on even if it is empty. */
#define VCP_SHARE_LO		0x1e0400000ULL
#define VCP_SHARE_HI		0x1f0000000ULL
#define VCP_SHARE_SIZE		0x400000
#define VCP_TCM_SIZE		0x20000		/* the ready message carries this */
#define VCP_MBOXES		5

/* SRAM words 1 to 7: loader, firmware, DRAM image (start and size), DRAM backup. Bits 32 and up sit in the low nibble. */
static const unsigned int vcp_region[7] = {
	0x06c00001, 0x00002000, 0x06c02001, 0x0001f200, 0x06e00001, 0x00130f70, 0x06f31001 };

static inline unsigned long long vcp_unpack(unsigned int v)
{
	return (v & ~0xfULL) | ((unsigned long long)(v & 0xf) << 32);
}

static inline unsigned int vcp_pack(unsigned long long a)
{
	return (unsigned int)(a | ((a >> 32) & 0xf));
}

static const unsigned long vcp_mbox_base[VCP_MBOXES] = { 0x1ecfb000, 0x1ecfc000, 0x1ecfd000, 0x1ecfe000, 0x1ecff000 };
#define VCP_MBOX_CLR		0x10c		/* read: pending, write 1: clear */

struct vcp_pin { unsigned char id, mbox, words, send; };
static const struct vcp_pin vcp_pins[] = {	/* send-table, then recv-table */
	{ 0, 0, 18, 1 }, { 2, 1, 2, 1 }, { 3, 1, 1, 1 }, { 12, 2, 18, 1 }, { 14, 2, 4, 1 }, { 16, 3, 2, 1 }, { 17, 3, 1, 1 },
	{ 18, 3, 6, 1 }, { 19, 3, 2, 1 }, { 24, 4, 4, 1 },
	{ 1, 0, 18, 0 }, { 2, 1, 1, 0 }, { 4, 1, 10, 0 }, { 5, 1, 1, 0 }, { 6, 1, 2, 0 }, { 13, 2, 18, 0 }, { 15, 2, 4, 0 },
	{ 16, 3, 1, 0 }, { 20, 3, 10, 0 }, { 21, 3, 6, 0 }, { 22, 3, 1, 0 }, { 23, 3, 2, 0 }, { 25, 4, 4, 0 } };
#define VCP_READY_0		5
#define VCP_READY_1		22

/* Bit in the mailbox's pending register; the message starts at word 2 * bit (each bit covers 64 bits). -1: no such pin. */
static inline int vcp_pin_bit(int id, int send, int *mbox)
{
	int m = -1, bit = 0;
	unsigned int i;

	for (i = 0; i < sizeof(vcp_pins) / sizeof(vcp_pins[0]); i++)
		if (vcp_pins[i].id == id && vcp_pins[i].send == send)
			m = vcp_pins[i].mbox;
	if (m < 0)
		return -1;
	for (i = 0; i < sizeof(vcp_pins) / sizeof(vcp_pins[0]); i++) {
		if (vcp_pins[i].mbox != m)
			continue;
		if (vcp_pins[i].id == id && vcp_pins[i].send == send) {
			*mbox = m;
			return bit;
		}
		bit += (vcp_pins[i].words + 1) / 2;
	}
	return -1;
}
#endif
