# USB-C: the charging current flips between 1.5 and 3 A

Seen on 2026-12-27 on the Moto Pad 2026 (MT6835), Linux 7.4, with a wall charger that supports USB Power Delivery (PD).

**What happens.** The tablet does not do PD yet (`pd-disable` in its devicetree), so it takes the current that the charger advertises on the CC
pin. About every 170 ms, the pin says 1.5 A for about 1 ms and then 3 A again. The kernel follows each time:

```
[ 1444.965071] CC1: 5 -> 4, CC2: 0 -> 0 [state SNK_READY, polarity 0, connected]
[ 1444.965075] Setting voltage/current limit 5000 mV 1500 mA
[ 1444.966213] CC1: 4 -> 5, CC2: 0 -> 0 [state SNK_READY, polarity 0, connected]
[ 1444.966217] Setting voltage/current limit 5000 mV 3000 mA
```

**Why, most likely.** A PD 3.x charger switches to 1.5 A while it sends a message, and it keeps offering its voltages because nobody answers.
The USB Type-C specification lets a sink wait 10 to 20 ms (tRpValueChange) before it believes such a change. Mainline's `tcpm.c` does not wait.

**Effect.** The limit in the charger chip is rewritten about 12 times a second. The tablet did run from this charger. Whether the battery charges
more slowly is not measured yet: it was at 75 %, where our 4.2 V limit already stops the charging.

**The fix** (`0001-*.patch`, for the USB development tree; not sent, not signed off). The kernel waits 15 ms, and only follows if the value is
still there and differs from the limit in use. No fix for this was found among the recent patches for `tcpm.c` on linux-usb (2026-12-27).

**Tests**, in an emulator with KASAN and lockdep, with a pretend port controller (`test/fake_tcpc.c`):

| | Before | With the fix |
|---|---|---|
| 20 dips of 1 ms | 40 changes of the limit | none |
| 300 ms of flapping, then 1.5 A | 101 changes | 1 change |
| A lasting change | at once | after 15 to 16 ms |
| 200 lasting changes, 30 ms each | all followed | all followed |
| Unplugged, or driver removed, right after a change | fine | fine |

Not tested on the tablet yet: `tcpm.c` is built into its kernel, so that needs a new boot image.
