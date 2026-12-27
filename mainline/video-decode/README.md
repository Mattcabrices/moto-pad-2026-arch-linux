# Hardware video decoding on mainline Linux (MT6835, Moto Pad 2026)

A V4L2 driver for the tablet's video decoder, for the mainline port at
[jimmielin/xt2575-mainline-linux](https://github.com/jimmielin/xt2575-mainline-linux). It gives programs a standard stateful decoder at
`/dev/videoN`. The decoder is run by firmware on a small co-processor (the VCP). The bootloader has already loaded that firmware; the driver starts it
and talks to it. No firmware is included here and none is needed.

**Experimental.** It has run on one tablet, an XT2575-4, since 2026-12-26. Written with a lot of help from Claude Code, checked by comparing decoded
pictures with software decoding, and not reviewed by a kernel maintainer.

## Two versions

| | Where | State |
|---|---|---|
| **New, written for mainline** | `../share/upstream/vdec-rfc/`, 11 draft patches and a cover letter | Runs on the tablet since 2026-12-26 evening. This one is meant to go into Linux |
| First version | `vdec/`, `vcp-start/`, `iommu/` | Works, but is a driver of its own beside the kernel's. Kept until the new one has run for longer |

The new version uses what the kernel already has: the co-processor is a `remoteproc` with the existing VCP mailbox driver, memory goes through the normal IOMMU driver, and
the decoder is an ordinary platform driver, `mtk-vcp-vdec`, set up from the device tree. It does not reserve 276 MiB. mpv and Firefox work with both.

To build it, take the port at `96ac02f92f0c` and apply, in this order:
1. `../share/upstream/iommu-rfc-v3/` (2 patches: the hypervisor's copy of the page table; v3 updates it in steps of 256 MiB and leaves the devicetree alone)
2. `mailbox: mtk-vcp-mailbox` fixes by Venkat Yadlapati (4 patches, patchwork series 1241711)
3. `../share/upstream/iommu-fix/` (1 patch: **a fix for a use-after-free in mainline's own MediaTek IOMMU driver**, which reloading the decoder runs into)
4. `media: v4l2: Add the MediaTek MT21S tiled NV12 format` (patch 1 of patchwork series 1241797)
5. `../share/upstream/vdec-rfc/`

Then add the alias `mtksmmu0 = "/soc/iommu@1e802000";` to `/aliases`, but only in the devicetree that the bootloader gets (`dtbo/sycamore-lk.dtso` in jimmielin's
repository), not in the kernel's own. **Only with a kernel that has step 1:** any other one loses the display. A kernel started with kexec would write another
page table address, and then the hypervisor halts the tablet.

Load `mtk-vcp-mailbox`, `mtk_vcp` and `mtk-vcp-vdec` before the tablet sleeps for the first time after a start; otherwise the co-processor's firmware does not start until
the next restart. `../share/vdec-boot/` does it at startup: a systemd service, and a script that expects the three modules and `../kit/vdec-test/load.sh` in
`/usr/local/lib/pad-vdec/<kernel>/`. If the tablet ever crashes while loading the decoder, the next start leaves it out.

Checked on the tablet, frame by frame against software decoding: H.264, HEVC and VP9 at 1080p, four videos at once, five times sleep, reloading, players killed in the
middle; seeking and size changes within a stream; v4l2-compliance with its streaming tests, 55 of 55 for each of the three; through mpv's path also with B frames in the
right order. One hour with three decoders at once: 1231 videos, no error. MPEG-4 and H.263 play with only rounding differences. Not checked: long sleep.
Fixed on 2026-12-27: if only the visible part of the picture changed within a stream, players were not told and showed the wrong part. The driver now reads that from the headers
itself, for H.264, HEVC and VP9. That also ends the 8 missing lines when an HEVC stream went from 1080p to 720p.
The PC tests are `../83-check-upstream-vdec.sh` and `upstream-test/`, those for the tablet `upstream-test/hw-test.sh`. Its `features` part
adds 33 less common streams (interlaced, many slices, lossless, hidden frames and so on): every frame exact. Formats the chip cannot decode end cleanly.

The official conformance streams (`upstream-test/conformance.py`, 2026-12-26):

| | streams | exact | other profile, refused | ends with an error | wrong, no error |
|---|---|---|---|---|---|
| H.264 | 204 | 170 | 25 | 5 | 4 |
| HEVC | 147 | 120 | 11 | 8 | 8 |
| VP9 | 305 | 221 | 2 | 82 | 0 |

Most errors are sizes that the chip does not have (28 under 16 pixels, about 30 too large) and 26 VP9 streams that change the frame size in a way the driver cannot
pass on. The wrong ones are listed in `../share/upstream/vdec-rfc/0000-cover-letter.txt`. They found three bugs in the driver, all fixed: VP9 in 4:2:2 and 4:4:4 and 24 of those 26 streams
gave wrong pictures without an error, and two H.264 streams with slice groups never ended, because the firmware kept every frame buffer. The driver also reads odd VP9 sizes itself now, which the firmware rounds up, and looks at the H.264 headers: it refuses slice groups, SP slices and monochrome, which came out wrong, and adds the offset of the visible part.

The rest of this page describes the first version.

## What works

| | |
|---|---|
| H.264, HEVC, VP9 | 8 bit, up to 2560x1440, landscape or portrait. Pictures were bit for bit the same as from software decoding |
| MPEG-4, H.263 | offered by the firmware (to 2048x1088 and 1408x1152) |
| mpv | 1080p30 and 1080p60 without dropped frames; seeking, loops and playlists |
| Firefox | H.264, HEVC and VP9, YouTube included (as VP9). 1080p30 drops a few frames at the start, 1080p60 10 to 20 % throughout. Software decoding drops as many: that is the drawing, not the decoder |
| Several videos at once | yes, until the frame memory is used up; then the next one is decoded in software |

Decoder thread in Firefox, percent of one CPU core, hardware / software: H.264 1080p30 34 / 52, H.264 1080p60 46 / 93, VP9 1080p30 38 / 79.

## What does not

- **No AV1, no 4K, no 10 bit.** The firmware does not offer them. Motorola's own Android has the same limits: its AV1 is a software decoder.
- **Encoding and protected video** are not implemented.
- **The kernel needs a patch**, so a new boot image: `iommu/`. The driver checks and refuses to start without it.
- **Sleep:** the tablet cannot sleep while a video is open. With none open, the firmware stops after 3 seconds and the tablet can sleep: three times 20 to 60 seconds
  of real sleep (s2idle), and the video was still exact after each. Once the driver has been loaded, the co-processor's power stays on during sleep, until the next
  restart: switched off, its firmware does not start again. What that costs in battery has not been measured. Longer sleep is not tested.
- **Not loaded at boot** (the new version is). Load it by hand. It takes 276 MiB of memory while loaded (`frames_mb=` changes the largest part, 192).
- Not tested: hours of continuous use, 1440p60, other variants of the tablet.
- The decoder runs at its lowest clock, 218 MHz.

## Build and load

1. Apply `iommu/0001-*.patch` to the port's kernel (made for, and running on, `96ac02f92f0c`, Linux 7.4), build the images as the port describes, and flash them. Keep your old images:
   they are the way back.
2. On the PC: `./build.sh KERNEL_SOURCE KERNEL_BUILD OUT`, then copy `OUT/modules` to the tablet.
3. On the tablet, as root: `./load.sh check`, then `./load.sh`. `./load.sh off` unloads it.

If a driver of this kind goes wrong the tablet can freeze or restart. Two early test versions did that. Save your work first.

**Players.** FFmpeg's V4L2 decoders need help with this driver, seeking and looping. Three small libraries in `tools/src/` do that; the build line is at the top of each:

| File | For |
|---|---|
| `mtk-v4l2-shim.c` | both: puts frames in order and untiles them |
| `mpv-v4l2-flush.c` | mpv: seeking, loops, falling back to software |
| `ff-v4l2-redirect.c` | Firefox: puts the hardware decoder behind the software one |

Install them in `/usr/local/lib` as `lib<name>.so`, with `config/video/mpv` and `config/firefox/firefox-gpu` in `/usr/local/bin`. Both launchers use the decoder only if it is
loaded. `config/firefox/archpad.cfg` turns AV1 off in Firefox, so that sites send VP9 instead. A video that exists only as AV1 then does not play.

## How it works

- `vdec/pad_vdec_core.c`: the firmware's messages. It is not trusted: it gets small numbers instead of kernel pointers, and a wrong or missing answer stops it.
- `vdec/pad_vdec_v4l2.c`: the `/dev/videoN` side.
- `vdec/pad_vdec_hw.c`, `pad_vdec_mem.c`: mailboxes, power, clocks, start and stop, memory at the addresses the firmware insists on.
- `vdec/pad_vdec_mt6835.c`, `vcp-start/vcp_prepare.h`: registers, secure calls, and the co-processor's way to memory.
- `iommu/`: the co-processor reads memory through a page table that belongs to MediaTek's hypervisor. The hypervisor copies ours, but only if the device tree has an
  alias `mtksmmu0` and only when it is asked after each change. The patch does both. They must go together: with the alias alone the display loses its picture.
- `vcp-start/pad_vcp.c`: a small module that only starts and stops the co-processor. For debugging.

Two things that cost us a crash each: the co-processor's registers may not be read before secure call `0x52e` has opened them, or after it has closed them again;
and its SRAM header has to be checked before a start.

## Tests

They run on a PC, in QEMU, against a pretend firmware that also misbehaves: `../75-check-vcp.sh`, `../76-check-vdec.sh`, `../77-check-v4l2.sh`. They are written for our own
folder layout (WSL, `/build/mainline`; variables `H` and `W`). `76` also compares every structure with the type information in the stock `mtk-vcodec-dec-v1.ko`, which you have
to take from your own tablet.

## License

The kernel code here is GPL-2.0. The three player libraries are MIT, like the rest of this repository. Message layouts and register facts come from MediaTek's
published GPL kernel sources and from the stock module's type information.
