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

**Effect.** The limit in the charger chip is rewritten about 12 times a second. The tablet did run from this charger. The battery does charge meanwhile: with
+1.3 A at 70 %, less as it comes near our 4.2 V limit. Whether it would charge faster without the flipping is not known.

**The fix** (`0001-*.patch`, for the USB development tree; [sent](https://patchwork.kernel.org/project/linux-usb/patch/20261227-usb-tcpm-stable-rp-v1-1-ccfda9897a68@gmail.com/) on 2026-12-27). The kernel waits 15 ms, and only follows if the advertised
current is still different from the limit in use. The wait starts when the value leaves that limit. A change to a lower value does not start it again, so a
source that keeps changing cannot put off a lower limit. A change to a value above the limit in use does, so a short one is never taken. No fix for this was found among the recent patches for `tcpm.c` on linux-usb (2026-12-27).

**Version 2** (`v2-0001-*.patch`, a draft: not sent, not signed off). Sashiko, the automatic review of the USB list, raised four points about version 1 on 2026-12-27. All four are right, and
the new version passes a test for each. Gemini 4 Neon found nothing wrong in it. It has run on the tablet since 2026-12-28: on a laptop's USB-C port the limit is set once at startup,
to 5 V and 3 A, and stays there. That port's CC level is steady, so with this version the dips themselves have only been tested in the emulator, not yet on a wall charger.

| | Version 1 | Version 2 |
|---|---|---|
| A port controller that needs 60 ms to find the limit of default Rp (`fusb302` with extcon is like that) | asked twice, 147 ms | asked once, 79 ms |
| The same, five short dips | asked 10 times | not asked |
| A second drop, handled just when the wait for the first one ends | waits again, 16 ms more | at most 0.6 ms after the controller has answered |
| A lasting rise, while the unused CC pin keeps changing | not followed until that ends | followed after 19 ms |
| 3 A for 12 ms, then the lowest value for 8 ms, with 1.5 A in use | takes the lowest value (10 of 10) | ignored (10 of 10) |

**Version 2 together with other open patches** (2026-12-28, on usb-next 190437dbf). Three patches on the list touch the same code:
"stop VDM state machine and skip CC updates on detach" (15118182, version 2) and "Support BC1.2 charger detection" (15086218, version 2) apply next to ours;
"Wait for SinkTxOk instead of polling for it" (15111215) needs a small merge by hand, both new branches stay. With all three, every test here passes in the emulator, and so do
new ones with a pretend BC1.2 detector (`-DWITH_BC12`, `bc=1`): its answer comes while our wait is running, or just when the cable is pulled. Not covered: the parts of
the first and third patch that need PD messages, because the pretend charger has no PD.

The test for a second drop was wrong before: it also counted how late the pretend controller answers, which depends on the timer tick, and so it failed in some runs. It now counts from
the answer.

**Tests**, in an emulator with KASAN and lockdep, with a pretend port controller (`test/fake_tcpc.c`):

| | Before | With the fix |
|---|---|---|
| 20 dips of 1 ms | 40 changes of the limit | none |
| 300 ms of flapping, then 1.5 A | 101 changes | 1 change |
| A lasting change | at once | after 15 to 17 ms |
| 200 lasting changes, 30 ms each | all followed | all followed |
| Goes on switching between two lower values | not run: it follows each change | followed within 20 ms |
| Lower value, while the unused CC pin keeps changing | not run: it follows each change | followed within 20 ms |
| From the lowest value to 1.5 A, with 3 A for 4 ms just when the wait ends | takes 3 A | 3 A is never taken (10 of 10; second version: taken 10 of 10) |
| A new dip while the end of an earlier wait is still being handled | takes 1.5 A | ignored (10 of 10; second version: taken 10 of 10) |
| CC gone, VBUS still there (automatic discharge) | limit 0 at once | limit 0 at once (second version: stayed at 3 A) |
| Unplugged, or driver removed, right after a change | fine | fine |

The two rows about sources that keep changing are there because the first version of this fix (published here earlier on 2026-12-27) failed them: it started
the wait again at each change, and never followed the lower limit. The three rows below them are there because the second version failed them. Gemini 4 Neon
(Google) found all of that in two reviews.

The third version is on the tablet since 2026-12-27, 22:02 (the second since 15:49). On a PC's USB port it connects and stays at 3 A as before, and USB networking works. That port does
not make the current flip, so that shows nothing about the fix.

**On a PD charger (a laptop's USB-C charger, 2026-12-27, 22:47), the fix works:** the CC pins changed 102 times in the first ten seconds, and the limit was set once, to 3 A.
It stayed there for the five minutes of the test. Then the pins were quiet: 102 changes are 51 messages, and a source stops after about 50 without an answer. The battery took up to 1.38 A, with the screen at
full brightness and a video playing. This may not be the charger of the first report, where the limit changed all the time.
