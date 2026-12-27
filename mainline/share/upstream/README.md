# Patches on their way to mainline Linux

By Matt Cabrices, for the Moto Pad 2026 (MT6835) on
[jimmielin/xt2575-mainline-linux](https://github.com/jimmielin/xt2575-mainline-linux). Written with Claude (Anthropic); each patch says so.

**None of this would run without the MT6835 port by Haipeng Lin ([@jimmielin](https://github.com/jimmielin)).** They also reviewed the IOMMU patches (the steps
and the place of the alias come from that review) and pointed out that the undocumented USB bit cannot go upstream, which led to finding the one setting that matters. The decoder also uses Venkat Yadlapati's fixes for
the VCP mailbox driver.

Only `iommu-fix/` has been sent to the kernel mailing lists so far. Status of 2026-12-27:

| Folder | What it is | Status |
|---|---|---|
| `iommu-fix/` | A use-after-free in mainline's MediaTek IOMMU driver | **Sent to the kernel mailing lists on 2026-12-26 (v1, `0001-*`).** Waiting for review. The `v2-*` files are the next version, not sent yet: also drops the references if the probe fails, and fixes a second use-after-free, of the page table's owner. Tested in an emulator with KASAN, and runs on the tablet since 2026-12-27 |
| `usb-dts/` | The USB stall fix: one line, `mediatek,pre-emphasis = <3>` | For the tablet's board file, on top of jimmielin's tree without its patches 0296 to 0298 |
| `usb/` | A new property for the receiver squelch threshold | **Held back.** Pre-emphasis alone fixes the stall, so there is no proof yet that a board needs this |
| `vdec-rfc/` | The hardware video decoder, 11 patches and a cover letter | Runs on the tablet: 511 of 656 official test streams exact, the rest is explained in the cover letter. Since 2026-12-27 it also tells players when only the visible part of the picture changes, and what Gemini 4 Neon found in a review of the driver is fixed. A draft for discussion, not signed off yet; needs the MT6835 basics in mainline first |
| `iommu-walk/` | A second bug in mainline's MediaTek IOMMU driver: a page table is freed while the hardware may still walk it, since 2021 | Found by Gemini 4 Neon on 2026-12-27. Shown in an emulator with KASAN, and gone there with the patch. Runs on the tablet since 2026-12-27, where no fault from this bug was ever seen. Not sent, not signed off |
| `iommu-rfc-v4/` | Keeps the hypervisor's copy of the display and video page table current, 3 patches and a cover letter | Runs on the tablet, the fourth version since 2026-12-27: it also updates the copy before a table is freed and keeps other devices out of the co-processor's addresses. Tested in emulators as well, one of them with the hypervisor's own code. A draft for discussion, not signed off yet. Read `../../video-decode/README.md` before using it: a wrong combination loses the display |
| `usb-typec/` | Charging current flips between 1.5 and 3 A on a wall charger | Found on 2026-12-27. A one-patch fix passes in an emulator (second version, the first could put off a lower limit for too long); runs on the tablet, but not tried with the wall charger yet; not sent, not signed off |
| `iommu-rfc-v2/` | The version before | Kept because it is linked from the discussion |

**USB, each setting alone** (device mode, USB Ethernet, checksums compared; one tablet, one cable, one PC):

| Setting | Result |
|---|---|
| pre-emphasis 3, squelch at mainline's 2 | works, 12 GiB each way at once |
| pre-emphasis 3 and squelch 5 | works, 12 GiB each way at once |
| squelch 5 only | stalls at once |
