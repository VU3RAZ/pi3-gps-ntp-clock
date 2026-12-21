# clockdash reference

`http://<pi>/clock/`: a static page (`clockdash/index.html`) that reads two JSON files written by the collector (`clockdash/clockdash.py`):

| File | Written | Contents |
|---|---|---|
| `/run/clockdash/status.json` | every 5 s | chrony tracking, sources and sourcestats; gpsd sky and fix; the last 15 min of PPS, PPSP and NMEA samples with statistics; kernel-minus-poller pairs; ppspoll health; Pi health |
| `/run/clockdash/history.json` | every 60 s | 48 h of 1-minute summaries (also saved to `/var/lib/clockdash/history.json` every 5 min) |

The collector uses only the Python standard library and runs as root under a sandboxed systemd unit. It needs root for `/var/log/chrony`, the journal and `vcgencmd`.

## Status tiles

Each tile shows its status in three ways: a coloured bar on the left with a light tint, an icon with a word (✓ good · ⚠ fair · ⚠ poor · ✕ bad), and its thresholds in a tooltip on hover. The colour never carries the meaning on its own.

Under each tile (except the temperature coefficient, which has no stored history) is a row of 24 candles covering the selected history range (1, 6, 24 or 48 h). Each candle's thin wick runs from the minimum to the maximum in its slice of time, and the short thick bar marks the average. The newest candle is drawn in the text colour. Hovering over a candle shows its time span with the min, average and max. Signed values (clock offset, NMEA) get a dashed zero line. Sources: offset `sys_offset`, jitter tiles `pps_noise` / `ppsp_noise`, poller `ppsp_drop`, crystal `freq`, satellites `usat`, NMEA `nmea_median`, temperature `temp`, under-voltage tile `core_v`.

| Tile | Graded on | Good | Fair | Poor | Bad |
|---|---|---|---|---|---|
| System clock offset | larger of the current offset and chrony's last correction | ≤ 1 µs | ≤ 10 µs | ≤ 100 µs | more, or not synchronised |
| PPS jitter (kernel) | per-pulse noise of the kernel PPS, 5 min (see below) | ≤ 1 µs | ≤ 2 µs | ≤ 5 µs | more, or no samples |
| PPSP jitter (poller) | per-pulse noise of ppspoll, 5 min | ≤ 50 ns | ≤ 100 ns | ≤ 300 ns | more, or no samples |
| PPS poller | % of pulses dropped + missed (15 min) | ≤ 30 % | ≤ 50 % | ≤ 80 % | more, or not running |
| Crystal frequency | chrony skew (also bad if \|frequency\| > 100 ppm) | ≤ 0.01 ppm | ≤ 0.05 | ≤ 0.2 | more |
| Satellites | satellites used in the fix | ≥ 6 | 5 | 4 | no 3D fix |
| NMEA offset (5 min) | \|median\| after correction | ≤ 5 ms | ≤ 20 ms | ≤ 100 ms | more |
| CPU temperature | SoC temperature | ≤ 70 °C | ≤ 75 | ≤ 80 | > 80, or throttling now |
| Under-voltage (24 h) | kernel "Undervoltage detected" events | 0 | ≤ 5 | ≤ 20 | more, or low right now |
| Temperature coefficient | \|slope\| of frequency against temperature | ≤ 0.05 ppm/°C | ≤ 0.1 | ≤ 0.3 | more |

**Per-pulse noise** is the robust spread (IQR/1.349) of differences between consecutive-second samples, divided by √2. A plain standard deviation of raw offsets over a minute mostly measures the *system clock* drifting between chrony's 16 s corrections (tens of ns per second when the temperature changes), not the PPS source. Differencing cancels that slow drift. The raw 1-minute standard deviation is still shown in each tile's note. The two jitter tiles use different scales because the two methods differ by more than tenfold. The source chrony is using is marked "★ reference".

chrony's **RMS offset** is shown but deliberately not graded. It is a slowly decaying average of past corrections, so after one disturbance (for example a clock step) it stays high for hours while the clock itself is already at a few ns.

## Panels

- **Sync status:** green when chrony is locked to PPSP at stratum 1; amber when it has fallen back to the kernel PPS or another source; red when not synchronised.
- **Sky view and signal strength:** every satellite from gpsd's SKY report, marked as used or not used, with the GNSS system and SNR.
- **Per-pulse charts (last 15 min):** PPSP, kernel PPS, kernel minus poller (same pulse), and NMEA. Outliers are clipped to the chart edge and counted in the subtitle.
- **History (1 / 6 / 24 / 48 h):** system offset, PPSP jitter, kernel PPS jitter, poller drop %, kernel-minus-poller median, crystal frequency, temperature, satellites used, NMEA median.
- **Stability factors:** frequency against temperature (scatter with least-squares slope), temperature rate of change per 10 min, CPU use, under-voltage events per hour, core voltage, CPU clock.
- **Tables:** chrony sources (reach in octal), tracking, PPS poller (state, allowed CPUs, other tasks on core 3, CPU use, counters, edge interval), GPS receiver, Pi health (throttle flags decoded).

## Privacy

The GPS receiver table shows the position to 5 decimal places (about 1 m). If the Pi is reachable from outside your LAN, protect `/clock/` with authentication or delete the "Position" row in `index.html`.
