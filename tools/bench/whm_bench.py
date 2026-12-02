#!/usr/bin/env python3
"""whm_bench.py - the WHM fleet's bench run, automated (0.74.2-rc9).

It drives the anchor's USB console (One), talks to the fleet over UDP and
HTTP from this computer, and checks what a program can check: every panel's
version, role, fleet key, strict mode, pins and heap; the fleet link's door
against unsigned, unapproved, forged, replayed and unsealed packets; the
HTTP endpoints and the write token; SSH; the patterns and screens, the
walker, the sounds; the OTA's skip path; one panel's reboot (its pins, key
and strict mode come back). What only eyes and ears can judge it prints as
LOOK or LISTEN, with the time (--ask waits for your y/n). It always ends
with every panel on 'fleet pattern walker'.

  python3 whm_bench.py                         # finds One on USB by its MAC
  python3 whm_bench.py --port /dev/ttyACM0 --watch /dev/ttyACM1
  python3 whm_bench.py --only A,B,C            # some sections (letters below)
  python3 whm_bench.py --skip I --ask
  python3 whm_bench.py --only J --fire-source http://192.168.1.20:8673

Sections: A One itself; B the fleet; C trust (the door); D display;
E walker; F media and music (the music screen's look - 'mp3 span', 'mp3
layout wall' - set and put back; the rest read-only unless --media /
--music, which also shows the one display across the strip in a show); G
sound; H the OTA's skip path; I persistence (reboots REBOOT_PANEL); J the
fire (0.76.0: Naomi's demo on every panel; with --fire-source, or a source
One already has, the live fire - one source, the same snapshots on every
panel, one across the strip, rotation, the frame); K restore (always runs,
even after a failure or Ctrl-C).

What it changes, and puts back: the patterns and screens (it ends on
'pattern walker'), a text banner (cleared), the walker's inputs and speed
(auto, at the speed it found), the life palette (the one it found), each
panel's music layout and span setting (rc10: as it found them), each
panel's fire settings and One's fire source (0.76.0: as it found them). It
reboots one panel in I (--no-reboot skips it). It never touches Wi-Fi, a
name, brightness, the clock, the SD card, the SSH keys or the fleet key; the
one identity it plants - 'Bench', heard from this computer, pending - it
forgets again ('keys forget Bench', which rc9 does without a new fleet key).
The forged packets come from this computer's address; every panel refuses
them and counts them (the trust line of 'sync status').

Everything goes to an output folder: the consoles' logs (One's and each
--watch port's), the UDP datagrams it heard (a summary) and report.txt.
Exit 0: no FAIL; 1: a FAIL; 2: a dependency, the port or the setup.
"""
# ==================== EDIT IF NEEDED ====================
VERSION = "0.76.0-rc13"           # what every panel should run
PANELS = ["One", "Two", "Three"]  # the fleet; the FIRST is the anchor, on USB
ONE_HOST = "one.local"            # the anchor's address (mDNS name or IP)
ONE_MAC = "9C:CC:01:FB:84:B8"     # finds the anchor's USB port (/dev/serial/by-id)
WATCH_MACS = ["90:E5:B1:D1:8C:54"]  # other panels on USB (Three): logged, and checked
REBOOT_PANEL = "Two"              # section I reboots this one
HEAP_WARN_KB = 40                 # internal heap at worst (min-ever) - BENCH-PROTOCOL T2
KNOWN_HOSTS = "whm-known_hosts"   # SSH: this run's own known_hosts (never ~/.ssh's)
SSH_USER = ""                     # empty: ssh's default user
UDP_PORT = 7777
BAUD = 115200
PORT_WAIT_S = 30                  # how long to wait for a USB port to (re)appear
# ========================================================
import argparse
import hashlib
import json
import os
import random
import re
import socket
import struct
import subprocess
import sys
import threading
import time
import traceback
import urllib.error
import urllib.request

if sys.version_info < (3, 6):
    print("needs Python 3.6 or newer")
    sys.exit(2)
try:
    import serial
except ImportError:
    print("needs pyserial:  sudo apt install python3-serial   (or: pip install pyserial)")
    sys.exit(2)
try:
    hashlib.blake2b(b"", digest_size=64)
except (AttributeError, ValueError):
    print("needs hashlib.blake2b (Python 3.6+ has it)")
    sys.exit(2)

# ---------------------------------------------------------------------------
# EdDSA over edwards25519 with BLAKE2b-512 - what the panels sign with
# (Monocypher 4's crypto_eddsa_*, main/monocypher.c: Ed25519's math, BLAKE2b
# in place of SHA-512; NOT RFC 8032's Ed25519). Pure Python, for the bench's
# own forger key. Checked at start against vectors made by the firmware's
# Monocypher (seed -> public key -> signature).
# ---------------------------------------------------------------------------
_P = 2 ** 255 - 19
_L = 2 ** 252 + 27742317777372353535851937790883648493
_D = -121665 * pow(121666, _P - 2, _P) % _P
_SQRT_M1 = pow(2, (_P - 1) // 4, _P)


def _h(*parts):
    h = hashlib.blake2b(digest_size=64)
    for p in parts:
        h.update(p)
    return h.digest()


def _recover_x(y, sign):
    if y >= _P:
        return None
    x2 = (y * y - 1) * pow(_D * y * y + 1, _P - 2, _P) % _P
    if x2 == 0:
        return None if sign else 0
    x = pow(x2, (_P + 3) // 8, _P)
    if (x * x - x2) % _P:
        x = x * _SQRT_M1 % _P
    if (x * x - x2) % _P:
        return None
    if (x & 1) != sign:
        x = _P - x
    return x


_GY = 4 * pow(5, _P - 2, _P) % _P
_GX = _recover_x(_GY, 0)
_G = (_GX, _GY, 1, _GX * _GY % _P)


def _padd(p, q):
    a = (p[1] - p[0]) * (q[1] - q[0]) % _P
    b = (p[1] + p[0]) * (q[1] + q[0]) % _P
    c = 2 * p[3] * q[3] * _D % _P
    d = 2 * p[2] * q[2] % _P
    e, f, g, h = b - a, d - c, d + c, b + a
    return (e * f % _P, g * h % _P, f * g % _P, e * h % _P)


def _pmul(s, p):
    q = (0, 1, 1, 0)
    while s:
        if s & 1:
            q = _padd(q, p)
        p = _padd(p, p)
        s >>= 1
    return q


def _penc(p):
    zi = pow(p[2], _P - 2, _P)
    x, y = p[0] * zi % _P, p[1] * zi % _P
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def _pdec(b):
    y = int.from_bytes(b, "little")
    s = y >> 255
    y &= (1 << 255) - 1
    x = _recover_x(y, s)
    return None if x is None else (x, y, 1, x * y % _P)


def _expand(seed):
    h = _h(seed)
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def ed_public(seed):
    return _penc(_pmul(_expand(seed)[0], _G))


def ed_sign(seed, msg):
    a, prefix = _expand(seed)
    A = _penc(_pmul(a, _G))
    r = int.from_bytes(_h(prefix, msg), "little") % _L
    R = _penc(_pmul(r, _G))
    k = int.from_bytes(_h(R, A, msg), "little") % _L
    return R + ((r + k * a) % _L).to_bytes(32, "little")


def ed_verify(pk, msg, sig):
    if len(sig) != 64 or len(pk) != 32:
        return False
    A, R = _pdec(pk), _pdec(sig[:32])
    s = int.from_bytes(sig[32:], "little")
    if A is None or R is None or s >= _L:
        return False
    k = int.from_bytes(_h(sig[:32], pk, msg), "little") % _L
    l, r = _pmul(s, _G), _padd(R, _pmul(k, A))
    return (l[0] * r[2] - r[0] * l[2]) % _P == 0 and (l[1] * r[2] - r[1] * l[2]) % _P == 0


# made by the firmware's main/monocypher.c (crypto_eddsa_key_pair, _sign)
_VECTORS = [
    ("0104070a0d101316191c1f2225282b2e3134373a3d404346494c4f5255585b5e",
     "2b74d765b8347f7a4628a0b21aff64860ad32acb1db03b2779e2255a1cef4243", b"",
     "db0f2a6cd3b3a70661baf4c1072373f27e06a6d86170d08306131830aea647014c955c64"
     "c9454012c44e56fca1ec0f5c4be3330b5c58ab59c1bb5f4498f6190d"),
    ("202326292c2f3235383b3e4144474a4d505356595c5f6265686b6e7174777a7d",
     "b34434911d4566b7181e228ad7f7edc42aea5772cdce4d4bed3bcdf3f128f934", b"WHM bench",
     "7604ff1226525f58d80703ee91496023b0301333a3f1c8bd8c4a04765747bc4836f8b4cc"
     "48b6eb257e3bd717ef39c60e42985e5b9c4d24c6db1ad665c72e1d0f"),
    ("3f4245484b4e5154575a5d606366696c6f7275787b7e8184878a8d909396999c",
     "a775217093a9b82c407a9653ca9447572c002507ad1de54a832489b20aeeac69",
     bytes((i * 7 + 3) & 255 for i in range(300)),
     "e71a41884fe81fc5e16357d012a5374fe4ac88c46cc9a56a0205d53b2ea57a6eb07467b1"
     "d6ee1a62f1e2c19d10b761e265a8783ec907d69c966ce5b7cf67330e"),
]


def ed_selftest():
    for seed, pk, msg, sig in _VECTORS:
        s, p, g = bytes.fromhex(seed), bytes.fromhex(pk), bytes.fromhex(sig)
        if ed_public(s) != p or ed_sign(s, msg) != g or not ed_verify(p, msg, g):
            return False
        bad = bytearray(g)
        bad[3] ^= 1
        if ed_verify(p, msg, bytes(bad)):
            return False
    return True


# ---------------------------------------------------------------------------
# The fleet link's datagrams (main/sync.c; offsets checked against the
# firmware's packed structs). Little-endian, fixed fields NUL-padded.
# ---------------------------------------------------------------------------
MAGIC = b"WHML"


def fstr(s, n):
    """a fixed n-byte field: at most n-1 characters, NUL-padded"""
    b = s.encode("ascii", "replace")[: n - 1]
    return b + b"\0" * (n - len(b))


def mk_cmd(frm, target, line, seq, exec_at=0):
    """whm_cmd_t, type 3, 212 B: seq@8 from@12 target@28 exec_at@44 line@52"""
    b = MAGIC + bytes([2, 3, 0, 0]) + struct.pack("<I", seq & 0xFFFFFFFF)
    b += fstr(frm, 16) + fstr(target, 16) + struct.pack("<q", exec_at) + fstr(line, 160)
    assert len(b) == 212
    return b


def mk_signed(seed, frm, target, line, seq, nonce, exec_at=0, badsig=False):
    """the signed line, 284 B: the 212, the nonce (8), EdDSA over those 220"""
    b = mk_cmd(frm, target, line, seq, exec_at) + struct.pack("<q", nonce)
    sig = os.urandom(64) if badsig else ed_sign(seed, b)
    return b + sig


def mk_ident(name, pk, xpk, seed=None, badsig=False):
    """whm_idt_t, type 13: name@8 pk@24 xpk@56 (88 B); signed: + 64 B"""
    b = MAGIC + bytes([2, 13, 0, 0]) + fstr(name, 16) + pk + xpk
    assert len(b) == 88
    if badsig:
        return b + os.urandom(64)
    return b + ed_sign(seed, b) if seed else b


def mk_ann(name, role, prio, seq, fw=VERSION):
    """whm_ann_t, type 1, 62 B - the bare announce: role@6 prio@7 seq@8
    name@10 fw@26 epoch@38 tsf@46 temp@54 rh@58"""
    b = MAGIC + bytes([1, 1, role & 255, prio & 255]) + struct.pack("<H", seq & 0xFFFF)
    b += fstr(name, 16) + fstr(fw, 12) + struct.pack("<qqff", 0, 0, 0.0, 0.0)
    assert len(b) == 62
    return b


def mk_nye(frm, year=2026, tz="UTC0", seq=1, start_tsf=0):
    """whm_nye_t, type 7, 44 B: year@6 seq@8 from@12 tz@28 start@36"""
    b = MAGIC + bytes([2, 7]) + struct.pack("<HI", year, seq) + fstr(frm, 16) + fstr(tz, 8)
    b += struct.pack("<q", start_tsf)
    assert len(b) == 44
    return b


def mk_dj(frm, title, playing=1, ch=2, rate=44100, seq=1):
    """whm_djb_t, type 6, 96 B: playing@6 ch@7 seq@8 rate@12 from@16 title@32"""
    b = MAGIC + bytes([2, 6, playing, ch]) + struct.pack("<II", seq, rate)
    b += fstr(frm, 16) + fstr(title, 64)
    assert len(b) == 96
    return b


def mk_wki3(frm, act, seq=1, exec_step=0, arg=0.0, anchor=0):
    """whm_wki3_t, type 11, 44 B: act@6 exec_step@8 seq@12 from@16 arg@32
    anchor@36 (act: 0 auto, 1 left, 2 right, 3 stop, 4 jump)"""
    b = MAGIC + bytes([2, 11, act, 0]) + struct.pack("<II", exec_step, seq)
    b += fstr(frm, 16) + struct.pack("<fq", arg, anchor)
    assert len(b) == 44
    return b


def cstr(b):
    return b.split(b"\0", 1)[0].decode("ascii", "replace")


def fp16(pk):
    """a key's fingerprint as the panels print it: its first 8 bytes, hex"""
    return pk[:8].hex()


# ---------------------------------------------------------------------------
# the report
# ---------------------------------------------------------------------------
class Report:
    def __init__(self, path, ask):
        self.f = open(path, "w", buffering=1)
        self.ask = ask
        self.rows = []
        self.t0 = time.time()

    def stamp(self):
        return time.strftime("%H:%M:%S")

    def out(self, s):
        print(s)
        self.f.write(s + "\n")

    def add(self, status, tid, text):
        self.rows.append((status, tid, text, self.stamp()))
        self.out("%-5s %-5s %s" % (status, tid, text))

    def ok(self, tid, text):
        self.add("PASS", tid, text)

    def fail(self, tid, text):
        self.add("FAIL", tid, text)

    def warn(self, tid, text):
        self.add("WARN", tid, text)

    def skip(self, tid, text):
        self.add("SKIP", tid, text)

    def info(self, tid, text):
        self.add("INFO", tid, text)

    def check(self, cond, tid, text, warn_only=False):
        if cond:
            self.ok(tid, text)
        elif warn_only:
            self.warn(tid, text)
        else:
            self.fail(tid, text)
        return bool(cond)

    def look(self, tid, text, kind="LOOK"):
        """something only a person can judge: printed with the time; with
        --ask, asked"""
        if not self.ask:
            self.add(kind, tid, text)
            return
        while True:
            try:
                a = input("%s %s %s - right? [y/n/s=skip] " % (kind, tid, text)).strip().lower()
            except EOFError:
                a = "s"
            if a in ("y", "n", "s", ""):
                break
        self.add({"y": "PASS", "n": "FAIL"}.get(a, kind), tid, "%s: %s" % (kind, text))

    def section(self, letter, title):
        self.out("")
        self.out("=== %s  %s  (%s)" % (letter, title, self.stamp()))

    def summary(self):
        n = {}
        for r in self.rows:
            n[r[0]] = n.get(r[0], 0) + 1
        self.out("")
        self.out("=== SUMMARY (%.0f min)  " % ((time.time() - self.t0) / 60) +
                 "  ".join("%s %d" % (k, n[k]) for k in
                           ("PASS", "FAIL", "WARN", "SKIP", "LOOK", "LISTEN", "INFO") if k in n))
        for st in ("FAIL", "WARN"):
            for r in self.rows:
                if r[0] == st:
                    self.out("  %-5s %-5s %s" % r[:3])
        looks = [r for r in self.rows if r[0] in ("LOOK", "LISTEN")]
        if looks:
            self.out("  to have seen or heard (the time it was due):")
            for r in looks:
                self.out("    %s %-6s %-5s %s" % (r[3], r[0], r[1], r[2]))
        return n.get("FAIL", 0)


# ---------------------------------------------------------------------------
# a panel's USB console
# ---------------------------------------------------------------------------
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
PROMPT = re.compile(r"^(?:[A-Za-z0-9_-]{1,16}> ?)+")
RESULT = re.compile(r"\[(?P<name>[A-Za-z0-9_-]{1,16})\] (?P<line>.+?) -> "
                    r"(?:rc (?P<rc>-?\d+): )?(?P<out>.*)$")
# what the app prints when it dies or stalls (a reboot's ROM line, rst:0x...,
# says nothing of why: the brief's rst= does - esp_reset_reason)
CRASH = re.compile(r"Guru Meditation|abort\(\) was called|Backtrace:|"
                   r"\*\*\*ERROR\*\*\* A stack overflow|"
                   r"task_wdt: Task watchdog got triggered|assert failed")
TOKEN_LINE = re.compile(r"^[0-9a-fA-F]{24}$")


class Console:
    """the panel's USB console: every line it prints, stamped, kept and
    logged; a line sent is logged as '>>> line'. Opened as miniterm does
    (DTR and RTS asserted: DTR=0/RTS=1 resets an ESP32-S3); if the port
    drops (a reboot re-enumerates USB) it waits for it and reopens."""

    def __init__(self, port, label, logpath, rep):
        self.port, self.label, self.rep = port, label, rep
        self.log = open(logpath, "a", buffering=1)
        self.lines = []                 # (t, clean text)
        self.lk = threading.Lock()
        self.drops = []                 # times the port went away
        self.crashes = []               # (t, line) that look like a crash
        self.s = self._open()
        if not self.s:
            raise OSError("cannot open %s" % port)
        self.alive = True
        self.buf = b""
        self.th = threading.Thread(target=self._reader, daemon=True)
        self.th.start()

    def _open(self):
        end = time.time() + PORT_WAIT_S
        while time.time() < end:
            if os.path.exists(self.port):
                try:
                    s = serial.Serial()
                    s.port, s.baudrate, s.timeout = self.port, BAUD, 0.05
                    s.dtr, s.rts = True, True
                    s.open()
                    return s
                except (OSError, serial.SerialException):
                    pass
            time.sleep(0.2)
        return None

    def _stamp(self):
        t = time.time()
        return "%s.%03d" % (time.strftime("%H:%M:%S", time.localtime(t)), int(t * 1000) % 1000)

    def _keep(self, raw):
        txt = ANSI.sub("", raw.decode("utf-8", "replace"))
        for seg in txt.split("\r"):
            seg = PROMPT.sub("", seg.rstrip())
            if not seg.strip():
                continue
            now = time.time()
            with self.lk:
                self.lines.append((now, seg))
            self.log.write("%s | %s\n" % (self._stamp(), "(the write token - 24 hex digits, "
                                           "not logged)" if TOKEN_LINE.match(seg.strip()) else seg))
            if CRASH.search(seg):
                self.crashes.append((now, seg))

    def _reader(self):
        while self.alive:
            try:
                b = self.s.read(4096)
            except Exception as e:           # OSError, SerialException; a closed port: TypeError
                if not self.alive:
                    return                   # closed by close()
                self.drops.append(time.time())
                self.log.write("%s | ===== port lost (%s) - waiting for it\n" % (self._stamp(), e))
                try:
                    self.s.close()
                except Exception:
                    pass
                self.s = self._open()
                if not self.s:
                    self.log.write("%s | ===== port did not come back\n" % self._stamp())
                    self.alive = False
                    return
                self.log.write("%s | ===== port back\n" % self._stamp())
                continue
            if not b:
                continue
            self.buf += b
            while b"\n" in self.buf:
                ln, self.buf = self.buf.split(b"\n", 1)
                self._keep(ln)

    def mark(self):
        with self.lk:
            return len(self.lines)

    def since(self, m):
        with self.lk:
            return [t for _, t in self.lines[m:]]

    def send(self, line):
        self.sent = line.strip()
        self.log.write("%s | >>> %s\n" % (self._stamp(), line))
        try:
            self.s.write(line.encode() + b"\r")
            self.s.flush()
        except (OSError, serial.SerialException, AttributeError) as e:
            self.log.write("%s | ===== could not send (%s)\n" % (self._stamp(), e))

    def wait(self, rx, m, timeout, count=1):
        """the first `count` lines since mark m that match rx, waiting up to
        timeout s; a list of re.Match (shorter on a timeout)"""
        rx = re.compile(rx) if isinstance(rx, str) else rx
        end = time.time() + timeout
        echo = getattr(self, "sent", None)
        while True:
            hits = [h for h in (rx.search(t) for t in self.since(m)
                                if t.strip() != echo) if h]
            if len(hits) >= count or time.time() >= end:
                return hits[:count] if count else hits
            time.sleep(0.05)

    def run(self, line, until=None, timeout=6.0, settle=0.8):
        """send a line; wait for `until` (a regex) or `settle` s; the text
        printed since, and the match (or None)"""
        m = self.mark()
        self.send(line)
        hit = None
        if until:
            h = self.wait(until, m, timeout)
            hit = h[0] if h else None
            time.sleep(0.2)
        else:
            time.sleep(settle)
        return self.since(m), hit

    def close(self):
        self.alive = False
        try:
            self.s.close()
        except Exception:
            pass


def results(lines, line_prefix=None):
    """result lines ('[Two] <line> -> <out>') among lines: {name: (rc, out)}
    - the last one per panel"""
    out = {}
    names = {p.lower(): p for p in PANELS}
    for t in lines:
        r = RESULT.search(t)
        if not r or r.group("name").lower() not in names:
            continue
        if line_prefix and not r.group("line").startswith(line_prefix[:47]):
            continue
        out[names[r.group("name").lower()]] = (int(r.group("rc") or 0), r.group("out"))
    return out


BRIEF = re.compile(r"brief: fw=(?P<fw>\S+) up=(?P<up>\d+) rst=(?P<rst>\S+) role=(?P<role>\S+) "
                   r"anchor=(?P<anchor>\S+) key=(?P<key>\d) strict=(?P<strict>\d) "
                   r"pins=(?P<pins>\d+)/(?P<pend>\d+) heap=(?P<heap>\d+)/(?P<hmin>\d+) "
                   r"tsf=(?P<tsf>\d) rssi=(?P<rssi>-?\d+) show=(?P<show>\S+)")
TRUST = re.compile(r"trust:  unsigned=(?P<unsigned>\d+) not approved=(?P<unapproved>\d+) "
                   r"bad signature=(?P<badsig>\d+) replay=(?P<replay>\d+) "
                   r"unchecked \(flood\)=(?P<unchecked>\d+)")
BAD_RESET = ("PANIC", "INT-WDT", "TASK-WDT", "WDT", "BROWNOUT", "EFUSE", "GLITCH", "LOCKUP")


def brief_of(s):
    m = BRIEF.search(s)
    if not m:
        return None
    d = m.groupdict()
    for k in ("up", "key", "strict", "pins", "pend", "heap", "hmin", "tsf", "rssi"):
        d[k] = int(d[k])
    return d


FIRE_BRIEF = re.compile(r"fire brief: dig=(?P<dig>[0-9a-f]{8}) seq=(?P<lo>\d+)-(?P<hi>\d+) "
                        r"from=(?P<frm>\S+) live=(?P<live>\d+) shows=(?P<shows>\S+) "
                        r"stale=(?P<stale>\d) role=(?P<role>\S+) demo=(?P<demo>\S+) "
                        r"mode=(?P<mode>\S+) ms=(?P<ms>[\d.]+)")
FIRE_SET = re.compile(r"fire: (?P<mode>each|one), span (?P<span>on|off), frame (?P<frame>on|off), "
                      r"names (?P<names>on|off), rotate (?:off|every (?P<rot>\d+) s), full blaze "
                      r"at (?P<rate>[\d.]+) MB/s, demo (?P<demo>\S+)")


def fire_brief_of(s):
    m = FIRE_BRIEF.search(s)
    if not m:
        return None
    d = m.groupdict()
    for k in ("lo", "hi", "live", "stale"):
        d[k] = int(d[k])
    d["ms"] = float(d["ms"])
    return d


def fire_set_of(s):
    m = FIRE_SET.search(s)
    return m.groupdict() if m else None


def fire_set_lines(st):
    """the lines that put a panel's fire settings back as they were"""
    return ["fire %s" % st["mode"], "fire span %s" % st["span"], "fire frame %s" % st["frame"],
            "fire names %s" % st["names"], "fire rotate %s" % (st["rot"] or "off"),
            "fire maxrate %s" % st["rate"], "fire demo %s" % st["demo"]]


def trust_of(s):
    m = TRUST.search(s)
    return {k: int(v) for k, v in m.groupdict().items()} if m else None


# ---------------------------------------------------------------------------
# UDP: what this computer hears on the fleet port, and what it sends
# ---------------------------------------------------------------------------
class Udp:
    def __init__(self, logpath, me_ip):
        self.me_ip = me_ip
        self.log = open(logpath, "a", buffering=1)
        self.tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.tx.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        self.lk = threading.Lock()
        self.idents = {}     # name -> dict(pk, xpk, signed, ip, t)
        self.ips = {}        # name -> ip (from its announces)
        self.seen = {}       # name -> when it last announced
        self.lines = []      # (t, bytes, ip): signed fleet lines (284 B)
        self.wraps = []      # (t, frm, to)
        self.fres = []       # (t, ip, dst): fleet result lines
        self.counts = {}
        self.why = ""
        self.pktinfo = False
        self.rx = None
        try:
            r = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            r.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if hasattr(socket, "SO_REUSEPORT"):
                try:
                    r.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
                except OSError:
                    pass
            r.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            if hasattr(socket, "IP_PKTINFO"):
                try:
                    r.setsockopt(socket.IPPROTO_IP, socket.IP_PKTINFO, 1)
                    self.pktinfo = True
                except OSError:
                    pass
            r.bind(("", UDP_PORT))
            r.settimeout(0.5)
            self.rx = r
        except OSError as e:
            self.why = "cannot listen on UDP %d (%s) - another program has it?" % (UDP_PORT, e)
        self.alive = True
        if self.rx:
            threading.Thread(target=self._sniff, daemon=True).start()

    def _sniff(self):
        while self.alive:
            dst = None
            try:
                if self.pktinfo:
                    b, anc, _, addr = self.rx.recvmsg(2048, socket.CMSG_SPACE(12))
                    for lvl, typ, data in anc:
                        if lvl == socket.IPPROTO_IP and typ == socket.IP_PKTINFO and len(data) >= 12:
                            dst = socket.inet_ntoa(data[8:12])
                else:
                    b, addr = self.rx.recvfrom(2048)
            except socket.timeout:
                continue
            except OSError:
                return
            self.take(b, addr[0], dst)

    def take(self, b, ip, dst=None):
        """one datagram heard: kept by what it is"""
        if ip == self.me_ip or len(b) < 8 or b[:4] != MAGIC:
            return
        t = time.time()
        typ, n = b[5], len(b)
        with self.lk:
            self.counts[(typ, n)] = self.counts.get((typ, n), 0) + 1
            if typ == 1 and n in (62, 82):
                self.ips[cstr(b[10:26])] = ip
                self.seen[cstr(b[10:26])] = t
            elif typ == 13 and n in (88, 152):
                nm = cstr(b[8:24])
                self.idents[nm] = dict(pk=b[24:56], xpk=b[56:88], signed=n == 152,
                                       ip=ip, t=t)
            elif typ == 3 and n == 284:
                self.lines.append((t, b, ip))
            elif typ == 14 and n == 112:
                self.wraps.append((t, cstr(b[8:24]), cstr(b[24:40])))
            elif typ == 19 and n in (252, 268):
                self.fres.append((t, ip, dst))

    def name_ip(self, name):
        with self.lk:
            return self.ips.get(name)

    def send(self, b, ip):
        try:
            self.tx.sendto(b, (ip, UDP_PORT))
            self.log.write("%.3f tx %d B type %d -> %s\n" % (time.time(), len(b), b[5], ip))
            return True
        except OSError as e:
            self.log.write("%.3f tx FAILED %d B -> %s (%s)\n" % (time.time(), len(b), ip, e))
            return False

    def summary(self):
        with self.lk:
            for (typ, n), c in sorted(self.counts.items()):
                self.log.write("heard type %2d, %4d B: %d\n" % (typ, n, c))


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------
def find_port(mac):
    d = "/dev/serial/by-id"
    if not os.path.isdir(d):
        return None
    for f in sorted(os.listdir(d)):
        if mac.lower() in f.lower():
            return os.path.join(d, f)
    return None


def resolve(host):
    try:
        return socket.gethostbyname(host)
    except OSError:
        return None


def my_ip_towards(ip):
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect((ip, UDP_PORT))
        a = s.getsockname()[0]
        s.close()
        return a
    except OSError:
        return None


def http(method, url, token=None, body=None, headers=None, limit=65536, timeout=8):
    """(status, headers, body[:limit]) - status 0 and the reason if it
    could not connect"""
    h = dict(headers or {})
    if token:
        h["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, data=body, method=method, headers=h)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, dict(r.headers), r.read(limit)
    except urllib.error.HTTPError as e:
        try:
            b = e.read(limit)
        except Exception:
            b = b""
        return e.code, dict(e.headers or {}), b
    except (urllib.error.URLError, OSError) as e:
        return 0, {}, str(e).encode()


# ---------------------------------------------------------------------------
# the run
# ---------------------------------------------------------------------------
class Bench:
    def __init__(self, a):
        self.a = a
        self.out = a.out
        os.makedirs(self.out, exist_ok=True)
        self.rep = Report(os.path.join(self.out, "report.txt"), a.ask)
        self.one = None
        self.watch = []          # (label, Console)
        self.udp = None
        self.one_ip = None
        self.me_ip = None
        self.token = None
        self.me = PANELS[0]
        self.members = PANELS[1:]
        self.brief0 = {}         # the first briefs, by panel
        self.trust0 = {}
        self.fp_two = None
        self.seed = os.urandom(32)          # the bench's own forger key
        self.pk = ed_public(self.seed)
        self.xpk = os.urandom(32)
        self.seq = random.randrange(1 << 30)
        self.walk_speed0 = None
        self.life0 = None
        self.strip_n = None      # panels in the strip ('wander': panel i of n)
        self.fleet_ok = False

    # -- plumbing ---------------------------------------------------------
    def nseq(self):
        self.seq += 1
        return self.seq

    def fleet(self, line, local_rx=None, want=None, timeout=8.0):
        """'fleet <line>' on One. {name: text}: each member's result line
        (its out, prefixed 'rc N: ' when not 0) and One's own answer - the
        first line matching local_rx One printed itself"""
        want = list(want or self.members)
        m = self.one.mark()
        self.one.send("fleet " + line)
        target = line.split()[0][1:] if line.startswith("@") else None
        if target:
            want = [w for w in want if w.lower() == target.lower()]
        stripped = line.split(None, 1)[1] if target else line
        end = time.time() + timeout
        res = {}
        while time.time() < end:
            lines = self.one.since(m)
            res = {k: ("rc %d: %s" % (rc, o) if rc else o)
                   for k, (rc, o) in results(lines, stripped).items()}
            if local_rx and not target:
                for t in lines:
                    if RESULT.search(t):
                        continue
                    if re.search(local_rx, t):
                        res[self.me] = t
                        break
            if all(w in res for w in want) and (not local_rx or target or self.me in res):
                break
            if any("this node is a follower" in t for t in lines):
                break
            time.sleep(0.1)
        time.sleep(0.2)
        return res

    def query(self, line, local_rx=None, parse=None, timeout=8.0, want=None):
        """every panel's answer to a fleet line (read-only lines only), parsed;
        a member whose answer was lost - it is one unicast datagram - is
        asked again, alone, twice at most"""
        target = line.split()[0][1:] if line.startswith("@") else None
        r = self.fleet(line, local_rx=local_rx, timeout=timeout, want=want)
        if not target:
            for p in want or self.members:
                for _ in range(2):
                    if p in r:
                        break
                    r.update(self.fleet("@%s %s" % (p, line), timeout=5.0))
        else:
            for _ in range(2):
                if any(k.lower() == target.lower() for k in r):
                    break
                r.update(self.fleet(line, timeout=5.0))
        return {k: (parse(v) if parse else v) for k, v in r.items()}

    def speeds(self):
        """every panel's walker speed target ('walk', its last line)"""
        r = self.query("walk", local_rx=r"^walk: -?[\d.]+x \(target")
        return {k: (re.search(r"target (-?[\d.]+)x", v) or [None, "?"])[1] for k, v in r.items()}

    def briefs(self, timeout=8.0):
        return self.query("status brief", r"^brief: fw=", brief_of, timeout)

    def trusts(self):
        return self.query("sync status", r"^trust:  unsigned=", trust_of)

    def keys_list(self):
        """everything 'keys' prints on One (its pending entries come after
        the 'pending (N)' line)"""
        m = self.one.mark()
        self.one.send("keys")
        self.one.wait(r"^pending \(\d+\)", m, 5)
        time.sleep(0.8)
        return self.one.since(m)

    def ip_of(self, name):
        if name == self.me:
            return self.one_ip
        ip = self.udp.name_ip(name) if self.udp else None
        return ip or resolve(name.lower() + ".local")

    def watched(self, name):
        for lb, c in self.watch:
            if lb.lower() == name.lower():
                return c
        return None

    # -- A: One itself -------------------------------------------------------
    def sec_A(self):
        R = self.rep
        R.section("A", "One itself (its USB console)")
        L, _ = self.one.run("status", until=r"^net:", timeout=6)
        st = [t for t in L if t.startswith("status:")]
        R.check(st and (" fw %s " % VERSION) in st[0] + " ", "A01",
                "status: %s" % (st[0] if st else "no 'status:' line"))
        idl = [t for t in L if t.startswith("ident:")]
        R.check(idl and "seal keyed" in idl[0] and "STRICT" in idl[0], "A02",
                "ident: %s" % (idl[0] if idl else "no 'ident:' line"))
        _, h = self.one.run("status brief", until=BRIEF, timeout=5)
        b = brief_of(h.string) if h else None
        if not b:
            R.fail("A03", "'status brief' printed no brief line (is One on %s?)" % VERSION)
            return
        if b["role"] != "anchor":
            R.info("A03", "One is %s (anchor %s) - claiming it: 'sync anchor'" %
                   (b["role"], b["anchor"]))
            self.one.run("sync anchor", settle=1.0)
            for _ in range(20):
                time.sleep(1.0)
                _, h = self.one.run("status brief", until=BRIEF, timeout=4)
                b = brief_of(h.string) if h else b
                if b and b["role"] == "anchor":
                    break
        self.brief0[self.me] = b
        R.check(b["fw"] == VERSION, "A03", "One runs %s (want %s)" % (b["fw"], VERSION))
        R.check(b["role"] == "anchor", "A04", "One is the anchor (role %s)" % b["role"])
        self.fleet_ok = b["role"] == "anchor"
        R.check(b["rst"] not in BAD_RESET, "A05", "One last started: %s" % b["rst"])
        R.check(b["key"] == 1 and b["strict"] == 1, "A06",
                "One holds the fleet key (%d), strict (%d)" % (b["key"], b["strict"]))
        R.check(b["tsf"] == 1, "A07", "One's TSF is locked (the shared timeline)")
        R.check(b["hmin"] >= HEAP_WARN_KB, "A08", "One's internal heap %d KB, %d KB at worst "
                "(BENCH-PROTOCOL T2: 40 at least)" % (b["heap"], b["hmin"]), warn_only=True)
        # keys: who is approved, and with what
        L = self.keys_list()
        appr = {}
        for t in L:
            m = re.match(r"\s+(\S+)\s+fp ([0-9a-f]{16})\s+exchange key: (.*)$", t)
            if m:
                appr[m.group(1)] = (m.group(2), m.group(3))
        miss = [p for p in self.members if p not in appr]
        R.check(not miss, "A09", "approved on One: %s%s" % (", ".join(sorted(appr)) or "none",
                                                           " - MISSING %s" % ", ".join(miss) if miss else ""))
        unsigned_x = [p for p in self.members if p in appr and not appr[p][1].startswith("signed")]
        R.check(not unsigned_x, "A10", "each member's exchange key came signed (rc9 IDENT)%s" %
                (": not yet for %s" % ", ".join(unsigned_x) if unsigned_x else ""), warn_only=True)
        if "Two" in appr:
            self.fp_two = appr["Two"][0]
        pend = [t.strip() for t in L if re.match(r"\s{2}\S+\s+fp [0-9a-f]{16}\s+heard", t)]
        if pend:
            R.info("A11", "pending on One (heard, not trusted): " + "; ".join(pend))
        _, h = self.one.run("secure", until=r"^secure: fleet key", timeout=4)
        R.check(h and "PRESENT" in h.string, "A12", "secure: %s" % (h.string if h else "no answer"))
        _, h = self.one.run("http token", until=r"^[0-9a-fA-F]{24}$", timeout=4)
        self.token = h.group(0) if h else None
        R.check(self.token, "A13", "the write token: %s" % ("24 hex digits" if self.token else "NOT printed"))
        L, h = self.one.run("sync status", until=TRUST, timeout=6)
        self.trust0[self.me] = trust_of(h.string) if h else None
        un = [t for t in L if t.startswith("unicast:")]
        R.check(un and all(("%s@" % p) in un[0] for p in self.members), "A14",
                "%s" % (un[0] if un else "no 'unicast:' line in 'sync status'"))
        # the read-only verbs: each prints what it should, none crashes
        # ('usage:' is no failure here: 'life', 'clock', 'pattern' and others
        #  print their usage after their state; '\S' = anything but the echo)
        sweep = [
            ("help", r"^commands:"), ("wifi status", r"^mode: "), ("tsf", r"^tsf: "),
            ("sensors", r"^imu: "), ("rtc", r"^rtc: "), ("ntp", r"^ntp: "),
            ("tz", r"^tz"), ("name", r"^node name: "), ("clock", r"^clock: "),
            ("vol", r"^vol: "), ("life", r"^life palette: "), ("timer", r"^timer: "),
            ("stopwatch", r"^stopwatch: "), ("wander", r"^wander: panel"),
            ("ota status", r"^running: "), ("sd info", r"\S"), ("screen list", r"\bclock\b"),
            ("media list", r"\S"), ("media status", r"\S"), ("ble", r"\S"),
            ("ssh", r"\S"), ("ssh keys", r"\S"), ("mem", r"^mem: internal free="),
            ("mem tasks", r"^mem: \d+ tasks"), ("sysinfo", r"^whm: "),
            ("walk", r"^walk: refs ok="), ("walk stats", r"^walk stats: "),
            ("walk lat", r"^walk lat: n="), ("pattern", r"^pattern: "), ("keys", r"^me: "),
            ("http", r"^http: port 80"), ("secure", r"^secure: fleet key"),
        ]
        bad = []
        for cmd, rx in sweep:
            L, h = self.one.run(cmd, until=rx, timeout=5)
            text = " | ".join(L[-3:])
            if not h or any("unknown command" in t for t in L):
                bad.append("%s (%s)" % (cmd, text[:80]))
            if cmd == "life":
                m = [re.match(r"^life palette: (\S+)", t) for t in L]
                m = [x for x in m if x]
                self.life0 = m[0].group(1) if m else None
            if cmd == "wander":
                m = [re.match(r"^wander: panel \d+ of (\d+)", t) for t in L]
                m = [x for x in m if x]
                self.strip_n = int(m[0].group(1)) if m else None
            if cmd == "walk":
                m = [re.search(r"^walk: (-?[\d.]+)x \(target (-?[\d.]+)x\)", t) for t in L]
                m = [x for x in m if x]
                self.walk_speed0 = m[0].group(2) if m else None
            if cmd == "mem tasks":
                hw = [(x.group(1), int(x.group(2))) for x in
                      (re.match(r"^\s*(\S+)\s+hw=\s*(\d+) B prio=", t) for t in L) if x]
                if hw:
                    lo = min(hw, key=lambda x: x[1])
                    R.check(lo[1] >= 512, "A15", "stacks: %d tasks, the least headroom %s %d B "
                            "(high-water: bytes never used)" % (len(hw), lo[0], lo[1]), warn_only=True)
            if cmd == "walk lat":
                m = [re.search(r"median=(\d+)ms", t) for t in L]
                m = [x for x in m if x]
                if m:
                    said = [t for t in L if t.startswith("walk lat:")] or [m[0].string]
                    R.info("A16", said[0])
        R.check(not bad, "A17", "%d read-only verbs answer as they should%s" %
                (len(sweep), (" - not: " + "; ".join(bad)) if bad else ""))

    # -- B: the fleet ---------------------------------------------------------
    def sec_B(self):
        R = self.rep
        R.section("B", "the fleet (from One)")
        if not self.fleet_ok:
            R.skip("B", "One is not the anchor - fleet lines would not go out")
            return
        bs = self.briefs()
        for p in PANELS:
            b = bs.get(p)
            if not b:
                R.fail("B01", "%s: no answer to 'fleet status brief'" % p)
                continue
            self.brief0[p] = b
            R.check(b["fw"] == VERSION and b["key"] == 1 and b["strict"] == 1 and
                    b["tsf"] == 1 and b["anchor"] == self.me and b["rst"] not in BAD_RESET,
                    "B01", "%-6s fw %s, %s of %s, key %d strict %d, tsf %d, started %s, up %ds" %
                    (p, b["fw"], b["role"], b["anchor"], b["key"], b["strict"], b["tsf"], b["rst"], b["up"]))
            R.check(b["pins"] == len(PANELS) - 1, "B02", "%-6s approves %d (want %d - the rest of "
                    "the fleet), %d pending" % (p, b["pins"], len(PANELS) - 1, b["pend"]), warn_only=True)
            R.check(b["hmin"] >= HEAP_WARN_KB, "B03", "%-6s heap %d KB, %d KB at worst" %
                    (p, b["heap"], b["hmin"]), warn_only=True)
            R.info("B04", "%-6s rssi %d dBm, shows %s" % (p, b["rssi"], b["show"]))
        tr = self.trusts()
        for p in PANELS:
            t = tr.get(p)
            if p == self.me and not t:
                t = self.trust0.get(p)
            R.check(t is not None, "B05", "%-6s trust: %s" % (p, t))
            if t:
                self.trust0[p] = t
        tg = self.speeds()
        R.check(len(tg) == len(PANELS) and len(set(tg.values())) == 1, "B06",
                "the walker's speed on every panel: %s" % tg)
        r = self.query("tsf", local_rx=r"^drift")
        R.info("B07", "TSF drift: %s" % {k: v[:60] for k, v in r.items()})
        r = self.query("@%s http token" % self.members[0])
        o = r.get(self.members[0], "")
        R.check("not over the fleet link" in o and not re.search(r"[0-9a-f]{24}", o), "B08",
                "'fleet @%s http token' is refused - no token over the fleet link (%s)" %
                (self.members[0], o[:70] or "no answer"))

    # -- C: trust ---------------------------------------------------------------
    def tdelta(self, before, after, key):
        return {p: (after[p][key] - before[p][key]) if before.get(p) and after.get(p) else None
                for p in PANELS}

    def sec_C(self):
        R = self.rep
        R.section("C", "trust - the door, from this computer (%s)" % self.me_ip)
        u = self.udp
        if not self.fleet_ok:
            R.skip("C", "One is not the anchor")
            return
        if not u or not u.rx:
            R.warn("C00", "not listening: %s - the checks that need what the fleet sends are skipped" %
                   (u.why if u else "no UDP"))
        ips = {p: self.ip_of(p) for p in PANELS}
        R.info("C00", "addresses: %s" % ips)
        if u and u.rx:
            for _ in range(40):           # a member's IDENT: every 15 s
                if all(p in u.idents for p in self.members):
                    break
                time.sleep(0.5)
            if not u.counts:
                R.warn("C00", "nothing heard on UDP %d - a firewall on this computer? (sudo ufw "
                       "allow %d/udp) - the checks that need what the fleet sends are skipped"
                       % (UDP_PORT, UDP_PORT))
            idn = dict(u.idents)
            for p in self.members:
                d = idn.get(p)
                R.check(d and d["signed"], "C00", "%s's IDENT heard%s" %
                        (p, (" - signed (rc9), fp %s" % fp16(d["pk"])) if d and d["signed"]
                         else (" - UNSIGNED (rc8?)" if d else " - NOT YET")), warn_only=True)
        send_to = [p for p in PANELS if ips[p]]

        def snap():
            t = self.trusts()
            for p in PANELS:
                if t.get(p) is None and p == self.me:
                    _, h = self.one.run("sync status", until=TRUST, timeout=6)
                    t[p] = trust_of(h.string) if h else None
            return t

        t0 = snap()
        b_before = self.briefs()
        # C01: unsigned lines - from a stranger, and in One's name
        m = self.one.mark()
        for p in send_to:
            u.send(mk_cmd("Ghost", "", "pattern red", self.nseq()), ips[p])
            u.send(mk_cmd(self.me, "", "secure strict off", self.nseq()), ips[p])
        time.sleep(1.5)
        h = self.one.wait(r"fleet: REFUSED an unsigned line from 'Ghost' at %s" % re.escape(self.me_ip),
                          m, 4)
        R.check(h, "C01", "One: '%s'" % (h[0].string.strip()[:110] if h else "no REFUSED line for 'Ghost'"))
        t1 = snap()
        d = self.tdelta(t0, t1, "unsigned")
        want = {p: (1 if p == self.me else 2) if ips[p] else None for p in PANELS}
        R.check(all(d[p] == want[p] for p in PANELS if want[p] is not None), "C02",
                "unsigned lines refused and counted: %s (want %s - One drops the one in its "
                "own name as its own echo)" % (d, want))
        # C03: signed, by a key no panel approved
        for p in send_to:
            u.send(mk_signed(self.seed, "Bench", "", "pattern red", self.nseq(),
                             int(time.time() * 1e6)), ips[p])
        time.sleep(1.5)
        t2 = snap()
        d = self.tdelta(t1, t2, "unapproved")
        R.check(all(d[p] == 1 for p in send_to), "C03",
                "a line signed by 'Bench' (approved nowhere): dropped, counted 'not approved' %s" % d)
        # C04: in Two's name, a signature that is not Two's
        forged = "Two" if "Two" in self.members else self.members[0]
        m = self.one.mark()
        for p in send_to:
            u.send(mk_signed(self.seed, forged, "", "pattern red", self.nseq(),
                             int(time.time() * 1e6), badsig=True), ips[p])
        time.sleep(1.5)
        h = self.one.wait(r"fleet: BAD SIGNATURE on a line from %s" % forged, m, 3)
        t3 = snap()
        d = self.tdelta(t2, t3, "badsig")
        want = {p: (0 if p == forged else 1) if ips[p] else None for p in PANELS}
        R.check(h and all(d[p] == want[p] for p in PANELS if want[p] is not None), "C04",
                "a line in %s's name, not signed by %s: BAD SIGNATURE %s (want %s - %s drops it as "
                "its own echo)" % (forged, forged, d, want, forged))
        b_after = self.briefs()
        same = [p for p in PANELS if b_before.get(p) and b_after.get(p) and
                b_after[p]["show"] == b_before[p]["show"] and b_after[p]["strict"] == 1]
        R.check(len(same) == len([p for p in PANELS if b_before.get(p)]), "C05",
                "nothing came of them: every panel shows what it showed, strict still on (%s)" %
                {p: b_after[p]["show"] for p in b_after if b_after[p]})
        # C06/C07: replays - an old line, and one just run
        if u and u.rx and u.counts and u.lines:
            old = [x for x in u.lines if x[2] == self.one_ip]
            if old:
                l0 = old[0]
                for _ in range(8):           # push it out of the 8 nonces kept
                    self.one.run("fleet @Nobody status brief", settle=0.4)
                time.sleep(1.0)
                ta = snap()
                m = self.one.mark()
                for p in self.members:
                    if ips[p]:
                        u.send(l0[1], ips[p])
                time.sleep(3.0)
                tb = snap()
                d = self.tdelta(ta, tb, "replay")
                ans = [t for t in self.one.since(m) if RESULT.search(t) and " status brief -> " in t]
                R.check(all(d[p] == 1 for p in self.members if ips[p]) and not ans, "C06",
                        "a line One signed %.0f s ago, sent again: dropped as a replay %s, no "
                        "answer came" % (time.time() - l0[0], {p: d[p] for p in self.members}))
                last = [x for x in u.lines if x[2] == self.one_ip and x[1][52:63] == b"sync status"]
                if last:
                    m = self.one.mark()
                    for p in self.members:
                        if ips[p]:
                            u.send(last[-1][1], ips[p])
                    time.sleep(2.5)
                    ans = [t for t in self.one.since(m) if RESULT.search(t)]
                    R.check(not ans, "C07", "a copy of the line just run ('sync status', %.1f s "
                            "ago): nothing ran twice (%d answers)" % (time.time() - last[-1][0], len(ans)))
                else:
                    R.skip("C07", "no 'sync status' line of One's heard to copy")
            else:
                R.skip("C06", "no signed line from One heard (from %s)" % self.one_ip)
        else:
            R.skip("C06", "not listening - nothing to replay")
        # C08-C14: forged IDENTs, at One
        two = u.idents.get(forged) if u and u.rx else None
        if two:
            m = self.one.mark()
            u.send(mk_ident(forged, two["pk"], os.urandom(32)), self.one_ip)
            h = self.one.wait(r"identity: an unsigned IDENT for %s carries another exchange key" % forged,
                              m, 4)
            R.check(h, "C08", "an unsigned IDENT for %s with another exchange key: %s" %
                    (forged, "ignored" if h else "NO 'ignored' line on One"))
            tw = [t for t in self.keys_list() if re.match(r"\s+%s\s+fp " % forged, t)]
            R.check(tw and tw[0].rstrip().endswith("exchange key: signed"), "C09",
                    "'keys' right after: %s's exchange key is still the one it signed (%s)" %
                    (forged, tw[0].strip() if tw else "NOT LISTED"))
            m = self.one.mark()
            u.send(mk_ident(forged, two["pk"], os.urandom(32), badsig=True), self.one_ip)
            h = self.one.wait(r"identity: a signed IDENT for %s \(fp [0-9a-f]+\) fails its signature" %
                              forged, m, 4)
            R.check(h, "C10", "a signed-looking IDENT for %s that %s never signed: %s" %
                    (forged, forged, "ignored" if h else "NO 'fails its signature' line on One"))
        else:
            R.skip("C08", "%s's IDENT not heard - its key is needed to forge with" % forged)
        m = self.one.mark()
        u.send(mk_ident(forged, self.pk, self.xpk, seed=self.seed), self.one_ip)
        h = self.one.wait(r"identity: MISMATCH for %s!" % forged, m, 4)
        R.check(h, "C11", "an IDENT for %s with another key: %s" %
                (forged, "MISMATCH - REJECTED" if h else "NO MISMATCH line on One"))
        m = self.one.mark()
        u.send(mk_ident("Bench", self.pk, self.xpk, seed=self.seed), self.one_ip)
        h = self.one.wait(r"identity: Bench fp %s heard" % fp16(self.pk), m, 4)
        R.check(h, "C12", "a new name, 'Bench', signed: %s" %
                ("pending - 'not approved here'" if h else "NO 'heard' line on One"))
        L = self.keys_list()
        pend = [t for t in L if re.match(r"\s+Bench\s+fp %s\s+heard" % fp16(self.pk), t)]
        tw = [t for t in L if re.match(r"\s+%s\s+fp " % forged, t)]
        R.check(pend and pend[0].rstrip().endswith(", signed"), "C13", "'keys' on One lists Bench "
                "as pending, signed (%s)" % (pend[0].strip() if pend else "not listed"))
        R.check(tw and (not self.fp_two or ("fp " + self.fp_two) in tw[0]) and
                tw[0].rstrip().endswith("exchange key: signed"), "C14",
                "and %s is approved as before - its key and exchange key unchanged (%s)" %
                (forged, tw[0].strip() if tw else "NOT LISTED"))
        # C15: the keywraps go to the approved panels only - 'Bench' is heard now
        if u and u.rx and u.counts:
            w0 = len(u.wraps)
            for k in range(10):
                for p in send_to:
                    u.send(mk_ann("Bench", 2, 0, 400 + k), ips[p])
                time.sleep(1.0)
            tos = {}
            for _, frm, to in u.wraps[w0:]:
                if frm == self.me:
                    tos[to] = tos.get(to, 0) + 1
            R.check("Bench" not in tos and all(tos.get(p, 0) >= 1 for p in self.members), "C15",
                    "10 s of the anchor's keywraps, 'Bench' heard all along: to %s - none to Bench" % tos)
        else:
            R.skip("C15", "not listening - keywraps not seen")
        # C16: forgetting a name only pending mints no new key
        tok0 = self.token
        _, h = self.one.run("keys forget Bench", until=r"^keys: (Bench|no pin)", timeout=4)
        _, h2 = self.one.run("http token", until=TOKEN_LINE, timeout=4)
        tok1 = h2.group(0) if h2 else None
        R.check(h and "dropped from pending" in h.string and "no new key" in h.string, "C16",
                "'keys forget Bench': %s" % (h.string.strip()[:100] if h else "no answer"))
        R.check(tok0 and tok1 == tok0, "C17", "the fleet key stayed: the write token is the same")
        if tok1 and tok1 != tok0:
            self.token = tok1                # the checks after use the one in force
        # C18: an election claim from nobody's panel
        for k in range(12):
            for p in send_to:
                u.send(mk_ann("Mallory", 0x81, 255, 700 + k), ips[p])
            time.sleep(1.0)
        bs = self.briefs()
        ok = [p for p in PANELS if bs.get(p) and bs[p]["anchor"] == self.me]
        R.check(len(ok) == len(PANELS) and bs.get(self.me) and bs[self.me]["role"] == "anchor", "C18",
                "12 s of 'Mallory' claiming the anchor at prio 255: every panel still follows %s (%s)" %
                (self.me, {p: bs[p]["anchor"] for p in bs if bs[p]}))
        # C19: announces in One's own name, from this computer
        f0 = len(u.fres) if u and u.rx else 0
        for k in range(12):
            for p in self.members:
                if ips[p]:
                    u.send(mk_ann(self.me, 0x81, 255, 800 + k), ips[p])
            time.sleep(1.0)
        bs = self.query("status brief", local_rx=r"^brief: fw=")
        got = [p for p in self.members if p in bs]
        # an answer addressed to this computer (IP_PKTINFO); without it, any
        # answer heard here at all (a member that knows One's address
        # answers by unicast: none should reach this computer)
        to_me = [x for x in (u.fres[f0:] if u and u.rx else [])
                 if (x[2] == self.me_ip if u.pktinfo else True)]
        R.check(len(got) == len(self.members) and not to_me, "C19",
                "12 s of announces in %s's name from this computer: the answers still go to %s "
                "(%d of %d came; %d to this computer)" % (self.me, self.me, len(got),
                                                         len(self.members), len(to_me)))
        # C20-22: state the fleet seals - NYE, DJ, a walk input - unsealed
        for tid, pkt, what in (("C20", mk_nye("Mallory"), "NYE"),
                               ("C21", mk_dj("Mallory", "BENCH"), "DJ"),
                               ("C22", mk_wki3("Mallory", 4), "wkinput")):
            m = self.one.mark()
            for p in send_to:
                u.send(pkt, ips[p])
            h = self.one.wait(r"SEAL: UNSEALED %s DROPPED" % what, m, 4)
            R.check(h, tid, "an unsealed %s: %s" % (what, h[0].string.strip()[:90] if h else
                                                    "NO 'UNSEALED ... DROPPED' line on One"))
            R.look(tid, "nothing changed on the panels (no countdown, no music, no jump)")
            time.sleep(11.0)             # the message is said once in 10 s
        # C23-: HTTP
        base = "http://%s" % (self.one_ip or ONE_HOST)
        for tid, meth, path, tok, want, what in (
                ("C23", "GET", "/", None, 200, "the index"),
                ("C24", "GET", "/manifest", None, 200, "the manifest"),
                ("C25", "GET", "/walk", None, 200, "the walker page"),
                ("C26", "GET", "/live", None, 200, "the live page"),
                ("C27", "GET", "/walk/jump", None, 401, "a walker input without the token"),
                ("C28", "GET", "/walk/jump", "0" * 24, 401, "with a wrong token"),
                ("C29", "GET", "/walk/jump", self.token, 200, "with the token"),
                ("C30", "POST", "/stream/frame", None, 401, "a frame without the token"),
                ("C31", "PUT", "/media/bench.whm", None, 401, "an upload without the token")):
            st, hd, body = http(meth, base + path, token=tok,
                                body=b"" if meth in ("POST", "PUT") else None)
            R.check(st == want, tid, "%s %s - %s: %d (want %d)%s" %
                    (meth, path, what, st, want, (" " + body[:60].decode("utf-8", "replace"))
                     if st in (0, 401) or st != want else ""))
        R.look("C29", "the walker jumped (the token's input)")
        m = self.one.mark()
        st, hd, body = http("GET", base + "/fw", headers={"X-WHM-FW-Want": "image"}, limit=1024)
        h = self.one.wait(r"fw: refused %s" % re.escape(self.me_ip), m, 3)
        R.check(st == 401 and h, "C32", "GET /fw from this computer, no token: %d (want 401), and "
                "One says why: %s" % (st, "yes" if h else "NO 'fw: refused' line"))
        if self.token:
            st, hd, body = http("GET", base + "/fw", token=self.token,
                                headers={"X-WHM-FW-Want": "image"}, limit=1024, timeout=15)
            R.check(st == 200 and body[:1] == b"\xe9", "C33", "GET /fw with the token: %d, an "
                    "ESP image (%s)" % (st, "0xE9 first" if body[:1] == b"\xe9" else body[:8].hex()))
        # SSH
        if not self.a.no_ssh:
            self.ssh_checks()

    def ssh_checks(self):
        R = self.rep
        if not shutil_which("ssh"):
            R.skip("C34", "no ssh on this computer")
            return
        kh = os.path.abspath(self.a.known_hosts)
        so = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "StrictHostKeyChecking=accept-new",
              "-o", "UserKnownHostsFile=" + kh]
        host = ("%s@%s" % (SSH_USER, ONE_HOST)) if SSH_USER else ONE_HOST
        for tid, cmd, rx in (("C34", "status brief", r"brief: fw=%s " % re.escape(VERSION)),
                             ("C35", "keys", r"^me: %s fp" % self.me),
                             ("C36", "http token", r"^[0-9a-fA-F]{24}$")):
            try:
                p = subprocess.run(["ssh"] + so + [host, cmd], stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, timeout=40)
                o = p.stdout.decode("utf-8", "replace")
            except subprocess.TimeoutExpired:
                R.fail(tid, "ssh %s %s: no answer in 40 s" % (ONE_HOST, cmd))
                continue
            ok = any(re.search(rx, ln.strip()) for ln in o.splitlines())
            if cmd == "http token" and ok:
                ok = any(ln.strip() == self.token for ln in o.splitlines())
            if not ok and ("Permission denied" in o or "Could not resolve" in o):
                R.warn(tid, "ssh %s %s: %s (your key loaded? ssh-add -l)" %
                       (ONE_HOST, cmd, o.strip().splitlines()[-1][:90] if o.strip() else "?"))
                return
            R.check(ok, tid, "ssh %s %s: %s" % (ONE_HOST, cmd,
                                                 "answers" if ok else (o.strip()[-90:] or "nothing")))

    # -- D: display ---------------------------------------------------------------
    def shows(self, want, tid, what):
        bs = self.briefs()
        got = {p: (bs[p]["show"] if bs.get(p) else "?") for p in PANELS}
        ok = all(re.match(want, v) for v in got.values())
        self.rep.check(ok, tid, "%s: %s" % (what, got))
        return ok

    def sec_D(self):
        R = self.rep
        R.section("D", "display - patterns, screens, text")
        if not self.fleet_ok:
            R.skip("D", "One is not the anchor")
            return
        for i, p in enumerate(("corners", "red", "green", "blue", "white", "gradient", "gray",
                               "checker", "sweep")):
            self.one.run("fleet pattern %s" % p, settle=1.5)
            self.shows(r"^pattern:%s$" % p, "D%02d" % (i + 1), "fleet pattern %s" % p)
        R.look("D09", "each pattern, on all panels together (white is the brightest: a brownout "
               "would show at the end, K02's rst=BROWNOUT)")
        for i, s in enumerate(("home", "clock", "timer", "stopwatch", "music", "level", "env",
                               "net", "sys", "sd", "vu", "life", "oracle")):
            self.one.run("fleet screen %s" % s, settle=1.5)
            self.shows(r"^screen:%s$" % s, "D%02d" % (i + 10), "fleet screen %s" % s)
        self.one.run("fleet screen auto", settle=1.5)
        self.shows(r"^auto:", "D23", "fleet screen auto (screens rotate)")
        self.one.run("fleet text BENCH %s" % VERSION, settle=1.5)
        self.shows(r"^text$", "D24", "fleet text BENCH")
        R.look("D24", "'BENCH %s' on every panel" % VERSION)
        self.one.run("fleet text clear", settle=1.5)
        self.shows(r"^(auto|screen):", "D25", "fleet text clear (back to the screens)")
        self.one.run("fleet text --span BENCH SPANS THE STRIP", settle=2.5)
        R.look("D26", "one message spans all the panels, as one strip")
        self.one.run("fleet text clear", settle=1.0)
        self.one.run("fleet pattern checker", settle=1.0)
        self.one.run("fleet text --over OVERLAY", settle=1.5)
        self.shows(r"^pattern:checker$", "D27", "an overlay rides above the pattern")
        R.look("D27", "'OVERLAY' over the checkerboard")
        self.one.run("fleet text clear", settle=1.0)
        self.one.run("fleet pattern cycle", settle=6.0)
        self.shows(r"^pattern:", "D28", "fleet pattern cycle (the validation tour)")
        self.one.run("fleet pattern wander", settle=8.0)
        self.shows(r"^pattern:wander$", "D29", "fleet pattern wander")
        R.look("D29", "the sprite crosses from panel to panel")
        # the palette on One alone (a member's may differ; 'life <pal>' saves)
        self.one.run("screen life", settle=1.0)
        _, h = self.one.run("life next", until=r"^life palette: ", timeout=4)
        R.check(h, "D30", "One: %s" % (h.string.strip() if h else "no answer to 'life next'"))
        R.look("D30", "One: the life screen in a new palette")
        if self.life0:
            _, h = self.one.run("life %s" % self.life0, until=r"^life palette: ", timeout=4)
            R.check(h and self.life0 in h.string, "D31", "One: back to the palette it had (%s)" %
                    self.life0)

    # -- E: walker ------------------------------------------------------------------
    def sec_E(self):
        R = self.rep
        R.section("E", "the walker")
        if not self.fleet_ok:
            R.skip("E", "One is not the anchor")
            return
        self.one.run("fleet pattern walker", settle=3.0)
        self.shows(r"^pattern:walker$", "E01", "fleet pattern walker")
        _, h = self.one.run("walk", until=r"^walk: refs ok=", timeout=4)
        r0 = re.search(r"ok=(\d+) snap=(\d+) stale=(\d+)", h.string) if h else None
        steps = [("E02", "walk r", r"^walk: r @step \d+", "he walks right, on every panel"),
                 ("E03", "walk l", r"^walk: l @step \d+", "he turns and walks left"),
                 ("E04", "walk jump", r"^walk: jump @step \d+", "he jumps"),
                 ("E05", "walk stop", r"^walk: stop @step \d+", "he stops")]
        # 'walk to <x>' takes the world's ABSOLUTE x (ui.c, a == 5); the
        # camera ('status': cam) is the strip's left edge, n panels of 64 px
        _, h = self.one.run("status", until=r"^walker: step", timeout=5)
        cam = re.search(r"cam (-?[\d.]+)", h.string) if h else None
        if cam and self.strip_n:
            x = int(round(float(cam.group(1)) + 32 * self.strip_n))
            # (0.76.0; the owner at the 0.76.0-rc1 bench: "it was him in the
            # middle of panel 1") he walks ~16-22 px a second and 'walk to'
            # holds 10 s; until 0.76.0 'walk auto' came 3 s after it, before
            # he got there from the side of the strip
            steps.append(("E06", "walk to %d" % x, r"^walk: seek %d @step \d+" % x,
                          "he walks to the middle of the strip (world x %d) and stands "
                          "there - up to 6 s to get there" % x))
        else:
            R.skip("E06", "walk to: the camera or the strip's size not read")
        steps.append(("E07", "walk auto", r"^walk: auto @step \d+", "he walks on his own again"))
        for tid, cmd, rx, look in steps:
            _, h = self.one.run(cmd, until=rx, timeout=4)
            R.check(h, tid, "%s: %s" % (cmd, h.string.strip() if h else "no answer"))
            R.look(tid, look)
            time.sleep(9.0 if tid == "E06" else 3.0)
        tgt = self.walk_speed0 or "1.00"
        L, _ = self.one.run("fleet walk speed 1.5", settle=2.0)
        tg = self.speeds()
        R.check(all(v == "1.50" for v in tg.values()) and len(tg) == len(PANELS), "E08",
                "fleet walk speed 1.5: %s" % tg)
        # (0.75.0) each panel says the speed it was asked for (rc13: "slewing
        # to 1.00x" - the target before the change applied at its step)
        said = {self.me: any(t.startswith("walk: slewing to ") for t in L)
                and all("slewing to 1.50x" in t for t in L if t.startswith("walk: slewing to "))}
        for t in L:
            r = RESULT.search(t)
            if r and r.group("line") == "walk speed 1.5":
                said[r.group("name")] = "slewing to 1.50x" in r.group("out")
        # (0.76.0-rc2) a member's answer is one unicast datagram and may be
        # lost (the model loses one in 20 - the rc2 gates caught E13 failing
        # so): that member is asked again, alone - the same speed, said again
        for p in self.members:
            for _ in range(2):
                if p in said:
                    break
                r = self.fleet("@%s walk speed 1.5" % p, timeout=5.0)
                if p in r:
                    said[p] = "slewing to 1.50x" in r[p]
        R.check(len(said) == len(PANELS) and all(said.values()), "E13",
                "'fleet walk speed 1.5': every panel says 'slewing to 1.50x' (%s)" % said)
        R.look("E08", "faster, on every panel, in step")
        time.sleep(4.0)
        self.one.run("fleet walk speed %s" % tgt, settle=2.0)
        tg = self.speeds()
        R.check(all(v == tgt for v in tg.values()) and len(tg) == len(PANELS), "E09",
                "fleet walk speed %s (as found): %s" % (tgt, tg))
        _, h = self.one.run("walk bench", until=r"^\[B\]", timeout=5)
        R.check(h, "E11", "walk bench: %s" % (h.string.strip()[:110] if h else "no [B] line"))
        _, h = self.one.run("walk", until=r"^walk: refs ok=", timeout=4)
        r1 = re.search(r"ok=(\d+) snap=(\d+) stale=(\d+)", h.string) if h else None
        if r0 and r1:
            ds, dt = int(r1.group(2)) - int(r0.group(2)), int(r1.group(3)) - int(r0.group(3))
            R.check(ds == 0 and dt == 0, "E12", "the walker's references over E: +%d snap, +%d stale"
                    % (ds, dt), warn_only=True)
        # E10 - THE INPUT LAW, over enough inputs to judge a median (0.75.0):
        # 60 more typed at One, left and right in turn, 0.2 s apart, then
        # 'walk auto' - the ring keeps the last 64. Over E02-E07's six alone,
        # an input stamped one frame ahead misses a 33 ms median one run in
        # four by chance (31% of inputs land above 33 ms); over 64, 0.15%
        for k in range(60):
            self.one.run("walk l" if k % 2 == 0 else "walk r", until=r"^walk: [lr] @step \d+",
                         timeout=3)
            time.sleep(0.15)
        self.one.run("walk auto", until=r"^walk: auto @step \d+", timeout=3)
        R.look("E10", "he turns back and forth 60 times, on every panel, in step - then walks on "
               "his own again")
        _, h = self.one.run("walk lat", until=r"^walk lat: n=", timeout=4)
        m = re.search(r"n=(\d+) median=(\d+)ms p95=(\d+)ms max=(\d+)ms", h.string) if h else None
        if m and int(m.group(1)) >= 48:
            R.check(int(m.group(2)) <= 33, "E10", "walk lat: median %s ms, p95 %s, max %s over the "
                    "last %s inputs (law: 33 at most - one frame; 25 until 0.75.0)" %
                    (m.group(2), m.group(3), m.group(4), m.group(1)))
        elif m and int(m.group(1)) > 0:
            R.check(False, "E10", "walk lat: %s inputs timed (want 48 of the last 64 - a panel "
                    "before 0.75.0 keeps 16): median %s ms" % (m.group(1), m.group(2)))
        else:
            R.skip("E10", "walk lat: no inputs measured")

    # -- F: media and music ------------------------------------------------------------
    def sec_F(self):
        R = self.rep
        R.section("F", "media and music")
        L, _ = self.one.run("media list", settle=1.5)
        files = [m.group(1) for m in (re.search(r"(\S+\.whm)\b", t) for t in L) if m]
        R.info("F01", "media list: %d .whm file(s)%s" % (len(files), (" - " + ", ".join(files[:4])) if files else ""))
        L, _ = self.one.run("mp3 list", settle=2.0)
        R.info("F02", "mp3 list: %s" % (" | ".join(L[1:4])[:120] if len(L) > 1 else "nothing"))
        if self.a.media:
            if files and self.fleet_ok:
                self.one.run("fleet media play %s once" % files[0], settle=10.0)
                R.look("F03", "'%s' plays on every panel, in step" % files[0])
                self.one.run("fleet media stop", settle=2.0)
            else:
                R.skip("F03", "no .whm on One's card, or One is not the anchor")
        else:
            R.skip("F03", "media play: not without --media")
        if self.a.music:
            if self.fleet_ok:
                self.one.run("mp3 fleet play 1", settle=15.0)
                L, _ = self.one.run("status", until=r"^net:", timeout=6)
                au = [t for t in L if t.startswith("audio:")]
                R.check(au and "CONDUCTING" in au[0], "F04", "%s" % (au[0] if au else "no 'audio:' line"))
                R.look("F04", "track 1 on every panel, in step (no echo between them)", "LISTEN")
                self.one.run("mp3 fleet stop", settle=2.0)
        else:
            R.skip("F04", "mp3 fleet play: not without --music")
        self.music_look()

    # (rc10) the music screen's look on every panel - 'mp3 span', 'mp3 layout
    # wall' - read, set, seen in a show (--music), and put back as found.
    # A line's answer is its last line printed: 'mp3 layout' and 'mp3 span'
    # end on the look line
    LOOK = re.compile(r"music: layout (\w+), art overlay (on|off), span (on|off)")

    def looks(self, line="mp3 layout"):
        return self.query(line, r"^music: layout ")

    def music_look(self):
        R = self.rep
        if not self.fleet_ok:
            R.skip("F05", "the music screen's look: One is not the anchor")
            return
        found = {p: self.LOOK.search(v) for p, v in self.looks().items()}
        ok = len(found) == len(PANELS) and all(found.values())
        R.check(ok, "F05", "mp3 layout (layout, overlay, span): %s" % {
            p: m.groups() if m else "?" for p, m in found.items()})
        if not ok:
            R.skip("F06", "the look not read from every panel - left as it is")
            return
        r = self.looks("mp3 span on")
        R.check(len(r) == len(PANELS) and all(
            (self.LOOK.search(v) or [0] * 4)[3] == "on" for v in r.values()),
            "F06", "fleet mp3 span on: %s" % r)
        r = self.looks("mp3 layout wall")
        R.check(len(r) == len(PANELS) and all(
            (self.LOOK.search(v) or [0] * 4)[1] == "wall" for v in r.values()),
            "F07", "fleet mp3 layout wall: %s" % r)
        if self.a.music:
            self.one.run("mp3 fleet play 1", settle=4.0)
            self.one.run("fleet screen music", settle=4.0)
            r = self.looks()
            m = {p: re.search(r"one display across (\d+) panels \(this is (\d+) of", v)
                 for p, v in r.items()}
            ok = (len(m) == len(PANELS) and all(m.values()) and
                  len({x.group(1) for x in m.values()}) == 1 and
                  len({x.group(2) for x in m.values()}) == len(PANELS))
            R.check(ok, "F08", "in the show, every panel one display across the strip: %s" % r)
            R.look("F08", "the wall: the art once, on the first panel; the title, the artist, "
                   "the bar and the time across the others - one screen")
            self.looks("mp3 layout full")
            time.sleep(5.0)
            R.look("F09", "span: each panel's art, and under it one line - 'title - artist' - "
                   "across the whole strip (scrolling across it if it is long)")
            self.one.run("mp3 fleet stop", settle=2.0)
        else:
            R.skip("F08", "the one display: not without --music (it needs a fleet show)")
        for p, mm in found.items():
            lay, span = mm.group(1), mm.group(3)
            for line in ("mp3 layout %s" % lay, "mp3 span %s" % span):
                if p == self.me:
                    self.one.run(line, until=r"^music: layout ", timeout=4)
                else:
                    self.query("@%s %s" % (p, line), want=[p])
        back = {p: self.LOOK.search(v) for p, v in self.looks().items()}
        R.check(all(back.get(p) and back[p].groups() == mm.groups() for p, mm in found.items()),
                "F10", "each panel's look as found: %s" % {
                    p: m.groups() if m else "?" for p, m in back.items()})

    # -- G: sound ------------------------------------------------------------------------
    def sec_G(self):
        R = self.rep
        R.section("G", "sound")
        self.one.run("tone 440 300", settle=1.0)
        R.look("G01", "One: a 440 Hz beep", "LISTEN")
        if self.fleet_ok:
            self.one.run("fleet tone 660 250", settle=1.5)
            R.look("G02", "every panel: one 660 Hz beep, together", "LISTEN")
            self.one.run("fleet chime", settle=3.0)
            R.look("G03", "every panel: the chime, together", "LISTEN")
        L, _ = self.one.run("audio", settle=4.0)
        R.check(not any("unavailable" in t for t in L), "G04", "audio (tone + microphone) on One%s" %
                ("" if not any("unavailable" in t for t in L) else ": " + [t for t in L if "unavailable" in t][0][:80]),
                warn_only=True)
        R.look("G04", "One: a 1 kHz burst", "LISTEN")

    # -- H: the OTA's skip path -----------------------------------------------------------
    def sec_H(self):
        R = self.rep
        R.section("H", "the OTA's version check (no download)")
        if not self.fleet_ok:
            R.skip("H", "One is not the anchor")
            return
        r = self.query("ota @%s.local" % self.me.lower(), local_rx=r"^ota: I am the source")
        R.check(self.me in r, "H01", "One: %s" % r.get(self.me, "no 'I am the source' line")[:90])
        for p in self.members:
            o = r.get(p, "")
            R.check("already at %s" % VERSION in o, "H02", "%s: %s" % (p, o[:100] or "no answer"))

    # -- I: persistence ---------------------------------------------------------------------
    def sec_I(self):
        R = self.rep
        R.section("I", "persistence - %s reboots" % REBOOT_PANEL)
        p = REBOOT_PANEL
        if not self.fleet_ok or p not in self.members:
            R.skip("I", "One is not the anchor, or %s is not a member" % p)
            return
        if self.a.no_reboot:
            R.skip("I", "--no-reboot")
            return
        b0 = self.briefs().get(p)
        if not b0:
            R.fail("I01", "%s does not answer before the reboot" % p)
            return
        m = self.one.mark()
        t0 = time.time()
        r = self.fleet("@%s reboot" % p, timeout=6)
        R.check("rebooting" in r.get(p, ""), "I01", "fleet @%s reboot: %s" % (p, r.get(p, "no answer "
                "(its answer goes out just before the restart)")), warn_only=True)
        b1 = last = None
        time.sleep(20.0)
        while time.time() - t0 < 150:
            b1 = self.fleet("@%s status brief" % p, timeout=6).get(p)
            b1 = brief_of(b1) if b1 else None
            if b1 and b1["up"] < time.time() - t0 + 30:
                break
            last, b1 = b1 or last, None
            time.sleep(8.0)
        if not b1 and last:
            R.fail("I02", "%s did not reboot: it answers, up %d s" % (p, last["up"]))
            return
        if not b1:
            heard = self.udp.seen.get(p, 0) if self.udp and self.udp.rx else 0
            R.fail("I02", "%s did not answer within 150 s%s" % (p, (" - yet it is back on the air "
                   "(announcing since %.0f s after the reboot): it runs none of One's lines - lost "
                   "its pins, or the fleet key?" % (heard - t0)) if heard > t0 + 5 else
                   " - and was not heard announcing either"))
            return
        R.check(b1["rst"] == "sw" and b1["fw"] == VERSION, "I02", "%s back after %.0f s: started %s, "
                "fw %s, up %d s" % (p, time.time() - t0, b1["rst"], b1["fw"], b1["up"]))
        R.check(b1["key"] == 1 and b1["strict"] == 1 and b1["pins"] == b0["pins"], "I03",
                "%s kept its fleet key (%d), strict (%d) and its %d approved pins (%d)" %
                (p, b1["key"], b1["strict"], b0["pins"], b1["pins"]))
        bad = [t for t in self.one.since(m) if re.search(r"MISMATCH for %s|BAD SIGNATURE on a line from %s"
                                                         % (p, p), t)]
        R.check(not bad, "I04", "One heard nothing wrong of %s while it rebooted%s" %
                (p, (": " + bad[0][:80]) if bad else ""))
        if self.watched(p):
            c = self.watched(p)
            R.check(c.drops, "I05", "%s's USB port went away and came back (%d)" % (p, len(c.drops)),
                    warn_only=True)

    # -- J: the fire (0.76.0) -------------------------------------------------------------------
    def fire_briefs(self):
        return self.query("fire brief", r"^fire brief: ", fire_brief_of)

    def fire_same(self, tries=6):
        """every panel holds the same snapshots: the same digest over the
        same seqs (a beacon landing between two answers: asked again)"""
        fb = {}
        for _ in range(tries):
            fb = self.fire_briefs()
            got = [fb.get(p) for p in PANELS]
            if all(got) and len({(b["dig"], b["lo"], b["hi"]) for b in got}) == 1:
                return True, fb
            time.sleep(0.7)
        return False, fb

    def sec_J(self):
        R = self.rep
        R.section("J", "the fire (Naomi Most's fireplace)")
        if not self.fleet_ok:
            R.skip("J", "One is not the anchor")
            return
        sets0 = self.query("fire settings", r"^fire: (each|one), ", fire_set_of)
        if not all(sets0.get(p) for p in PANELS):
            R.fail("J01", "'fire settings' from every panel (a panel without 0.76?): %s" %
                   {p: bool(sets0.get(p)) for p in PANELS})
            return
        L, _ = self.one.run("fire", settle=1.5)
        src0 = next((m.group(1) for m in (re.match(r"^fire: source (\S+) - ", t) for t in L) if m),
                    None)
        R.ok("J01", "the fire's settings, as found: %s; One's source: %s" %
             ({p: "%s/%s" % (sets0[p]["mode"], sets0[p]["demo"]) for p in PANELS}, src0 or "none"))
        try:
            self.fire_run(src0)
        finally:
            self.fire_restore(sets0, src0)

    def fire_run(self, src0):
        R = self.rep
        n = len(PANELS)
        for line in ("fire each", "fire span on", "fire frame on", "fire names on",
                     "fire rotate off", "fire demo all"):
            self.one.run("fleet " + line, settle=0.6)
        self.one.run("fleet pattern fire", settle=4.0)
        self.shows(r"^pattern:fire$", "J02", "fleet pattern fire")
        fb = self.fire_briefs()
        R.check(all(fb.get(p) and fb[p]["demo"] == "all" and fb[p]["shows"] not in ("-", "embers")
                    for p in PANELS), "J02",
                "'fire demo': Naomi's scenarios on every panel (%s)" %
                {p: (fb[p]["shows"] if fb.get(p) else "no answer") for p in PANELS})
        R.look("J02", "her scenarios: one fire per scenario, brightest first, across the strip")
        ms = {p: fb[p]["ms"] for p in PANELS if fb.get(p)}
        R.check(ms and max(ms.values()) < 10.0, "J03", "drawing a frame, ms (each panel's "
                "average): %s - under its 10 ms lead (0.76.0-rc2)" % ms, warn_only=True)
        url = self.a.fire_source or src0
        if not url:
            R.skip("J04", "the live fire: One has no source - --fire-source http://<host>:8673 "
                   "(Naomi's server, the /api/torrents patch) to run it")
            return
        if self.a.fire_source and self.a.fire_source != src0:
            self.one.run("fire source %s" % self.a.fire_source, settle=1.0)
        self.one.run("fleet fire demo off", settle=8.0)
        same, fb = self.fire_same()
        live = fb[self.me]["live"] if fb.get(self.me) else 0
        R.check(same and all(fb[p]["frm"] == self.me for p in PANELS) and fb[self.me]["role"] == "src",
                "J04", "the live fire: One polls %s, every panel holds its snapshots - %s live "
                "(%s)" % (url, live, {p: (("%s %s-%s %s" % (fb[p]["dig"], fb[p]["lo"], fb[p]["hi"],
                                                          fb[p]["frm"])) if fb.get(p) else "no answer")
                                     for p in PANELS}))
        L, _ = self.one.run("fire", settle=1.5)
        ago = next((float(m.group(1)) for m in (re.search(r"last answer ([\d.]+) s ago", t)
                                                for t in L) if m), None)
        R.check(ago is not None and ago < 10.0, "J05", "One's last answer from the server: %s" %
                ("%.1f s ago" % ago if ago is not None else "none (%s)" %
                 next((t for t in L if t.startswith("fire: source")), "no source line")))
        if live == 0:
            R.look("J06", "embers on every panel: no torrent moved data in the last minute")
        else:
            R.look("J06", "'fire each': a fire per live torrent (%d live), in id order across "
                   "the strip" % live)
        self.one.run("fleet fire one", settle=3.0)
        same, fb = self.fire_same()
        shows = {p: fb[p]["shows"] if fb.get(p) else "no answer" for p in PANELS}
        R.check(same and (live == 0 or all(shows[p] == "1/%d" % n for p in PANELS)), "J07",
                "'fire one': the liveliest torrent across all %d panels (%s)" % (n, shows))
        R.look("J07", "one fire across the strip - the liveliest torrent")
        # (rc2) where 'fire one' spends a frame, each panel: a setting
        # starts the window afresh - 5 s more of it first
        time.sleep(5.0)
        tm = self.query("fire time", r"^fire time: ")
        R.info("J07", "where a frame goes in 'fire one' (ms mean/worst): %s" %
               {p: (re.sub(r"^fire time: ", "", tm[p]) if tm.get(p) else "no answer")
                for p in PANELS})
        self.one.run("fleet fire rotate 10", settle=1.0)
        R.look("J08", "'fire rotate 10': every 10 s the next live torrent, its name across the "
               "strip at each turn")
        time.sleep(11.0)
        self.one.run("fleet fire rotate off", settle=1.0)
        self.one.run("fleet fire frame off", settle=2.0)
        R.look("J09", "'fire frame off': the fire edge to edge, no furnace")
        self.one.run("fleet fire frame on", settle=1.0)

    def fire_restore(self, sets0, src0):
        R = self.rep
        for p in PANELS:
            for line in fire_set_lines(sets0[p]):
                if p == self.me:
                    self.one.run(line, settle=0.5)
                else:
                    self.fleet("@%s %s" % (p, line), timeout=5.0)
        if self.a.fire_source and self.a.fire_source != src0:
            self.one.run("fire source %s" % (src0 or "off"), settle=1.0)
        back = self.query("fire settings", r"^fire: (each|one), ", fire_set_of)
        R.check(all(back.get(p) == sets0[p] for p in PANELS), "J10",
                "each panel's fire settings as found (%s)" %
                {p: ("as found" if back.get(p) == sets0[p] else back.get(p)) for p in PANELS})

    # -- K: restore -----------------------------------------------------------------------------
    def sec_K(self):
        R = self.rep
        R.section("K", "restore - every panel on the walker")
        if not self.one or not self.one.alive:
            R.fail("K01", "One's console is gone - restore by hand: 'fleet pattern walker'")
            return
        self.one.run("fleet text clear", settle=0.8)
        self.one.run("fleet walk auto", settle=0.8)
        if self.walk_speed0:
            self.one.run("fleet walk speed %s" % self.walk_speed0, settle=0.8)
        self.one.run("fleet pattern walker", settle=3.0)
        if self.fleet_ok:
            self.shows(r"^pattern:walker$", "K01", "fleet pattern walker - where it ends")
            bs = self.briefs()
            for p in PANELS:
                b, b0 = bs.get(p), self.brief0.get(p)
                if not b or not b0:
                    continue
                rebooted = b["up"] < b0["up"]
                R.check(b["rst"] not in BAD_RESET and (not rebooted or p == REBOOT_PANEL), "K02",
                        "%-6s up %d s, started %s%s" % (p, b["up"], b["rst"],
                                                       " - REBOOTED during the run" if rebooted and p != REBOOT_PANEL else ""))
            tr = self.trusts()
            for p in PANELS:
                if tr.get(p) and self.trust0.get(p):
                    d = {k: tr[p][k] - self.trust0[p][k] for k in tr[p]}
                    R.info("K03", "%-6s trust counts over the run: %s" % (p, d))
        else:
            R.look("K01", "every panel on the walker")
        for lb, c in [("One", self.one)] + self.watch:
            R.check(not c.crashes, "K04", "%s's console: %s" %
                    (lb, "no crash, panic or watchdog line" if not c.crashes else
                     "%d crash-like line(s), the first: %s" % (len(c.crashes), c.crashes[0][1][:90])))

    # -- the whole ------------------------------------------------------------------------------
    def start(self):
        R = self.rep
        R.out("whm_bench %s - %s - out: %s" % (VERSION, time.strftime("%Y-%m-%d %H:%M:%S"), self.out))
        if not ed_selftest():
            R.fail("S00", "the bench's EdDSA (BLAKE2b) does not match the firmware's vectors")
            return 2
        R.ok("S00", "the bench's EdDSA matches the firmware's Monocypher (3 vectors)")
        port = self.a.port or find_port(ONE_MAC)
        if not port:
            R.fail("S01", "One (%s) is not on USB - --port to name it; seen: %s" %
                   (ONE_MAC, ", ".join(os.listdir("/dev/serial/by-id")) if os.path.isdir("/dev/serial/by-id") else "none"))
            return 2
        try:
            self.one = Console(port, "One", os.path.join(self.out, "one.log"), R)
        except OSError as e:
            R.fail("S01", "%s (in use? fuser -v %s)" % (e, port))
            return 2
        R.ok("S01", "One's console: %s" % port)
        for w in self.a.watch + [find_port(mac) for mac in WATCH_MACS if not self.a.watch]:
            if not w or w == port:
                continue
            try:
                lb = "watch%d" % (len(self.watch) + 1)
                c = Console(w, lb, os.path.join(self.out, "%s.log" % lb), R)
                self.watch.append((lb, c))
                R.ok("S02", "watching %s" % w)
            except OSError as e:
                R.warn("S02", "cannot watch %s (%s)" % (w, e))
        self.one_ip = resolve(ONE_HOST)
        if not self.one_ip:
            R.fail("S03", "%s does not resolve (mDNS? use its IP in ONE_HOST)" % ONE_HOST)
            return 2
        self.me_ip = my_ip_towards(self.one_ip)
        R.ok("S03", "%s is %s; this computer is %s" % (ONE_HOST, self.one_ip, self.me_ip))
        if not self.a.no_udp:
            self.udp = Udp(os.path.join(self.out, "udp.log"), self.me_ip)
            if self.udp.rx:
                R.ok("S04", "listening on UDP %d (what the fleet broadcasts)%s" %
                     (UDP_PORT, "" if self.udp.pktinfo else " - no IP_PKTINFO: C19 counts every answer heard"))
            else:
                R.warn("S04", self.udp.why)
        time.sleep(1.0)
        _, h = self.one.run("status brief", until=BRIEF, timeout=5)
        if not h:
            self.one.run("", settle=1.0)
            _, h = self.one.run("status brief", until=BRIEF, timeout=5)
        if not h:
            R.fail("S05", "One does not answer 'status brief' - is it on %s?" % VERSION)
            return 2
        # name the watched consoles by what they say
        for i, (lb, c) in enumerate(self.watch):
            m = c.mark()
            c.send("status")
            hits = c.wait(r"^status: (\S+) \|", m, 4)
            if hits:
                self.watch[i] = (hits[0].group(1), c)
                R.info("S06", "%s is %s" % (lb, hits[0].group(1)))
        return 0

    def run(self):
        rc = self.start()
        if rc:
            return rc
        secs = [s for s in "ABCDEFGHIJ" if (not self.a.only or s in self.a.only)
                and s not in self.a.skip]
        try:
            for s in secs:
                try:
                    getattr(self, "sec_" + s)()
                except KeyboardInterrupt:
                    raise
                except Exception:
                    self.rep.fail(s, "the bench itself failed in section %s:\n%s" % (s, traceback.format_exc()))
        except KeyboardInterrupt:
            self.rep.warn("K", "interrupted - restoring")
        finally:
            try:
                self.sec_K()
            except Exception:
                self.rep.fail("K", "restore failed:\n%s" % traceback.format_exc())
            if self.udp:
                self.udp.summary()
                self.udp.alive = False
            nf = self.rep.summary()
            for _, c in [("One", self.one)] + self.watch:
                if c:
                    c.close()
        return 1 if nf else 0


def shutil_which(cmd):
    for d in os.environ.get("PATH", "").split(os.pathsep):
        p = os.path.join(d, cmd)
        if os.path.isfile(p) and os.access(p, os.X_OK):
            return p
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="\n\n".join(__doc__.split("\n\n")[1:]))
    ap.add_argument("--port", help="One's USB console (default: found by ONE_MAC)")
    ap.add_argument("--watch", action="append", default=[], help="another panel's USB console "
                    "to log (default: WATCH_MACS)")
    ap.add_argument("--out", default="whm-bench-%s-%s" % (VERSION, time.strftime("%H%M%S")),
                    help="the output folder")
    ap.add_argument("--only", default="", help="sections to run, e.g. A,B,C")
    ap.add_argument("--skip", default="", help="sections to skip, e.g. I")
    ap.add_argument("--ask", action="store_true", help="ask y/n at each LOOK and LISTEN")
    ap.add_argument("--media", action="store_true", help="F: play the first .whm on every panel")
    ap.add_argument("--music", action="store_true", help="F: mp3 fleet play 1, for 15 s")
    ap.add_argument("--no-reboot", action="store_true", help="I: do not reboot REBOOT_PANEL")
    ap.add_argument("--fire-source", default="", help="J: Naomi's server for the live fire, "
                    "http://<host>:8673 (set on One for the run, put back after)")
    ap.add_argument("--no-udp", action="store_true", help="C: send nothing from this computer")
    ap.add_argument("--no-ssh", action="store_true", help="C: no SSH checks")
    ap.add_argument("--known-hosts", default=KNOWN_HOSTS, help="SSH's known_hosts for this run")
    a = ap.parse_args()
    a.only = set(x.strip().upper() for x in a.only.split(",") if x.strip())
    a.skip = set(x.strip().upper() for x in a.skip.split(",") if x.strip())
    if a.no_udp:
        a.skip.add("C")
    sys.exit(Bench(a).run())


if __name__ == "__main__":
    main()
