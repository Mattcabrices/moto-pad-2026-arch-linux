// SPDX-License-Identifier: GPL-2.0
/* On a PC: cc -Wall -o t test.c && ./t */
#include <assert.h>
#include <stdio.h>
#include "vcp_layout.h"
int main(void)
{
	int m, i, s;
	assert(vcp_unpack(vcp_region[0]) == VCP_FW_IOVA && vcp_unpack(vcp_region[2]) == VCP_FW_IOVA + 0x2000);
	assert(vcp_unpack(vcp_region[4]) == VCP_FW_IOVA + 0x200000);
	assert(vcp_unpack(vcp_region[6]) + vcp_region[5] <= VCP_FW_IOVA + VCP_COPY_SIZE);	/* image and backup fit */
	assert(!(VCP_SHARE_LO % VCP_SHARE_SIZE) && VCP_SHARE_LO > 0x1e0000000ULL && VCP_SHARE_HI == 0x1f0000000ULL);
	assert(vcp_pack(0x150400000ULL) == 0x50400001 && vcp_unpack(vcp_pack(0x15fc00000ULL)) == 0x15fc00000ULL);
	assert(vcp_pin_bit(5, 0, &m) == 8 && m == 1);
	assert(vcp_pin_bit(22, 0, &m) == 15 && m == 3);
	assert(vcp_pin_bit(0, 1, &m) == 0 && m == 0 && vcp_pin_bit(1, 0, &m) == 9 && m == 0);
	assert(vcp_pin_bit(5, 1, &m) == -1);
	for (s = 0; s < 2; s++) for (i = 0; i < 26; i++) assert(vcp_pin_bit(i, s, &m) < 32);
	puts("layout ok");
}
