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


class Panel:
    """One keep-alive HTTP connection to a panel, reopened on failure."""

    def __init__(self, host, timeout=5):
        self.host, self.timeout, self.c = host, timeout, None

    def req(self, method, path, body=None, headers=None):
        for attempt in (0, 1):
            try:
                if not self.c:
                    self.c = http.client.HTTPConnection(self.host, timeout=self.timeout)
                self.c.request(method, path, body=body, headers=headers or {})
                r = self.c.getresponse()
                return r.status, r.read().decode("utf-8", "replace").strip()
            except (OSError, http.client.HTTPException) as e:
                if self.c:
                    self.c.close()
                self.c = None
                if attempt or hasattr(body, "read"):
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
FRAMES_BEHIND = 2                 # a panel's frames waiting: then the oldest go
SOUND_BEHIND = 8                  # ...its bundles (1.3 s of sound at 160 ms)


class Member:
    """(rc7) one panel whmcast sends to itself: frames and sound, each on a
    connection and a thread of its own"""

    def __init__(self, name, addr, tok, fleet=None):
        self.name, self.addr, self.tok, self.fleet = name, addr, tok, fleet
        self.cv = threading.Condition()
        self.q = {"frame": collections.deque(), "sound": collections.deque()}
        self.n = {k: {"ok": 0, "late": 0, "bad": 0, "drop": 0} for k in self.q}
        self.last, self.dead, self.stop_ = "", "", False
        self.busy = 0                           # requests on the wire now
        self.th = [threading.Thread(target=self.run, args=(k,), daemon=True) for k in self.q]
        for t in self.th:
            t.start()

    def put(self, kind, path, body):
        with self.cv:
            if self.dead:
                return
            q = self.q[kind]
            while len(q) >= (FRAMES_BEHIND if kind == "frame" else SOUND_BEHIND):
                q.popleft()
                self.n[kind]["drop"] += 1
            q.append((path, body))
            self.cv.notify_all()

    def run(self, kind):
        p = Panel(self.addr)
        while True:
            with self.cv:
                while not self.q[kind] and not self.stop_:
                    self.cv.wait()
                if self.stop_ and not self.q[kind]:
                    return
                path, body = self.q[kind].popleft()
                self.busy += 1
            st, txt = p.req("POST", path, body=body, headers=auth(self.tok))
            back = ""
            with self.cv:
                self.busy -= 1
                self.cv.notify_all()
                if st == 200:
                    self.n[kind]["ok"] += 1
                    continue
                self.last = "HTTP %s %s" % (st or "-", txt)
                if st == 503 and txt.startswith("late"):
                    self.n[kind]["late"] += 1
                else:
                    self.n[kind]["bad"] += 1
                if (st in (400, 401, 404, 413) or
                        (st == 409 and txt.startswith("via names no panel"))) and not self.dead:
                    self.dead = back = "%s refused it: %s" % (self.name, self.last)
                    for k in self.q:
                        self.q[k].clear()
            if back and self.fleet:              # outside the lock: it takes the others'
                self.fleet.fail(back)

    def close(self, wait=2.0):
        end = time.monotonic() + wait
        with self.cv:
            while (any(self.q.values()) or self.busy) and time.monotonic() < end:
                self.cv.wait(0.05)
            self.stop_ = True
            self.cv.notify_all()

    def summary(self):
        f, s = self.n["frame"], self.n["sound"]
        out = "%s %d frames" % (self.name, f["ok"])
        for k, what in (("late", "late"), ("drop", "dropped behind"), ("bad", "refused")):
            if f[k]:
                out += ", %d %s" % (f[k], what)
        if s["ok"] or s["late"] or s["bad"] or s["drop"]:
            out += " and %d bundles%s" % (s["ok"], "".join(
                ", %d %s" % (s[k], w) for k, w in (("late", "late"), ("drop", "dropped behind"),
                                                    ("bad", "refused")) if s[k]))
        return out


class Fleet:
    """(rc7) who whmcast sends a cast to: the ingest (the clock) and, on the
    direct lane, every other panel itself"""

    def __init__(self, host, tok, want=True):
        self.host, self.tok, self.me, self.members = host, tok, "", []
        self.direct, self.why, self.fell = False, "", ""
        self.lk = threading.Lock()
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
            elif len(f) >= 3 and f[0] == "peer":
                peers.append((f[1], f[2]))
        if not VIA_OK.match(self.me):
            self.why = "the ingest's name %r cannot be carried on the lane" % self.me
            return
        if not peers:
            self.why = "%s knows no other panel to send to" % self.host
            return
        for name, addr in peers:
            st, txt = Panel(addr, timeout=3).req("GET", "/stream/peers", headers=auth(self.tok))
            if st != 200:
                self.why = ("%s (%s) %s - %s sends the frames on" % (
                    name, addr, "is before 0.76.0-rc7 (flash it)" if st == 404 else
                    "answered HTTP %s %s" % (st or "-", txt[:60]), self.host))
                return
        self.members = [Member(n, a, self.tok, self) for n, a in peers]
        self.direct = True

    def say(self):
        if self.direct:
            return "direct: %s stamps, whmcast sends to %s" % (
                self.me, ", ".join([self.me] + [m.name for m in self.members]))
        return "relayed (%s)" % self.why

    def path(self, path):
        return path + "&direct=1" if self.direct else path

    def fail(self, why):
        """a panel cannot take direct frames: the ingest sends them on again,
        to every panel, from the next one"""
        with self.lk:
            if not self.direct:
                return
            self.direct, self.why, self.fell = False, why, why
        print("whmcast: %s - from here %s sends the frames on (relayed)" % (why, self.host))
        for mb in self.members:
            with mb.cv:
                for k in mb.q:
                    mb.q[k].clear()
                mb.cv.notify_all()

    def frame(self, path, body, reply):
        m = DIRECT_FRAME.search(reply) if self.direct else None
        if m:
            q = "%s&due=%s&via=%s&seq=%s" % (path, m.group(2), self.me, m.group(1))
            for mb in self.members:
                mb.put("frame", q, body)

    def sound(self, path, body, reply):
        m = DIRECT_SOUND.search(reply) if self.direct else None
        if m:
            q = "%s&due=%s&via=%s" % (path, m.group(1), self.me)
            for mb in self.members:
                mb.put("sound", q, body)

    def close(self, wait=2.0):
        for mb in self.members:
            mb.close(wait)

    def summary(self):
        if not self.members:
            return ""
        return "; direct to " + ", ".join(mb.summary() for mb in self.members) + (
            "; then relayed (%s)" % self.fell if self.fell else "")


JPEG_SLACK = 2048                 # whm_media.h WHM_LIVE_JPEG_SLACK
LATE = re.compile(r"last fan-out: [^,]*, (\d+) ms, due ([+-]\d+) ms")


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


def ogg_opus(path, kbps):
    """(0.76.0-rc4) the file's sound as the panels take it: Opus, 48 kHz
    stereo, 20 ms packets (ffmpeg's libopus, as the page's encoder), read
    from an Ogg stream. Yields the pre-skip (OpusHead) first, then each
    packet; nothing if the file has no sound or ffmpeg cannot encode it."""
    p = subprocess.Popen(["ffmpeg", "-v", "error", "-i", path, "-vn", "-ac", "2", "-ar", "48000",
                          "-c:a", "libopus", "-b:a", "%dk" % kbps, "-frame_duration", "20",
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

    def summary(self):
        if self.skip is None and not self.sent:
            return "; sound: none (%s)" % self.last if self.last else ""
        return "; sound: %d bundles, %d taken, %d refused (%d late)%s" % (
            self.sent, self.ok, self.bad, self.late, " - " + self.last if self.last else "")


def cast(host, frames, w, h, fps, tokens, codec="jpeg", quality=90, sound=None, direct=True):
    tok = tokens.get(host)
    if not tok:
        return 1
    p = Panel(host)
    fleet = Fleet(host, tok, direct)            # (rc7) every panel, directly
    print("whmcast: the cast goes %s" % fleet.say())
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
        e, body = "rle", None
        if codec == "jpeg":
            body = jpeg(raw, w, h, quality)
            if len(body) <= w * h * 4 + JPEG_SLACK:
                e = "jpeg"
            else:                             # over the panel's bound: lossless
                body = None
        if body is None:
            body = rle(raw, w, h)
        path = "/stream/frame?w=%d&h=%d&pts=%d&e=%s" % (w, h, int(k * 1000 / fps), e)
        st, txt = p.req("POST", fleet.path(path), body=body, headers=auth(tok))
        sent += 1
        k += 1
        if st == 200:
            ok += 1
            streak = 0
            last = txt
            nbytes += len(body)
            fleet.frame(path, body, txt)        # (rc7) the others, directly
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


class Media:
    """--serve's /media/*: the files the page lends, their probe, their remux."""

    def __init__(self, port):
        self.port, self.lock, self.files = port, threading.Lock(), {}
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
        return cmd + ["-f", "matroska", "pipe:1"]


def serve(host, port, tokens, direct=True):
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

    def the_fleet(hd):
        """the fleet as it is now: asked again at a cast's start (nothing
        from the page for 10 s) - a panel may have come, gone or moved"""
        with flock:
            now = time.monotonic()
            if fleet[0] is None or now - fleet[1] > 10:
                if fleet[0]:
                    fleet[0].close(0.0)
                    if fleet[0].summary():       # what the cast before took
                        print("whmcast: the page's last cast%s" % fleet[0].summary())
                t = hd.get("Authorization", "")[7:].strip() or tok
                fleet[0] = Fleet(host, t, direct)
                print("whmcast: the page's cast goes %s" % fleet[0].say())
            fleet[1] = now
            return fleet[0]
    media = Media(port)               # (rc5) sound the browser cannot decode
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

        def do_GET(self):
            u = urllib.parse.urlparse(self.path)
            if u.path in ("/", "/live"):
                return self.reply(200, "text/html", page)
            if not u.path.startswith("/media/"):
                return self.reply(404, "text/plain", "only /live here")
            if not self.own():
                return self.reply(403, "text/plain", "whmcast --serve lends files only to its own page")
            q = dict(urllib.parse.parse_qsl(u.query))
            if u.path == "/media/hello":
                return self.jreply(200, {"ok": 1, "ffmpeg": media.ffmpeg, "opus": media.opus})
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
            if s0 >= f.size or e < s0:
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
                        n = min(MEDIA_CHUNK, e - nxt + 1)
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
            if u.path not in ("/stream/frame", "/stream/audio"):   # (rc4) the sound
                return self.reply(404, "text/plain", "only /stream/frame and /stream/audio here")
            hd = auth(tok)                   # the page's own token wins
            if self.headers.get("Authorization"):
                hd = {"Authorization": self.headers["Authorization"]}
            fl = the_fleet(hd)               # (rc7) the direct lane
            snd = u.path == "/stream/audio"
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
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    media.close_all()
    if fleet[0]:
        fleet[0].close()
        if fleet[0].summary():
            print("whmcast: the page's casts%s" % fleet[0].summary())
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
    ap.add_argument("--sound-kbps", type=int, choices=(128, 160), default=128,
                    help="the sound's Opus bitrate (default 128)")
    ap.add_argument("--relay", action="store_true",
                    help="(rc7) send only to --host and let it send the frames on (before rc7's "
                         "way); by default every panel is sent to directly")
    a = ap.parse_args()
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
        sys.exit(serve(hosts[0], a.serve, tokens, not a.relay))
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
