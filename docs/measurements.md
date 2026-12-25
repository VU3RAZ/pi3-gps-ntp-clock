# Measurements and change log

These are the measurements behind the numbers in the README, from one Raspberry Pi 3B with a u-blox M8 (firmware 2.01, protocol 15), Raspberry Pi OS bookworm, kernel 6.12 and chrony 4.3, in December 2026. The Pi also streams a USB SDR, so the USB interrupt load is realistic rather than idle.

## How the numbers were taken

- **chrony's filtered spread:** the `Std Dev` column of `chronyc sourcestats`, for one source after it has settled.
- **Raw sample statistics:** column 8 of `/var/log/chrony/refclocks.log` (the cooked offset: raw sample plus configured `offset`), over a stated window. Percentiles are reported instead of standard deviation wherever a few outliers would dominate.
- **Kernel minus poller:** the same pulse measured by both sources, paired by second. This removes any common error in the system clock and shows only how the two timestamps differ.
- **Poller health:** the per-minute line from `ppspoll` (sent / dropped / missed / mean bracket width).

## 1. Baseline problems before ppspoll

| Problem | Symptom | Fix |
|---|---|---|
| Floating PPS line | PPS samples jumping ±45 ms: a false "edge" on the falling side | `dtoverlay=pps-gpio,gpiopin=21,pull=down` |
| GPS on the mini-UART, which shares a clock with the CPU | serial timing varied | `dtoverlay=disable-bt` (GPS on the PL011) |
| GPS at 9600 baud | the once-a-second burst of 11 sentences (~770 bytes) takes ≈0.8 s. gpsd's timestamp choice varied between restarts: the NMEA offset was ≈0 ms in one session and **−507 ms** in the next, which chrony marked as a falseticker | receiver set to 115200 and saved in it (`gpsctl -s 115200`, `ubxtool -p SAVE`) |
| gpsd after a restart at 115200 | gpsd stayed at 9600 instead of searching for the speed; NMEA reach 0 for 12 min | `GPSD_OPTIONS="-n -G -s 115200"` |
| CPU pinning done with `taskset` in `rc.local` | lost whenever chronyd or gpsd restarted (gpsd had silently moved off its core) | `CPUAffinity=` in systemd drop-ins |
| chrony refclock logs at 1 Hz | ≈25 MB/day written to the SD card | `/var/log/chrony` on tmpfs, rotated daily |

## 2. Where the PPS interrupt goes

`/proc/interrupts`, sampled 10 s apart with the SDR streaming:

| Interrupt | Spread over cores | Rate | Affinity settable? |
|---|---|---|---|
| `dwc_otg_sim-fiq` (USB FIQ) | evenly over all 4 | ≈8,400 /s in total | no |
| `dwc_otg_hcd` (USB) | evenly over all 4 | ≈580 /s | no ("Operation not permitted") |
| `uart-pl011`, `mmc0/1` | evenly over all 4 | low | no |
| `pps@15` (GPIO21) | evenly over all 4 | 1 /s | no |
| `arch_timer` | per core; low on isolated core 3 | 250 /s per busy core | — |

The kernel (`6.12.x-rpi-v8`) is built with `CONFIG_NO_HZ_IDLE` but **not** `CONFIG_NO_HZ_FULL` or `CONFIG_RCU_NOCB_CPU`. So `isolcpus=3` is the only isolation available, and `irqaffinity=`, `nohz_full=` and `rcu_nocbs=` have no useful effect.

## 3. Kernel PPS against ppspoll

### First run (poller version 1, sharing core 3 with chronyd and gpsd)
Ten minutes, both sources measured; the kernel PPS selected.

| | Kernel PPS | PPSP |
|---|---|---|
| `sourcestats` std dev | 309 ns | **51 ns** |
| raw, middle 50 % | 1.6 µs wide | 0.75 µs wide |
| median offset, relative to each other | — | poller sees the edge **8.85 µs earlier** |

### The bracketing bug
The PPSP raw distribution had a second cluster about 13 µs late, roughly 9 % of samples. The cause was in version 1: it took the clock time **after** each low read. When the kernel PPS interrupt (triggered by the edge itself) landed on core 3 between a low read and that clock read, the "last low" time was taken after the interrupt handler had finished. The bracket looked narrow, so the late sample was accepted.

Version 2 keeps one clock read between every pair of GPIO reads and brackets the edge with the reads on **both** sides. An interruption anywhere in the bracket now widens it past the 2 µs limit, and the sample is dropped. After the fix, the raw PPSP p1–p99 range was **8.56 … 9.93 µs**: one cluster, 1.4 µs wide, against the kernel PPS's 8.3 µs.

### With PPSP preferred and core 3 dedicated
chronyd and gpsd moved to cores 0–2; ppspoll alone on core 3. Snapshots of `chronyc sourcestats`:

| When | Kernel PPS std dev | PPSP std dev |
|---|---|---|
| 10 min after the switch | 1.46 µs | **19 ns** |
| ≈1 h later | 453 ns | **26 ns** |

Poller per minute, typically: 44–47 sent, 13–17 dropped, 0 missed, mean bracket 255–280 ns. Its CPU use is ≈0.1–0.7 % of one core.

Kernel minus poller for the same pulse, median: **+8.9 µs** (5th–95th percentile about 7.6 … 10.1 µs). That is the interrupt path's delay. It's compensated with `offset 8.9e-6` on the kernel PPS line, which keeps the kernel PPS usable as a backup.

### v3: timer-counter fit
**Cost of each operation** on a Pi 3B (`ppspoll/bench/bracketbench.c`, 200,000 runs, core 2):

| Operation | Median |
|---|---|
| GPIO level read (`GPLEV0` over the peripheral bus) | **57.7 ns**, very consistent |
| `clock_gettime(CLOCK_REALTIME)` | 52–104 ns |
| `cntvct_el0` read | under one tick (the counter ticks every 52.08 ns) |
| v2 bracket: 2 × (GPIO read + `clock_gettime`) | 260 ns |
| 2 × (GPIO read + `dsb ld` + counter read) | 156 ns (3 ticks) |

**Timing around real edges** (`edgedump.c`, the loop alone on core 3):
- Before the edge: counter steps alternate 1, 2, 1, 2 ticks, i.e. ≈78 ns per iteration. A perfect metronome.
- **At the edge, in 2 of 3 pulses, one iteration stalled for ≈12.4 µs** (234–241 ticks): the kernel PPS interrupt landing on core 3.
- **For ≈40 µs after the edge,** iterations slow to 3–5 ticks: the kernel PPS handler on another core contends for the peripheral bus.
- Conclusion: fit only before the edge, and reject pulses whose edge iteration stalled.

**Counter-to-clock calibration** (`caltest.c`): with integer arithmetic, `(t − t0) − (c − c0) × 52.083 ns` agrees across all 48 readings to ±0.5 ns (the 1 ns resolution of `clock_gettime`). The first attempt computed this in `double` on epoch nanoseconds. That is quantised to 256 ns, and gave 22 calibration failures a minute.

**First minute of v3:** 0 calibration failures (45 of 48 readings agreeing on average), mean edge interval **83 ns** (v2: ≈260 ns), mean fit residual 35 ns. Sent 35 of 61: 18 dropped for edge stalls, 8 for bent lines.

**Per-pulse noise against v2** (standard deviation of pulse-to-pulse differences ÷ √2, which cancels slow system-clock wander):

| | per-pulse noise, robust (IQR/1.349) | per-pulse noise, std dev | chrony `sourcestats` std dev |
|---|---|---|---|
| v2 (bracket), 16 min | 56.8 ns | 68.8 ns | 74 ns |
| **v3 (fit), 20 min** | **27.0 ns** | 53.4 ns | — |

Extremes of the pulse-to-pulse differences (1st … 99th percentile): v2 −230 … +257 ns, **v3 −103 … +76 ns**. So v3 halves the typical per-pulse noise and makes the tails about 3× tighter. The plain standard deviation improves less because a few remaining outliers dominate it, and chrony's median filter discards most of those. Fit residual of sent pulses: median 26 ns, 95th percentile 70 ns.

chrony's `sourcestats` std dev for PPSP isn't a clean comparison between versions: it also contains the system clock's own wander between chrony updates, which changes with temperature.

### Robustness under reduced CPU clock
Under-voltage makes the Pi 3 firmware drop the ARM clock to 600 MHz, and this Pi's supply triggers that several times a day. One such event exposed three bugs in the first v3. Each was then reproduced by capping `scaling_max_freq` at 600 MHz for 2 minutes:

| Problem at 600 MHz | Cause | Fix |
|---|---|---|
| ≈240,000 calibration failures in one minute | `clock_gettime` slows down, so every `[cnt \| clock_gettime \| cnt]` reading was wider than the 1–2 ticks accepted; and a failure retried at once, in a tight loop | accept readings up to 4 ticks wide, require agreement from half the readings, and on a failure skip that pulse only |
| 30–45 pulses a minute missed | the wider calibration search took > 1 ms at 600 MHz and ran *before* polling, so the edge had already passed | take the 48 readings before the edge (≈10 µs); solve after it. The polling deadline uses a rough conversion from one reading |
| failures fed on themselves | the next window was predicted from a *dropped* pulse's fit, and the wide re-acquisition scan ran into the kernel's real-time limit (950 ms/s), which corrupted the next fit | predict from the raw counter at the edge iteration; re-acquire by aiming at the next whole second (the clock is disciplined); wide scan only after 3 misses, with a 5 ms sleep every 200 ms |

After the fixes, at 600 MHz: **0 missed, 0 calibration failures**, 21–29 pulses sent a minute (more of them dropped as stalls, since each iteration takes ≈150 ns instead of ≈84).

**GPS outage backoff.** During a bad-reception stretch (01:20–02:40 IST, 3–5 satellites used, sometimes 0), pulses went missing. The wide 1.5 s re-acquisition scan then ran on almost every attempt, which kept core 3 about 97 % busy. CPU use reached 29 % and the SoC heated up by 4 °C. This scan is only needed when the system clock is badly off. During an outage chrony holds the clock to within microseconds, so a returning pulse still lands in the normal ±0.5 ms window at the whole second. That window is now tried every second. The wide scan runs after misses 10–12 in a row, then every 8th miss up to 30, every 30th up to 120, and every 60th after that. The first version started at miss 3. Then, on the morning of 2026-12-21, fades of a few seconds (09:36, 09:47–09:50, 3–4 satellites used) each still set off 3 wide scans, up to 9 a minute, so the start moved to miss 10. In a simulated outage (a test copy on core 2 watching an unused GPIO), 60 seconds of misses ran 6 wide scans, and fades shorter than 10 s run none. After the first two minutes the duty falls to 1.5 s in 60. The stats line adds `wide scans N`.

### Does the SDR matter? (readsb stopped for 10 min)
| | with readsb | without readsb |
|---|---|---|
| USB FIQ (`dwc_otg_sim-fiq`), per s | 8,448 | **8,151** |
| USB host interrupts (`dwc_otg_hcd`), per s | 572 | 271 |
| **kernel PPS** per-pulse noise, robust | 1,231 ns | **831 ns** (−32 %) |
| kernel PPS extremes, 1st…99th percentile | −4.9 … +4.4 µs | −2.9 … +2.6 µs |
| PPSP per-pulse noise, robust | 28.1 ns | 30.1 ns |
| PPSP std dev | 71.5 ns | **25.2 ns** |
| PPSP extremes | −158 … +86 ns | −80 … +68 ns |
| ppspoll drops per minute | 18–35 | 14–23 |

- **The ≈8,000 FIQs a second are not the SDR's.** They are the USB controller's 8 kHz microframe tick, which runs whatever the traffic. On a Pi 3B the Ethernet chip is on the same USB bus, so it can't be avoided.
- The SDR's traffic causes about a third of the kernel PPS jitter. The remaining ≈0.8 µs comes from the interrupt path and the USB tick.
- PPSP's typical noise doesn't change; readsb only adds occasional outliers and extra drops, which chrony's filter removes. **An SDR and the time server can share this Pi** as long as the poller is the reference.

## 4. NMEA offset at 115200 baud

| gpsd mode | Raw NMEA median (relative to PPS) | `offset` used |
|---|---|---|
| NMEA text, 9600 baud | varied between restarts (≈ −0.1 s … −0.6 s) | 0.102 (could not be fixed) |
| NMEA text, 115200 baud | ≈ −0.085 s (+16.5 ms with offset 0.102) | — (short-lived) |
| **UBX binary, 115200** (gpsd switches the u-blox to binary at start) | ≈ **−0.047 s** or ≈ **−0.087 s** (two states, see below) | **0.067** (the midpoint; 0.063 first, refined the same evening) |

With 0.046, the first 7 minutes gave a median of +1.7 ms; 5th–95th percentile −3.4 … +4.2 ms (the u-blox's serial-timing jitter).

**Two timing states in UBX mode.** In the hour after setting 0.046, the cooked NMEA offset sat at about +1 ms, then at 11:44:37 UTC it jumped to **−35 ms** and stayed there. Nothing happened on the system at that moment, and a later gpsd restart kept the −35 ms state. gpsd timestamps a fix at the end of each burst of messages, decides for itself which message ends the burst, and can change that choice mid-run. A 36 ms shift at 115200 baud is ≈400 bytes, about the size of the satellite-list message that feeds the dashboard's sky view. So the NMEA offset has two stable states and can switch between them at any time. The hour-long job correctly refused to average them (the spread check failed: p5 −35 ms, p95 +3.5 ms). The midpoint (0.063) was applied, so either state is within about ±18 ms. Check after applying: state B moved from −39.6 ms to −22.9 ms, the expected +17 ms. Three more hours at 0.063 (≈7,000 readings, two more switches at 18:21 and 19:16 IST, neither linked to anything on the system) put the states at +16.4 and −24.4 ms: 40.8 ms apart, not 36. The offset was refined to their midpoint, **0.067**, so each state is ≈ ±20 ms. Within a state the readings also wander a few ms with CPU load and serial timing. NMEA only has to number the seconds (±0.5 s); the offset matters only if PPS is lost and NMEA becomes the fallback.

**Cause of the two states, found 2026-12-21.** For 75 minutes, a logger read gpsd's raw relay (`?WATCH={"raw":2}`) and timestamped every UBX message as it arrived. Each second the receiver sends TIM-TP (+31…35 ms after the second), NAV-PVT (+41…45 ms), NAV-SAT, NAV-POSLLH, NAV-DOP, NAV-VELNED and lastly NAV-TIMEUTC (+75…82 ms). The batch creeps by a few ms but never jumps. gpsd's timestamp follows one of two messages:

| State | gpsd delay (raw) | Matches |
|---|---|---|
| early | 42–44 ms | NAV-PVT arrival, −1.3 ms |
| late | 74–81 ms | NAV-TIMEUTC arrival, −0.5 ms |

The choice follows the sign of NAV-PVT's `nano` field. This M8 doesn't steer its own clock, so its measurement epoch sits a few hundred µs off the true second. That offset drifts at the receiver crystal's rate, 0.24 µs/s on that morning, and the receiver corrects it periodically. At 03:52:06 UTC `nano` was +18,984 ns and rising by 0.24 µs/s, so it crossed zero at 03:50:47 UTC. chrony's log shows the NMEA switch from late to early between 03:50:42 and 03:50:48 UTC. With `nano` ≥ 0 the epoch time is the new second and gpsd timestamps NAV-PVT. With `nano` < 0 it reads as the previous second, so gpsd waits for NAV-TIMEUTC. The ~26-minute half-period is the time the epoch offset takes to cross from one side of zero to the other. That's why the period changes with temperature. It costs nothing: NMEA only numbers the seconds, and the 0.067 midpoint keeps both states within ±20 ms.

### The sign mistake
In `refclocks.log`, the cooked offset equals **raw + configured offset**, so the correction is **new = current − median(cooked)**. During development it was once applied the other way (0.102 → 0.158 instead of 0.046), which doubled the error to about 113 ms. On the next chrony restart, chrony selected NMEA briefly before any PPS samples had arrived, and **stepped the system clock by ≈114 ms**. PPSP took over within minutes, but LAN clients were served wrong time in between. The poller also recorded "missed" pulses, because the expected edge had moved out of its ±0.5 ms window. Lessons:

- Check the sign against a fresh measurement before restarting chrony.
- After any NMEA offset change, watch `chronyc sources` for the first 2 minutes.

### chrony poll interval for PPSP: 16 s → 4 s

The system-clock offset showed bursts of ±40–80 ns that flipped sign every few minutes. chrony's tracking log (closed box, 02:45–08:00) put the 16 s corrections at 37 ns SD, with a broad spectral bump at 2–4.5 min. Autocorrelation was negative at 1–2 min and positive near 3 min. That is chrony's loop ringing: the Pi crystal wanders 0.5–2 ppb over minutes (0.5 ppb for 3 min is 90 ns), and a 16 s update with a 16-pulse median reacts late. Per-pulse noise (≈28 ns) was not the limit: a 16-pulse median of it is ≈9 ns.

Changing the PPSP refclock from `poll 4 filter 16` to `poll 2 filter 4` tracks the crystal faster at the cost of noisier single updates:

| Window | Poll | Temp | \|offset\| median / p95 / max (dashboard, 1 min) | 1-min mean of raw PPSP offset, SD | 4-min mean, SD |
|---|---|---|---|---|---|
| night 02:45–08:00 | 16 s | 68.2 °C | 5 / 37 / 72 ns | 48.5 ns | 23.7 ns |
| midday 11:50–13:38 | 16 s | 69.0 °C | 4 / 32 / 85 ns | 42.0 ns | 18.7 ns |
| 14:00–16:10 | 4 s | 71.3 °C | 4 / 15 / 84 ns | 21.6 ns | 11.4 ns |

About half the wander, with per-pulse noise (28.5 ns) and minute-to-minute frequency change (1.9 ppb/min) unchanged, in a warmer window.

### u-blox qErr (sawtooth correction): no gain here

UBX-TIM-TP reports qErr, the known quantisation error of the next pulse. It is valid on this NEO-M8N and spans ±10.5 ns (6.0 ns rms). Logged against ppspoll's per-pulse offsets for 20 min (669 matched pulses), the correlation was −0.06…+0.04 at lags −2…+2 s, where a visible 6 ns term would give ≈+0.19. Subtracting qErr made the scatter slightly worse with either sign. qErr flips nearly every second (lag-1 autocorrelation −0.43), so its 1-min mean wanders only 0.8 ns, against 39.5 ns for the PPSP offset. The poller's ±22 ns step hides it per pulse, and it averages out over time. qErr correction is worth it only with sub-ns pulse timestamping, or when the sawtooth "hangs" (not seen in this window; bounded at ±10 ns anyway).

### Fixed 1000 MHz ARM clock

With the `performance` governor, the Pi 3 runs at 1200 MHz and 1.32 V all the time. Lowering the clock to 1000 MHz (`scaling_max_freq`, then `arm_freq=1000` in config.txt) leaves the core voltage at 1.3188 V. The firmware lowers it only at the 600 MHz idle step. So the expected saving was small. First 20 minutes, against the hour before at 1200 MHz:

| | 1200 MHz, 16:50–17:48 | 1000 MHz, 17:52–18:12 |
|---|---|---|
| SoC temperature | 73.4 °C | 71.5 °C |
| \|offset\| median / p95 / max | 4 / 45 / 68 ns | 6 / 15 / 15 ns |
| Frequency change | 4.2 ppb/min | 1.7 ppb/min |
| Per-pulse noise | 28.7 ns | 30.8 ns |
| ppspoll mean gap (poll step) | 83 ns | 97 ns |
| Missed pulses | 0 | 0 |

The 1200 MHz hour was disturbed (a 40 ppb crystal step at 16:43, a test logger, profiling runs), and the evening was cooling. Against the clean 14:00–16:10 window (15 ns p95, 1.9 ppb/min, 28.5 ns noise), 1000 MHz holds the clock about the same, about 2 °C cooler, for ≈2 ns more per-pulse noise. Kept.

## 5. Change log

| Step | Change |
|---|---|
| 1 | PPS pull-down; GPS moved to the PL011 UART; gpsd watchdog |
| 2 | chrony PPS refclock `poll 4 filter 16`; NMEA offset measured over 1 h |
| 3 | Desktop packages removed; boots to `multi-user.target`; chrony logs on tmpfs |
| 4 | u-blox switched to 115200 and saved; gpsd `-s 115200` |
| 5 | chronyd and gpsd pinned with systemd `CPUAffinity` (replacing `rc.local` `taskset`) |
| 6 | ppspoll v1 alongside the kernel PPS (`noselect`) |
| 7 | ppspoll v2: edge bracketed on both sides |
| 8 | core 3 dedicated to ppspoll; chronyd and gpsd on cores 0–2 |
| 9 | PPSP set to `prefer`; kernel PPS demoted to backup with `offset 8.9e-6` |
| 10 | NMEA offset re-measured for UBX at 115200: 0.046 (an hour's refinement then running) |
| 11 | Dashboard: poller panels and performance-coloured status tiles |
| 12 | u-blox UBX-TIM-TP (sawtooth `qErr`) enabled and saved. Measured sawtooth: ±10.4 ns, 6.2 ns rms (48 MHz receiver clock). Too small to matter next to v2's ≈75 ns per-pulse noise, so not applied yet |
| 13 | ppspoll v3: timer-counter fit, pre-edge only, edge-stall rejection, integer-only calibration |
| 14 | ppspoll v3 robustness: calibration solved after the edge, tolerant of a slow CPU, no tight retry loops, re-acquisition aimed at the whole second; per-pulse log rotated daily |
| 15 | Measured: v3 per-pulse noise 27 ns vs v2 57 ns; readsb accounts for ≈⅓ of kernel PPS jitter; NMEA has two UBX timing states 36 ms apart |
| 16 | NMEA offset set to the midpoint of the two UBX states, 0.063 (refined to 0.067 after 3 h more data); Wi-Fi turned off (`nmcli radio wifi off`, `dtoverlay=disable-wifi`): the timing Pi runs on wired Ethernet only |
| 17 | Dashboard: min/avg/max candles under each status tile; ppspoll backs off its wide re-acquisition scan during GPS outages |
| 18 | u-blox: dynamic model portable → stationary; antenna cable delay 50 ns (default) → 1 ns for the 10 cm cable (moves the PPS ≈49 ns closer to UTC: absolute accuracy, not jitter); ppspoll first wide scan at miss 10; PackageKit (started by apt's hook after the daily `apt-get update`) masked |
| 19 | u-blox: GPS + BeiDou instead of GPS + GLONASS, saved. Fix lost for ≈9 s at the switch (no wide scans). BeiDou satellites came in at 37–38 dB within 4 min; GLONASS's best had been 29 dB |
| 20 | chrony PPSP refclock `poll 4 filter 16` → `poll 2 filter 4` (loop ringing from crystal wander; p95 offset 37 → 15 ns). qErr correction tested and not adopted |
| 21 | clockdash CPU 4.6 % → 1.6 % of a core (C JSON encoder, float statistics); ARM clock fixed at 1000 MHz (`arm_freq=1000`), ≈2 °C cooler |
| 22 | NMEA (gpsd SHM) refclock was a ~45 ms square wave (raw −40 / −85 ms, ~25 min per level), from gpsd stamping before or after the 400-byte NAV-SAT depending on the sign of the receiver clock's sub-ms offset; both levels also wandered 7–24 ms over the day. Receiver output cut to NAV-PVT + NAV-TIMEGPS 1 Hz, NAV-SAT every 10 s (`ubx-msgrates`, ~700 → ~190 bytes/s); first hour after: raw −43…−53 ms |
| 23 | NAV-SAT every 10 s still put a comb on the NMEA trace (≈2 % of seconds 35 ms late). NAV-SAT now off; clockdash polls it every 10 s at mid-second for the sky view: NMEA raw −43…−54 ms, a few late seconds remain (<1 %). The clock is unaffected either way: chrony's time comes from PPSP only |
| 24 | u-blox (2026-12-23 20:45 IST): static hold 0 → 20 cm/s (max 200 m), NAVX5 maxSVs 20 → 32, SBAS usage range+corrections → corrections only; saved; now kept by `ubx-config`. Compare the night of 23→24 with 22→23 (p50 15 ns, p95 88 ns, PPSP ~37 % dropped) |
| 25 | `ubx-config` replaces `ubx-msgrates`: checks message rates, NMEA off, NAV5/NAVX5/SBAS/TP5/GNSS after each gpsd start and every 5 min, re-applies and saves only what differs (after a gpsd restart it turned gpsd's NAV-SAT/POSECEF/VELECEF/DOP back off) |
| 26 | 2026-12-24: the NMEA comb was back after row 24 (≈4–6 % of seconds 35 ms late, exactly every 10 s at :x1, the clockdash NAV-SAT poll: with 30+ satellites the reply went out with the next epoch). NAV-SAT now sent every second by the receiver (`ubx-config`), clockdash reads gpsd's SKY reports and no longer polls: every second carries the same delay. NMEA raw median −40 → −75 ms, p1…p99 −37…+4 → −5…+7 ms, late seconds 4 % → 0. The +35 ms shift stays inside the NMEA refclock's ±100 ms precision (offset 0.067 left as is) |
| 27 | 2026-12-24: PPSP reach often 152/106/32 although the clock was fine. chrony's `filter 4` needs at least 4 samples between polls; at `poll 2` that is all 4 pulses, and ppspoll drops ≈ 35 % (gap > 120 ns), so most polls produced no sample. `poll 3 filter 8` (any 4 of 8) still missed about 1 poll in 8 (reach 336/356). Now `poll 4 filter 16`, as the kernel PPS: any 4 of 16, averaging up to 16. Reach 377 steadily |
| 28 | 2026-12-24 12:05 IST: drops jumped 38 → 70 % and stayed (same boot, no software change, during a heavy under-voltage burst); a reboot restored 36 %. 2026-12-25: found that peripheral interrupts reach isolated core 3 (the Pi kernel rotates the GPU interrupt routing over all active cores on every ack; affinity can't be set). Patched kernel (`kernel/`): core 3 gets none, drops 36 → 11–15 %, edge stalls 15 → 2 /min, PPSP std dev ≈40 ns |
| 29 | 2026-12-25, patched kernel: PPSP poll/filter re-tuned live (scored 27–35 min each, 1-min mean offset p50/p95): `poll 4 filter 16` 50/177 ns, `poll 2 filter 3` 13/30, `poll 1 filter 2` 11/22 (chrony gets a sample on ~79 % of polls). Shorter polls win: the crystal wander, not pulse noise, limits the clock |
| 30 | Crystal temperature feed-forward: from 48 h of per-minute data, chrony's frequency = −0.190 ppm/°C × (T − 60) + 0.0033 × (T − 60)² with T the SoC temperature lagged 8 min (98–99 % of the variance; load, CPU use, time of day add nothing; residual 0.034 ppm, same on a held-out day, mostly the sensor's 0.54 °C steps). `tempcomp-feed` + chrony `tempcomp`: chrony frequency std dev 0.035 → 0.011 ppm, 1-min offset p50/p95 10.6/21.6 → 7.1/21.0 ns at `poll 1 filter 2`; `poll 2 filter 3` + tempcomp 9.3/25.6 (still loses). Sign: chrony 4.3 sets the kernel to comp − reported frequency, so `k1` is the negated crystal slope. Simulated holdover with the model: 1 h 46/167 µs p50/p95 vs 143/453 µs holding the last frequency |
