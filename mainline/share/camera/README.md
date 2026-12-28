# Cameras: a power fix and what is inside

Moto Pad 2026 (XT2575-4, MT6835), Linux 7.4. **The cameras do not work yet.** This is a fix for their power supply and the facts a driver needs.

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

Still missing: camera clocks, the CSI receiver (SENINF), sensor drivers and the device tree nodes.

## camid.c

The test module that read the IDs. It switches VIO28 off, sets 1.2 V, powers the sensors, only reads from them, and puts everything back. It is written for this tablet only: do not load it on another device. It always ends with "Operation canceled", so that it never stays loaded; the result is in `dmesg`. `power=0` only switches VIO28 off, `power=1` also reads the IDs. With the patch applied, build it with `-DVIO28_NAME=\"vio28\"`.
