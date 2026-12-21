# Hardware options: what limits this clock and what would improve it

Notes from December 2026 on where the remaining error comes from on the Pi 3 + NEO-M8N build, and which receivers, boards and oscillators would do better. Prices are Indian retail (incl. GST) seen on 21 Dec 2026 and will change. Items marked *(unverified)* are from memory and need a datasheet or schematic check before buying or wiring.

## 1. Where the error comes from now

| Source | Size | Notes |
|---|---|---|
| ppspoll timing step + fit residual | ~28 ns per pulse | GPIO polling on the isolated core 3 ([measurements.md](measurements.md) §3) |
| u-blox PPS sawtooth (qErr) | ±10 ns, 6 ns rms | Hidden by the poller's noise and averages out within seconds; correcting it gave no gain here ([measurements.md](measurements.md), "u-blox qErr") |
| Pi crystal wander | 0.5–2 ppb over minutes; occasional 40 ppb steps | Dominates the minute-scale offset. Halved by polling PPSP every 4 s instead of 16 s |
| Network path to clients | 10–100 µs | USB-attached Ethernet on the Pi 3, plus each client's OS. Irrelevant for ordinary NTP clients; matters for PTP |

With `poll 2 filter 4` the system clock sits within 15 ns (p95) of the PPS. Further gains need better hardware in one of three places: the **receiver**, the **pulse timestamping**, or the **oscillator**.

## 2. GPS receiver

### The module in this build

The board is a generic GY-GPS6MV2 with a module labelled NEO-M8N-0-10. u-blox's PCN UBX-15030279 says a genuine -0-10 ships with firmware SPG 3.01 (`FWVER=SPG 3.01`, `PROTVER=18.00`, `MOD=NEO-M8N-0`). This one reports `2.01 (75331)`, `PROTVER 15.00` and no FWVER/MOD lines: ROM 2.01 firmware with no flash image. So the label is not genuine. **Do not flash it.**

What SPG 3.01 would add (u-blox migration guide UBX-15028330), and whether it helps timing:

| 3.01 feature | Timing value |
|---|---|
| Galileo (flash firmware only) | More satellites, fewer fades; no change to pulse quality |
| BeiDou cold-start sensitivity −138 → −143 dBm | Faster first fix only |
| NAV-TIMELS, NAV-TIMEBDS/GAL/GLO | Leap-second and per-GNSS time info; chrony does not need them |
| CFG-TP5 time base Galileo/BeiDou, UTC standard selection | Minor |
| Spoofing flag, message signing, geofence, power save, wrist model | None |

A static look at a genuine SPG 3.01 image confirmed that its UBX message tables contain **no timing mode** (no CFG-TMODE2/TMODE3, no TIM-SVIN) and no oscillator control (no CFG-SMGR/DOSC/ESRC). SPG firmware cannot be turned into timing firmware. The firmware image is proprietary and is not part of this repository.

### Timing receivers

Timing variants add a **fixed-position (survey-in) mode**: once the position is known, the receiver needs only one satellite to keep the PPS correct, and the pulse is cleaner.

| Module | Bands | PPS accuracy (approx.) | Notes |
|---|---|---|---|
| LEA-5T / LEA-6T / NEO-6T | GPS L1 | 30–50 ns | Old, discontinued |
| **NEO-M8T** | L1, multi-GNSS | ~20 ns | Same NEO footprint as the NEO-M8N. Closest upgrade; ~₹3–5k |
| LEA-M8T | L1, multi-GNSS | ~20 ns | LEA package |
| LEA-M8F | L1, multi-GNSS | ~20 ns | Can discipline an external VCTCXO/OCXO; probably near end of life |
| **ZED-F9T** | L1 + L2/L5 | ~5 ns, better in differential mode | Current reference timing module; needs a dual-band antenna. Board + antenna roughly ₹25–35k |
| LEA-F9T *(unverified)* | dual-band | ~5 ns | LEA-package F9T for telecom timing |
| NEO-F10T | L1 + L5 | ~5 ns class | Dual-band in the NEO footprint; needs an L1/L5 antenna |

Buy only from authorised distributors. Relabelled M8030-based modules are common in "M8T" and "F9T" listings, as on this board.

## 3. Time-server platform

The Pi 3 timestamps the PPS by polling a GPIO on an isolated core (~28 ns per pulse). Its Ethernet is on USB, so it cannot timestamp network packets in hardware. Any platform below fixes one or both. Each still needs a better oscillator (§4) for the largest gain.

| Platform | Price (Dec 2026) | PPS timestamping | Network timestamping | Reuses this repo | Effort |
|---|---|---|---|---|---|
| Raspberry Pi 3 (now) | – | GPIO polling, ~28 ns | Software, USB Ethernet | – | – |
| **Raspberry Pi CM4 + official IO board** | IO board ₹3,542; CM4 Lite 1 GB ₹7,661, 2 GB/16 GB no Wi-Fi ₹9,999; 12 V supply extra | PPS into the BCM54210PE PHY's SYNC_IN, ns-level *(confirm the IO board brings SYNC_IN to a header)* | PTP in the PHY | **Yes:** chrony, gpsd, dashboard | Low |
| **Teensy 4.1** (NXP i.MX RT1062, 600 MHz) | ₹3,592 + RJ45 MagJack kit (not stocked; ~₹50–500) | Timer capture at 150 MHz, ~7 ns | IEEE 1588 in the ENET MAC (QNEthernet library) | No | Medium |
| **NUCLEO-H753ZI** (STM32H753, 480 MHz) | ₹5,319 | TIM2 32-bit capture, ~4 ns at 240 MHz | IEEE 1588 in the ETH MAC; RJ45 + LAN8742A on board | No | Medium–high |
| NUCLEO-H723ZG (550 MHz) | ₹5,612 | as H753ZI | as H753ZI | No | Medium–high |
| NUCLEO-H755ZI-Q (dual core) | ₹5,769 | as H753ZI | as H753ZI | No | Higher (dual core, on-chip SMPS noise) |
| TI EK-TM4C1294XL LaunchPad *(price unverified)* | ~₹2.5–3.5k | Timer capture at 120 MHz | IEEE 1588; MAC+PHY in the chip, RJ45 on board | No | Medium |
| ESP32-P4 Ethernet board *(PTP support unverified)* | ~₹2–3k | Timer capture | PTP in the EMAC (to confirm) | No | Medium |
| W5500-EVB-Pico (RP2040 + W5500) | ~₹1–1.5k | PIO at 8 ns | **None:** software, µs-level | No | Medium |
| NXP FRDM-K64F, Renesas EK-RA6M5, Microchip SAME54 Xplained | ~₹4–7k | Timer capture | IEEE 1588 | No | Medium; fewer hobby examples |

### Cheaper STM32 kits (bare board + LAN8720 module + ST-LINK clone)

| Board | Board price | Total with LAN8720 (₹321) and ST-LINK clone (~₹300) |
|---|---|---|
| WeAct STM32H723VGT6 core board | ₹2,099 | ≈ ₹2,700 |
| STM32F407VET6 board | ₹1,999 | ≈ ₹2,600 |
| WeAct STM32H743VIT6 board | ₹2,649 | ≈ ₹3,250 |

All three chips have an Ethernet MAC with IEEE 1588. The catch is nine 50 MHz RMII wires to the PHY module: unreliable on jumper wires over ~10 cm. The WeAct boards' LCD, SD and QSPI wiring must be checked against the RMII pins (PA1, PA2, PA7, PC1, PC4, PC5, PB11–PB13) and the PPS timer pin. Saving about ₹2,600 over the NUCLEO-H753ZI is rarely worth that.

### Boards that do not fit

- **NUCLEO-H7A3ZI-Q, H7B3, H7B0:** these chips have no Ethernet MAC.
- **STM32F407G-DISC1 (Discovery):** the chip has Ethernet but the board has no PHY or RJ45. It needs the old STM32F4DIS-BB base board or a LAN8720 module.
- **Nucleo-64 boards, Blue Pill and Black Pill (F103/F401/F411), G0/G4/L4/L5/U0/U5/WB boards:** no Ethernet MAC.
- **STM32H750:** has Ethernet, but only 128 KB of internal flash; code runs from QSPI.
- **STM32MP257F-DK:** a Linux processor board, effectively another Pi.

### Suggested paths

1. **Least new code:** CM4 + IO board. PPS goes to the PHY's SYNC_IN, chrony and ptp4l serve NTP and PTP, and the dashboard and repo carry over. ppspoll is no longer needed.
2. **Cheapest real upgrade:** Teensy 4.1. Ethernet with PTP is on the board.
3. **STM32:** NUCLEO-H753ZI (or H723ZG / H743ZI2).

## 4. Oscillator

On every platform above, minute-scale wander comes from the board's crystal. Today's system clock already follows the PPS to 15 ns (p95). The remaining wander is the crystal changing frequency with temperature, sometimes by 40 ppb within minutes. Options:

- **TCXO** (±0.5–2 ppm, roughly 10 times more stable with temperature): an easy swap on MCU boards that take an external HSE clock.
- **OCXO** (ppb-class): the step to single-digit-ns holdover and minute-scale stability. Needs power (~1–2 W warm-up) and a disciplining loop (EFC voltage from a DAC, or steering the MCU/PHY clock).
- **Monitoring the crystal temperature** with a DS18B20 next to the crystal shows whether the current offset steps are thermal before anything is bought.

## 5. Wiring the GPS to a NUCLEO-H753ZI (or H743ZI2)

*(unverified: check UM2407 before soldering)*

| GPS board | Nucleo pin | Label | Function |
|---|---|---|---|
| VCC | 5V | CN8 5V | GY board regulates to 3.3 V |
| GND | GND | – | |
| TX | PG9 | D0 (CN10) | USART6_RX |
| RX | PG14 | D1 (CN10) | USART6_TX (only for configuration) |
| PPS | PA5 | D13 (CN7) | TIM2_CH1 input capture, 32-bit; enable the internal pull-down |
| *(test output)* | PB5 | D22 (CN7) | ETH_PPS_OUT: board-generated 1 PPS, for comparison against the GPS PPS on a scope |

Pins to avoid on this board:
- Ethernet RMII: PA1, PA2, PA7, PC1, PC4, PC5, PG11, PG13, PB13.
- ST-LINK virtual serial port: PD8, PD9.
- LEDs: PB0, PE1, PB14.

PA5 is not 5 V tolerant. The NEO-M8's 3.3 V outputs are fine.

During development, one GPS can feed both the Pi and the new board:
- Connect GPS TX and PPS to both, with short branches and common ground.
- Only one side may drive the GPS RX pin.
- Both then see the same pulse and can be compared directly.
