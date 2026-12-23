# One-off: receiver settings for timing (static hold 20 cm/s, maxSVs 32, SBAS corrections
# without SBAS ranging), saved to BBR/flash/EEPROM. gpsd does not touch these, so they survive
# gpsd restarts. Uses ubx-navdb's gpsd I/O. Run as root: sudo python3 tools/ubx-timing-cfg.py
import importlib.machinery, importlib.util, struct, time
ld = importlib.machinery.SourceFileLoader("navdb", "/usr/local/sbin/ubx-navdb")
sp = importlib.util.spec_from_loader("navdb", ld); m = importlib.util.module_from_spec(sp); ld.exec_module(m)
rx = m.Receiver()

def setcfg(mid, payload, name):
    for _ in range(3):
        rx.send(m.ubx(0x06, mid, payload))
        end = time.monotonic() + 2
        while time.monotonic() < end:
            rx._read()
            for f in rx.frames():
                if f[2] == 0x05 and f[6:8] == bytes((0x06, mid)):
                    print(name, "ACK" if f[3] == 1 else "NAK"); return f[3] == 1
    print(name, "no reply"); return False

nav5 = bytearray(rx.poll(0x06, 0x24)); x5 = bytearray(rx.poll(0x06, 0x23)); sb = bytearray(rx.poll(0x06, 0x16))
print("before: staticHold", nav5[22], "cm/s maxDist", struct.unpack_from("<H", nav5, 28)[0], "| maxSVs", x5[11], "| SBAS usage", hex(sb[1]))
struct.pack_into("<H", nav5, 0, 0x0040); nav5[22] = 20
struct.pack_into("<HHI", x5, 0, x5[0] | x5[1] << 8, 0x0004, 0); x5[11] = 32
sb[1] = 0x02
ok = setcfg(0x24, bytes(nav5), "CFG-NAV5 static hold 20 cm/s") & setcfg(0x23, bytes(x5), "CFG-NAVX5 maxSVs 32") & setcfg(0x16, bytes(sb), "CFG-SBAS usage diffCorr only")
if ok:
    setcfg(0x09, struct.pack("<IIIB", 0, 0x1f1f, 0, 0x17), "CFG-CFG save (BBR, flash, EEPROM)")
time.sleep(1)
nav5 = rx.poll(0x06, 0x24); x5 = rx.poll(0x06, 0x23); sb = rx.poll(0x06, 0x16)
print("after:  staticHold", nav5[22], "cm/s maxDist", struct.unpack_from("<H", nav5, 28)[0], "| maxSVs", x5[11], "| SBAS usage", hex(sb[1]), "| dynModel", nav5[2], "minElev", nav5[12])
