#!/usr/bin/env python3
"""whmcast.py - live video to the WHM fleet, the cast page on localhost,
and .whm/.mp3 uploads (docs/MEDIA.md).

  cast a file:     python3 tools/whmcast.py --host one.local --file clip.mp4 --size 192x64
  cast the screen: python3 tools/whmcast.py --host one.local         (needs mss, Pillow)
  browser cast:    python3 tools/whmcast.py --host one.local --serve 8090
                   then open http://localhost:8090/live - screen share and
                   camera need a secure context, and localhost is one
  upload:          python3 tools/whmcast.py --host one.local,two.local --upload a.whm "My Song.mp3"

Casting and uploads need the panel's write token ('http token' on its
console). Give it with --token or $WHM_TOKEN; with neither, whmcast asks
the panel over ssh (`ssh <host> http token` - the key that opens its
shell; --ssh names another ssh target, e.g. an alias). A fleet with a key
shares one token; a panel without one has its own.

Casting paces frames on the wall clock (late frames are skipped, so pts
stays true), clamps --fps to 30 and the size to 512x64, and stops with a
message on any refusal (HTTP 4xx). (0.76.0-rc3) Frames go as JPEG, 4:4:4,
--quality 90 by default (Pillow's libjpeg-turbo: the same bytes the /live
page writes), a few KB each; --codec rle sends them lossless (~4 B a pixel
of video - the fan-out to the other panels then takes ~10 x as long, and
they may miss frames: whmcast says so when the panel reports it). (0.76.0-rc4)
A --file's sound goes too - Opus, 20 ms packets, beside the frames on their
clock (--sound off to leave it). (0.76.0-rc5) --serve converts a file's
sound the browser cannot decode (DTS, AC-3, E-AC-3, TrueHD - Chrome on
Linux decodes none of them): the page lends it the file, read by ffmpeg
here as the page plays a remux of it - the picture as it is, the sound
stereo Opus (it needs ffmpeg and ffprobe on PATH). (0.76.0-rc7) A cast
goes to every panel directly: the --host panel stamps each frame's and
bundle's due (the fleet's clock) and sends nothing on, and whmcast sends
every other panel its copy with that due - the panel's own fan-out was the
cast's pace (~6 ms a datagram on the bench). A fleet with a panel before
rc7 is sent to the old way (the --host panel relays); --relay asks for it.
(0.76.0-rc8) Each panel is sent only its own 64 columns (the strip every
rc8 panel says it shows; --whole: every panel the whole frame); what waits
for a panel goes only while its due can still be met; a panel's name is
looked up once and its address kept; the last lines say each panel's
upload times and how much of the due was left. (0.76.0-rc9) The sender
keeps the clock: when every panel answers GET /stream/clock, whmcast
stamps every due itself on the panels' shared TSF and sends every panel -
the --host panel too - its strip on its own connection and queue, --lead
ahead (800 ms; the page's through --serve 600), so a panel's stall costs
only its own frames; --clock ingest is rc8's way. Each panel's JPEG
quality follows its link (--adapt on|off, --qmin; --quality the most).
--log CSV: a row for every frame and bundle to every panel, with TCP's
round trip. Watch the panels as it casts: tools/whm_watch.py. (0.76.0-rc10)
The lead is as far as the panels' ring holds at the fps (what GET
/stream/clock says; 1300 ms at 10-20 fps, 1000 at 30), the sound 1300 ms
ahead, the page's 1000 (--lead 600 for a camera); a reply the network held
is not taken for a slow link; the byte cap comes from a fit of latency and
bandwidth.
Uploads ask the panel first (GET
/upload), so a refusal never costs the transfer. Exit 0 ok, 1 the panel
refused or the link failed, 2 bad arguments or a missing dependency.
"""
import argparse
import collections
import http.client
import io
import http.server
import json
import os
import re
import secrets
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.parse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from whmconv import MAX_W, MAX_H, check as whm_check, frames_raw, parse_size, rle  # noqa: E402

MAX_FPS = 30                      # whm_media.h WHM_LIVE_MAX_FPS
# the panel's whm_media_name_ok(): one path component, 5..63 bytes, .whm/.mp3;
# spaces fine (URL-escaped on the wire); no / \ : * ? " < > | or control
# characters; no leading dot/space, no space/dot right before the extension
NAME_OK = re.compile(r'^(?![. ])[^/\\:*?"<>|\x00-\x1f\x7f]{1,59}(?<![ .])\.(?i:whm|mp3)$')
TOKEN_RE = re.compile(r"^[0-9a-fA-F]{24}$")
TOKEN_HELP = ("the token is 'http token' on the panel's console (USB, or: ssh <panel> http "
              "token); pass it with --token or WHM_TOKEN")


def fetch_token(target):
    """`ssh <target> http token` - the panel prints its write token alone."""
    if not shutil.which("ssh"):
        return None, "no ssh on PATH"
    try:
        r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", target,
                            "http token"], capture_output=True, text=True, timeout=40)
    except subprocess.TimeoutExpired:
        return None, "ssh %s timed out" % target
    except OSError as e:
        return None, "ssh: %s" % e
    out = r.stdout.strip()
    if r.returncode == 0 and TOKEN_RE.match(out):
        return out.lower(), None
    why = (r.stderr.strip() or out or "exit %d" % r.returncode).splitlines()
    return None, "ssh %s http token: %s" % (target, why[-1][:160] if why else "no output")


class Tokens:
    """--token / $WHM_TOKEN for every host, else each host's own over ssh."""

    def __init__(self, given, ssh_target=None):
        self.given = (given or os.environ.get("WHM_TOKEN", "")).strip()
        self.ssh_target, self.cache = ssh_target, {}
        if self.given and not TOKEN_RE.match(self.given):
            sys.exit("whmcast: the token is 24 hex digits; got %r" % self.given[:40])

    def get(self, host, fresh=False):
        if self.given and not fresh:
            return self.given
        if host in self.cache and not fresh:
            return self.cache[host]
        tgt = self.ssh_target or host.split(":")[0]
        print("whmcast: asking %s for its token over ssh..." % tgt)
        tok, why = fetch_token(tgt)
        if not tok:
            print("whmcast: no token: %s\n         %s" % (why, TOKEN_HELP))
            return None
        self.cache[host] = tok
        return tok


def auth(tok):
    return {"Authorization": "Bearer " + tok} if tok else {}


# ---- (0.76.0-rc8) A NAME, LOOKED UP ONCE. The owner's computer answered
# "one.local" on one lookup and not the next ("gaierror: Name or service not
# known" in the middle of a --serve session - mDNS on Linux is like that),
# and http.client looks the name up again for every new connection. A name
# is now looked up once and its address kept; it is looked up again only
# when a connection to the kept address fails, and the kept address stays
# if that lookup fails too.
_ADDR, _ADDR_LK, _LOOK = {}, threading.Lock(), {}


def _is_ip(h):
    try:
        socket.inet_aton(h)
        return h.count(".") == 3
    except OSError:
        return False


def addr_of(hostport, fresh=False):
    """host[:port] -> address[:port], the name's address kept (see above)"""
    host, sep, port = hostport.partition(":")
    if _is_ip(host):
        return hostport
    with _ADDR_LK:
        ip = _ADDR.get(host)
        look = _LOOK.setdefault(host, threading.Lock())
    if ip and not fresh:
        return ip + sep + port
    with look:                            # one lookup of a name at a time: the
        with _ADDR_LK:                    # frames' and the sound's threads start
            now = _ADDR.get(host)         # together, and each would say it
        if now and (now != ip or not fresh):
            return now + sep + port       # another thread looked it up meanwhile
        return _lookup(host, sep, port, ip)


def _lookup(host, sep, port, ip):
    tries = 1 if ip else 3                # a kept address: one try, then it stays
    for i in range(tries):
        try:
            new = socket.getaddrinfo(host, None, socket.AF_INET, socket.SOCK_STREAM)[0][4][0]
        except OSError:
            if i < tries - 1:
                time.sleep(0.5)
            continue
        with _ADDR_LK:
            _ADDR[host] = new
        if ip != new:
            print("whmcast: %s is %s%s" % (host, new, " (it was %s)" % ip if ip else
                                           " - kept; looked up again only if it stops answering"))
        return new + sep + port
    return (ip or host) + sep + port      # the kept address, or the name (its error)


class Panel:
    """One keep-alive HTTP connection to a panel, reopened on failure; (rc8)
    to the address its name had when first looked up (addr_of)."""

    def __init__(self, host, timeout=5):
        self.host, self.timeout, self.c, self.fresh = host, timeout, None, False
        self.tcp = None                   # (rc9) TCP_INFO after the last request

    def req(self, method, path, body=None, headers=None, retry=True):
        for attempt in (0, 1):
            try:
                if not self.c:
                    # a kept-alive connection the panel closed is the usual
                    # failure: the retry goes to the same address; only a
                    # request that failed twice has the name looked up again
                    self.c = http.client.HTTPConnection(addr_of(self.host, fresh=self.fresh),
                                                        timeout=self.timeout)
                    self.fresh = False
                self.c.request(method, path, body=body, headers=headers or {})
                r = self.c.getresponse()
                out = r.status, r.read().decode("utf-8", "replace").strip()
                self.tcp = tcp_info(self.c.sock) if TCP_INFO is not None else None   # (rc9)
                return out
            except (OSError, http.client.HTTPException) as e:
                if self.c:
                    self.c.close()
                self.c = None
                if attempt or not retry or hasattr(body, "read"):
                    self.fresh = True
                    return 0, "%s: %s" % (type(e).__name__, e)
        return 0, "unreachable"


# ---- (0.76.0-rc7) THE DIRECT LANE. The owner: "Can we do the fan-out
# ourselves and send each frame data directly to each panel rather than
# relaying it through the anchor?" - "it makes no sense to relay the frame
# content". The ingest (--host) stays the fleet's clock: with &direct=1 it
# stamps the frame's (or bundle's) due, takes its own copy and sends nothing
# on, and says the due as a TSF ("tsf <us>") and the frame's seq. whmcast
# sends every other panel the same bytes with &due=&via=&seq= - each on
# connections of its own, so a slow panel slows only itself; a panel that
# falls behind gets the newest (a frame past its due is no use to it).
# The panels and their addresses: the ingest's GET /stream/peers (its fresh
# peers); each answers the same (rc7) or 404 (older: then whmcast relays).
# A panel that cannot take them after all (it refuses the request, or does
# not hear the ingest now) sends the cast back to the relay: the ingest
# sends every frame on again, to every panel, from the next one.
DIRECT_FRAME = re.compile(r"\bseq (\d+), due [+-]*\d+ ms, tsf (\d+),")
DIRECT_SOUND = re.compile(r"\btsf (\d+), direct\b")
VIA_OK = re.compile(r"^[A-Za-z0-9_.-]{1,15}$")
DUE_LEFT = re.compile(r"\bdue ([+-]*\d+) ms")
WHOLE = False                     # (rc8) --whole: every panel the whole frame
DUE_MARGIN = 0.03                 # (rc8) s: sent later than its due less this, it is no use
LEAD_MS = 0                       # (rc9) --lead: how far ahead of its due a frame goes;
                                  # (rc10) 0: as far as the panels' ring holds at the fps,
                                  # up to LEAD_CAP_MS (Fleet.fit_lead)
LEAD_CAP_MS = 1300                # (rc10) a file's frames: never further ahead than this
QUIET_S = 3.0                     # (rc12) a panel that took no frame this long while frames
                                  #   went to it is said to be quiet (Member.quiet): over the
                                  #   longest hold the owner's network showed (2.5 s)
PAGE_LEAD_MS = 1000               # (rc9) the page's through --serve: 600; (rc10) 1000, what
                                  # the ring holds at the page's 30 fps - a film rides out a
                                  # 1 s hold; a camera or screen share feels it: --lead 600
LEAD_MAX_MS = 1400                # (rc10) --lead's most (the panels refuse past AHEAD_MS)
SOUND_LEAD_MS = 1300              # (rc10) a file's sound: this far ahead (the slots reach 1.5 s)
RING_SLOTS = 34                   # (rc10) a panel's ring when it does not say (rc9's
AHEAD_MS = 1500                   #   WHM_LIVE_SLOTS, WHM_LIVE_AHEAD_MS); rc10's GET
                                  #   /stream/clock says both
CLOCK = "sender"                  # (rc9) --clock: sender (stamped here) or ingest (rc8)
CLOCKS_APART_S = 1.0              # (rc16) panels' clocks further apart than this are two clocks
STREAM = True                     # (rc11) --transport: stream (one upload a panel, nothing
                                  # waited for) or request (rc10: a request a frame)
PUSH_LEN = 1 << 30                # (rc11) a stream's Content-Length; then a new stream
PUSH_LOWAT = 4096                 # (rc11) no more than this unsent in the socket before a
                                  # record goes in: what waits, waits here, where its due
                                  # is watched (a panel's window is 11.5 KB: with this,
                                  # under 16 KB is ever on its way)
PUSH_STALL_S = 1.0                # (rc11) a write that moves nothing this long: reconnect
PUSH_SNDBUF = 262144              # the socket's send buffer: never what a record waits on
ADAPT = True                      # (rc9) --adapt: each panel's JPEG quality follows its link
QMIN = 35                         # (rc9) --qmin: the least quality adapting goes to
LOG = None                        # (rc9) --log: a CSV row a panel a frame/bundle


# ---- (0.76.0-rc9) WHAT THE LINK DID: Linux's TCP_INFO for a connection -
# its round trip, the retransmissions in all, the segments lost now, and how
# long the panel's receive window held the sender back - read after every
# request (the bench's question: are the stalls losses or a full panel?).
# Elsewhere (macOS, Windows) nothing: the figures say so.
TCP_INFO = getattr(socket, "TCP_INFO", None) if sys.platform.startswith("linux") else None


def tcp_info(sock, full=False):
    """full: (rc11) and what the socket holds unsent (notsent, bytes)"""
    if TCP_INFO is None or sock is None:
        return None
    try:
        b = sock.getsockopt(socket.IPPROTO_TCP, TCP_INFO, 232)
    except OSError:
        return None
    if len(b) < 104:
        return None
    u = struct.unpack_from
    d = {"rto_ms": u("=I", b, 8)[0] / 1000.0, "lost": u("=I", b, 32)[0],
         "rtt_ms": u("=I", b, 68)[0] / 1000.0, "rttvar_ms": u("=I", b, 72)[0] / 1000.0,
         "retrans": u("=I", b, 100)[0]}
    if len(b) >= 184:
        d["rwnd_limited_ms"] = u("=Q", b, 176)[0] / 1000.0
    if full and len(b) >= 148:
        d["notsent"] = u("=I", b, 144)[0]
        # sent and not yet acknowledged (segments x the segment size: at
        # most that), and the rate the far end has been taking them at
        d["unacked"] = u("=I", b, 24)[0] * u("=I", b, 16)[0]
        d["rate"] = u("=Q", b, 160)[0] if len(b) >= 168 else 0
        d["acked"] = u("=Q", b, 120)[0] if len(b) >= 128 else 0
    return d


class Clock:
    """(0.76.0-rc9) THE SENDER KEEPS THE CLOCK. The fleet's clock is the
    Wi-Fi TSF every panel on the AP shares; whmcast asks the panels for it
    (GET /stream/clock) about once a second, in turn, and keeps the answers
    that came back fastest: the TSF at a request's middle is known to within
    half its round trip. From them, this computer's monotonic clock against
    the TSF - an offset, and (over 10 s and more) the rate between the two,
    held to +-500 ppm. now() is the TSF now; mono(tsf) the monotonic time a
    TSF falls on. Frames and bundles are stamped and paced on it, so a
    panel's stall delays only that panel's copy: nothing waits for an
    ingest, and nothing re-anchors because one frame came late."""

    def __init__(self, addrs, tok):
        self.addrs, self.tok = list(addrs), tok
        self.ps = {a: Panel(a, timeout=1.5) for a in self.addrs}
        self.s = collections.deque(maxlen=96)     # (t_mid, tsf_us, rtt_s)
        self.lk = threading.Lock()
        self.off, self.rate, self.i, self.fails = None, 1e6, 0, 0
        self.stop_ = threading.Event()
        self.th = None

    def sample(self):
        a = self.addrs[self.i % len(self.addrs)]
        self.i += 1
        t0 = time.monotonic()
        st, txt = self.ps[a].req("GET", "/stream/clock", headers=auth(self.tok), retry=False)
        t1 = time.monotonic()
        m = re.match(r"tsf (\d+)", txt) if st == 200 else None
        if not m:
            self.fails += 1
            return False
        with self.lk:
            self.s.append(((t0 + t1) / 2, int(m.group(1)), t1 - t0))
            self._fit()
        return True

    def _fit(self):
        s = list(self.s)
        best = min(x[2] for x in s)
        good = [x for x in s if x[2] <= best * 1.5 + 0.002]
        rate = 1e6
        if len(good) >= 4 and good[-1][0] - good[0][0] >= 10:
            n = len(good)
            mt = sum(x[0] for x in good) / n
            mv = sum(x[1] for x in good) / n
            var = sum((x[0] - mt) ** 2 for x in good)
            if var > 0:
                r = sum((x[0] - mt) * (x[1] - mv) for x in good) / var
                rate = min(1e6 * (1 + 5e-4), max(1e6 * (1 - 5e-4), r))
        offs = sorted(x[1] - rate * x[0] for x in good[-9:])
        self.off, self.rate = offs[len(offs) // 2], rate

    def start(self, n=8):
        """n quick samples, then one a second in the background; False if
        no panel answers"""
        for _ in range(n * 2):
            if sum(1 for _ in self.s) >= n:
                break
            self.sample()
            time.sleep(0.03)
        if self.off is None:
            return False
        self.th = threading.Thread(target=self._run, daemon=True)
        self.th.start()
        return True

    def _run(self):
        while not self.stop_.wait(1.0):
            self.sample()

    def stop(self):
        self.stop_.set()

    def now(self):
        with self.lk:
            return int(self.off + self.rate * time.monotonic())

    def mono(self, tsf):
        with self.lk:
            return (tsf - self.off) / self.rate

    def say(self):
        with self.lk:
            s = list(self.s)
        if not s:
            return "no clock"
        return "the fleet's clock to within %.1f ms (the best of %d round trips), %+.0f ppm" % (
            min(x[2] for x in s) * 500, len(s), (self.rate / 1e6 - 1) * 1e6)


# ---- (0.76.0-rc11) THE STREAM. Until rc11 every frame and bundle was a
# request, and the next went when the reply to the last had come. The
# owner's rc9 and rc10 probes: the panels took the frames on time, and their
# replies did not always arrive - of a panel's packets to the computer 1-2%
# were lost in a good run, 10-25% in a bad one (the other way 0-3%) - and a
# lost reply came again only when the panel's TCP timer fired, 1.0-1.5 s
# later (every hold in the logs ends on its panel's own 500 ms grid). A cast
# of 400 frames drew 38. Now, to a panel that says "push 1" (GET
# /stream/clock, rc11), each Member opens ONE upload - POST /stream/push -
# and writes its frames and sound into it record after record (a 32-byte
# header, the payload: http_svc.c, THE STREAM). Nothing is waited for: what
# comes back is TCP's ACKs and a line of counters five times a second. A
# lost packet of the upload is Linux's to resend - tens of ms, inside the
# lead. What cannot go in time waits HERE, not in the socket (no record goes
# in while more than PUSH_LOWAT is unsent), so its due is still watched and
# a late frame is dropped instead of sent.
def push_record(kind, path, body):
    """the record for a frame or bundle whose request would have been
    POST <path> with <body> (stamped: due, via and seq in the path)"""
    q = urllib.parse.parse_qs(urllib.parse.urlsplit(path).query)

    def g(k, d=0):
        return int(q[k][0]) if k in q else d
    if kind == "frame":
        h = struct.pack("<2sBBIqIIHHHBB", b"WP", 1, 0, len(body), g("due"), g("seq"),
                        g("pts") & 0xFFFFFFFF, g("w"), g("h"), g("x", 0xFFFF),
                        1 if q.get("e", ["rle"])[0] == "jpeg" else 0, 0)
    else:
        h = struct.pack("<2sBBIqIHHq", b"WP", 2, 0, len(body), g("due"), g("sid"),
                        g("skip"), g("n"), g("s"))
    return h + body


def push_end(at_tsf=0):
    """the stream's last record: the cast is over at this TSF (0: not said)"""
    return struct.pack("<2sBBIq16x", b"WP", 255, 0, 0, int(at_tsf))


PUSH_S = re.compile(r"^s (\d+) f (\d+) (\d+) (\d+) (\d+) (\d+) (\d+) l (\d+) (-?\d+) (-?\d+) "
                    r"a (\d+) (\d+) (\d+) t (-?\d+)$")


class Member:
    """(rc7) one panel whmcast sends to itself: frames and sound, each on a
    connection and a thread of its own. (rc8) A frame or bundle waits only
    while its due can still be met - it goes from the queue when its due has
    passed, not when two newer ones arrive (rc7 dropped 1-2% of the frames
    on the bench that way, a stall of 100 ms enough) - and each panel's own
    figures are kept: how long its uploads took, and how much of the due
    was left when it took each one (its reply's "due +N ms"); a refusal is
    counted by its reason. (rc9) And, stamped by whmcast, its JPEG quality:
    each panel's own, following its link (adapt()), and what TCP said of
    each request (retransmissions, the round trip)."""

    QCAP = 64                     # at most this many waiting, whatever their due

    def __init__(self, name, addr, tok, fleet=None, strip=None, qmax=90):
        self.name, self.addr, self.tok, self.fleet = name, addr, tok, fleet
        self.strip = strip                        # (rc8) its columns: 64 x strip
        self.cv = threading.Condition()
        self.q = {"frame": collections.deque(), "sound": collections.deque()}
        self.n = {k: {"ok": 0, "late": 0, "bad": 0, "drop": 0} for k in self.q}
        self.up = {k: [] for k in self.q}         # upload ms, the last 4096
        self.left = {k: [] for k in self.q}       # due left at the panel, ms
        self.why = collections.Counter()          # refusals by reason
        self.last, self.dead, self.stop_ = "", "", False
        self.busy = 0                           # requests on the wire now
        # (rc9) the adaptive quality: where it is, its range, what it did
        self.qmax = self.qual = qmax
        self.qlo, self.qhi, self.qsum, self.qn, self.good = qmax, qmax, 0, 0, 0
        self.cap, self.shrunk = None, 0
        self.up_avg, self.seq_step = 0.0, 0     # uploads smoothed; the first seq coded after a step
        # (rc10) the link as uploads that were not held show it, and the holds
        self.fit = collections.deque(maxlen=48)   # (bytes, ms) of frames not held
        self.fast = collections.deque(maxlen=32)  # their upload ms (the usual)
        self.lat_ms, self.bw = None, None          # the fit: ms + bytes / (bytes a ms)
        self.holds, self.hold_seq = 0, -1
        self.tcp = {k: {"retrans": 0, "rtt": [], "rwnd_ms": 0.0} for k in self.q}
        # (rc11) the stream: its queue (frames and sound, in the order they came),
        # its socket, what the panel's lines said
        self.stream = False                       # Fleet.probe: the panel said "push 1"
        self.sq = collections.deque()
        self.sock, self.s_gen, self.s_bytes, self.s_open_t = None, 0, 0, 0.0
        self.s_cur = {"kind": None}               # the open stream's counts, as last said
        self.s_base = collections.Counter()       # the streams' before it
        self.s_hello, self.s_end, self.s_refused = "", "", ""
        self.s_503 = 0                    # opens refused 503, in a row
        self.s_status, self.s_fb = 0, None        # its HTTP status; (least left, late) unread
        self.s_n = collections.Counter()          # written, streams, stalls, refused opens
        self.s_lag = []                           # ms from put() to written, the last 4096
        self.s_left_least, self.s_late_seen = None, 0
        self.s_ack = [None, 0, 0.0]       # the socket, its bytes acknowledged, when that last moved
        # (rc12) QUIET: when a frame last went to this panel, when it last
        # said it took one, and its count then (quiet())
        self.fed_t, self.took_t, self.took_n = 0.0, 0.0, 0
        self.stalls = collections.deque(maxlen=8)  # when each stall began (s_poll)
        self.lags = collections.deque()   # (when, the frame's wait or None, dropped): the last second
        # (rc11) THE WAY THERE: how long a frame takes from its last byte here to
        # the panel's taking it - the lead it was written with less the due left
        # the panel says it took it with
        self.s_wr = collections.deque(maxlen=512)   # (seq, ms ahead of its due as written)
        self.s_seq0 = 0                           # the last seq the line before spoke of
        self.transit_ms, self.transit_t, self.transit_max = 0.0, 0.0, 0.0
        self.th = [threading.Thread(target=self.run, args=(k,), daemon=True) for k in self.q]
        self.th.append(threading.Thread(target=self.run_stream, daemon=True))
        for t in self.th:
            t.start()

    def put(self, kind, path, body, deadline, meta=None):
        """deadline: time.monotonic() after which it is no use to the panel"""
        with self.cv:
            if kind == "frame":                   # (rc12) quiet()'s clock
                now = time.monotonic()
                if now - self.fed_t > 2.0:        # a cast begins: counted from here
                    self.took_t = now
                self.fed_t = now
            if self.dead:
                return
            if self.stream:                       # (rc11) a record of the one upload
                while len(self.sq) >= 2 * self.QCAP:
                    self.n[self.sq.popleft()[0]]["drop"] += 1
                self.sq.append((kind, push_record(kind, path, body), deadline, meta,
                                time.monotonic()))
                self.cv.notify_all()
                return
            q = self.q[kind]
            while len(q) >= self.QCAP:
                q.popleft()
                self.n[kind]["drop"] += 1
            q.append((path, body, deadline, meta))
            self.cv.notify_all()

    def quiet(self):
        """(rc12) THE PAGE KNOWS WHEN THE PANELS STOP (the owner, 2026-12-01:
        "the browser is happy but no frames are displayed" - his Wi-Fi had
        gone, and the page's line stayed green: through --serve it shows
        whmcast's answer, given at once, never a panel's). For how long this
        panel has taken no frame while frames went to it, in seconds: by its
        own word - the stream's lines, a request's 200 - not by what was
        written to a socket. 0.0 while it takes them, and with no cast on
        (nothing put for 2 s: the next frame put starts the count again). Over QUIET_S it is said: to the page in every
        answer, and here."""
        with self.cv:
            now = time.monotonic()
            if now - self.fed_t > 2.0:
                return 0.0
            return max(0.0, now - self.took_t)

    HOLD_MS = 300                 # (rc10) an upload over this and 6 x the usual: a hold

    def adapt(self, upload_ms, left_ms, nbytes, dropped=False, seq=None):
        """(rc9) ADAPTIVE QUALITY, this panel's own: its strip's JPEG quality
        down 10 when its link falls behind - a frame reached it with under
        40% of the lead left, or went past due in the queue, or its uploads
        are slow and stay slow (this one and their average both over 90% of
        the frame's interval: one stall is not a slow link) - and up 3 after
        a second of frames that took under half the interval with over 60%
        of the lead left. One step a frame coded after the last step: the
        frames already queued behind a stall were coded before it, and the
        stall's backlog costs one step, not one a frame (seq: the frame's
        seq, from its meta). The content decides the rest: a busy or noisy
        picture codes larger at a quality than a calm one, and the byte cap
        catches it on the frame it happens (code_for, page_fit).
        (0.76.0-rc10) A HOLD is not a slow link. On rc9's bench every
        panel's replies were held 1.0-1.5 s at a time, all panels at once -
        the network, not the size: the bytes went at once, the panels timed
        their uploads at 100 ms at worst (since boot). rc9 took each hold, and every frame
        queued behind it, for a slow link: the quality fell to 35 in every
        run but one and 98-150 frames a panel were coded again smaller. Now
        an upload over HOLD_MS and 6 x this panel's usual is a hold: it
        moves nothing - not the quality, not the cap, not the average - and
        neither do the frames that waited behind it (coded before it ended:
        seq <= hold_seq). THE BYTE CAP from the link as the other uploads
        show it - a fit of upload ms = latency + bytes / bandwidth (the
        bytes went in ~4 ms a KB on the bench, after ~15-20 ms however
        small): the bytes that go in 80% of a frame's interval after the
        latency. rc9's cap divided the bytes by the whole upload, latency
        and all, and cut small strips that would have gone in time. While
        the sizes vary too little to fit, no cap: the late and slow signals
        decide."""
        fl = self.fleet
        if not (ADAPT and fl and fl.adapt_on):
            return
        iv = 1000.0 / max(1.0, fl.fps)
        lead = fl.lead_ms
        if upload_ms is not None and upload_ms > 0:
            med = sorted(self.fast)[len(self.fast) // 2] if len(self.fast) >= 5 else 0.0
            self.fast.append(upload_ms)           # the usual, holds and all: a link always
            if upload_ms > max(self.HOLD_MS, 6.0 * med):   # this slow becomes the usual
                self.holds += 1                   # (rc10) held: it says nothing of the link,
                self.hold_seq = fl.seq            # nor do the frames coded before it ended
                return
        if seq is not None and seq <= self.hold_seq:
            return                                # it waited behind a hold
        if upload_ms and upload_ms > 0:
            self.up_avg = upload_ms if not self.up_avg else 0.8 * self.up_avg + 0.2 * upload_ms
            if nbytes:
                self.fit.append((nbytes, upload_ms))
                self.fit_link(iv)
        slow = upload_ms is not None and upload_ms > 0.9 * iv and self.up_avg > 0.9 * iv
        bad = dropped or slow or (left_ms is not None and left_ms < 0.4 * lead)
        if bad:
            self.good = 0
            if seq is None or seq >= self.seq_step:  # coded after the last step
                self.qual = max(QMIN, self.qual - 10)
                self.seq_step = fl.seq + 1            # the next frame the fleet stamps
        else:
            self.good += 1
            if self.good >= max(5, int(fl.fps)) and (left_ms is None or left_ms > 0.6 * lead) and \
                    (upload_ms is None or upload_ms < 0.5 * iv):
                self.qual = min(self.qmax, self.qual + 3)
                self.good = 0
        self.qlo, self.qhi = min(self.qlo, self.qual), max(self.qhi, self.qual)

    def fit_link(self, iv):
        """(rc10) the link from the uploads not held: a least-squares line of
        upload ms against bytes - its intercept the latency, its slope the
        ms a byte (1 / the bandwidth) - and from it the byte cap: what goes
        in 80% of a frame's interval after the latency (at least 1200 B).
        The sizes must vary (by 15% and more) for a slope to mean anything:
        until they do, or while the line does not rise, no cap"""
        s = list(self.fit)
        if len(s) < 8:
            return
        n = float(len(s))
        mx = sum(b for b, _ in s) / n
        my = sum(m for _, m in s) / n
        vx = sum((b - mx) ** 2 for b, _ in s) / n
        if vx < (0.15 * mx) ** 2:
            self.cap, self.lat_ms, self.bw = None, None, None
            return
        cov = sum((b - mx) * (m - my) for b, m in s) / n
        if cov <= 0:
            self.cap, self.lat_ms, self.bw = None, None, None
            return
        slope = cov / vx                          # ms a byte
        self.bw = max(20.0, 1.0 / slope)          # bytes a ms (no less than 20 KB/s)
        self.lat_ms = max(0.0, my - slope * mx)
        budget = 0.8 * iv - self.lat_ms
        self.cap = max(1200, int(self.bw * budget)) if budget > 0 else 1200

    def note_q(self, q):
        self.qsum += q
        self.qn += 1

    def run(self, kind):
        p = Panel(self.addr, timeout=2)         # a frame is due in < 1 s
        while True:
            with self.cv:
                while not self.q[kind] and not self.stop_:
                    self.cv.wait()
                if self.stop_ and not self.q[kind]:
                    return
                path, body, deadline, meta = self.q[kind].popleft()
                if time.monotonic() > deadline:   # its due passed while it waited
                    self.n[kind]["drop"] += 1
                    if kind == "frame":
                        self.adapt(None, None, 0, dropped=True, seq=(meta or {}).get("seq"))
                    log_row(self.name, kind, meta, "past due", None, None, None, None)
                    continue
                self.busy += 1
            t0 = time.monotonic()
            st, txt = p.req("POST", path, body=body, headers=auth(self.tok),
                            retry=time.monotonic() < deadline - 0.05)
            ms = (time.monotonic() - t0) * 1000.0
            ti, back, left = p.tcp, "", None
            with self.cv:
                self.busy -= 1
                self.cv.notify_all()
                up = self.up[kind]
                up.append(ms)
                if len(up) > 4096:
                    del up[:1024]
                tc = self.tcp[kind]
                if ti:
                    tc["retrans"] = max(tc["retrans"], ti["retrans"])
                    tc["rtt"].append(ti["rtt_ms"])
                    if len(tc["rtt"]) > 4096:
                        del tc["rtt"][:1024]
                    tc["rwnd_ms"] = max(tc["rwnd_ms"], ti.get("rwnd_limited_ms", 0.0))
                if st == 200:
                    self.n[kind]["ok"] += 1
                    if kind == "frame":           # (rc12) quiet()
                        self.took_t = time.monotonic()
                    m = DUE_LEFT.search(txt)
                    if m:
                        left = int(m.group(1).replace("+", "") or 0)
                        lf = self.left[kind]
                        lf.append(left)
                        if len(lf) > 4096:
                            del lf[:1024]
                else:
                    self.last = "HTTP %s %s" % (st or "-", txt)
                    self.why["%s %s" % (st or "no reply", " ".join(txt.split()[:4])[:48])] += 1
                    if st == 503 and txt.startswith("late"):
                        self.n[kind]["late"] += 1
                    else:
                        self.n[kind]["bad"] += 1
                    if (st in (400, 401, 404, 413) or
                            (st == 409 and txt.startswith("via names no panel"))) and not self.dead:
                        self.dead = back = "%s refused it: %s" % (self.name, self.last)
                        for k in self.q:
                            self.q[k].clear()
            if kind == "frame" and st in (200, 503):
                self.adapt(ms, left if st == 200 else 0, len(body), seq=(meta or {}).get("seq"))
            log_row(self.name, kind, meta, "ok" if st == 200 else "HTTP %s" % (st or "-"),
                    round(ms, 1), left, len(body), ti)
            if back and self.fleet:              # outside the lock: it takes the others'
                self.fleet.fail(back)

    # ---- (rc11) the stream ----
    def s_close(self, why=""):
        """the stream's socket closed here; its counts go to the base"""
        with self.cv:
            sk, self.sock = self.sock, None
            self.s_gen += 1
            c = self.s_cur
            if c.get("kind"):
                for k in ("f_ok", "f_dup", "f_late", "f_full", "f_bad", "f_other",
                          "a_ok", "a_late", "a_bad"):
                    self.s_base[k] += c.get(k, 0)
            self.s_cur = {"kind": None}
            if why:
                self.last = why
            self.cv.notify_all()
        if sk:
            try:
                sk.close()
            except OSError:
                pass

    def s_counts(self):
        """the panel's counts into n (under cv): the base and the open stream's"""
        c, b = self.s_cur, self.s_base
        g = lambda k: b[k] + (c.get(k, 0) if c.get("kind") else 0)   # noqa: E731
        f, a = self.n["frame"], self.n["sound"]
        f["ok"], f["late"] = g("f_ok") + g("f_dup"), g("f_late")
        f["bad"] = g("f_full") + g("f_bad") + g("f_other")
        a["ok"], a["late"], a["bad"] = g("a_ok"), g("a_late"), g("a_bad")
        if f["ok"] != self.took_n:                # (rc12) it took one: quiet()
            self.took_n, self.took_t = f["ok"], time.monotonic()

    def s_reader(self, sk, gen):
        """the panel's lines: its status, then its counters, until it closes"""
        buf, head, refused = b"", True, 0
        try:
            while not refused:
                try:
                    d = sk.recv(4096)
                except socket.timeout:            # the socket's timeout is the writer's
                    with self.cv:
                        if gen != self.s_gen:
                            return
                    continue
                if not d:
                    break
                buf += d
                while b"\n" in buf:
                    ln, buf = buf.split(b"\n", 1)
                    ln = ln.decode("utf-8", "replace").rstrip("\r")
                    with self.cv:
                        if gen != self.s_gen:
                            return
                        if head:                  # the status line, the headers, a blank
                            if ln.startswith("HTTP/"):
                                st = ln.split(" ", 2)
                                self.s_status = int(st[1]) if len(st) > 1 and st[1].isdigit() else 0
                            elif not ln:
                                head = False
                            self.cv.notify_all()
                            continue
                        if self.s_status != 200:  # a refusal's body: its reason
                            self.s_refused = "HTTP %d %s" % (self.s_status, ln)
                            refused = self.s_status
                            break
                        m = PUSH_S.match(ln)
                        if m:
                            v = [int(x) for x in m.groups()]
                            late0 = self.s_base["f_late"] + (self.s_cur.get("f_late", 0)
                                                             if self.s_cur.get("kind") else 0)
                            c = dict(zip(("seq", "f_ok", "f_dup", "f_late", "f_full", "f_bad",
                                          "f_other", "l_n", "l_min", "l_mean", "a_ok",
                                          "a_late", "a_bad", "tsf"), v), kind="s")
                            self.s_cur = c
                            self.s_counts()
                            if c["l_n"]:          # frames taken since the line before
                                lf = self.left["frame"]
                                lf.append(c["l_mean"])
                                if len(lf) > 4096:
                                    del lf[:1024]
                                if self.s_left_least is None or c["l_min"] < self.s_left_least:
                                    self.s_left_least = c["l_min"]
                                # the way there: these frames were written
                                # so far ahead, and taken with that much left
                                # (not those that sat out a stall: theirs
                                # is the stall's length, not the link's)
                                wr = [a for q, a in self.s_wr
                                      if self.s_seq0 < q <= c["seq"] and q > self.hold_seq]
                                if wr:
                                    self.transit_ms = max(0.0, sum(wr) / len(wr) - c["l_mean"])
                                    self.transit_t = time.monotonic()
                                    self.transit_max = max(self.transit_max, self.transit_ms)
                            # (what a line says of frames that sat out a
                            # stall is the stall's, not the link's: no
                            # word for the quality)
                            clean = self.s_seq0 >= self.hold_seq
                            self.s_seq0 = c["seq"]
                            late = self.n["frame"]["late"] - late0
                            if (c["l_n"] or late) and clean:
                                self.s_fb = (c["l_min"] if c["l_n"] else None, late)
                            log_row(self.name, "panel", {"k": c["f_ok"], "seq": c["seq"]},
                                    "taken %d late %d other %d" % (
                                        c["f_ok"] + c["f_dup"], c["f_late"],
                                        c["f_full"] + c["f_bad"] + c["f_other"]),
                                    None, c["l_min"] if c["l_n"] else None, None, None)
                        elif ln.startswith("whm-push "):
                            self.s_hello = ln
                            self.s_503 = 0
                        elif ln.startswith("x "):
                            self.last = ln[2:]
                            self.why[" ".join(ln[2:].split()[:5])[:48]] += 1
                        elif ln.startswith("end "):
                            self.s_end = ln[4:]
                        self.cv.notify_all()
        except OSError:
            pass
        with self.cv:
            mine = gen == self.s_gen
            if mine and not refused and self.s_status not in (0, 200):
                refused = self.s_status           # a refusal's reason may end without a line end
                self.s_refused = "HTTP %d %s" % (refused, buf.decode("utf-8", "replace").strip())
        if mine and refused:
            self.s_refuse(refused)
        elif mine:
            self.s_close()

    def s_connect(self):
        """open the upload; False: not now (its reason in last)"""
        if time.monotonic() - self.s_open_t < 0.25:   # not a storm of them
            return False
        self.s_open_t = time.monotonic()
        try:
            host, _, port = addr_of(self.addr).partition(":")
            sk = socket.create_connection((host, int(port or 80)), timeout=2)
            sk.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            try:
                # room for a record whatever is still unacknowledged: the
                # kernel's own send buffer starts at 16 KB, its bookkeeping
                # twice the bytes, and a write begun into a full one waits
                # for acknowledgements with no due watched (the slow-link
                # test: a frame written whole 0.2 s after its due). What may
                # wait is decided before a record is begun (s_write), by
                # what is unsent - never by this buffer
                sk.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, PUSH_SNDBUF)
            except OSError:
                pass
            if sys.platform.startswith("linux"):  # TCP_THIN_LINEAR_TIMEOUTS: a stream of
                try:                              # few packets resends on a steady timer,
                    sk.setsockopt(socket.IPPROTO_TCP, 16, 1)   # not a doubling one
                except OSError:
                    pass
            # (not TCP_NOTSENT_LOWAT: with it the kernel takes no byte past
            # the mark, and a record begun under it waited there for its
            # second half - 0.5 s on the slow-link test, written whole after
            # its due. The mark is kept here, before a record is begun)
            sk.sendall(("POST /stream/push?via=%s HTTP/1.1\r\nHost: %s\r\n%sContent-Type: "
                        "application/octet-stream\r\nContent-Length: %d\r\n\r\n" % (
                            self.fleet.me if self.fleet else self.name, self.addr, "".join(
                                "%s: %s\r\n" % kv for kv in auth(self.tok).items()),
                            PUSH_LEN)).encode())
            sk.settimeout(0.1)                    # a write's step, a read's look
        except (OSError, ValueError) as e:
            self.last = "the stream did not open: %s" % e
            self.s_n["refused"] += 1
            return False
        with self.cv:
            self.s_gen += 1
            gen = self.s_gen
            self.sock, self.s_bytes, self.s_status = sk, 0, 0
            self.s_hello = self.s_end = self.s_refused = ""
            self.s_cur = {"kind": None}
            self.s_n["streams"] += 1
            threading.Thread(target=self.s_reader, args=(sk, gen), daemon=True).start()
        # no wait for its answer: the panel's server calls the handler when the
        # body's first byte is there, so the first record goes with the
        # request - a refusal comes to the reader (s_refuse), as it comes
        return True

    def s_refuse(self, st):
        """the panel refused the stream: 404 - it has none (before rc11): the
        requests' way from here; 400/401/409 - nothing will change that: the
        cast ends as a refused request ends it; 503 - again later, and after
        eight in a row the requests' way"""
        why = self.s_refused or "HTTP %d" % st
        self.s_n["refused"] += 1
        self.s_close("%s refused the stream: %s" % (self.name, why))
        self.why["%s %s" % (st, " ".join(why.split()[2:6])[:44])] += 1
        back = ""
        with self.cv:
            self.s_503 = self.s_503 + 1 if st == 503 else 0
            if st == 404 or self.s_503 >= 8:
                # (503, eight opens running - 2 s and more: the panel cannot
                # make its stream now - no memory for its task; until rc11's
                # review this was tried again every 0.25 s for ever)
                if st != 404:
                    print("whmcast: %s refuses the stream (%s) - a request a frame to it from "
                          "here" % (self.name, why), file=sys.stderr)
                self.stream = False
                for kind, rec, dl, meta, _ in self.sq:
                    self.n[kind]["drop"] += 1
                self.sq.clear()
            elif st in (400, 401, 409):   # nothing here will change that (409: the via
                if not self.dead:         # names no panel, or another client is casting -
                    self.dead = back = self.last   # as a refused request ends the cast)
                self.sq.clear()
        if back and self.fleet:
            self.fleet.fail(back)
        return False

    def s_poll(self, sk):
        """the socket's TCP_INFO - and (rc11) STALL OR SLOW LINK: how long
        nothing was acknowledged while bytes were out. A stall (the air
        lost a packet, the panel's or this computer's radio was away)
        acknowledges nothing for its length and then everything; a link
        slower than the cast acknowledges all the time, slowly. rc11's
        first stream told them apart as rc10 did a request - a wait over
        HOLD_MS and 6 x the usual - and a slow link's first long wait, the
        usual still short, read as a stall: the quality stayed up and every
        frame after it was dropped past due (the tools test's slow link)."""
        ti = tcp_info(sk, full=True)
        if not ti:
            return None
        now, a = time.monotonic(), self.s_ack
        if a[0] is not sk or ti["acked"] != a[1] or not (ti["unacked"] or ti["notsent"]):
            a[0], a[1], a[2] = sk, ti["acked"], now
        elif (now - a[2]) * 1000.0 > self.HOLD_MS:
            # A STALL - one, however many records meet it (a[2], when the
            # acknowledgements stopped, names it), and the connection's, not
            # a frame's: the record standing at the socket through it may
            # be a sound bundle, and the frames behind it are written in a
            # burst once it is over, their own waits acknowledged at once
            # (the first full gate run: such a stall was never counted, and
            # the frames' long waits took the quality down twice). While it
            # lasts, the frames coded so far are its own (hold_seq) -
            # however often it comes: rc11 took the third stall in 3 s for
            # "how this link goes" and a slow link's wait; on the owner's
            # network they come that often, and the quality sat at 35
            if not self.stalls or self.stalls[-1] != a[2]:
                self.stalls.append(a[2])
                self.holds += 1
            if self.fleet:
                self.hold_seq = max(self.hold_seq, self.fleet.seq)
        return ti

    def s_write(self, rec, deadline, guard=True):
        """the record into the socket, whole or not at all: "sent", "past
        due" (its due passed while it waited for the socket: not started),
        "stalled" (nothing moved for PUSH_STALL_S: the connection is
        dropped, a new one next) or "broke".

        NOTHING IS DROPPED ON A GUESS (the owner's rc11 probe, 2026-12-01).
        rc11 dropped a record that "would not be there by its due": by the
        kernel's figures (the bytes out at the rate they had been leaving)
        and by the way there the panel's lines showed. On his network -
        this computer's own Wi-Fi leg: 59% of its frames sent again, 2.7%
        lost for good, a stall of 0.3-1.6 s every second or two - both
        guesses said "never" for as long as a stall lasted and a second
        after it: of One's 148 frames dropped in a 400-frame cast NONE had
        run out of time, 104 were dropped within 0.4 s of being queued,
        some at once, with a second of their lead left - frames a stall
        over a moment later would have let through in time. The lead is
        there to ride a stall out: a record waits here, in order, while
        its due can still be met - less only the connection's own round
        trip (at most 0.1 s) - and what does arrive late the panel drops,
        as it always has. guard=False: the end record, its due as given"""
        sk = self.sock
        if sk is None:
            return "broke"
        while True:                       # what the socket has not sent yet: waited for here
            ti = self.s_poll(sk)
            rtt = min(0.1, ti["rtt_ms"] / 1000.0) if ti and guard else 0.0
            if time.monotonic() + rtt > deadline:
                return "past due"
            if not ti or ti.get("notsent", 0) <= PUSH_LOWAT:
                break
            if self.sock is not sk:
                return "broke"
            time.sleep(0.002)
        mv, last = memoryview(rec), time.monotonic()
        try:
            while mv:
                try:
                    n = sk.send(mv)
                except socket.timeout:
                    n = 0
                if n:
                    mv, last = mv[n:], time.monotonic()
                elif time.monotonic() - last > PUSH_STALL_S:
                    self.s_n["stalls"] += 1
                    self.s_close("%s's stream stalled %.1f s - a new connection" % (
                        self.name, PUSH_STALL_S))
                    return "stalled"
                if self.sock is not sk:
                    return "broke"
        except OSError as e:
            self.s_close("%s's stream broke: %s" % (self.name, e))
            return "broke"
        self.s_bytes += len(rec)
        return "sent"

    def adapt_stream(self, lag_ms, dropped=False, seq=None, fb=None):
        """(rc11) the adaptive quality for a stream. There is no reply to
        time: the signal is how long a frame waited to go - from put() to
        its last byte in the socket, which takes no record while more than
        PUSH_LOWAT is unsent - and what the panel says of the frames it
        took (fb: the least due left since its line before, the frames it
        found late).

        A SLOW LINK IS ONE WHOSE QUEUE NEVER EMPTIES (the owner's rc11
        probe). rc11 called a link slow when a frame's wait and its running
        average passed 90% of the frame interval - 45 ms at 20 fps. On a
        link that hiccups (his: round trips of 100-500 ms, a retry burst
        every second) every hiccup was that, each took 10 off, and the 3
        back needed a whole second without one: the quality went to 35 in
        a second and stayed. A hiccup's queue empties again; a slow link's
        does not. So: down 10 when, over the last second (8 frames at
        least), even the frame that waited least waited over 90% of the
        interval - or a frame's due passed here, or the panel took one
        with under 40% of the lead left or found one late; up 3 after a
        second in which half the frames went at once and none was lost.
        One step a frame coded after the last step, as ever. Nothing
        acknowledged for HOLD_MS while bytes are out (s_poll) is a stall,
        not a slow link: counted, and the frames coded before it ended
        move nothing."""
        fl = self.fleet
        if not (ADAPT and fl and fl.adapt_on):
            return
        iv = 1000.0 / max(1.0, fl.fps)
        lead = fl.lead_ms
        if seq is not None and seq <= self.hold_seq:      # a stall's own (s_poll)
            return
        now = time.monotonic()
        w = self.lags
        w.append((now, lag_ms, dropped))
        while len(w) > 8 and w[0][0] < now - 1.0:
            w.popleft()
        full = len(w) >= 8 and now - w[0][0] >= 0.9       # a second of frames to judge by
        went = [l for _, l, d in w if l is not None]
        slow = full and went and min(went) > 0.9 * iv
        short = fb is not None and ((fb[0] is not None and fb[0] < 0.4 * lead) or fb[1] > 0)
        if dropped or slow or short:
            if seq is None or seq >= self.seq_step:
                self.qual = max(QMIN, self.qual - 10)
                self.seq_step = fl.seq + 1
                w.clear()                                  # the step's effect: judged afresh
        elif full and not any(d for _, _, d in w) and \
                2 * sum(1 for l in went if l < 0.5 * iv) >= len(w):
            self.qual = min(self.qmax, self.qual + 3)
            w.clear()
        self.qlo, self.qhi = min(self.qlo, self.qual), max(self.qhi, self.qual)

    def run_stream(self):
        while True:
            with self.cv:
                while not self.sq and not self.stop_:
                    self.cv.wait()
                if self.stop_ and not self.sq:
                    return
                kind, rec, deadline, meta, t_put = self.sq.popleft()
                fb, self.s_fb = self.s_fb, None
                self.busy += 1
            if self.sock is not None:
                self.s_poll(self.sock)
            seq = (meta or {}).get("seq")
            st = "past due"
            if time.monotonic() <= deadline:
                if self.sock is None and not self.s_connect():
                    st = "no stream"
                else:
                    if self.s_bytes + len(rec) > PUSH_LEN - 64:   # the length ran out
                        sk0 = self.sock
                        if self.s_write(push_end(0), time.monotonic() + 1, guard=False) == "sent":
                            # ...and the panel's "end" waited for (1 s): the
                            # next stream ends this one where it stands, and
                            # its last frames would be lost with it
                            with self.cv:
                                until = time.monotonic() + 1.0
                                while not self.s_end and self.sock is sk0 and \
                                        time.monotonic() < until:
                                    self.cv.wait(0.05)
                        self.s_close()
                        st = "no stream" if not self.s_connect() else ""
                    if st != "no stream":
                        st = self.s_write(rec, deadline)
            ms = (time.monotonic() - t_put) * 1000.0
            ti = tcp_info(self.sock) if self.sock is not None and TCP_INFO is not None else None
            with self.cv:
                self.busy -= 1
                if st == "sent":
                    self.s_n["written"] += 1
                    if kind == "frame" and seq is not None:
                        self.s_wr.append((seq, (deadline + DUE_MARGIN - time.monotonic()) * 1000.0))
                    lg = self.s_lag
                    lg.append(ms)
                    if len(lg) > 4096:
                        del lg[:1024]
                    if kind == "frame":
                        up = self.up[kind]
                        up.append(ms)
                        if len(up) > 4096:
                            del up[:1024]
                else:
                    self.n[kind]["drop"] += 1
                    self.s_n[st] += 1
                tc = self.tcp[kind]
                if ti:
                    tc["retrans"] = max(tc["retrans"], ti["retrans"])
                    tc["rtt"].append(ti["rtt_ms"])
                    if len(tc["rtt"]) > 4096:
                        del tc["rtt"][:1024]
                self.cv.notify_all()
            if kind == "frame":
                self.adapt_stream(ms if st == "sent" else None, dropped=st != "sent", seq=seq,
                                  fb=fb)
            elif fb is not None:
                with self.cv:
                    if self.s_fb is None:
                        self.s_fb = fb            # a frame's to use: kept for it
            log_row(self.name, kind, meta, st, round(ms, 1), None, len(rec) - 32, ti)

    def close(self, wait=2.0, end_at=0):
        end = time.monotonic() + wait
        with self.cv:
            while (any(self.q.values()) or self.sq or self.busy) and time.monotonic() < end:
                self.cv.wait(0.05)
            self.stop_ = True
            self.cv.notify_all()
            sk = self.sock if not (self.sq or self.busy) else None   # its writer is done
        if sk is not None:                        # (rc11) the stream's end: when the cast
            if self.s_write(push_end(end_at), time.monotonic() + 1.0, guard=False) == "sent":   # is over
                with self.cv:
                    until = time.monotonic() + 1.5
                    while not self.s_end and self.sock is sk and time.monotonic() < until:
                        self.cv.wait(0.05)
        self.s_close()

    @staticmethod
    def _pct(v, q):
        v = sorted(v)
        return v[min(len(v) - 1, int(q * (len(v) - 1) + 0.5))] if v else 0

    def summary(self):
        f, s = self.n["frame"], self.n["sound"]
        out = "%s %d frames" % (self.name, f["ok"])
        # (a stream's drops are also those its connection took with it)
        gone = self.s_n["no stream"] + self.s_n["broke"] + self.s_n["stalled"]
        drop = "not sent (past due, or their stream was down)" if gone else \
            "past due before they went"
        for k, what in (("late", "late"), ("drop", drop), ("bad", "refused")):
            if f[k]:
                out += ", %d %s" % (f[k], what)
        if s["ok"] or s["late"] or s["bad"] or s["drop"]:
            out += " and %d bundles%s" % (s["ok"], "".join(
                ", %d %s" % (s[k], w) for k, w in (("late", "late"), ("drop", drop),
                                                    ("bad", "refused")) if s[k]))
        return out

    def figures(self):
        """(rc8) the panel's own figures, one line: uploads and due left;
        (rc9) its quality, and what TCP said"""
        with self.cv:
            up, lf, why = list(self.up["frame"]), list(self.left["frame"]), self.why.most_common(3)
            sup = list(self.up["sound"])
            tf, ts = self.tcp["frame"], self.tcp["sound"]
            rtt = list(tf["rtt"]) + list(ts["rtt"])
        if self.s_n["streams"]:                   # (rc11) a stream's figures
            sn = self.s_n
            out = "%s: streamed - %d records in %d stream%s%s; a frame waited %.0f ms to go " \
                "(p95 %.0f, worst %.0f)" % (
                    self.name, sn["written"], sn["streams"], "" if sn["streams"] == 1 else "s",
                    "".join(", %d %s" % (sn[k], w) for k, w in (
                        ("stalled", "stalled (a new connection each)"), ("broke", "lost as one broke"),
                        ("no stream", "with no stream open"), ("refused", "opens refused"))
                        if sn[k]),
                    self._pct(up, 0.5), self._pct(up, 0.95), max(up) if up else 0)
            if lf:
                out += ", due left as the panel took them %d ms (its lines' least %d), the way " \
                    "there %.0f ms at most" % (
                        self._pct(lf, 0.5), self.s_left_least if self.s_left_least is not None
                        else min(lf), self.transit_max)
        elif not up and not sup:
            return ""
        else:
            out = "%s: a frame's upload %.0f ms (p95 %.0f, worst %.0f)" % (
                self.name, self._pct(up, 0.5), self._pct(up, 0.95), max(up) if up else 0)
            if lf:
                out += ", due left as it took it %d ms (p5 %d, least %d)" % (
                    self._pct(lf, 0.5), self._pct(lf, 0.05), min(lf))
        if sup:
            out += "; a bundle's %.0f ms (p95 %.0f, worst %.0f)" % (
                self._pct(sup, 0.5), self._pct(sup, 0.95), max(sup))
        if self.qn:
            out += "; quality %d..%d (mean %.0f)%s%s" % (
                self.qlo, self.qhi, self.qsum / self.qn,
                ", %d frames coded again under the cap" % self.shrunk if self.shrunk else "",
                ", %d %s" % (self.holds, "long waits ridden out (not taken for a slow link)"
                             if self.s_n["streams"] else
                             "held replies ridden out (rc10: not taken for a slow link)")
                if self.holds else "")
        if rtt:
            out += "; TCP: %d retransmitted, round trip %.0f ms (p95 %.0f)%s" % (
                tf["retrans"] + ts["retrans"], self._pct(rtt, 0.5), self._pct(rtt, 0.95),
                ", the panel's window held it %.0f ms" % (tf["rwnd_ms"] + ts["rwnd_ms"])
                if tf["rwnd_ms"] + ts["rwnd_ms"] >= 1 else "")
        if why:
            out += "; refused: " + ", ".join("%d x %s" % (n, w) for w, n in why)
        return out


_LOG_LK = threading.Lock()
_LOG_W = [None]


def log_open(path):
    """(rc9) --log: a CSV row for every frame and bundle to every panel"""
    import csv
    f = open(path, "w", newline="")
    _LOG_W[0] = (f, csv.writer(f))
    _LOG_W[0][1].writerow(["t", "panel", "kind", "k", "pts_ms", "seq", "quality", "bytes", "status",
                           "upload_ms", "due_left_ms", "tcp_rtt_ms", "tcp_retrans_total", "tcp_lost"])


def log_row(name, kind, meta, status, ms, left, nbytes, ti):
    if _LOG_W[0] is None:
        return
    m = meta or {}
    with _LOG_LK:
        if _LOG_W[0] is None:             # closed since (a panel's reader, still on its line)
            return
        _LOG_W[0][1].writerow([round(time.time(), 3), name, kind, m.get("k", ""), m.get("pts", ""),
                               m.get("seq", ""), m.get("q", ""), nbytes if nbytes is not None else
                               m.get("bytes", ""), status, "" if ms is None else ms,
                               "" if left is None else left,
                               ti["rtt_ms"] if ti else "", ti["retrans"] if ti else "",
                               ti["lost"] if ti else ""])


def log_close():
    with _LOG_LK:
        if _LOG_W[0]:
            _LOG_W[0][0].close()
            _LOG_W[0] = None


class Fleet:
    """(rc7) who whmcast sends a cast to: the ingest (the clock) and, on the
    direct lane, every other panel itself. (rc9) Or, when every panel has a
    clock to ask (GET /stream/clock), STAMPED: whmcast is the clock, every
    panel - the first, One, too - gets its frames and sound from here with
    the due, the lane's name (the first panel's) and the seq; the first
    panel is a member like the rest (it takes its own name as the lane)."""

    def __init__(self, host, tok, want=True, fps=10, quality=90):
        self.host, self.tok, self.me, self.members = host, tok, "", []
        self.direct, self.why, self.fell = False, "", ""
        self.strip = None                         # (rc8) the ingest's strip
        self.strips = False                       # (rc8) every panel said its strip
        self.lk = threading.Lock()
        # (rc9) stamped by this computer
        self.stamped, self.clock, self.all = False, None, []
        self.split = ""                   # (rc16) the panels are on two clocks: why
        self.fps, self.qmax, self.lead_ms = fps, quality, LEAD_MS or LEAD_CAP_MS
        self.slots, self.ahead_ms = RING_SLOTS, AHEAD_MS    # (rc10) the panels' least
        self.ring_said = 0                                  # how many panels said theirs
        self.sound_lead_ms = SOUND_LEAD_MS
        self.adapt_on = ADAPT
        self.anchor, self.seq = None, int.from_bytes(os.urandom(3), "little") + 1
        self.streams, self.why_stream, self.last_due = False, "", 0     # (rc11)
        self.page = {"pts_v": None, "pts_a": None, "t": 0.0, "slew": 0.0, "n": 0}
        if want:
            self.probe()
        else:
            self.why = "--relay: %s sends the frames on" % host

    def probe(self):
        st, txt = Panel(self.host, timeout=5).req("GET", "/stream/peers", headers=auth(self.tok))
        if st == 404:
            self.why = "%s is before 0.76.0-rc7: it sends the frames on itself" % self.host
            return
        if st != 200:
            self.why = "%s's GET /stream/peers: HTTP %s %s" % (self.host, st or "-", txt[:80])
            return
        peers = []
        for line in txt.splitlines():
            f = line.split()
            if len(f) >= 2 and f[0] == "me":
                self.me = f[1]
            elif len(f) >= 2 and f[0] == "strip" and f[1].isdigit():
                self.strip = int(f[1])
            elif len(f) >= 3 and f[0] == "peer":
                peers.append((f[1], f[2]))
        if not VIA_OK.match(self.me):
            self.why = "the ingest's name %r cannot be carried on the lane" % self.me
            return
        if not peers:
            self.why = "%s knows no other panel to send to" % self.host
            return
        strips = {}
        for name, addr in peers:
            st, txt = Panel(addr, timeout=3).req("GET", "/stream/peers", headers=auth(self.tok))
            if st != 200:
                self.why = ("%s (%s) %s - %s sends the frames on" % (
                    name, addr, "is before 0.76.0-rc7 (flash it)" if st == 404 else
                    "answered HTTP %s %s" % (st or "-", txt[:60]), self.host))
                return
            m = re.search(r"^strip (\d+)$", txt, re.M)
            strips[name] = int(m.group(1)) if m else None
        # (rc9) in strip order: the lines read left to right as the panels
        # hang, whatever order the peers answered in (a stable sort: without
        # strips, the peers' own order)
        peers = sorted(peers, key=lambda na: (strips[na[0]] is None, strips[na[0]] or 0))
        self.members = [Member(n, a, self.tok, self, strips[n], self.qmax) for n, a in peers]
        # (rc8) THE STRIPS: when every panel says which columns it shows,
        # each is sent only its own (a panel before rc8 says nothing: then
        # every panel gets the whole frame, as in rc7)
        self.strips = (not WHOLE and self.strip is not None and
                       all(v is not None for v in strips.values()))
        self.direct = True
        # (rc9) STAMPED: every panel answers GET /stream/clock (rc9 and later)
        if CLOCK == "sender":
            addrs = [self.host] + [a for _, a in peers]
            ok, push = True, 0
            offs = []                            # (rc16) each panel's clock against this computer's
            for a in addrs:                      # (rc10) and what each panel's ring holds
                t0 = time.monotonic()
                st, txt = Panel(a, timeout=3).req("GET", "/stream/clock", headers=auth(self.tok))
                t1 = time.monotonic()
                mt = re.match(r"tsf (\d+)", txt or "") if st == 200 else None
                if mt:
                    offs.append((int(mt.group(1)) / 1e6 - (t0 + t1) / 2,
                                 self.me if a == self.host else next(n for n, x in peers if x == a)))
                ok &= st == 200
                push += bool(st == 200 and re.search(r"^push 1$", txt or "", re.M))   # (rc11)
                ms = re.search(r"^slots (\d+)$", txt or "", re.M)
                ma = re.search(r"^ahead (\d+)$", txt or "", re.M)
                if st == 200 and ms and ma:
                    self.slots = min(self.slots, int(ms.group(1)))
                    self.ahead_ms = min(self.ahead_ms, int(ma.group(1)))
                    self.ring_said += 1
            # (rc16) ONE CLOCK? The panels' clock is their access point's
            # (its TSF): panels on two radios of one network have two, and
            # a cast stamped on one is seconds off for the others (the
            # owner's split, 2026-12-08: 310 s). Said, not cast into: an
            # rc16 panel moves to the best-ranked panel's access point by
            # itself, in about 20 s
            if len(offs) >= 2:
                ref = offs[0][0]
                away = [(n, o - ref) for o, n in offs[1:] if abs(o - ref) > CLOCKS_APART_S]
                if away:
                    self.split = "THE PANELS ARE ON TWO CLOCKS: %s from %s's - they are on different " \
                        "access points of one network (a mesh, an extender), and a cast stamped on one " \
                        "clock is not in step on the other. 0.76.0-rc16 panels move to one access point " \
                        "by themselves ('sync status' says where each is); before rc16, reboot the " \
                        "panels on the wrong one until whm_split_check.sh says ONE CLOCK" % (
                            ", ".join("%s is %+.1f s" % (n, d) for n, d in away), offs[0][1])
            if not ok:
                self.why_clock = "a panel before 0.76.0-rc9 (no /stream/clock): %s stamps" % self.me
                return
            clk = Clock(addrs, self.tok)
            if not clk.start():
                self.why_clock = "no panel's clock answered: %s stamps" % self.me
                return
            self.clock, self.stamped = clk, True
            self.ingest = Member(self.me, addr_of(self.host), self.tok, self, self.strip, self.qmax)
            self.all = [self.ingest] + self.members
            # (rc11) THE STREAM, when every panel takes one (rc11 and later)
            self.streams = STREAM and push == len(addrs)
            self.why_stream = "" if self.streams else "--transport request" if not STREAM else \
                "%d of %d panels are before 0.76.0-rc11 (no stream)" % (len(addrs) - push, len(addrs))
            for mb in self.all:
                mb.stream = self.streams
            self.lead_ms = self.fit_lead(self.fps, LEAD_MS)
            self.sound_lead_ms = max(200, min(SOUND_LEAD_MS, self.ahead_ms - 200))

    def fit_lead(self, fps, want_ms):
        """(0.76.0-rc10) the frames' lead: want_ms (--lead), or by default
        as far ahead as the panels hold - their ring keeps a frame from its
        arrival until the next is shown, so a lead L at fps f fills L x f of
        its slots, and 4 are kept spare (the frame shown, the next, a late
        one, a partial); no due past the panels' ahead limit, less 200 ms
        for the clock - and no further than LEAD_CAP_MS. On rc9's bench the
        replies were held 1.0-1.5 s at a time and rc9's 800 ms lead lost
        every frame behind a hold: at 20 fps this is 1300 ms, at 30 1000."""
        cap = min(LEAD_CAP_MS if not want_ms else LEAD_MAX_MS, self.ahead_ms - 200,
                  int((self.slots - 4) * 1000 / max(1.0, float(fps))))
        return max(200, min(want_ms, cap) if want_ms else cap)

    def say(self):
        if self.stamped:
            return "stamped: whmcast keeps the clock (%s; lead %d ms, the sound's %d - the " \
                "panels' ring %d frames, %d ms ahead%s%s) and %s to %s%s" % (
                self.clock.say(), self.lead_ms, self.sound_lead_ms, self.slots, self.ahead_ms,
                "" if self.ring_said == len(self.all) else " (rc9's: %d of %d panels said)" % (
                    self.ring_said, len(self.all)),
                ", quality adapting per panel %d..%d" % (
                    QMIN, self.qmax) if self.adapt_on else "",
                "streams (one upload a panel, no reply waited for)" if self.streams else
                "sends a request a frame (%s)" % self.why_stream,
                ", ".join(m.name for m in self.all),
                "; each its own strip (%s)" % ", ".join(
                    "%s %d" % (m.name, m.strip) for m in self.all) if self.strips else "")
        if self.direct:
            return "direct: %s stamps, whmcast sends to %s%s%s" % (
                self.me, ", ".join([self.me] + [m.name for m in self.members]),
                "; each its own strip (%s)" % ", ".join(
                    "%s %d" % (n, s) for n, s in [(self.me, self.strip)] +
                    [(m.name, m.strip) for m in self.members]) if self.strips else "",
                " (%s)" % self.why_clock if getattr(self, "why_clock", "") and CLOCK == "sender"
                else "")
        return "relayed (%s)" % self.why

    def path(self, path):
        return path + "&direct=1" if self.direct else path

    def strip_set(self, w):
        """(rc8) the strips the panels show, those on a canvas w wide"""
        s = {m.strip for m in self.members} | {self.strip}
        return sorted(i for i in s if i is not None and 64 * i < w)

    def fail(self, why):
        """a panel cannot take direct frames: the ingest sends them on again,
        to every panel, from the next one. (rc9) Stamped, the same: the cast
        goes back to the ingest's own lane, relayed"""
        with self.lk:
            if not self.direct and not self.stamped:
                return
            self.direct, self.stamped, self.why, self.fell = False, False, why, why
        print("whmcast: %s - from here %s sends the frames on (relayed)" % (why, self.host))
        for mb in self.members + self.all:
            with mb.cv:
                for k in mb.q:
                    mb.q[k].clear()
                mb.sq.clear()
                mb.cv.notify_all()

    @staticmethod
    def deadline(reply, t):
        """(rc8) when the ingest's due passes, on this computer's clock: the
        reply says how far ahead it was ("due +N ms") as it was sent"""
        m = DUE_LEFT.search(reply)
        left = int(m.group(1).replace("+", "") or 0) / 1000.0 if m else 0.4
        return t + left - DUE_MARGIN

    def frame(self, path, body, reply, t=None, strips=None):
        """the ingest took the frame (reply); now every other panel: the
        same path and body - or, (rc8) with strips ({strip: (path, body)}),
        each panel its own strip's, and nothing to a panel whose columns
        are off the canvas"""
        m = DIRECT_FRAME.search(reply) if self.direct else None
        if m:
            tail = "&due=%s&via=%s&seq=%s" % (m.group(2), self.me, m.group(1))
            dl = self.deadline(reply, t if t is not None else time.monotonic())
            for mb in self.members:
                if strips is None:
                    mb.put("frame", path + tail, body, dl)
                elif mb.strip in strips:
                    sp, sb = strips[mb.strip]
                    mb.put("frame", sp + tail, sb, dl)

    def sound(self, path, body, reply, t=None):
        m = DIRECT_SOUND.search(reply) if self.direct else None
        if m:
            q = "%s&due=%s&via=%s" % (path, m.group(1), self.me)
            dl = self.deadline(reply, t if t is not None else time.monotonic())
            for mb in self.members:
                mb.put("sound", q, body, dl)

    # ---- (rc9) stamped by whmcast ----
    def next_seq(self):
        with self.lk:
            self.seq = self.seq % 0xFFFFFFF0 + 1
            return self.seq

    def stamp_frame(self, per, due, meta):
        """per: {member: (path, body, q)} - each panel its own (strip or
        whole frame, at its quality); due: the TSF it is drawn at"""
        seq = self.next_seq()
        dl = self.clock.mono(due) - DUE_MARGIN
        self.last_due = max(self.last_due, due)
        for mb, (path, body, q) in per.items():
            mt = dict(meta, seq=seq, q=q, bytes=len(body))
            mb.note_q(q)
            mb.put("frame", path + "&due=%d&via=%s&seq=%d" % (due, self.me, seq), body, dl, mt)
        return seq

    def stamp_sound(self, path, body, due, meta, only=None):
        """only: (rc14) the one panel this bundle is for (its own mix)"""
        dl = self.clock.mono(due) - DUE_MARGIN
        for mb in self.all:
            if only is None or mb is only:
                mb.put("sound", path + "&due=%d&via=%s" % (due, self.me), body, dl, meta)

    def page_due(self, pts_us, audio):
        """(rc9) the page's pts on the fleet's clock, through --serve: the
        anchor set at its first frame or bundle (a lead ahead of now), again
        after 3 s of nothing, a pts back or a jump of over 1 s (a new cast,
        a seek); between, the anchor slews at most 0.5 ms a second towards
        the lead (the page's clock against the TSF - parts per million; the
        panels' sound servo takes that), a re-anchor only if the page's
        capture falls 300 ms off it (it stalled, or ran on).
        (0.76.0-rc10) THE FRAMES SET IT. A bundle is posted when its 10th
        packet is captured and coded - its pts (its first packet's) is ~200
        ms and more old when it comes - so an anchor set by the sound sat
        that late, and every frame after it went the lead and ~220 ms ahead
        (the page test: 1224 ms of a 1000 ms lead; at 30 fps 37 frames of
        the ring's 34 slots). It slewed back at 0.5 ms a second, under the
        300 ms that re-anchors. Now an anchor the sound sets is provisional:
        the first frame sets it again if it is over 30 ms off (the sound's
        line moves once, at the start; the panels' sound arms on it)."""
        g = self.page
        now = self.clock.now()
        t = time.monotonic()
        last = g["pts_a"] if audio else g["pts_v"]
        lead = self.lead_ms * 1000
        re_ = self.anchor is None or t - g["t"] > 3.0 or \
            (last is not None and (pts_us < last or pts_us - last > 1000000))
        fix = False
        if not re_ and not audio:
            obs = self.anchor + pts_us - now          # the lead this frame has
            if abs(obs - lead) > (30000 if g.get("prov") else 300000):
                re_ = True                            # (rc10) the sound's anchor: provisional
                fix = bool(g.get("prov"))             # (rc11) ...set right once: this one stands
            elif g["t"]:
                step = max(-500.0, min(500.0, (lead - obs) * 0.05)) * min(1.0, t - g["t"])
                self.anchor += int(step)
        if re_:
            self.anchor = now + lead - pts_us
            g["pts_v"] = g["pts_a"] = None
            g["n"] += 1
        if not audio:
            # (rc11) a cast's FIRST frame is provisional too: it is the page's
            # slowest (its connection made, the coder started - 20-60 ms on
            # the test bench, more on a loaded one), every frame after it
            # came that much further ahead, and the slew takes 20 s over it.
            # Until rc11 the requests' own delay hid it (the page test: a
            # 1000 ms lead measured 1017-1061 at the panels once the stream
            # took that delay away). The next frame sets it right if it is
            # over 30 ms off, and that anchor stands
            g["prov"] = re_ and not fix
        elif re_:
            g["prov"] = True                          # the sound set it: until a frame comes
        if audio:
            g["pts_a"] = pts_us
        else:
            g["pts_v"] = pts_us
        g["t"] = t
        return self.anchor + pts_us

    def close(self, wait=2.0):
        """(rc11) a stream's last record says when the cast is over: a frame
        after the last one's due - every panel goes back to its pattern at
        that instant (until rc11 each went 3 s after its own last frame
        came). The panels close one beside the other, not one after another."""
        end_at = self.last_due + int(1e6 / max(1.0, self.fps)) if self.streams and \
            self.last_due else 0
        mbs = list({id(m): m for m in self.members + self.all}.values())
        ths = [threading.Thread(target=mb.close, args=(wait, end_at), daemon=True) for mb in mbs]
        for t in ths:
            t.start()
        for t in ths:
            t.join(wait + 4)
        if self.clock:
            self.clock.stop()

    def summary(self):
        mbs = self.all if self.all else self.members
        if not mbs:
            return ""
        return "; %s to " % ("stamped, sent" if self.all else "direct") + \
            ", ".join(mb.summary() for mb in mbs) + (
            "; then relayed (%s)" % self.fell if self.fell else "")

    def figures(self):
        """(rc8) each panel's own figures, a line each (empty: none)"""
        mbs = self.all if self.all else self.members
        return "\n".join("whmcast:   " + f for f in (mb.figures() for mb in mbs) if f)


JPEG_SLACK = 2048                 # whm_media.h WHM_LIVE_JPEG_SLACK
LATE = re.compile(r"last fan-out: [^,]*, (\d+) ms, due ([+-]\d+) ms")


def strip_frame(raw, w, h, x, codec, quality, pts, whole=False):
    """(rc8) the frame - or, unless whole, its columns x..x+63 (fewer at the
    canvas's edge) - coded as --codec says: (path, body). JPEG over the
    panel's bound falls back to RLE (lossless), as for a whole frame."""
    if whole:
        sw, px = w, raw
    else:
        sw = min(64, w - x)
        px = b"".join(raw[(y * w + x) * 3:(y * w + x + sw) * 3] for y in range(h))
    e, body = "rle", None
    if codec == "jpeg":
        body = jpeg(px, sw, h, quality)
        if len(body) <= sw * h * 4 + JPEG_SLACK:
            e = "jpeg"
        else:
            body = None
    if body is None:
        body = rle(px, sw, h)
    path = "/stream/frame?w=%d&h=%d&pts=%d&e=%s" % (sw, h, pts, e)
    return (path if whole else path + "&x=%d" % x), body


def code_for(mb, raw, w, h, codec, pts, whole):
    """(0.76.0-rc9) one panel's copy of a frame, stamped by whmcast: its
    strip (or the whole frame) at its own quality (Member.adapt); a JPEG
    over the panel's byte cap is coded once more, 25 lower (no lower than
    --qmin) - the picture's content decides the size at a quality, and a
    busy or noisy frame is caught on the frame it comes. RLE as before for
    --codec rle, or a JPEG over the panel's bound. (path, body, quality)"""
    if whole:
        x, sw, px = 0, w, raw
    else:
        x = 64 * mb.strip
        sw = min(64, w - x)
        px = b"".join(raw[(y * w + x) * 3:(y * w + x + sw) * 3] for y in range(h))
    e, q, body = "rle", 0, None
    if codec == "jpeg":
        q = mb.qual
        body = jpeg(px, sw, h, q)
        if mb.cap and len(body) > mb.cap and q > QMIN:
            q = max(QMIN, q - 25)
            body = jpeg(px, sw, h, q)
            mb.shrunk += 1
        if len(body) <= sw * h * 4 + JPEG_SLACK:
            e = "jpeg"
        else:
            body = None
    if body is None:
        body, q = rle(px, sw, h), 0
    path = "/stream/frame?w=%d&h=%d&pts=%d&e=%s" % (sw, h, pts, e)
    return (path if whole else path + "&x=%d" % x), body, q


def cast_stamped(p, fleet, frames, w, h, fps, tok, codec, quality, snd_src, host):
    """(0.76.0-rc9) the cast, stamped here: each frame's due is the anchor
    (a lead after the first) plus its pts, on the fleet's clock; it goes
    when the clock reaches its due less the lead - to every panel at once,
    each on its own connection and queue - and is skipped, pts kept true,
    if this computer fell more than a frame behind. A panel that stalls
    delays its own copies only; what waits past its due is dropped
    there."""
    clk = fleet.clock
    lead = fleet.lead_ms * 1000
    # (rc11) the anchor is set as the first frame arrives, not before the
    # source was opened: ffmpeg's start-up used to make the first frame "more
    # than a frame behind" - skipped, every cast ("1 skipped (late)")
    fleet.anchor = None
    snd = None
    if snd_src:
        snd = Sound(host, tok, snd_src[0], snd_src[1], time.monotonic(), fleet)
        snd.start()
    k = sent = skipped = nbytes = 0
    said = time.monotonic()
    for raw in frames:
        pts = int(k * 1000 / fps)
        if fleet.anchor is None:
            fleet.anchor = clk.now() + lead - pts * 1000
        due = fleet.anchor + pts * 1000
        if not fleet.stamped:                    # a panel refused: relayed from here
            path, body = strip_frame(raw, w, h, 0, codec, quality, pts, whole=True)
            st, txt = p.req("POST", path, body=body, headers=auth(tok))
            sent += 1
            k += 1
            if 400 <= st < 500:
                print("whmcast: %s REFUSED frame %d: HTTP %d %s" % (host, k - 1, st, txt))
                break
            continue
        at = clk.mono(due - lead)
        now = time.monotonic()
        if now > at + 1.0 / fps:                 # behind: skip, keep pts true
            k += 1
            skipped += 1
            continue
        if at > now:
            time.sleep(at - now)
        per = {}
        for mb in fleet.all:
            if fleet.strips and (mb.strip is None or 64 * mb.strip >= w):
                continue                         # its columns are off the canvas
            per[mb] = code_for(mb, raw, w, h, codec, pts, not fleet.strips)
        fleet.stamp_frame(per, due, {"k": k, "pts": pts})
        nbytes += sum(len(b) for _, b, _ in per.values())
        sent += 1
        k += 1
        if time.monotonic() - said > 5:
            said = time.monotonic()
            print("whmcast: %d frames, %.1f KB a frame (every panel's copy); %s" % (
                sent, nbytes / sent / 1024, ", ".join(
                    "%s %d taken q%d%s" % (mb.name, mb.n["frame"]["ok"], mb.qual, quiet_say(mb))
                    for mb in fleet.all)))
    if snd:
        snd.stop_.set()
        snd.join(2)
    fleet.close(wait=max(fleet.lead_ms, fleet.sound_lead_ms) / 1000.0 + 1.5)
    ok = fleet.ingest.n["frame"]["ok"] if fleet.all else 0
    print("whmcast: done - %d sent, %d accepted, %d skipped (late)%s%s%s" % (
        sent, ok, skipped, ", %.1f KB a frame (every panel's copy)" % (nbytes / sent / 1024)
        if sent else "", snd.summary() if snd else "", fleet.summary()))
    if fleet.figures():
        print(fleet.figures())
    log_close()
    return 0 if ok or sent else 1


def need_pillow(why):
    try:
        import PIL.Image  # noqa: F401
    except ImportError:
        print("whmcast: %s needs Pillow (pip install pillow)" % why)
        sys.exit(2)


def jpeg(raw, w, h, quality):
    """one frame as the panels take it: baseline JPEG, 4:4:4"""
    from PIL import Image
    b = io.BytesIO()
    Image.frombytes("RGB", (w, h), raw).save(b, "JPEG", quality=quality, subsampling=0)
    return b.getvalue()


def quiet_say(mb):
    """(rc12) ' - NO FRAME TAKEN for 4 s' for a panel that is quiet, else ''"""
    q = mb.quiet()
    return " - NO FRAME TAKEN for %d s" % q if q >= QUIET_S else ""


VOLUME = 100                      # (rc12) --volume: the file's sound, 0..100 (as the page's slider)


def volume_gain(v):
    """the slider's gain, here as on the page: its square (50 is -12 dB)"""
    return (max(0, min(100, v)) / 100.0) ** 2


# ---- (0.76.0-rc14) THE STEREO ACROSS THE PANELS. The owner: "each panel has a
# mono speaker and they are evenly spaced. Let's do a smart stereo mix across
# the soundbar ... anchor a virtual center for the stereo imaging and do a
# smart mixdown in the center, and then give me stereo separation across
# however many panels we have" - "optional ... without it, the panels keep
# the current stereo mixdown mono across the fleet".
# A panel's place in the strip, left to right, is p in -1..+1 (evenly spaced:
# its rank among the strips the panels show). It plays the middle, (L+R)/2 -
# what every panel plays without this - and p times the side, (R-L)/2:
#     out = (1-p)/2 * L + (1+p)/2 * R
# The middle panel plays today's mix exactly; the left end L alone, the
# right end R alone; between them the blend is linear. What is panned to
# the centre (a voice) is as loud on every panel as it is today - the
# centre stays where it was - and what is panned to a side leans to it.
# Two panels are L and R; one stays mono. The two gains sum to 1: no sample
# can clip that did not clip in L or R.
# The mix is the SENDER's: each panel is sent its own stream, coded as one
# channel (as each is sent its own 64 columns of the picture). The panels'
# sound code is as it was - their packet check takes a one-channel stream
# as it takes a two-channel one - and every stream runs on the one sample
# clock. Only where whmcast stamps (every panel on rc9 or later) and the
# panels show strips ('wander <i> <n>'); else every panel gets the mono mix
# as before, and whmcast says why.
SPREAD = False                    # --spread (a file's cast); the page asks per cast
SPREAD_KBPS = 96                  # one channel a panel


def spread_gains(strip, strips):
    """(a, b): the panel showing strip plays a * L + b * R; (0.5, 0.5) - the
    mono mix - where there is no strip to go by or only one"""
    s = sorted(set(strips))
    if len(s) < 2 or strip not in s:
        return 0.5, 0.5
    p = 2.0 * s.index(strip) / (len(s) - 1) - 1.0
    return (1.0 - p) / 2.0, (1.0 + p) / 2.0


def ogg_opus(path, kbps, mix=None):
    """(0.76.0-rc4) the file's sound as the panels take it: Opus, 48 kHz
    stereo, 20 ms packets (ffmpeg's libopus, as the page's encoder), read
    from an Ogg stream. Yields the pre-skip (OpusHead) first, then each
    packet; nothing if the file has no sound or ffmpeg cannot encode it."""
    vol = ["-af", "volume=%.4f" % volume_gain(VOLUME)] if VOLUME != 100 else []
    ch = "2"
    if mix is not None:           # (rc14) this panel's own mix, one channel: stereo first
        ch = "1"                  #   (a 5.1 film's usual downmix), then a * L + b * R
        vol = ["-af", "aformat=channel_layouts=stereo,pan=mono|c0=%.4f*c0+%.4f*c1%s" % (
            mix[0], mix[1], ",volume=%.4f" % volume_gain(VOLUME) if VOLUME != 100 else "")]
    p = subprocess.Popen(["ffmpeg", "-v", "error", "-i", path, "-vn", "-ac", ch, "-ar", "48000"] + vol +
                         ["-c:a", "libopus", "-b:a", "%dk" % kbps, "-frame_duration", "20",
                          "-application", "audio", "-f", "ogg", "-"],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    cur, idx = b"", 0
    try:
        while True:
            hd = p.stdout.read(27)
            if len(hd) < 27 or hd[:4] != b"OggS":
                break
            seg = p.stdout.read(hd[26])
            body = p.stdout.read(sum(seg))
            o = 0
            for n in seg:
                cur += body[o:o + n]
                o += n
                if n < 255:                    # a packet ends
                    if idx == 0:
                        if cur[:8] != b"OpusHead" or len(cur) < 19:
                            return
                        yield cur[10] | cur[11] << 8
                    elif idx > 1:              # not OpusTags
                        yield cur
                    idx += 1
                    cur = b""
    finally:
        p.stdout.close()
        p.kill()
        p.wait()


class Sound(threading.Thread):
    """(0.76.0-rc4) the file's sound beside the frames: bundles of 20 ms
    packets, each POSTed when its last sample is due on the cast's clock (as
    the page sends them), pts on the frames' clock - packet j at j * 20 ms -
    on a connection of its own. (rc6) As many packets as fill the panel's
    two datagrams (1400 B of packets each, whole packets - sync.c's
    WHM_LIVE_FRAG_PAY), at most 10: every datagram costs the ingest's
    fan-out the same whatever its size."""

    def __init__(self, host, tok, path, kbps, t0, fleet=None):
        super().__init__(daemon=True)
        self.p, self.tok, self.t0 = Panel(host), tok, t0
        self.fleet = fleet                      # (rc7) the direct lane
        self.path, self.kbps = path, kbps
        self.spread = ""                        # (rc14) how the panels' sound is mixed, said
        self.src = ogg_opus(path, kbps)
        self.sid = int.from_bytes(os.urandom(4), "little")
        self.stop_ = threading.Event()
        self.ok = self.late = self.bad = self.sent = 0
        self.last = ""
        self.skip = None

    def run(self):
        try:
            self.skip = next(self.src)
        except StopIteration:
            self.last = "the file has no sound (or this ffmpeg has no libopus)"
            return
        if self.fleet and self.fleet.stamped:
            return self.run_stamped()
        j = 0
        pend = None
        while not self.stop_.is_set():
            pk, d, o = [], 1, 0
            while len(pk) < 10:
                x = pend if pend is not None else next(self.src, None)
                pend = None
                if x is None:
                    break
                ln = 2 + len(x)
                if o + ln > 1400 and o > 0:
                    if d == 2:
                        pend = x                       # the next bundle's first
                        break
                    d, o = d + 1, 0
                o += ln
                pk.append(x)
            if not pk:
                return
            at = self.t0 + (j + len(pk)) * 0.020         # its last sample's time
            wait = at - time.monotonic()
            if wait > 0 and self.stop_.wait(wait):
                return
            body = b"".join(bytes([len(x) & 255, len(x) >> 8]) + x for x in pk)
            path = "/stream/audio?sid=%d&s=%d&pts=%d&n=%d&skip=%d" % (
                self.sid, j * 960, j * 20000, len(pk), self.skip)
            st, txt = self.p.req("POST", self.fleet.path(path) if self.fleet else path,
                                 body=body, headers=auth(self.tok))
            self.sent += 1
            if st == 200:
                self.ok += 1
                if self.fleet:
                    self.fleet.sound(path, body, txt)
            else:
                self.bad += 1
                self.late += "late" in txt
                self.last = "HTTP %s %s" % (st or "-", txt)
                if st in (400, 401, 404, 413):
                    if st == 404:
                        self.last = "this panel's firmware takes no sound (0.76.0-rc4 and later do)"
                    print("whmcast: the sound is refused (%s) - the frames go on without it" % self.last)
                    return
            j += len(pk)

    def run_stamped(self):
        """(0.76.0-rc9) stamped by whmcast: bundles of 10 packets (200 ms;
        no datagram to fill any more), each due at the anchor plus its pts,
        sent to every panel a full lead before its first sample is due"""
        fl = self.fleet
        clk, lead, j = fl.clock, fl.sound_lead_ms * 1000, 0   # (rc10) its own lead
        # (rc14) the stereo across the panels: a stream a panel, each its own
        # mix; the same samples in every stream's packet j (one file, one
        # coder's settings, one pre-skip)
        per = None
        if SPREAD:
            strips = [m.strip for m in fl.all]
            if None in strips or len(set(strips)) < 2:
                self.spread = "--spread: the panels show no strips ('wander <i> <n>' on each) - the mono mix on every panel"
            else:
                per = {}
                for m in fl.all:
                    g = ogg_opus(self.path, SPREAD_KBPS, spread_gains(m.strip, strips))
                    if next(g, None) != self.skip:        # its pre-skip: the same coder
                        per = None
                        self.spread = "--spread: the streams' pre-skips differ - the mono mix on every panel"
                        break
                    per[m] = g
                if per:
                    self.spread = "the stereo across the panels: " + ", ".join(
                        "%s %.0f%% L + %.0f%% R" % ((m.name,) + tuple(100 * x for x in spread_gains(m.strip, strips)))
                        for m in sorted(fl.all, key=lambda m: m.strip))
            print("whmcast: %s" % self.spread)
        while not self.stop_.is_set():
            pk = []
            while len(pk) < 10:
                x = next(self.src, None)
                if x is None:
                    break
                pk.append(x)
            if not pk:
                return
            mine = None
            if per:                               # each panel's own 10 packets
                mine = {m: [x for x in (next(g, None) for _ in range(len(pk))) if x is not None]
                        for m, g in per.items()}
                if any(len(v) != len(pk) for v in mine.values()):
                    return                        # a stream ended short: the sound ends with it
            while fl.anchor is None:              # (rc11) set by the cast's first frame
                if self.stop_.wait(0.005):
                    return
            due = fl.anchor + j * 20000
            wait = clk.mono(due - lead) - time.monotonic()
            if wait > 0 and self.stop_.wait(wait):
                return
            body = b"".join(bytes([len(x) & 255, len(x) >> 8]) + x for x in pk)
            path = "/stream/audio?sid=%d&s=%d&pts=%d&n=%d&skip=%d" % (
                self.sid, j * 960, j * 20000, len(pk), self.skip)
            if fl.stamped and mine:               # (rc14)
                for m, v in mine.items():
                    fl.stamp_sound(path, b"".join(bytes([len(x) & 255, len(x) >> 8]) + x for x in v),
                                   due, {"k": j // 10, "pts": j * 20}, only=m)
                self.sent += 1
                self.ok += 1
            elif fl.stamped:
                fl.stamp_sound(path, body, due, {"k": j // 10, "pts": j * 20})
                self.sent += 1
                self.ok += 1
            else:                                 # a panel refused: relayed from here
                st, txt = self.p.req("POST", path, body=body, headers=auth(self.tok))
                self.sent += 1
                self.ok += st == 200
                self.bad += st != 200
            j += len(pk)

    def summary(self):
        if self.skip is None and not self.sent:
            return "; sound: none (%s)" % self.last if self.last else ""
        return "; sound: %d bundles, %d taken, %d refused (%d late)%s%s" % (
            self.sent, self.ok, self.bad, self.late, " - " + self.last if self.last else "",
            " (the stereo across the panels)" if self.spread.startswith("the stereo") else "")


def cast(host, frames, w, h, fps, tokens, codec="jpeg", quality=90, sound=None, direct=True):
    tok = tokens.get(host)
    if not tok:
        return 1
    p = Panel(host)
    fleet = Fleet(host, tok, direct, fps, quality)   # (rc7) every panel, directly
    if fleet.split:                             # (rc16) two clocks: no cast is in step
        print("whmcast: %s" % fleet.split)
        return 1
    print("whmcast: the cast goes %s" % fleet.say())
    if fleet.stamped:                           # (rc9) whmcast keeps the clock
        return cast_stamped(p, fleet, frames, w, h, fps, tok, codec, quality, sound, host)
    t0 = time.monotonic()
    snd = None
    if sound:                                  # (path, kbps): the file's sound
        snd = Sound(host, tok, sound[0], sound[1], t0, fleet)
        snd.start()
    k = sent = ok = skipped = streak = 0
    last = ""
    late_said = -1e9
    nbytes = 0
    for raw in frames:
        due = t0 + k / fps
        now = time.monotonic()
        if now > due + 1.0 / fps:             # behind: skip, keep pts true
            k += 1
            skipped += 1
            continue
        if due > now:
            time.sleep(due - now)
        pts = int(k * 1000 / fps)
        strips = None
        if fleet.direct and fleet.strips:      # (rc8) each panel its own strip
            strips = {i: strip_frame(raw, w, h, 64 * i, codec, quality, pts)
                      for i in fleet.strip_set(w)}
        if strips and fleet.strip in strips:
            path, body = strips[fleet.strip]
            # direct=1 as decided above: a member may have sent the cast to
            # the relay meanwhile (Fleet.fail, its own thread), and a strip
            # without it is refused (400) - the ingest stamps this one and
            # keeps it, the others miss one frame, the next goes relayed
            post = path + "&direct=1"
        else:       # no strips, or the ingest's columns are off the canvas: whole
            path, body = strip_frame(raw, w, h, 0, codec, quality, pts, whole=True)
            post = fleet.path(path)
        e = "jpeg" if "e=jpeg" in path else "rle"
        st, txt = p.req("POST", post, body=body, headers=auth(tok))
        sent += 1
        k += 1
        if st == 200:
            ok += 1
            streak = 0
            last = txt
            nbytes += len(body) if not strips else sum(len(b) for _, b in strips.values())
            fleet.frame(path, body, txt, strips=strips)   # (rc7) the others, directly
            if ok % max(1, int(fps * 5)) == 1:
                print("whmcast: %d frames, %.1f KB a frame, %s%s" % (ok, nbytes / ok / 1024, txt,
                                                                    fleet.summary()))
            m = LATE.search(txt)
            if m and int(m.group(2)) < 0 and time.monotonic() - late_said > 5:
                late_said = time.monotonic()
                print("whmcast: the frames reach the other panels too late (the last went out "
                      "%d ms after it was due): they drop them - %s" % (
                          -int(m.group(2)), "use --codec jpeg" if e == "rle"
                          else "lower --quality or --fps"))
            continue
        if 400 <= st < 500:
            print("whmcast: %s REFUSED frame %d: HTTP %d %s" % (host, k - 1, st, txt))
            if st == 401:
                print("         " + TOKEN_HELP)
            if snd:
                snd.stop_.set()
            fleet.close()
            return 1
        streak += 1
        print("whmcast: frame %d not taken (%s) - %s" % (k - 1, "HTTP %d" % st if st else "no reply", txt))
        if streak >= 10:
            print("whmcast: giving up - 10 frames in a row failed")
            if snd:
                snd.stop_.set()
            fleet.close()
            return 1
    if snd:
        snd.stop_.set()
        snd.join(2)
    fleet.close()
    print("whmcast: done - %d sent, %d accepted, %d skipped (late)%s%s%s%s" %
          (sent, ok, skipped, ", %.1f KB a frame" % (nbytes / ok / 1024) if ok else "",
           "; last: " + last if last else "", snd.summary() if snd else "", fleet.summary()))
    if fleet.figures():                   # (rc8) each panel's uploads and margins
        print(fleet.figures())
    log_close()
    return 0 if ok else 1


def screen_frames(w, h):
    try:
        import mss
        from PIL import Image
    except ImportError:
        sys.exit("whmcast: screen casting needs mss and Pillow (pip install mss pillow)")
    with mss.mss() as s:
        mon = s.monitors[1]
        while True:
            shot = s.grab(mon)
            im = Image.frombytes("RGB", shot.size, shot.bgra, "raw", "BGRX")
            yield im.resize((w, h), getattr(Image, "Resampling", Image).LANCZOS).tobytes()


# ---- (0.76.0-rc5) SOUND THE BROWSER CANNOT DECODE. A film's sound is often
# DTS, AC-3, E-AC-3 or TrueHD, and a browser decodes none of them on Linux
# (Chrome: AC-3/E-AC-3 only through Windows' and macOS' own decoders, DTS
# nowhere): it plays the picture and drops the sound without a word, and
# the page then sends the panels silence. --serve converts it here with
# ffmpeg. The browser never tells this server where the file is, so the
# page lends it: ffmpeg reads http://127.0.0.1:<port>/media/f/<id> as any
# file it can seek, and each read is asked of the page (GET /media/need),
# which answers with that slice of its File (POST /media/give) - nothing
# copied to disk. /media/play remuxes it live from a time t: the picture
# copied as it is, the sound to Opus, stereo, the file's own timestamps
# kept (-copyts: the <video> clock reads the file's time) - and the page's
# <video> plays that, so the panels and this computer get the real sound.

BROWSER_SOUND = {"aac", "mp3", "opus", "vorbis", "flac"}   # every browser decodes these
MEDIA_CHUNK = 2 << 20             # a read asked of the page
MEDIA_AHEAD = 2                   # reads in flight per reader
MEDIA_FILES = 4                   # files lent at once (the oldest closed)
MEDIA_IDLE_S = 30                 # a file the page stops serving is closed


class Lent:
    """A file the page lends: its reads asked of the page, its answers kept
    until the reader takes them."""

    def __init__(self, size, name):
        self.id = secrets.token_hex(16)  # unguessable: only its page and ffmpeg know it
        self.size, self.name = size, name
        self.cv = threading.Condition()
        self.want, self.got, self.dropped, self.q = [], {}, set(), 0
        self.seen, self.closed, self.procs = time.monotonic(), False, set()
        self.duration = 0.0               # (rc13) the film's length, from its probe (remux)

    def ask(self, off, n):
        with self.cv:
            self.q += 1
            self.want.append((self.q, off, n))
            self.cv.notify_all()
            return self.q

    def wait(self, q, tmo=20):
        end = time.monotonic() + tmo
        with self.cv:
            while q not in self.got and not self.closed:
                r = end - time.monotonic()
                if r <= 0:
                    return None
                self.cv.wait(r)
            return self.got.pop(q, None)

    def drop(self, qs):
        """a reader gone: what it asked is no longer wanted"""
        with self.cv:
            qs = set(qs)
            self.want = [w for w in self.want if w[0] not in qs]
            for q in qs:
                if self.got.pop(q, None) is None:
                    self.dropped.add(q)

    def need(self, tmo=20):
        end = time.monotonic() + tmo
        with self.cv:
            self.seen = time.monotonic()
            while not self.want and not self.closed:
                r = end - time.monotonic()
                if r <= 0:
                    break
                self.cv.wait(r)
            self.seen = time.monotonic()
            w, self.want = self.want, []
            return w

    def give(self, q, b):
        with self.cv:
            if q in self.dropped:
                self.dropped.discard(q)
            elif not self.closed:
                self.got[q] = b
                self.cv.notify_all()

    def close(self):
        with self.cv:
            self.closed = True
            self.want, self.got = [], {}
            self.cv.notify_all()
            procs = list(self.procs)
        for p in procs:
            try:
                p.kill()
            except OSError:
                pass


# ---- (0.76.0-rc14) A FILE STILL DOWNLOADING. The owner: "can we improve our
# file reader so that we can start playing most filetypes while they are still
# downloading? ... its partial right now and we cannot load it". The page
# cannot: once a file changes after it was picked, the browser refuses every
# read of it (NotReadableError - tried: a picked file read, grown by one
# write, then unreadable), and a download changes it all the time. So whmcast
# reads the file itself: --media-dir <folder> names the one folder it may read
# from, the page lists that folder's films (GET /media/dir) and picks one by
# its name there (POST /media/open {"disk": name} - never a path of the
# page's making), and from then on it is a file as a lent one is: probed,
# remuxed from a time, its sound converted if the browser cannot decode it -
# ffmpeg reading it through /media/f/<id> as before, from the disk now.
# What "still downloading" asks of that read:
#   - the file's size is said as what it WILL be (a Matroska file says so in
#     its first bytes: the Segment's size), so ffmpeg does not take today's
#     end for the film's;
#   - a read that begins beyond what is there fails at once (416) - ffmpeg's
#     look for the index at a Matroska file's end, which it then does
#     without;
#   - a read that reaches what is there WAITS for the download (while the
#     file still grows: 20 s without a byte is "no longer"), so the film
#     plays on into what arrives;
#   - "what is there" is the file's first run of data: a sparse file (a
#     torrent's, its pieces out of order) counts to its first hole.
# Not cured: an MP4 with its index at the end cannot start before it is
# whole; pieces out of order play to the first gap and wait there.
MEDIA_EXT = {".mkv", ".mp4", ".m4v", ".mov", ".webm", ".ts", ".m2ts", ".mts", ".avi", ".mpg",
             ".mpeg", ".ogv", ".flv", ".wmv", ".part", ".crdownload"}
DISK_LIVE_S = 20                  # a file that grew in the last 20 s is still downloading
DISK_CHUNK = 256 << 10            # its reads: small, to stay near the download's edge
DISK_OPEN_END = 1 << 50           # the size said of a growing file that does not say its own


def ebml_total(path):
    """a Matroska (WebM) file's whole size as its first bytes say it - the
    EBML header, then the Segment's size - or 0 (not Matroska, or a Segment
    of unknown size: a live recording)"""
    try:
        with open(path, "rb") as f:
            b = f.read(64)
    except OSError:
        return 0

    def vint(o):
        if o >= len(b) or not b[o]:
            return None, o
        n = 9 - b[o].bit_length()
        if o + n > len(b):
            return None, o
        v = b[o] & (0xFF >> n)
        for x in b[o + 1:o + n]:
            v = v << 8 | x
        return (None if v == (1 << 7 * n) - 1 else v), o + n     # all ones: unknown
    if b[:4] != b"\x1a\x45\xdf\xa3":
        return 0
    hl, o = vint(4)
    if hl is None or o + hl + 4 > len(b) or b[o + hl:o + hl + 4] != b"\x18\x53\x80\x67":
        return 0
    sz, o2 = vint(o + hl + 4)
    return o2 + sz if sz else 0


class Disk:
    """A file on this computer's disk, read as a lent one is (ask, wait,
    drop) - and, while it is still being written, waited for."""

    chunk = DISK_CHUNK

    def __init__(self, path, name):
        self.id = secrets.token_hex(16)
        self.path, self.name = path, name
        self.cv = threading.Condition()
        self.seen, self.closed, self.procs = time.monotonic(), False, set()
        self.duration = 0.0
        self.acopy = self.nosound = False  # its sound as it is (the browser decodes it); none
        self.n, self.t_change, self.t_open = -1, None, time.monotonic()   # the bytes there, when they grew
        st = os.stat(path)
        self.live0 = time.time() - st.st_mtime < DISK_LIVE_S     # written to just now
        self.have()
        tot = ebml_total(path)
        self.size = max(tot, st.st_size) if tot else (DISK_OPEN_END if self.live0 else st.st_size)

    def have(self):
        """the bytes that are there: the file's first run of data"""
        try:
            fd = os.open(self.path, os.O_RDONLY)
        except OSError:
            return max(0, self.n)
        try:
            n = os.fstat(fd).st_size
            try:
                n = min(n, os.lseek(fd, 0, os.SEEK_HOLE))
            except (OSError, AttributeError):
                pass
        finally:
            os.close(fd)
        if n != self.n:
            if self.n >= 0:
                self.t_change = time.monotonic()
            self.n = n
        return n

    def live(self):
        """still downloading: it grew in the last DISK_LIVE_S (or, not yet
        watched that long, was written to just before it was opened)"""
        if self.have() >= self.size:
            return False
        ref = self.t_change if self.t_change is not None else (self.t_open if self.live0 else None)
        return ref is not None and time.monotonic() - ref < DISK_LIVE_S

    def ask(self, off, n):
        return (off, n)

    def wait(self, q, tmo=60):
        """n bytes at off: at once if they are there; waited for while the
        file still grows; None when it does not (or this reader's file is
        closed)"""
        off, n = q
        end = time.monotonic() + tmo
        while not self.closed:
            self.seen = time.monotonic()
            if self.have() >= off + n:
                try:
                    with open(self.path, "rb") as f:
                        f.seek(off)
                        return f.read(n)
                except OSError:
                    return None
            if not self.live() or time.monotonic() > end:
                return None
            time.sleep(0.2)
        return None

    def drop(self, qs):
        pass

    def need(self, tmo=20):               # the page lends nothing of it
        self.seen = time.monotonic()
        return []

    def give(self, q, b):
        pass

    def close(self):
        self.closed = True
        for p in list(self.procs):
            try:
                p.kill()
            except OSError:
                pass


class Media:
    """--serve's /media/*: the files the page lends, their probe, their remux."""

    def __init__(self, port, folder=None):
        self.port, self.lock, self.files = port, threading.Lock(), {}
        # (rc14) --media-dir: the one folder whmcast reads films from itself
        self.dir = os.path.realpath(os.path.expanduser(folder)) if folder else None
        self.ffmpeg = bool(shutil.which("ffmpeg") and shutil.which("ffprobe"))
        self.opus = False
        if self.ffmpeg:
            try:
                enc = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True,
                                     text=True, timeout=20).stdout
                self.opus = "libopus" in enc
            except (OSError, subprocess.TimeoutExpired):
                self.ffmpeg = False
        threading.Thread(target=self.reap, daemon=True).start()

    def url(self, f):
        return "http://127.0.0.1:%d/media/f/%s" % (self.port, f.id)

    def open(self, size, name):
        f = Lent(size, name)
        with self.lock:
            self.files[f.id] = f
            old = sorted(self.files.values(), key=lambda x: x.seen)[:-MEDIA_FILES]
        for o in old:
            self.close(o.id)
        return f

    def listing(self):
        """(rc14) --media-dir's films: [{name, size, at, growing}] - the
        folder itself and one level under it (a torrent's own folder), the
        newest first, 300 at most; nothing hidden, no link followed out"""
        out = []
        if not self.dir:
            return out
        now = time.time()
        for root, dirs, files in os.walk(self.dir):
            depth = 0 if root == self.dir else root[len(self.dir):].count(os.sep)
            dirs[:] = [d for d in dirs if not d.startswith(".")] if depth < 1 else []
            for n in files:
                if n.startswith(".") or os.path.splitext(n)[1].lower() not in MEDIA_EXT:
                    continue
                p = os.path.join(root, n)
                try:
                    st = os.stat(p)
                except OSError:
                    continue
                if not os.path.isfile(p) or not os.path.realpath(p).startswith(self.dir + os.sep):
                    continue
                out.append({"name": os.path.relpath(p, self.dir), "size": st.st_size, "at": int(st.st_mtime),
                            "growing": now - st.st_mtime < DISK_LIVE_S})
        out.sort(key=lambda e: -e["at"])
        return out[:300]

    def open_disk(self, name):
        """a film of the listing, by its name there: None if it is not one"""
        if not self.dir or not any(e["name"] == name for e in self.listing()):
            return None
        f = Disk(os.path.join(self.dir, name), name)
        with self.lock:
            self.files[f.id] = f
            old = sorted(self.files.values(), key=lambda x: x.seen)[:-MEDIA_FILES]
        for o in old:
            self.close(o.id)
        return f

    def get(self, fid):
        with self.lock:
            return self.files.get(fid or "")

    def close(self, fid):
        with self.lock:
            f = self.files.pop(fid or "", None)
        if f:
            f.close()

    def reap(self):
        while True:
            time.sleep(5)
            with self.lock:
                idle = [f.id for f in self.files.values() if time.monotonic() - f.seen > MEDIA_IDLE_S]
            for fid in idle:
                self.close(fid)

    def close_all(self):
        with self.lock:
            ids = list(self.files)
        for fid in ids:
            self.close(fid)

    def probe(self, f):
        """what the file holds, and whether its sound needs converting"""
        try:
            r = subprocess.run(["ffprobe", "-v", "error", "-show_entries",
                                "format=duration:stream=index,codec_type,codec_name,channels:"
                                "stream_disposition=default:stream_tags=language", "-of", "json",
                                self.url(f)], capture_output=True, text=True, timeout=60)
            j = json.loads(r.stdout or "{}")
        except (OSError, subprocess.TimeoutExpired, ValueError) as e:
            return {"ok": 0, "why": "ffprobe: %s" % e}
        st = j.get("streams") or []
        if r.returncode or not st:
            return {"ok": 0, "why": (r.stderr.strip().splitlines() or ["ffprobe read nothing"])[-1][:160]}
        au = [s for s in st if s.get("codec_type") == "audio"]
        vi = [s for s in st if s.get("codec_type") == "video"]
        pick = next((i for i, s in enumerate(au) if (s.get("disposition") or {}).get("default")), 0)
        try:
            dur = float((j.get("format") or {}).get("duration") or 0)
        except ValueError:
            dur = 0.0
        a = au[pick] if au else None
        f.duration = dur                  # (rc13) the remux says it (Media.remux)
        if isinstance(f, Disk):
            # (rc14) a file whmcast reads itself is always played as its
            # remux (the page has no file to play); its sound as it is where
            # the browser decodes it
            f.acopy = bool(a) and a.get("codec_name") in BROWSER_SOUND
            f.nosound = not au
            return {"ok": 1, "duration": dur, "video": vi[0].get("codec_name") if vi else None,
                    "audio": [{"codec": s.get("codec_name"), "ch": s.get("channels"),
                               "lang": (s.get("tags") or {}).get("language")} for s in au],
                    "a": pick, "convert": True, "disk": True, "copy": f.acopy, "nosound": not au,
                    "to": "Opus" if self.opus else "AAC", "growing": f.live(),
                    "have": f.have(), "size": f.size if f.size < DISK_OPEN_END else 0}
        return {"ok": 1, "duration": dur, "video": vi[0].get("codec_name") if vi else None,
                "audio": [{"codec": s.get("codec_name"), "ch": s.get("channels"),
                           "lang": (s.get("tags") or {}).get("language")} for s in au],
                "a": pick, "convert": bool(a) and a.get("codec_name") not in BROWSER_SOUND,
                "to": "Opus" if self.opus else "AAC"}

    def remux(self, f, t, a):
        """the file from t (s), its picture copied, its sound a-th track to
        stereo Opus (AAC without libopus), its own timestamps - Matroska.
        The stereo: the usual downmix in floating point (the centre and the
        surrounds at -3 dB, as a browser mixes 5.1 it can decode), then a
        limiter at -0.5 dBFS for the peaks a loud 5.1 mix would clip (only
        they are touched; its 5 ms look-ahead compensated, so the sound
        keeps its place against the picture)"""
        cmd = ["ffmpeg", "-nostdin", "-v", "error"]
        if t > 0:
            cmd += ["-ss", "%.3f" % t]
        cmd += ["-copyts", "-i", self.url(f), "-map", "0:v:0?", "-map", "0:a:%d" % a, "-c:v", "copy",
                "-af", "aformat=channel_layouts=stereo,alimiter=limit=0.944:level=0:latency=1"]
        cmd += (["-c:a", "libopus", "-b:a", "192k"] if self.opus else ["-c:a", "aac", "-b:a", "256k"])
        if getattr(f, "acopy", False):    # (rc14) a disk file's sound the browser decodes: as it is
            i = cmd.index("-af")
            cmd[i:] = ["-c:a", "copy"]
        if getattr(f, "nosound", False):  # ...or a film without sound: the picture alone
            i = cmd.index("-map")
            cmd[i:] = ["-map", "0:v:0", "-c:v", "copy"]
            if f.duration > 0 and not os.environ.get("WHM_REMUX_NO_DURATION"):
                d = int(round(f.duration * 1000))
                cmd += ["-metadata:s:v:0", "DURATION=%02d:%02d:%02d.%03d000000" % (
                    d // 3600000, d // 60000 % 60, d // 1000 % 60, d % 1000)]
            return cmd + ["-f", "matroska", "pipe:1"]
        # (0.76.0-rc13) THE REMUX SAYS HOW LONG THE FILM IS. The owner: "I cannot
        # scrub the ... video ... It seeks but the playhead still thinks it's
        # starting from the beginning". A Matroska stream written to a pipe
        # has no Duration unless the muxer knows one up front, and ffmpeg's
        # knows one only from a stream's DURATION tag - which a Matroska
        # source carries (ffmpeg's and mkvmerge's files) and an MP4 does not.
        # Reproduced in Chromium 158: an H.264 film from an MP4, sought to
        # 0:30 - the data buffered from 30 s, the browser's clock running
        # from 0 (the first frame shown, frozen, the playhead counting from
        # 0:00 towards it); the same film from a Matroska file, or with the
        # Duration, starts its clock at 30 s. (VP9 from an MP4 did not show
        # it: what in Chrome decides is not established - the page also puts
        # the clock right itself, rc13.) The tag: the film's whole length
        # (the timestamps are the file's, -copyts, and run to it), on the
        # sound's stream, which is always there. WHM_REMUX_NO_DURATION=1
        # leaves it out - rc12's stream, for the page test's check of the
        # page's own cure
        if f.duration > 0 and not os.environ.get("WHM_REMUX_NO_DURATION"):
            d = int(round(f.duration * 1000))
            cmd += ["-metadata:s:a:0", "DURATION=%02d:%02d:%02d.%03d000000" % (
                d // 3600000, d // 60000 % 60, d // 1000 % 60, d % 1000)]
        return cmd + ["-f", "matroska", "pipe:1"]


def recode(body, q):
    """(0.76.0-rc9) a JPEG from the page coded again at quality q (Pillow),
    for a panel whose link takes less: None without Pillow, or when it would
    not be smaller"""
    try:
        from PIL import Image
        im = Image.open(io.BytesIO(body))
        im.load()
        b = io.BytesIO()
        im.convert("RGB").save(b, "JPEG", quality=q, subsampling=0)
        out = b.getvalue()
        return out if len(out) < len(body) else None
    except Exception:                                # noqa: BLE001 - not a JPEG Pillow reads
        return None


def page_fit(mb, path, body):
    """(rc9) the page's frame (or strip) for one panel, stamped by whmcast:
    as the page coded it while the panel's link keeps up; coded again at the
    panel's adapted quality when it does not, and 25 lower than that when
    it is over the panel's byte cap (Member.adapt) - the page codes once,
    every panel gets what its link takes. (body, quality; 100: as sent)"""
    q = mb.qual
    if not ADAPT or "e=jpeg" not in path:
        return body, q
    if mb.cap and len(body) > mb.cap:
        q = max(QMIN, min(q, 90) - 25)
        mb.shrunk += 1
    if q < 100:
        b = recode(body, q)
        if b is not None:
            return b, q
    return body, 100


def serve(host, port, tokens, direct=True, media_dir=None):
    tok = tokens.get(host)
    if not tok:
        return 1
    p = Panel(host)
    st, page = p.req("GET", "/live")
    if st != 200:
        print("whmcast: %s gave no /live page (%s %s)" % (host, st or "", page))
        return 1
    lock = threading.Lock()
    # (rc7) the page's frames and its sound to the ingest each on a
    # connection of its own (a bundle no longer waits behind a frame's
    # upload), and on the direct lane to every other panel from here
    ps, slock = Panel(host), threading.Lock()
    fleet, flock = [None, 0.0], threading.Lock()

    def the_fleet(hd, fresh=False):
        """the fleet as it is now: asked again at a cast's start (nothing
        from the page for 10 s; (rc8) or the page asking, at its start,
        whether to send strips) - a panel may have come, gone or moved"""
        with flock:
            now = time.monotonic()
            if fleet[0] is None or now - fleet[1] > 10 or (fresh and now - fleet[1] > 2):
                if fleet[0]:
                    fleet[0].close(0.0)
                    if fleet[0].summary():       # what the cast before took
                        print("whmcast: the page's last cast%s" % fleet[0].summary())
                        if fleet[0].figures():
                            print(fleet[0].figures())
                t = hd.get("Authorization", "")[7:].strip() or tok
                fleet[0] = Fleet(host, t, direct, 10, 100)
                # (rc9) a camera feels the lead; (rc10) at most what the
                # panels' ring holds at the page's 30 fps
                fleet[0].lead_ms = fleet[0].fit_lead(30, PAGE_LEAD_MS)
                if fleet[0].split:              # (rc16) said; an rc16 fleet heals itself
                    print("whmcast: %s" % fleet[0].split)
                print("whmcast: the page's cast goes %s" % fleet[0].say())
            fleet[1] = now
            return fleet[0]
    if media_dir and not os.path.isdir(os.path.expanduser(media_dir)):
        print("whmcast: --media-dir %s is not a folder" % media_dir)
        return 1
    media = Media(port, media_dir)    # (rc5) sound the browser cannot decode; (rc14) the disk's films
    mine = ("localhost:%d" % port, "127.0.0.1:%d" % port)

    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        # (0.76.0-rc4) THE REPLY STALL, here too: a reply is the headers'
        # write and then the body's, and with Nagle the body waited for the
        # page's delayed ACK (40 ms and more a frame - the panel's own
        # server had the same; http_svc.c stream_nodelay)
        disable_nagle_algorithm = True

        def log_message(self, *a):
            pass

        def reply(self, code, ctype, body):
            b = body.encode() if isinstance(body, str) else body
            try:
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(b)))
                self.end_headers()
                self.wfile.write(b)
            except OSError:                  # the page went (a reload, a closed tab)
                self.close_connection = True

        def own(self):
            # ONLY ITS OWN PAGE (0.74.2 review #14): this server adds the token,
            # so any web page in the browser could POST frames through it. A
            # browser names the page's origin; it must be this server (and
            # the Host header must be it too - a rebound DNS name is not).
            # (rc5) The same for /media/*: a file the page lends is the
            # page's; ffmpeg's own reads come as 127.0.0.1:<port>, no Origin.
            org = self.headers.get("Origin")
            return self.headers.get("Host", "") in mine and (
                org is None or org in ["http://" + h for h in mine])

        def jreply(self, code, obj):
            self.reply(code, "application/json", json.dumps(obj))

        def stamped(self, fl, recs, pts, whole=None):
            """(rc9) the page's frame stamped here: its due on the fleet's
            clock (Fleet.page_due), each panel its strip (recs) or the whole
            frame (whole: (path, body)), at what its link takes; the reply
            at once - the page never waits for a panel"""
            now = time.monotonic()
            if fl.page.get("tf"):
                dt = now - fl.page["tf"]
                if 0.01 < dt < 2:
                    fl.fps = 0.8 * fl.fps + 0.2 / dt
            fl.page["tf"] = now
            due = fl.page_due(pts * 1000, False)
            per = {}
            for mb in fl.all:
                if whole is not None:
                    path, b = whole
                elif mb.strip in recs:
                    path, b = recs[mb.strip]
                else:
                    continue
                b, q = page_fit(mb, path, b)
                per[mb] = (path, b, q)
            seq = fl.stamp_frame(per, due, {"pts": pts})
            # (rc12) and which panels take none of it: the page says so in red
            qs = [(m.name, m.quiet()) for m in fl.all]
            qs = [(n, q) for n, q in qs if q >= QUIET_S]
            now_q = set(n for n, _ in qs)
            with flock:
                was, fl.quiet_said = getattr(fl, "quiet_said", set()), now_q
            for n in sorted(now_q - was):
                print("whmcast: %s takes no frames (none for %d s) - still sending" % (n, QUIET_S),
                      flush=True)
            for n in sorted(was - now_q):
                print("whmcast: %s takes frames again" % n, flush=True)
            self.reply(200, "text/plain", "ok seq %d, due +%d ms, stamped by whmcast for %s%s" % (
                seq, (due - fl.clock.now()) // 1000, ", ".join(m.name for m in per),
                "; NO FRAMES TAKEN by " + ", ".join("%s for %d s" % x for x in qs) if qs else ""))

        def strips(self, u, body):
            """(rc8) POST /stream/strips?h=&pts= from the page: its frame as
            each panel's strip - records of x (u16 LE), w (u16), the coding
            (u8: 1 jpeg, 0 rle), the length (u32) and the bytes. The ingest's
            goes to it (direct=1: it stamps); every other panel's, with the
            due it gives, from here. 409 when the cast is not on strips now:
            the page sends whole frames then."""
            q = dict(urllib.parse.parse_qsl(u.query))
            hd = {"Authorization": self.headers["Authorization"]} \
                if self.headers.get("Authorization") else auth(tok)
            fl = the_fleet(hd)
            if not ((fl.direct or fl.stamped) and fl.strips):
                return self.reply(409, "text/plain", "whole frames: the cast is %s" % fl.say())
            recs, o = {}, 0
            try:
                h, pts = int(q["h"]), int(q["pts"])
                while o < len(body):
                    x, w = body[o] | body[o + 1] << 8, body[o + 2] | body[o + 3] << 8
                    e = "jpeg" if body[o + 4] else "rle"
                    n = int.from_bytes(body[o + 5:o + 9], "little")
                    if x % 64 or not 0 < w <= 64 or o + 9 + n > len(body):
                        raise ValueError
                    recs[x // 64] = ("/stream/frame?w=%d&h=%d&pts=%d&e=%s&x=%d" % (w, h, pts, e, x),
                                     body[o + 9:o + 9 + n])
                    o += 9 + n
            except (KeyError, ValueError, IndexError):
                return self.reply(400, "text/plain", "strips: h, pts and records of x, w, e, n, bytes")
            if fl.stamped:                   # (rc9) whmcast keeps the clock
                return self.stamped(fl, recs, pts)
            if fl.strip not in recs:
                return self.reply(409, "text/plain", "whole frames: no strip for the ingest's columns")
            path, b = recs[fl.strip]
            with lock:                       # direct=1 as decided (see cast())
                code, txt = p.req("POST", path + "&direct=1", body=b, headers=hd)
            if code == 200:
                fl.frame(path, b, txt, strips=recs)
            self.reply(code or 502, "text/plain", txt if code else "panel unreachable: " + txt)

        def volume(self, method, query="", body=b""):
            """(rc12) the page's GET /stream/volume (what the ingest has
            saved as its speaker level, 'mp3 vol') and POST ?v=<0-100> (the
            ingest sends every panel the fleet line): passed on with the
            token, from this server's own page only - and only v, a number"""
            if not self.own():
                return self.reply(403, "text/plain", "only this server's own page")
            path = "/stream/volume"
            if method == "POST":
                v = dict(urllib.parse.parse_qsl(query)).get("v", "")
                if body or not v.isdigit() or int(v) > 100:
                    return self.reply(400, "text/plain", "POST /stream/volume?v=<0-100>, no body")
                path += "?v=%d" % int(v)
            hd = auth(tok)                   # the page's own token wins
            if self.headers.get("Authorization"):
                hd = {"Authorization": self.headers["Authorization"]}
            code, txt = Panel(host, timeout=5).req(method, path, headers=hd)
            if code == 200 and method == "POST":
                print("whmcast: the panels' own speaker level: %s" % txt.strip()[:60])
            self.reply(code or 502, "text/plain", txt if code else "panel unreachable: " + txt)

        def do_GET(self):
            u = urllib.parse.urlparse(self.path)
            if u.path in ("/", "/live"):
                return self.reply(200, "text/html", page)
            if u.path == "/stream/lane":      # (rc8) strips or whole frames?
                if not self.own():
                    return self.reply(403, "text/plain", "only this server's own page")
                hd = {"Authorization": self.headers["Authorization"]} \
                    if self.headers.get("Authorization") else auth(tok)
                fl = the_fleet(hd, fresh=True)
                d = fl.direct or fl.stamped
                ss = fl.strip_set(64 * 32) if d and fl.strips else []
                # (rc14) the stereo across the panels: the strips to mix for -
                # where whmcast stamps and every panel shows one (two at least)
                sp = sorted({m.strip for m in fl.all}) if fl.stamped and fl.all and all(
                    m.strip is not None for m in fl.all) else []
                return self.jreply(200, {"direct": d, "strips": ss, "stamped": fl.stamped,
                                         "ingest": fl.strip if ss else None,
                                         "spread": sp if len(sp) >= 2 else []})
            if u.path == "/stream/volume":    # (rc12) the panels' own speaker level
                return self.volume("GET")
            if not u.path.startswith("/media/"):
                return self.reply(404, "text/plain", "only /live here")
            if not self.own():
                return self.reply(403, "text/plain", "whmcast --serve lends files only to its own page")
            q = dict(urllib.parse.parse_qsl(u.query))
            if u.path == "/media/hello":
                return self.jreply(200, {"ok": 1, "ffmpeg": media.ffmpeg, "opus": media.opus,
                                         # (rc14) --media-dir: its folder's own name (not its path)
                                         "dir": os.path.basename(media.dir) if media.dir else None})
            if u.path == "/media/dir":           # (rc14) the films whmcast may read itself
                return self.jreply(200, {"dir": os.path.basename(media.dir) if media.dir else None,
                                         "files": media.listing() if media.ffmpeg else []})
            if u.path.startswith("/media/f/"):
                return self.lent(media.get(u.path[len("/media/f/"):]))
            f = media.get(q.get("id"))
            if not f:
                return self.jreply(404, {"end": 1, "why": "no such file here (closed, or idle 30 s)"})
            if u.path == "/media/need":
                w = f.need()
                if f.closed:
                    return self.jreply(200, {"end": 1})
                return self.jreply(200, {"q": [{"q": i, "off": o, "len": n} for i, o, n in w]})
            if u.path == "/media/probe":
                return self.jreply(200, media.probe(f))
            if u.path == "/media/have":          # (rc14) how much of a disk file is there now
                if not isinstance(f, Disk):
                    return self.jreply(404, {"why": "not a file whmcast reads itself"})
                f.seen = time.monotonic()
                return self.jreply(200, {"have": f.have(), "growing": f.live(),
                                         "size": f.size if f.size < DISK_OPEN_END else 0})
            if u.path == "/media/play":
                try:
                    t, a = max(0.0, float(q.get("t", "0"))), max(0, int(q.get("a", "0")))
                except ValueError:
                    return self.reply(400, "text/plain", "t (s) and a (the sound's track)")
                return self.play(f, t, a)
            self.reply(404, "text/plain", "no such /media/ path")

        def lent(self, f):
            """ffmpeg's read of a lent file: a range, asked of the page in
            chunks, MEDIA_AHEAD in flight"""
            if not f:
                return self.reply(404, "text/plain", "no such file")
            m = re.match(r"bytes=(\d*)-(\d*)$", self.headers.get("Range", "bytes=0-"))
            if not m or not (m.group(1) or m.group(2)):
                return self.reply(416, "text/plain", "a byte range")
            if m.group(1):
                s0, e = int(m.group(1)), min(int(m.group(2) or f.size - 1), f.size - 1)
            else:                                    # the last n bytes
                s0, e = max(0, f.size - int(m.group(2))), f.size - 1
            # (rc14) a disk file still downloading: a read that begins beyond
            # what is there fails at once (ffmpeg's look for an index at the end)
            if s0 >= f.size or e < s0 or (isinstance(f, Disk) and s0 > f.have()):
                self.send_response(416)
                self.send_header("Content-Range", "bytes */%d" % f.size)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            self.send_response(206)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Range", "bytes %d-%d/%d" % (s0, e, f.size))
            self.send_header("Content-Length", str(e - s0 + 1))
            self.end_headers()
            off = nxt = s0
            fly = []
            try:
                while off <= e:
                    while len(fly) < MEDIA_AHEAD and nxt <= e:
                        n = min(getattr(f, "chunk", MEDIA_CHUNK), e - nxt + 1)
                        fly.append((f.ask(nxt, n), n))
                        nxt += n
                    q, n = fly.pop(0)
                    b = f.wait(q)
                    if b is None or len(b) != n:     # the page gone, or a short read
                        break
                    self.wfile.write(b)
                    off += n
            except OSError:                          # ffmpeg seeked: it closed this read
                pass
            f.drop([q for q, _ in fly])
            self.close_connection = True

        def play(self, f, t, a):
            """the lent file remuxed live from t: what the page's <video> plays"""
            p = subprocess.Popen(media.remux(f, t, a), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            f.procs.add(p)
            err = []
            threading.Thread(target=lambda: err.append(p.stderr.read()[-600:]), daemon=True).start()
            print("whmcast: playing the page's file from %d:%02d, its sound converted to %s" % (
                int(t) // 60, int(t) % 60, "Opus" if media.opus else "AAC"))
            self.send_response(200)
            self.send_header("Content-Type", "video/x-matroska")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()
            try:
                while True:
                    b = p.stdout.read1(65536)
                    if not b:
                        break
                    self.wfile.write(b)
            except OSError:                          # the page moved on (a seek, a new file)
                pass
            finally:
                p.kill()
                p.wait()
                f.procs.discard(p)
                e = err[0].decode("utf-8", "replace").strip() if err and err[0] else ""
                if e and not f.closed:
                    print("whmcast: ffmpeg: %s" % e.splitlines()[-1][:200])
            self.close_connection = True

        def do_POST(self):
            u = urllib.parse.urlparse(self.path)
            n = int(self.headers.get("Content-Length", "0"))
            if not self.own():
                self.rfile.read(n)
                return self.reply(403, "text/plain",
                                  "whmcast --serve takes frames only from its own page")
            if n > MEDIA_CHUNK + 4096:
                return self.reply(413, "text/plain", "too large")
            body = self.rfile.read(n)
            if u.path.startswith("/media/"):         # (rc5) a lent file
                q = dict(urllib.parse.parse_qsl(u.query))
                if u.path == "/media/open":
                    if not media.ffmpeg:
                        return self.jreply(503, {"ok": 0, "why": "no ffmpeg/ffprobe on this computer"})
                    try:
                        j = json.loads(body or b"{}")
                        if isinstance(j, dict) and "disk" in j:   # (rc14) a film of --media-dir, by its name there
                            fd = media.open_disk(str(j["disk"]))
                            if not fd:
                                return self.reply(404, "text/plain", "not a film of the folder whmcast reads "
                                                  "(--media-dir)")
                            print("whmcast: reading the page's pick from --media-dir itself%s" % (
                                " - it is still being written" if fd.live() else ""))
                            return self.jreply(200, {"id": fd.id})
                        size = int(j["size"])
                    except (ValueError, KeyError, TypeError):
                        return self.reply(400, "text/plain", "{size, name}")
                    if not 0 < size < 1 << 44:
                        return self.reply(400, "text/plain", "size")
                    return self.jreply(200, {"id": media.open(size, str(j.get("name", ""))[:200]).id})
                if u.path == "/media/close":
                    media.close(q.get("id"))
                    return self.reply(200, "text/plain", "closed")
                if u.path == "/media/give":
                    f = media.get(q.get("id"))
                    if not f:
                        return self.jreply(404, {"end": 1})
                    try:
                        f.give(int(q.get("q", "")), body)
                    except ValueError:
                        return self.reply(400, "text/plain", "q")
                    return self.reply(200, "text/plain", "ok")
                return self.reply(404, "text/plain", "no such /media/ path")
            if u.path == "/stream/volume":       # (rc12) set on every panel
                return self.volume("POST", u.query, body)
            if u.path == "/stream/strips":       # (rc8) each panel its own strip
                return self.strips(u, body)
            if u.path not in ("/stream/frame", "/stream/audio"):   # (rc4) the sound
                return self.reply(404, "text/plain", "only /stream/frame and /stream/audio here")
            hd = auth(tok)                   # the page's own token wins
            if self.headers.get("Authorization"):
                hd = {"Authorization": self.headers["Authorization"]}
            fl = the_fleet(hd)               # (rc7) the direct lane
            snd = u.path == "/stream/audio"
            if fl.stamped:                   # (rc9) stamped here, sent to every panel
                q = dict(urllib.parse.parse_qsl(u.query))
                try:
                    pts = int(q["pts"])
                except (KeyError, ValueError):
                    return self.reply(400, "text/plain", "pts")
                if not snd:
                    return self.stamped(fl, None, pts, whole=(self.path, body))
                due = fl.page_due(pts, True)
                left = (due - fl.clock.now()) // 1000
                if left < 0:
                    return self.reply(503, "text/plain", "late: this sound is due in %+d ms" % left)
                to = fl.all
                path = self.path
                if "x" in q:                 # (rc14) one strip's own mix: to the panels showing it
                    to = [m for m in fl.all if m.strip is not None and str(m.strip) == q["x"]]
                    if not to:
                        return self.reply(400, "text/plain", "x: no panel shows that strip")
                    path = re.sub(r"&x=\d+", "", path)
                    for m in to:
                        fl.stamp_sound(path, body, due, {"pts": pts // 1000}, only=m)
                else:
                    fl.stamp_sound(path, body, due, {"pts": pts // 1000})
                return self.reply(200, "text/plain", "ok sound %s packets, due +%d ms; stamped by "
                                  "whmcast for %s" % (q.get("n", "?"), left,
                                                      ", ".join(m.name for m in to)))
            with (slock if snd else lock):   # a connection each, in order
                code, txt = (ps if snd else p).req("POST", fl.path(self.path), body=body, headers=hd)
            if code == 200:
                (fl.sound if snd else fl.frame)(self.path, body, txt)
            self.reply(code or 502, "text/plain", txt if code else "panel unreachable: " + txt)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), H)
    srv.daemon_threads = True
    print("whmcast: serving %s's cast page - open http://localhost:%d/live" % (host, port))
    print("         (frames and sound go to http://%s/stream/ with the token - (rc7) and to every other "
          "panel directly; Ctrl-C ends)" % host)
    print("         (rc5) a file's sound the browser cannot decode (DTS, AC-3, E-AC-3, TrueHD) is " +
          ("converted here by ffmpeg" if media.ffmpeg else "NOT converted: no ffmpeg/ffprobe on PATH"))
    if media.dir:                     # (rc14)
        print("         (rc14) the page may pick a film from %s (%d there now): read from the disk here, "
              "one still downloading too%s" % (media.dir, len(media.listing()),
                                               "" if media.ffmpeg else " - NOT without ffmpeg/ffprobe"))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    media.close_all()
    if fleet[0]:
        fleet[0].close()
        if fleet[0].summary():
            print("whmcast: the page's casts%s" % fleet[0].summary())
            if fleet[0].figures():
                print(fleet[0].figures())
    return 0


def upload(hosts, files, tokens):
    bad = 0
    for f in files:
        name = os.path.basename(f)
        if not NAME_OK.match(name):
            sys.exit("whmcast: '%s' - a panel takes 5..63 bytes ending .whm or .mp3; spaces are "
                     "fine, but not / \\ : * ? \" < > | or a leading dot or space; rename it" % name)
        if name.lower().endswith(".whm"):
            why = whm_check(f)
            if why:
                sys.exit("whmcast: %s is not a valid .whm: %s" % (f, why))
    for host in hosts:
        tok = tokens.get(host)
        if not tok:
            bad += len(files)
            continue
        p = Panel(host, timeout=30)
        for f in files:
            name = os.path.basename(f)
            size = os.path.getsize(f)
            q = "/upload?n=%s&s=%d" % (urllib.parse.quote(name, safe=""), size)
            st, txt = p.req("GET", q, headers=auth(tok))
            if st == 401 and not tokens.given:
                tok = tokens.get(host, fresh=True) or tok     # a key arrived since
                st, txt = p.req("GET", q, headers=auth(tok))
            if st == 404:
                st = 200                     # a 0.74.1 panel: no preflight
            if st != 200:
                print("whmcast: %s refuses %s (%d B): %s %s" % (host, name, size, st or "no reply",
                                                                txt))
                if st == 401:
                    print("         " + TOKEN_HELP)
                bad += 1
                continue
            with open(f, "rb") as fh:
                st, txt = p.req("PUT", "/media/" + urllib.parse.quote(name, safe=""), body=fh,
                                headers=dict(auth(tok), **{"Content-Length": str(size)}))
            print("whmcast: %s <- %s (%d B): %s %s" % (host, name, size, st or "no reply", txt))
            if st != 201:
                bad += 1
    return 1 if bad else 0


def main():
    global WHOLE, CLOCK, LEAD_MS, PAGE_LEAD_MS, ADAPT, QMIN, STREAM, VOLUME, SPREAD
    ap = argparse.ArgumentParser(description="live-cast, serve the cast page, upload (docs/MEDIA.md)")
    ap.add_argument("--host", default="one.local", help="panel (comma list for --upload)")
    ap.add_argument("--size", default="128x64")
    ap.add_argument("--fps", type=float, default=10)
    ap.add_argument("--file", help="cast this video/GIF (ffmpeg)")
    ap.add_argument("--serve", type=int, metavar="PORT", help="serve the cast page on localhost")
    ap.add_argument("--upload", nargs="+", metavar="FILE", help="PUT .whm/.mp3 files")
    ap.add_argument("--token", help="the panel's write token ('http token'; default $WHM_TOKEN, "
                    "else asked over ssh)")
    ap.add_argument("--ssh", metavar="TARGET", help="ssh target for the token (default: the host)")
    ap.add_argument("--codec", choices=("jpeg", "rle"), default="jpeg",
                    help="live frames: jpeg (default; needs Pillow) or rle (lossless, ~10 x larger)")
    ap.add_argument("--quality", type=int, default=90, help="JPEG quality 1..100 (default 90)")
    ap.add_argument("--sound", choices=("on", "off"), default="on",
                    help="(--file) the file's sound to the panels, Opus (default on; needs ffmpeg "
                         "with libopus and a 0.76.0-rc4+ fleet)")
    ap.add_argument("--volume", type=int, default=100, metavar="0-100",
                    help="(rc12, --file) the cast's volume, as the page's slider: the file's sound "
                         "scaled before it is encoded (default 100: as it is). The panels' own "
                         "speaker level ('mp3 fleet vol', the page's 'panel speakers: max') is the "
                         "ceiling over it")
    ap.add_argument("--media-dir", metavar="FOLDER",
                    help="(rc14, --serve) a folder whose films whmcast reads from the disk itself: "
                         "the page lists them, and one still downloading plays as it arrives (a "
                         "browser cannot read a file that is still being written). The page sees "
                         "the folder's film names and what whmcast makes of the one picked - "
                         "nothing else of the disk")
    ap.add_argument("--spread", action="store_true",
                    help="(rc14, --file) the stereo across the panels: each panel its own mix by its "
                         "place in the strip - the left end the left channel, the right end the "
                         "right, the middle both (what every panel plays without this); the page "
                         "has a box for it")
    ap.add_argument("--sound-kbps", type=int, choices=(128, 160), default=128,
                    help="the sound's Opus bitrate (default 128)")
    ap.add_argument("--relay", action="store_true",
                    help="(rc7) send only to --host and let it send the frames on (before rc7's "
                         "way); by default every panel is sent to directly")
    ap.add_argument("--whole", action="store_true",
                    help="(rc8) on the direct lane, send every panel the whole frame (rc7's way); "
                         "by default each panel gets only its own strip")
    ap.add_argument("--clock", choices=("sender", "ingest"), default="sender",
                    help="(rc9) who stamps the frames' dues: sender (this computer, on the fleet's "
                         "clock - the default with a 0.76.0-rc9 fleet) or ingest (--host, rc8's way)")
    ap.add_argument("--lead", type=int, default=0, metavar="MS",
                    help="(rc9) stamped: how long before its due a frame is sent, 200..%d ms "
                         "(rc10: by default as far as the panels' ring holds at the fps, at most "
                         "%d - 1300 at 20 fps, 1000 at 30; the page's through --serve %d); never "
                         "more than the ring holds" % (LEAD_MAX_MS, LEAD_CAP_MS, PAGE_LEAD_MS))
    ap.add_argument("--adapt", choices=("on", "off"), default="on",
                    help="(rc9) stamped: each panel's JPEG quality follows its link (default on; "
                         "--quality is the most it goes to)")
    ap.add_argument("--qmin", type=int, default=35, help="(rc9) the least quality --adapt goes to")
    ap.add_argument("--transport", choices=("stream", "request"), default="stream",
                    help="(rc11) stamped: stream - one upload a panel, its frames and sound "
                         "record after record, no reply waited for (the default with a "
                         "0.76.0-rc11 fleet); request - a request a frame, rc10's way")
    ap.add_argument("--log", metavar="CSV", help="(rc9) a row for every frame and bundle to every "
                    "panel: its quality, size, upload, the due left, TCP's round trip")
    a = ap.parse_args()
    if not 0 <= a.volume <= 100:
        ap.error("--volume is 0..100")
    VOLUME = a.volume
    SPREAD = a.spread
    WHOLE = a.whole
    CLOCK = a.clock
    ADAPT = a.adapt == "on"
    STREAM = a.transport == "stream"
    if a.lead:
        if not 200 <= a.lead <= LEAD_MAX_MS:
            ap.error("--lead must be 200..%d" % LEAD_MAX_MS)
        LEAD_MS = PAGE_LEAD_MS = a.lead
    if not 1 <= a.qmin <= 100:
        ap.error("--qmin must be 1..100")
    QMIN = a.qmin
    if a.log:
        log_open(a.log)
    if not 1 <= a.quality <= 100:
        ap.error("--quality must be 1..100")
    tokens = Tokens(a.token, a.ssh)
    hosts = [h.strip() for h in a.host.split(",") if h.strip()]
    if not hosts:
        ap.error("--host")
    if a.upload:
        for f in a.upload:
            if not os.path.isfile(f):
                ap.error("no such file: %s" % f)
        sys.exit(upload(hosts, a.upload, tokens))
    if len(hosts) != 1:
        ap.error("cast and serve take one --host (the ingest: the fleet's clock)")
    if a.serve:
        sys.exit(serve(hosts[0], a.serve, tokens, not a.relay, a.media_dir))
    w, h = parse_size(a.size)
    fps = a.fps
    if not 0 < fps:
        ap.error("--fps must be > 0")
    if fps > MAX_FPS:
        print("whmcast: --fps %g clamped to %d (the panels' ring is sized for it)" % (fps, MAX_FPS))
        fps = MAX_FPS
    if a.codec == "jpeg":
        need_pillow("--codec jpeg (the default; --codec rle does without)")
    if a.file:
        if not os.path.exists(a.file):
            ap.error("no such file: %s" % a.file)
        if not shutil.which("ffmpeg"):
            sys.exit("whmcast: --file needs ffmpeg on PATH (apt install ffmpeg / brew install ffmpeg)")
        snd = None
        if a.sound == "on":
            enc = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True,
                                 text=True).stdout
            if "libopus" in enc:
                snd = (a.file, a.sound_kbps)
            else:
                print("whmcast: this ffmpeg has no libopus - casting without the sound "
                      "(a full ffmpeg build has it)")
        sys.exit(cast(hosts[0], frames_raw(a.file, w, h, fps), w, h, fps, tokens, a.codec,
                      a.quality, snd, not a.relay))
    sys.exit(cast(hosts[0], screen_frames(w, h), w, h, fps, tokens, a.codec, a.quality,
                  None, not a.relay))


if __name__ == "__main__":
    main()
