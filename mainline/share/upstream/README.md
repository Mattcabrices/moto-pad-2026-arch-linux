# Patches on their way to mainline Linux

By Matt Cabrices, for the Moto Pad 2026 (MT6835) on
[jimmielin/xt2575-mainline-linux](https://github.com/jimmielin/xt2575-mainline-linux). Written with Claude (Anthropic); each patch says so.

**None of this would run without the MT6835 port by Haipeng Lin ([@jimmielin](https://github.com/jimmielin)).** They also reviewed the IOMMU patches (the steps
and the place of the alias come from that review) and pointed out that the undocumented USB bit cannot go upstream, which led to finding the one setting that matters. The decoder also uses Venkat Yadlapati's fixes for
the VCP mailbox driver.

`iommu-fix/` (version 1), `bluetooth-l2cap/` and `usb-typec/` (version 1) have been sent to the kernel mailing lists so far. Status of 2026-12-29 (nothing accepted yet, all waiting for review):

| Folder | What it is | Status |
|---|---|---|
| `iommu-fix/` | Three use-after-frees in mainline's MediaTek IOMMU driver | **Sent to the kernel mailing lists on 2026-12-26 (v1, `0001-*`).** Waiting for review; Haipeng Lin tested version 1 and gave a Tested-by. The `v2-*` files are the next version, not sent and not signed off yet: four patches. They also drop the references if the probe fails, flush the TLB while the IOMMU is still powered but has no user any more, flush table walks before a page table is freed (missing since 2021; both found by Gemini 4 Neon), and fix a use-after-free of the page table's owner. Tested in an emulator with KASAN. All four run on the tablet since 2026-12-27. Patches 1, 3 and 4 also had a test of their own there; the bugs themselves, and what patch 2 changes, were only seen in the emulator. Of the open patches by others for this driver, version 1 applies next to MT6983, MT6797 and the resume flag; version 2 needs a small merge by hand with MT6983 (15085275), which also reads the removed `m4u_dom` (use `ttbr`) |
| `iommu-banks/` | Kernel warnings when mainline's MediaTek IOMMU driver is unbound on chips where some banks are not used (MT8195) | One line, there since 2022. Found on 2026-12-27 by Gemini 4 Neon. Shown in an emulator, not on an MT8195; the tablet has one bank and is not affected. Not sent, not signed off |
| `bluetooth-l2cap/` | Three bugs in how Linux puts received Bluetooth data together: a use-after-free during disconnect, and very long frames that get lost | **Sent to the Bluetooth and kernel mailing lists on 2026-12-27 (v1, `0001` to `0003`).** Waiting for review. The `v2-*` files are the same code with shorter titles, because the automatic check there found two titles too long; not sent. Found by Gemini 4 Neon. Tested in an emulator and on the tablet with a pretend controller, and BlueZ's own test suites pass. On 2026-12-28 also tested in emulators together with 11 open patches by others for the same subsystem (Lee Jones' series of nine, version 3, and two by Zong Cao): all apply, all 737 BlueZ tests pass, and all three bugs are still there without ours. Not specific to this tablet |
| `usb-dts/` | The USB stall fix: one line, `mediatek,pre-emphasis = <3>` | For the tablet's board file, on top of jimmielin's tree without its patches 0296 to 0298 |
| `usb/` | A new property for the receiver squelch threshold | **Held back.** Pre-emphasis alone fixes the stall, so there is no proof yet that a board needs this |
| `vdec-rfc/` | The hardware video decoder, 11 patches and a cover letter | Runs on the tablet: 511 of 656 official test streams exact, the rest is explained in the cover letter. Since 2026-12-27 it also tells players when only the visible part of the picture changes, and what Gemini 4 Neon found in a review of the driver is fixed. A draft for discussion, not signed off yet; needs the MT6835 basics in mainline first. Newest change (2026-12-27): closing a video no longer hangs if the firmware never stops sending requests (shown in the emulator only); with it, the tablet gives the same results as before in all video tests |
| `iommu-rfc-v4/` | Keeps the hypervisor's copy of the display and video page table current, 3 patches and a cover letter | Runs on the tablet, the fourth version since 2026-12-27: it also updates the copy before a table is freed and keeps other devices out of the co-processor's addresses. Tested in emulators as well, one of them with the hypervisor's own code. A draft for discussion, not signed off yet. Read `../../video-decode/README.md` before using it: a wrong combination loses the display |
| `usb-typec/` | Charging current flips between 1.5 and 3 A on a wall charger | Found on 2026-12-27. A one-patch fix passes in an emulator (third version: the first could put off a lower limit for too long, the second could take a higher one that lasted only for a moment). It works on the tablet with a laptop's PD charger: 102 changes on the pins, the limit was set once; [sent to the USB list](https://patchwork.kernel.org/project/linux-usb/patch/20261227-usb-tcpm-stable-rp-v1-1-ccfda9897a68@gmail.com/) on 2026-12-27. The automatic review there found four small problems; a draft of version 2 fixes them, and runs on the tablet since 2026-12-28 |
| `iommu-rfc-v2/` | The version before | Kept because it is linked from the discussion |

**USB, each setting alone** (device mode, USB Ethernet, checksums compared; one tablet, one cable, one PC):

| Setting | Result |
|---|---|
| pre-emphasis 3, squelch at mainline's 2 | works, 12 GiB each way at once |
| pre-emphasis 3 and squelch 5 | works, 12 GiB each way at once |
| squelch 5 only | stalls at once |
