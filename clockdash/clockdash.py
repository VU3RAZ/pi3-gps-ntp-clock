#!/usr/bin/python3
"""clockdash collector: GPS + chrony + PPS + Pi health -> JSON for the /clock/ dashboard.

Writes (atomically):
  /run/clockdash/status.json   every 5 s: chrony tracking/sources/sourcestats, gpsd sky/fix,
                               last 15 min of PPS, PPSP (core-3 poller) and NMEA refclock samples,
                               ppspoll per-minute counters, Pi health
  /run/clockdash/history.json  every 60 s: 48 h of 1-minute summaries
State: /var/lib/clockdash/history.json (persisted every 5 min and at exit).
Stdlib only. Runs as root (needs /var/log/chrony and /dev/vcio), sandboxed by systemd.
"""
import collections
import csv
import datetime as dt
import json
import os
import re
import signal
import socket
import statistics
import subprocess
import threading
import time

RUN = "/run/clockdash"
STATE = "/var/lib/clockdash/history.json"
REFLOG = "/var/log/chrony/refclocks.log"
THERMAL_CSV = "/var/log/pi-thermal/pi-thermal.csv"
HIST_MAX = 48 * 60
SAMPLES_MAX = 900          # 15 min of 1 Hz refclock samples
GNSS = {0: "GPS", 1: "SBAS", 2: "Galileo", 3: "BeiDou", 4: "IMES", 5: "QZSS", 6: "GLONASS", 7: "NavIC"}
GNSS_LETTER = {0: "G", 1: "S", 2: "E", 3: "C", 4: "I", 5: "J", 6: "R", 7: "I"}


def write_json(path, obj):
    tmp = path + ".tmp"
    data = json.dumps(obj, separators=(",", ":"))   # dumps uses the C encoder; dump(obj, f) does not
    with open(tmp, "w") as f:
        f.write(data)
    os.chmod(tmp, 0o644)
    os.replace(tmp, path)


def pstdev(v):
    """Population standard deviation in plain floats (statistics.pstdev uses exact fractions: slow)."""
    n = len(v)
    if n < 2:
        return 0.0
    m = sum(v) / n
    return (sum((x - m) ** 2 for x in v) / n) ** 0.5


def fnum(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


# ---------------------------------------------------------------- gpsd
SKY_POLL = 10   # s between NAV-SAT polls


class Gpsd(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True)
        self.lock = threading.Lock()
        self.sky = None
        self.tpv = None
        self.device = None
        self.last_msg = 0.0

    def run(self):
        while True:
            try:
                s = socket.create_connection(("127.0.0.1", 2947), 5)
                s.settimeout(30)
                s.sendall(b'?WATCH={"enable":true,"json":true}\n')
                f = s.makefile("r", encoding="utf-8", errors="replace")
                for line in f:
                    try:
                        d = json.loads(line)
                    except ValueError:
                        continue
                    c = d.get("class")
                    with self.lock:
                        self.last_msg = time.time()
                        if c == "SKY" and d.get("satellites"):
                            self.sky = d
                        elif c == "TPV":
                            self.tpv = d
                        elif c == "DEVICES" and d.get("devices"):
                            self.device = d["devices"][0]
                        elif c == "DEVICE":
                            self.device = d
            except OSError:
                pass
            time.sleep(5)

    def poll_sky(self):
        """Ask the receiver for UBX-NAV-SAT every SKY_POLL s, half-way through the second.

        The receiver no longer sends NAV-SAT on its own (sbin/ubx-msgrates): sent right after
        the epoch's time messages, its ~400 bytes made gpsd stamp some seconds ~35 ms late.
        A poll answered mid-second keeps it well clear of them; gpsd still turns the reply
        into the SKY report read above. Needs root (gpsd's control socket)."""
        frame = bytes.fromhex("b56201350000" "36a3")
        while True:
            time.sleep(SKY_POLL - time.time() % SKY_POLL + 0.5)
            with self.lock:
                path = (self.device or {}).get("path") or "/dev/serial0"
            try:
                c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                c.settimeout(2)
                c.connect("/run/gpsd.sock")
                c.sendall(b"&" + path.encode() + b"=" + frame.hex().encode() + b"\n")
                c.recv(64)
                c.close()
            except OSError:
                pass

    def snapshot(self):
        with self.lock:
            sky, tpv, dev, last = self.sky, self.tpv, self.device, self.last_msg
        sats = []
        for x in (sky or {}).get("satellites", []):
            g = x.get("gnssid", 0)
            sats.append({
                "id": f"{GNSS_LETTER.get(g, '?')}{x.get('svid', x.get('PRN'))}",
                "sys": GNSS.get(g, str(g)), "prn": x.get("PRN"),
                "el": x.get("el"), "az": x.get("az"), "snr": x.get("ss"),
                "used": bool(x.get("used")), "health": x.get("health"),
            })
        t = tpv or {}
        return {
            "age_s": round(time.time() - last, 1) if last else None,
            "device": {k: (dev or {}).get(k) for k in ("path", "driver", "subtype", "bps", "activated")},
            "fix": {k: t.get(k) for k in ("mode", "status", "time", "lat", "lon", "altMSL", "altHAE",
                                         "eph", "epv", "ept", "sep", "speed", "leapseconds")},
            "dop": {k: (sky or {}).get(k) for k in ("hdop", "vdop", "pdop", "tdop", "gdop")},
            "nsat": len(sats), "usat": sum(1 for s in sats if s["used"]),
            "satellites": sats,
        }


# ---------------------------------------------------------------- chrony refclock log follower
class RefclockFollower:
    def __init__(self):
        self.pps = collections.deque(maxlen=SAMPLES_MAX)
        self.ppsp = collections.deque(maxlen=SAMPLES_MAX)
        self.nmea = collections.deque(maxlen=SAMPLES_MAX)
        self.f = None
        self.ino = None

    def _open(self):
        try:
            f = open(REFLOG, "r", errors="replace")
        except OSError:
            return
        st = os.fstat(f.fileno())
        if self.f is None:                       # first open: start from the last ~2000 lines
            f.seek(max(0, st.st_size - 2000 * 90))
            f.readline()
        if self.f:
            self.f.close()
        self.f, self.ino = f, st.st_ino

    def poll(self):
        try:
            if self.f is None or os.stat(REFLOG).st_ino != self.ino:
                self._open()
        except OSError:
            return
        if not self.f:
            return
        for line in self.f:
            p = line.split()
            if len(p) < 9 or p[0].startswith("="):
                continue
            try:
                ts = dt.datetime.fromisoformat(f"{p[0]}T{p[1][:15]}+00:00").timestamp()
                off = float(p[7])
            except ValueError:
                continue
            if p[2] == "PPS":
                self.pps.append((round(ts, 3), off))
            elif p[2] == "PPSP":
                self.ppsp.append((round(ts, 3), off))
            elif p[2] == "NMEA":
                self.nmea.append((round(ts, 3), off))


# ---------------------------------------------------------------- chrony + Pi health
def chronyc(*args):
    try:
        out = subprocess.run(["chronyc", "-c", "-n", *args], capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.TimeoutExpired):
        return []
    return [r for r in csv.reader(out.splitlines()) if r]


def chrony_state():
    tr = chronyc("tracking")
    tracking = {}
    if tr and len(tr[0]) >= 14:
        r = tr[0]
        tracking = {
            "ref_id": r[0], "ref_name": r[1], "stratum": int(r[2]), "ref_time": fnum(r[3]),
            "system_offset_s": fnum(r[4]), "last_offset_s": fnum(r[5]), "rms_offset_s": fnum(r[6]),
            "freq_ppm": fnum(r[7]), "resid_freq_ppm": fnum(r[8]), "skew_ppm": fnum(r[9]),
            "root_delay_s": fnum(r[10]), "root_dispersion_s": fnum(r[11]),
            "update_interval_s": fnum(r[12]), "leap": r[13],
        }
    stats = {r[0]: r for r in chronyc("sourcestats") if len(r) >= 8}
    sources = []
    for r in chronyc("sources"):
        if len(r) < 10:
            continue
        s = stats.get(r[2])
        sources.append({
            "mode": r[0], "state": r[1], "name": r[2], "stratum": int(r[3]), "poll": int(r[4]),
            "reach": r[5], "last_rx_s": fnum(r[6]), "offset_s": fnum(r[8]), "error_s": fnum(r[9]),
            "np": int(s[1]) if s else None, "span_s": fnum(s[3]) if s else None,
            "freq_ppm": fnum(s[4]) if s else None, "skew_ppm": fnum(s[5]) if s else None,
            "sd_s": fnum(s[7]) if s else None,
        })
    return tracking, sources


THROTTLE_BITS = {0: "under-voltage now", 1: "frequency capped now", 2: "throttled now", 3: "soft temp limit now",
                 16: "under-voltage occurred", 17: "frequency capping occurred", 18: "throttling occurred",
                 19: "soft temp limit occurred"}


_cpu_prev = None


def cpu_util():
    """CPU busy % since the previous call (from /proc/stat)."""
    global _cpu_prev
    try:
        v = [int(x) for x in open("/proc/stat").readline().split()[1:]]
    except (OSError, ValueError):
        return None
    idle, total = v[3] + v[4], sum(v)
    prev, _cpu_prev = _cpu_prev, (idle, total)
    if not prev or total == prev[1]:
        return None
    return round(100 * (1 - (idle - prev[0]) / (total - prev[1])), 1)


def vc(cmd):
    try:
        return subprocess.run(["vcgencmd", *cmd], capture_output=True, text=True, timeout=3).stdout.strip()
    except (OSError, subprocess.TimeoutExpired):
        return ""


def pi_health():
    h = {}
    h["cpu_util"] = cpu_util()
    try:
        h["cpu_mhz"] = int(open("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq").read()) / 1000
    except (OSError, ValueError):
        pass
    try:
        h["core_v"] = float(vc(["measure_volts", "core"]).split("=")[1].rstrip("V"))
    except (ValueError, IndexError):
        pass
    try:
        h["temp_c"] = int(open("/sys/class/thermal/thermal_zone0/temp").read()) / 1000
    except (OSError, ValueError):
        pass
    try:
        v = int(vc(["get_throttled"]).split("=")[1], 16)
        h["throttled"] = hex(v)
        h["throttled_flags"] = [t for b, t in THROTTLE_BITS.items() if v & (1 << b)]
        h["undervolt_now"] = bool(v & 1)
        h["capped_now"] = bool(v & 2) or bool(v & 4)
    except (ValueError, IndexError):
        pass
    try:
        h["load"] = [float(x) for x in open("/proc/loadavg").read().split()[:3]]
        h["uptime_s"] = float(open("/proc/uptime").read().split()[0])
    except (OSError, ValueError):
        pass
    return h


def pulse_noise(samples, since):
    """Per-pulse noise of a PPS source, insensitive to the system clock's slow wander: differences of
    consecutive-second samples / sqrt(2). Returns robust (IQR/1.349) and plain std dev, in seconds."""
    pts = [(round(t), o) for t, o in samples if t >= since]
    d = [b[1] - a[1] for a, b in zip(pts, pts[1:]) if b[0] - a[0] == 1 and abs(b[1] - a[1]) < 20e-6]
    if len(d) < 10:
        return None
    d.sort()
    n = len(d)
    iqr = d[(3 * n) // 4] - d[n // 4]
    return {"n": n, "robust": iqr / 1.349 / 2 ** 0.5, "sd": pstdev(d) / 2 ** 0.5}


def kernel_minus_poller(pps, ppsp):
    """Per-second difference kernel PPS - PPSP (both as chrony logs them, after configured offsets)."""
    k = {round(t): o for t, o in pps}
    return [(round(t), k[round(t)] - o) for t, o in ppsp if round(t) in k]


def cpulist(spec):
    """'0-2,3' -> {'0','1','2','3'}"""
    out = set()
    for part in spec.split(","):
        if "-" in part:
            a, b = part.split("-")
            out.update(str(i) for i in range(int(a), int(b) + 1))
        elif part:
            out.add(part)
    return out


class PollerStats:
    """ppspoll health: its per-minute journal counters plus process/CPU state from /proc."""
    LINE = re.compile(r"sent (\d+), dropped \(gap>(\d+) ns\) (\d+), missed (\d+), socket errors (\d+), mean gap (\d+) ns")

    def __init__(self):
        self.last_cpu = None          # (wall, jiffies)
        self.minutes = []             # (epoch, sent, dropped, missed, sockerr, gap_ns) — last 15
        self.pid = None
        self.others = []
        self.others_t = 0.0

    def _pid(self):
        if self.pid:
            try:
                if open(f"/proc/{self.pid}/comm").read().strip() == "ppspoll":
                    return self.pid
            except OSError:
                pass
        self.pid = self._find_pid()
        return self.pid

    def _find_pid(self):
        for d in os.listdir("/proc"):
            if d.isdigit():
                try:
                    if open(f"/proc/{d}/comm").read().strip() == "ppspoll":
                        return int(d)
                except OSError:
                    pass
        return None

    def refresh_journal(self):
        try:
            out = subprocess.run(["journalctl", "-u", "ppspoll", "-q", "-o", "short-unix", "--since", "-16min",
                                  "--no-pager"], capture_output=True, text=True, timeout=10).stdout
        except (OSError, subprocess.TimeoutExpired):
            return
        rows = []
        for line in out.splitlines():
            m = self.LINE.search(line)
            if m:
                try:
                    t = round(float(line.split()[0]))
                except ValueError:
                    continue
                sent, maxgap, dropped, missed, sockerr, gap = map(int, m.groups())
                rows.append((t, sent, dropped, missed, sockerr, gap, maxgap))
        self.minutes = rows[-15:]

    def _others(self, pid):
        others = []
        for d in os.listdir("/proc"):
            if d.isdigit() and int(d) != pid:
                try:
                    st = open(f"/proc/{d}/stat").read().rsplit(")", 1)[1].split()
                    comm = open(f"/proc/{d}/comm").read().strip()
                    if int(st[1]) == 2 or int(st[36]) != 3:      # kernel thread, or last ran elsewhere
                        continue
                    allowed = next((ln.split()[1] for ln in open(f"/proc/{d}/status") if ln.startswith("Cpus_allowed_list")), "")
                    if allowed == "0-3" and comm in ("systemd", "init"):
                        continue
                    if "3" in cpulist(allowed):
                        others.append(comm)
                except (OSError, IndexError, ValueError):
                    pass
        return sorted(set(others))

    def snapshot(self):
        pid = self._pid()
        snap = {"running": pid is not None}
        if pid:
            try:
                st = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
                jiff = int(st[11]) + int(st[12])          # utime + stime
                snap["last_cpu"] = int(st[36])
                snap["rt_priority"] = int(st[37])
                now = time.monotonic()
                if self.last_cpu and now > self.last_cpu[0]:
                    snap["cpu_pct"] = round(100 * (jiff - self.last_cpu[1]) / os.sysconf("SC_CLK_TCK") / (now - self.last_cpu[0]), 2)
                self.last_cpu = (now, jiff)
                for line in open(f"/proc/{pid}/status"):
                    if line.startswith("Cpus_allowed_list"):
                        snap["cpus_allowed"] = line.split()[1]
            except (OSError, IndexError, ValueError):
                pass
        # other tasks currently allowed on the poller's core (full /proc scan: once a minute)
        if time.monotonic() - self.others_t >= 60:
            self.others_t = time.monotonic()
            self.others = self._others(pid)
        snap["others_on_core3"] = self.others
        m = self.minutes
        snap["minutes"] = [{"t": r[0], "sent": r[1], "dropped": r[2], "missed": r[3], "sockerr": r[4], "gap_ns": r[5]} for r in m]
        if m:
            sent, dropped, missed = sum(r[1] for r in m), sum(r[2] for r in m), sum(r[3] for r in m)
            tot = sent + dropped + missed
            snap["last"] = snap["minutes"][-1]
            snap["max_gap_ns"] = m[-1][6]
            snap["window_min"] = len(m)
            snap["sent"], snap["dropped"], snap["missed"] = sent, dropped, missed
            snap["drop_pct"] = round(100 * dropped / tot, 1) if tot else None
            snap["mean_gap_ns"] = round(sum(r[5] * r[1] for r in m) / sent) if sent else None
        return snap


def undervolt_events():
    """Kernel 'Undervoltage detected!' timestamps (epoch s) over the last 48 h, from the journal."""
    try:
        out = subprocess.run(["journalctl", "-k", "-q", "-o", "short-unix", "--since", "-48h", "--no-pager",
                              "--grep", "Undervoltage detected"], capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return []
    ev = []
    for line in out.splitlines():
        try:
            ev.append(round(float(line.split()[0])))
        except (ValueError, IndexError):
            pass
    return ev


def stats(vals):
    if not vals:
        return None
    s = sorted(vals)
    n = len(s)
    return {"n": n, "mean": sum(s) / n, "sd": pstdev(s),
            "median": s[n // 2], "p5": s[int(n * 0.05)], "p95": s[min(n - 1, int(n * 0.95))],
            "min": s[0], "max": s[-1]}


# ---------------------------------------------------------------- history
def load_history():
    try:
        h = json.load(open(STATE))
        if isinstance(h, list):
            return collections.deque(h, maxlen=HIST_MAX)
    except (OSError, ValueError):
        pass
    hist = collections.deque(maxlen=HIST_MAX)
    try:                                         # seed from the 24 h thermal/chrony logger
        for r in csv.DictReader(open(THERMAL_CSV)):
            t = dt.datetime.strptime(r["utc"], "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=dt.timezone.utc).timestamp()
            hist.append({"t": t, "sys_offset": fnum(r["sys_offset_s"]), "rms_offset": fnum(r["rms_offset_s"]),
                         "freq": fnum(r["freq_ppm"]), "skew": fnum(r["skew_ppm"]), "temp": fnum(r["temp_c"]),
                         "load": fnum(r["load1"]), "cpu_mhz": fnum(r.get("arm_mhz")), "core_v": fnum(r.get("volts")),
                         "uv": bool(int(r.get("throttled") or "0", 16) & 1)})
    except (OSError, KeyError, ValueError):
        pass
    return hist


def main():
    os.makedirs(RUN, exist_ok=True)
    os.makedirs(os.path.dirname(STATE), exist_ok=True)
    gps = Gpsd()
    gps.start()
    threading.Thread(target=gps.poll_sky, daemon=True).start()
    ref = RefclockFollower()
    poller = PollerStats()
    hist = load_history()
    stop = threading.Event()

    def save(*_):
        try:
            write_json(STATE, list(hist))
        except OSError:
            pass

    def on_term(*_):
        save()
        stop.set()

    signal.signal(signal.SIGTERM, on_term)
    signal.signal(signal.SIGINT, on_term)
    last_min = last_save = 0.0
    minute = {"uv": False, "cap": False, "util": []}
    uv_events = []
    while not stop.is_set():
        now = time.time()
        ref.poll()
        tracking, sources = chrony_state()
        g = gps.snapshot()
        health = pi_health()
        minute["uv"] |= bool(health.get("undervolt_now"))
        minute["cap"] |= bool(health.get("capped_now"))
        if health.get("cpu_util") is not None:
            minute["util"].append(health["cpu_util"])
        health["undervolt_events"] = uv_events
        health["undervolt_24h"] = sum(1 for t in uv_events if t > now - 86400)
        pps_recent = [o for t, o in ref.pps if t > now - 60]
        ppsp_recent = [o for t, o in ref.ppsp if t > now - 60]
        diff = kernel_minus_poller(ref.pps, ref.ppsp)
        if now - last_min >= 60:
            poller.refresh_journal()
        pstat = poller.snapshot()
        nmea_recent = [o for t, o in ref.nmea if t > now - 300]
        status = {
            "time": now, "tracking": tracking, "sources": sources, "gps": g, "pi": health,
            "pps": {"samples": list(ref.pps), "stats_1min": stats(pps_recent), "noise_5min": pulse_noise(ref.pps, now - 300),
                    "stats_15min": stats([o for _, o in ref.pps])},
            "ppsp": {"samples": list(ref.ppsp), "stats_1min": stats(ppsp_recent), "noise_5min": pulse_noise(ref.ppsp, now - 300),
                     "stats_15min": stats([o for _, o in ref.ppsp]), "poller": pstat},
            "kernel_minus_poller": {"samples": diff, "stats_15min": stats([d for _, d in diff])},
            "nmea": {"samples": list(ref.nmea), "stats_5min": stats(nmea_recent),
                     "stats_15min": stats([o for _, o in ref.nmea])},
        }
        try:
            write_json(os.path.join(RUN, "status.json"), status)
        except OSError:
            pass
        if now - last_min >= 60:
            if not last_min:
                uv_events = undervolt_events()
            last_min = now
            ps = stats(pps_recent)
            ns = stats(nmea_recent)
            qs = stats(ppsp_recent)
            ds = stats([d for t, d in diff if t > now - 60])
            pl = pstat.get("last") or {}
            ptot = (pl.get("sent") or 0) + (pl.get("dropped") or 0) + (pl.get("missed") or 0)
            hist.append({
                "t": round(now), "sys_offset": tracking.get("system_offset_s"),
                "rms_offset": tracking.get("rms_offset_s"), "freq": tracking.get("freq_ppm"),
                "skew": tracking.get("skew_ppm"), "temp": health.get("temp_c"),
                "load": (health.get("load") or [None])[0],
                "pps_sd": ps["sd"] if ps else None, "pps_mean": ps["mean"] if ps else None,
                "nmea_median": ns["median"] if ns else None,
                "ppsp_sd": qs["sd"] if qs else None, "ppsp_mean": qs["mean"] if qs else None,
                "ppsp_noise": (pulse_noise(ref.ppsp, now - 300) or {}).get("robust"),
                "pps_noise": (pulse_noise(ref.pps, now - 300) or {}).get("robust"),
                "kmp_median": ds["median"] if ds else None,
                "ppsp_drop": round(100 * pl["dropped"] / ptot, 1) if ptot else None,
                "ppsp_missed": pl.get("missed"), "ppsp_gap": pl.get("gap_ns"),
                "usat": g["usat"], "nsat": g["nsat"], "hdop": g["dop"].get("hdop"),
                "ref": tracking.get("ref_name"),
                "cpu_util": round(statistics.fmean(minute["util"]), 1) if minute["util"] else None,
                "cpu_mhz": health.get("cpu_mhz"), "core_v": health.get("core_v"),
                "uv": minute["uv"], "cap": minute["cap"],
            })
            uv_events = undervolt_events()
            minute = {"uv": False, "cap": False, "util": []}
            try:
                write_json(os.path.join(RUN, "history.json"), list(hist))
            except OSError:
                pass
        if now - last_save >= 300:
            last_save = now
            save()
        stop.wait(5)


if __name__ == "__main__":
    main()
