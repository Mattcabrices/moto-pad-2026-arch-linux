# Cameras: drivers, a power fix and what is inside

Moto Pad 2026 (XT2575-4, MT6835), Linux 7.4. **Both cameras deliver complete pictures with the draft drivers here.** There is no camera app support yet.

## Drivers (draft)

[`driver/camera.patch`](driver/camera.patch) is everything in one patch: the driver for both sensors, the CSI-2 receiver (SENINF), the capture engine (CAMSV), the camera clocks, bindings and device tree nodes. It includes the power fix below. It is for jimmielin/xt2575-mainline-linux with the [decoder patches](../upstream/vdec-rfc/) on top.

On one tablet, 2026-12-28 and 29, raw 10-bit at 30 frames/s:

| | Rear | Front |
|---|---|---|
| Size | 3264x2448 | 2592x1944 |
| Frames checked, all complete and different | 20 of 20 | 20 of 20 |
| Still good after sleep | yes | yes |
| `v4l2-compliance`, capture device | 83 of 83 | 83 of 83 |
| `v4l2-compliance`, sensor | 46 of 46, 2 warnings | 46 of 46, 2 warnings |

The warnings are about a crop that can be read but not set; it is fixed.

**Do not leave out the part in `mtk_iommu.c`.** The capture engine only sends 32-bit addresses. Without that part, it writes to addresses that belong to the screen.

- Options: `CONFIG_VIDEO_SC820ACS`, `CONFIG_VIDEO_MEDIATEK_ISP6S`, `CONFIG_COMMON_CLK_MT6835_CAMSYS`.
- `/dev/video*` named `mtk-camsv`: input 0 is the rear camera, input 1 the front one. The pictures are raw Bayer data; nothing here turns them into normal ones.
- [`driver/check-frames.py`](driver/check-frames.py) does the frame check of the table.
- After a sleep before the drivers are loaded, they also need Eric Chan's patch [PM: sleep: core: Skip inactive links when clearing direct_complete](https://patchwork.kernel.org/project/linux-pm/patch/20261211152825.652122-1-ericchancf@google.com/). Without it, the sensors cannot be powered on.

Not done: autofocus of the rear camera, check of the red and blue order, white balance and exposure control, libcamera. Not signed off, and not sent to the kernel lists: the receiver and capture parts build on Venkat Yadlapati's MT6983 camera series, which is still under review, so they wait for its next version.

Credits: the MT6835 port is by Haipeng Lin ([@jimmielin](https://github.com/jimmielin)). The receiver and capture drivers are based on Venkat Yadlapati's MT6983 series, the MT8365 CAMSV driver by Julien Stephan and others at BayLibre, and the MT8188 series posted by MediaTek. The sensor settings come from MediaTek's GPL drivers for this tablet. By Matt Cabrices, written with Claude (Anthropic).

## Fix: VIO28 is on at 2.8 V, it should be 1.2 V

VIO28 of the MT6377 is the core supply (DVDD) of both camera sensors. The stock device tree fixes it at 1.2 V. The mainline port does not describe it, so the kernel leaves it as it finds it: on, at 2.8 V, all the time.

[`0001-dts-vio28-1v2.patch`](0001-dts-vio28-1v2.patch) describes it at 1.2 V. It is for the port's board file (jimmielin/xt2575-mainline-linux).

On one tablet with the patch, 2026-12-28: 1.2 V is set 0.11 s after the kernel starts, and the output is switched off at 32 s because nothing uses it. Both sensors still answer. Whether the time at 2.8 V harmed the picture is not known.

To check a tablet: MT6377 register `0x1dcf` bit 0 is the enable, `0x1fa5` the voltage (0 = 1.2 V, 9 = 2.8 V).

## Sensors in this tablet

| | Rear | Front |
|---|---|---|
| Sensor | SmartSens SC820ACS | SmartSens SC520CS |
| ID (registers 0x3107, 0x3108) | 0xd154 | 0xee4b |
| I2C | i2c8 (GPIO143, 144), address 0x36 | i2c4 (GPIO135, 136), address 0x36 |
| Reset | GPIO26 | GPIO27 |
| Clock, 24 MHz | GPIO89 (CMMCLK1) | GPIO90 (CMMCLK2) |

Other tablets may differ. The stock driver also knows, rear: OV13B10, GC13A0, GC08A8; front: SC820CS, GC05A2, GC08A8.

Supplies, shared by both: VAUD18 at 1.8 V (I/O), VIO28 at 1.2 V (core), VFP at 2.8 V (analog). VIBR at 2.8 V feeds the rear autofocus. Stock order for these two sensors: reset low, I/O, core, analog, clock, reset high.

## camid.c

The test module that read the IDs. It switches VIO28 off, sets 1.2 V, powers the sensors, only reads from them, and puts everything back. It is written for this tablet only: do not load it on another device. It always ends with "Operation canceled", so that it never stays loaded; the result is in `dmesg`. `power=0` only switches VIO28 off, `power=1` also reads the IDs. With the patch applied, build it with `-DVIO28_NAME=\"vio28\"`.
