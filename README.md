# Raspberry Pi 3 GPS-disciplined NTP server: sub-µs PPS on a dedicated core

A stratum-1 NTP server built from a **Raspberry Pi 3B** and a **u-blox M8** GPS with a PPS output, running chrony.

The main change from a standard Pi PPS setup is **`ppspoll`**. It timestamps the GPS pulse by polling the GPIO pin on an isolated CPU core, instead of relying on the kernel's interrupt-driven `pps-gpio` driver. On a Pi 3 that removes a **systematic ≈9 µs delay** and most of the jitter.

Also included:
- the tuned chrony, gpsd and systemd configuration;
- fixes for several traps found along the way;
- **clockdash**, a small dependency-free web dashboard for the clock.

Further documentation:
- [docs/measurements.md](docs/measurements.md): every measurement behind these numbers, how it was taken, and a change log including mistakes.
- [docs/dashboard.md](docs/dashboard.md): the dashboard's panels, data files and the thresholds behind its status colours.
- [docs/hardware-options.md](docs/hardware-options.md): what limits the clock now, and the receivers, boards and oscillators that would improve it, with prices and wiring.

## Results (same Pi, same GPS, same hour)

| | Kernel PPS (`pps-gpio` interrupt) | **ppspoll (core 3 poller)** |
|---|---|---|
| chrony filtered spread (`sourcestats` std dev) | 300 ns – 1.5 µs | **19 – 74 ns** with v2 once preferred (v3: see docs/measurements.md) |
| **per-pulse noise** (pulse-to-pulse differences ÷ √2, robust) | ≈1.1–1.3 µs | v2: 57 ns · **v3: 27 ns** |
| raw samples, 5th–95th percentile width | 4 – 6 µs | **≈1.3 µs** |
| uncertainty of each pulse's timestamp | interrupt latency, µs | v2: ≈260 ns bracket · **v3: ≈83 ns** (one loop iteration) |
| systematic delay vs the actual edge | **≈ +8.9 µs (late)** | tens of ns (GPIO read latency) |
| samples discarded as unreliable | none (it can't tell) | 10–25 % (it can tell) |
| CPU cost | — | ≈0.1–0.7 % of one core |

The 8.9 µs is not jitter: the kernel source was making the whole clock run about 9 µs behind UTC. With ppspoll preferred, the kernel PPS stays configured as a backup with that delay compensated (`offset 8.9e-6`).

## How it works

### Why the kernel PPS is slow and noisy on a Pi 3
On a Pi 3, a GPIO edge goes first to the GPIO block, then to the VideoCore interrupt controller, then to the ARM local interrupt controller, and only then reaches a core. That core finds the GPIO bank, calls the pinctrl handler, which calls the PPS handler, which finally reads the clock. Every step involves peripheral-bus reads, and the latency adds up to several µs. Worse, it varies:

- **Peripheral interrupts are dealt round-robin to all four cores**, and on this SoC their affinity **cannot be changed** (`/proc/irq/*/smp_affinity` returns `Operation not permitted`). The PPS interrupt lands on whichever core is next, busy or not. (The kernel's interrupt chip moves the routing to the next core on every interrupt; `kernel/` has a patch that keeps it off the isolated core.)
- **The USB controller (`dwc_otg`) raises thousands of FIQs per second**, which outrank normal interrupts. With a USB device streaming (an SDR, say), a PPS edge often has to wait for one to finish.
- The driver stamps the time *after* all of that, so it cannot know how late it was.

### What ppspoll does instead
- Core 3 is removed from the scheduler (`isolcpus=3`). chronyd and gpsd are pinned to cores 0–2, so **ppspoll is the only user task on core 3**. It runs at `SCHED_FIFO` priority 70 with its memory locked.
- Each second it sleeps until **0.5 ms before the expected edge**, then busy-polls the GPIO level register (`GPLEV0` via `/dev/gpiomem`).
- **v3 (current, `-M 1`, "fit").** After every pin read it reads the ARM generic timer directly (`cntvct_el0`, 19.2 MHz, 52 ns per tick) into a ring buffer.
  - A GPIO read on a Pi 3 takes a nearly constant 57.7 ns, so before the edge the loop runs like a metronome: ≈78–83 ns per iteration, counter steps 1, 2, 1, 2…
  - A **least-squares line through the 128 iterations before the edge** places each iteration in time to a few ns, finer than the counter tick. The edge lies between iteration *k−1* (low) and *k* (high), and is timestamped at the line's value for *k − ½*. Uncertainty: half an iteration, ≈22 ns rms per pulse.
  - **Only pre-edge points are fitted.** After the edge, the kernel's own PPS interrupt handler (on another core) competes for the peripheral bus and slows the loop for ≈40 µs.
  - **A pulse is dropped** if the pre-edge line is bent (residual > 120 ns: something interrupted the loop), or if the edge iteration itself took more than 3 ticks. The second case is the kernel PPS interrupt landing on core 3, which stalls the loop for ≈12 µs right at the edge.
  - **Counter to system time:** `clock_gettime()` reads the same counter, so 48 readings of `counter | clock_gettime | counter` taken just before each edge fix the conversion to ≈1 ns. All of this arithmetic is integer, relative to a base: a `double` can't hold epoch nanoseconds (its resolution at 1.8×10¹⁸ is 256 ns), which was a bug in the first v3 attempt.
- **v2 (`-M 0`, "bracket").** One `clock_gettime()` between pin reads. The edge is bracketed by the clock reads before the last low read and after the first high read (≈260 ns); the timestamp is the midpoint. Dropped if the bracket exceeds 2 µs.
- The sample goes to chrony through its `SOCK` refclock protocol as a pulse (no seconds numbering; chrony takes that from the system clock, which the NMEA source keeps within ±0.5 s).
- It logs one line a minute: sent / dropped / missed, mean edge interval, mean fit residual, edge stalls, calibration failures. `-l file.csv` also logs every pulse.
- `ppspoll/bench/` holds the three measurement tools behind this design: `bracketbench.c` (cost of each operation), `edgedump.c` (per-iteration timing around real edges), `caltest.c` (counter-to-clock consistency).

> **A bug worth knowing about (v1).** The first version took the "last low" time *after* each read. When the PPS interrupt fired on core 3 just after a low read, that time was taken after the interrupt handler had finished, so the bracket *looked* narrow while the sample was ≈13 µs late (about 9 % of samples). v2 fixed this by bracketing on both sides.

Core 3 can't be made fully interrupt-free on a Pi 3: hardware interrupts still rotate onto it, which is why some pulses are dropped (v2: 10–25 %; v3, which is stricter: ≈40 %, about 30 % of them stalls from the kernel PPS interrupt itself). The Raspberry Pi OS kernel is also built without `CONFIG_NO_HZ_FULL` and `CONFIG_RCU_NOCB_CPU`, so `nohz_full=` and `rcu_nocbs=` do nothing, and `irqaffinity=` can't move these interrupts.

## Hardware

- Raspberry Pi 3B, Raspberry Pi OS (bookworm, 64-bit), headless.
- u-blox M8 GPS module with a PPS output (any NEO-M8 board with a TIMEPULSE pin).

| GPS | Pi header |
|---|---|
| TX | GPIO15 / RXD, pin 10 |
| RX | GPIO14 / TXD, pin 8 |
| PPS (TIMEPULSE) | GPIO21, pin 40 |
| VCC / GND | 3.3 V or 5 V as your module requires / GND |

**Power supply matters more than anything in this repo.** An undersized supply gives "Undervoltage detected" events under load, and PPS jitter visibly worsens with each one. Use a 5.1 V ≥2.5 A supply with a short, thick cable. The dashboard counts under-voltage events per hour.

Thermal: the Pi's crystal frequency follows the SoC temperature (this unit measured about +0.015 ppm/°C). Keeping the Pi in an enclosed box (with load kept steady) makes chrony's job easier, but watch the CPU temperature (the dashboard plots frequency against temperature).

## Files

```
boot/config.txt.snippet        UART on PL011, disable-bt, pps-gpio on GPIO21 with pull-down
boot/cmdline.txt.snippet       isolcpus=3
kernel/                        patch: peripheral interrupts skip the isolcpus core (build/install notes)
sbin/tempcomp-feed             smoothed SoC temperature for chrony tempcomp (crystal feed-forward)
systemd/tempcomp-feed.service  runs it, before chrony
chrony/chrony.conf             refclocks: NMEA (SHM 0), kernel PPS (backup), PPSP (ppspoll, prefer)
gpsd/gpsd.default              /etc/default/gpsd: -n -G -s 115200
ppspoll/ppspoll.c, Makefile    the poller (v3 fit method; v2 bracket method with -M 0)
ppspoll/bench/                 measurement tools used to design it
systemd/ppspoll.service        runs ppspoll on core 3, restarts with chrony
systemd/chrony.service.d/      override.conf: SCHED_FIFO 60, CPUAffinity=0-2; ramlog.conf
systemd/gpsd.service.d/cpu.conf  CPUAffinity=0-2
systemd/var-log-chrony.mount   chrony logs on a 96 MB tmpfs (no SD wear from 1 Hz refclock logs)
logrotate/chrony               daily, keep 2 (fits the tmpfs)
logrotate/ppspoll              daily rotation of ppspoll's per-pulse log in /run (keep 2, compressed; SIGHUP reopens)
systemd/gpsd-watchdog.*, sbin/gpsd-watchdog   restart gpsd if chrony's NMEA reach drops to 0
clockdash/                     the web dashboard (collector + page + lighttpd alias + install.sh)
systemd/ubx-navdb-*, sbin/ubx-navdb   optional: save the receiver's navigation database hourly, restore it after a cold start
systemd/ubx-config.*, sbin/ubx-config   keep the receiver configured (messages, timing settings, GNSS); re-applied after gpsd starts and every 5 min
tools/pi-thermal-log*          optional 1-minute CSV logger of temperature/throttling/chrony state
                               (stops itself after the epoch written in /var/lib/pi-thermal.stop, if present)
tools/rc.local.snippet         'performance' CPU governor
```

## Installation

Run on the Pi as root, from a clone of this repository. Check every file against your system before copying; nothing here was tested on anything except a Pi 3B with Raspberry Pi OS bookworm.

1. **Packages**
   ```sh
   apt install chrony gpsd gpsd-clients pps-tools gcc make
   systemctl disable --now hciuart
   ```
2. **Boot configuration.** Add `boot/config.txt.snippet` to `/boot/firmware/config.txt`, and append `isolcpus=3` to `/boot/firmware/cmdline.txt`. Reboot, then check `ppstest /dev/pps0` and that `cat /dev/serial0` shows GPS data. Optional but recommended: the kernel patch in `kernel/`, without which core 3 still takes a quarter of all peripheral interrupts (ppspoll drops ≈36 % of pulses instead of ≈12 %).
3. **GPS at 115200 baud.** At 9600 baud a full burst of NMEA sentences takes ≈0.8 s per second, and the serial timestamp gpsd reports moves around between restarts. Switch the receiver and save the setting in it:
   ```sh
   gpsctl -s 115200 /dev/serial0
   ubxtool -P 15 -p SAVE      # use your receiver's protocol version
   ```
   Then copy `gpsd/gpsd.default` to `/etc/default/gpsd`. The `-s 115200` matters: after a restart, gpsd 3.22 stayed at 9600 instead of searching for the speed, and chrony lost NMEA.

   Optional timing settings for the receiver. Set these, then `ubxtool -P 15 -p SAVE` again:
   ```sh
   ubxtool -P 15 -p MODEL,2   # dynamic model "stationary": the antenna doesn't move
   # antenna cable delay (CFG-TP5 antCableDelay, ns): the factory default of 50 ns assumes a ~10 m cable.
   # About 5 ns per metre of coax; here 10 cm -> 1 ns. Edit the 0x01,0x00 pair (little-endian int16).
   ubxtool -P 15 -c 0x06,0x31,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x40,0x42,0x0f,0x00,0x40,0x42,0x0f,0x00,0x00,0x00,0x00,0x00,0xa0,0x86,0x01,0x00,0x00,0x00,0x00,0x00,0x77,0x00,0x00,0x00
   ```
   The CFG-TP5 line also rewrites the other time-pulse fields with the M8 defaults: 1 s period, 100 ms pulse when locked, no pulse when unlocked, flags 0x77. Read yours first with `ubxtool -P 15 -p CFG-TP5` and keep any you have changed.

   Satellite systems: firmware 2.01 tracks two main systems at once. In the Asia-Pacific region, BeiDou usually gives more and stronger high-elevation satellites than GLONASS, which helps with a limited sky view:
   ```sh
   ubxtool -P 15 -d GLONASS && ubxtool -P 15 -e BEIDOU && ubxtool -P 15 -p SAVE
   ```
4. **CPU pinning and chrony.** Copy `systemd/chrony.service.d/*` and `systemd/gpsd.service.d/*` to `/etc/systemd/system/…`. Install `chrony/chrony.conf` and **change `allow`** to your subnet. Optionally install the tmpfs mount for chrony's logs (`var-log-chrony.mount`: set the uid/gid for `_chrony`, then `systemctl enable var-log-chrony.mount`) and `logrotate/chrony`.
5. **ppspoll**
   ```sh
   cd ppspoll && make && make install
   systemctl daemon-reload && systemctl restart chrony && systemctl enable --now ppspoll
   install -m 0644 ../logrotate/ppspoll /etc/logrotate.d/ppspoll   # if you use -l (per-pulse log in RAM)
   journalctl -u ppspoll -f          # one line per minute
   chronyc sources                    # PPSP should become '*'
   ```
   To evaluate it before trusting it, change `prefer` to `noselect` on the SOCK line and keep `prefer` on the kernel PPS line. Then compare both for a while (`chronyc sourcestats`, or the dashboard's "kernel PPS minus poller" chart).
6. **Calibrate the two offsets for your own hardware** (see below).
7. **Dashboard (optional)**
   ```sh
   apt install lighttpd
   cd clockdash && sh install.sh     # then open http://<pi>/clock/
   ```

8. **Navigation database save and restore (optional, fast first fix).** Without a working backup cell on the GPS board, every power-up is a cold start: 10+ minutes to a fix with a weak antenna, and BeiDou may not come back at all. `ubx-navdb` reads the receiver's own database (UBX-MGA-DBD: almanac, ephemeris, ionosphere for every system it tracks) every hour while it has a good fix. When the receiver has no fix it sends back the time from chrony, the last position and that database. Measured here: a cold start went from 10+ minutes to a 3D fix in 18 s. It talks through gpsd, so gpsd keeps running. No u-blox account is needed. (u-blox's AssistNow service now requires UBX-SEC-UNIQID, which ROM firmware 2.01 does not have.)
   ```sh
   sudo install -m 755 sbin/ubx-navdb /usr/local/sbin/
   sudo install -m 644 systemd/ubx-navdb-* /etc/systemd/system/
   sudo systemctl daemon-reload
   sudo ubx-navdb save && sudo ubx-navdb status
   sudo systemctl enable --now ubx-navdb-save.timer ubx-navdb-restore.timer
   ```
   The database only holds systems the receiver is tracking when it is saved: a system it has never acquired (BeiDou after a long outage, say) still has to be found once on its own.

9. **Keep the receiver configured (`ubx-config`).** The board's backup cell is dead, the ROM firmware only gets its settings back from the board's EEPROM, and gpsd turns on its own UBX messages (about 650 bytes a second) whenever it identifies the receiver. `ubx-config` checks every setting this clock relies on after each gpsd start and every 5 minutes, re-applies whatever differs and saves it to BBR/flash/EEPROM; matching settings are left alone.
   - Messages: NAV-PVT, NAV-TIMEGPS and NAV-SAT every second; all NMEA off (gpsd makes its own). NAV-SAT (~400 bytes, ~35 ms at 115200 baud) delays gpsd's time stamp: sent every second it delays every second the same (a constant NMEA offset); sent every 10 s, or polled by clockdash, it delayed only some seconds, a comb on the NMEA trace. clockdash reads the sky view from gpsd's SKY reports.
   - Navigation: stationary model, static hold 20 cm/s, up to 32 satellites, SBAS for corrections but not ranging, GPS + BeiDou (+ QZSS), GLONASS off.
   - Time pulse: 1 Hz, 100 ms, rising edge, UTC, cable delay 1 ns, only with a fix.
   The reference values are in the script: change them there for another receiver or antenna. gpsd's `-b` would also stop the reconfiguring, but it blocks client writes, which `ubx-navdb` and `ubx-config` need.
   ```sh
   sudo install -m 755 sbin/ubx-config /usr/local/sbin/
   sudo install -m 644 systemd/ubx-config.service systemd/ubx-config.timer /etc/systemd/system/
   sudo systemctl daemon-reload && sudo ubx-config --check
   sudo systemctl enable --now ubx-config.service ubx-config.timer
   ```

### Calibrating the offsets
Both offsets in `chrony.conf` are specific to this hardware and setup. Don't copy them blindly.

- **Kernel PPS delay** (`offset 8.9e-6` on the `PPS` line). Run both PPS sources for 10–30 min and take the median of the per-second difference. The dashboard's "Kernel PPS minus poller" panel shows the remaining error after the configured correction.
- **NMEA delay** (`offset` on the `SHM 0` line). This depends on the receiver, the baud rate and the protocol gpsd puts the receiver in. gpsd switches a u-blox to binary UBX output at start; with UBX at 115200 the delay was 46 ms, and with NMEA at 9600 it was ≈100–600 ms depending on the restart. Average **at least an hour**: u-blox serial timing jitters by milliseconds.
  - In `/var/log/chrony/refclocks.log`, column 8 is the *cooked* offset, which equals **raw + configured offset**. So **new offset = current offset − median(column 8)**.
  - **Get the sign right.** Applying it backwards doubles the error. If chrony is then restarted, it may select NMEA briefly before the PPS sources have samples and **step the clock** by the error. That happened during development: a 114 ms step.

## clockdash: the clock dashboard

`clockdash/clockdash.py` is a standard-library-only Python collector, run as a sandboxed systemd service. Every 5 s it writes `/run/clockdash/status.json`, and every minute it adds to a 48 h history. `index.html` is a single static page served by lighttpd under `/clock/`. It shows:

- Status tiles coloured by performance (good / fair / poor / bad, each with an icon and a word; thresholds on hover): sync state, system offset, per-pulse jitter of the kernel PPS and of PPSP (separate tiles), the poller's drop rate and edge interval, crystal frequency, satellites, NMEA offset, CPU temperature, under-voltage count, and the measured temperature coefficient (ppm/°C).
- A sky plot and signal-strength bars for every satellite (GPS, GLONASS, BeiDou, QZSS, SBAS).
- Per-pulse charts for the last 15 min: PPSP, kernel PPS, kernel minus poller for the same pulse, and NMEA.
- History over 1, 6, 24 or 48 h: system offset, jitter of both PPS sources, poller drop %, kernel-minus-poller median, frequency, temperature, satellites used, NMEA median.
- Stability factors: frequency against temperature (scatter with fitted slope), rate of temperature change, CPU use, under-voltage events per hour, core voltage, CPU clock.
- chrony's sources and tracking, GPS receiver details, Pi health (throttle flags decoded), and a poller status card.
- Light and dark themes. No external scripts, fonts or CDNs.

Note that the page shows the receiver's position. If the Pi is reachable from outside your LAN, protect `/clock/` or remove that row.

## Other things learned

- **PPS pull-down.** Without `pull=down`, the PPS input picked up false edges on the falling side of the pulse (±45 ms errors).
- **Keep gpsd running with `-n`**, and use a watchdog: if chrony's NMEA reach hits 0, gpsd is restarted.
- **chronyd at `SCHED_FIFO`** with `CPUAffinity` set in a systemd drop-in, not with `taskset` in `rc.local`. A `taskset` done once at boot is lost the first time the service restarts.
- **Log to RAM.** chrony's `refclocks` log at 1 Hz from three sources is about 25 MB/day. Putting `/var/log/chrony` on tmpfs with daily rotation saves the SD card.
- **Keep the timing Pi light.** It runs headless with no desktop packages, booting to `multi-user.target`. Kernel-PPS jitter grew noticeably under heavy load (for example, an `apt upgrade`).
- **Pi 4 and Pi 5:** not tested. On the Pi 4 the GPIO register layout used here is the same, so ppspoll should work. The Pi 5's GPIO sits on the RP1 chip behind PCIe, so ppspoll would need rewriting for it.

## Licence

MIT. See [LICENSE](LICENSE).
