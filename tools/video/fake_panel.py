#!/usr/bin/env python3
"""A localhost stand-in for one panel's HTTP surface, for the host-tool and
page tests (tools/video/tools_test.py, browser_test.py). It is NOT the
firmware: the firmware's own handlers are exercised by the C harness. It
serves a given /live page, decodes every POST /stream/frame with an
independent decoder of the documented RLE (docs/MEDIA.md), or (0.76.0-rc3,
?e=jpeg) with Pillow's libjpeg-turbo - a baseline 4:4:4 or other JPEG of
exactly w x h, as the panels take - answers the upload preflight (GET
/upload) and stores PUT /media/<name> - all of it only with the write token
(0.74.2), as a header or ?t=. Scripted refusals and stalls let the tests
check that clients surface them; 'late' answers as a panel whose fan-out
went out after the frames' due."""
import http.server
import io
import json
import re
import threading
import urllib.parse

TOKEN = "0123456789abcdef01234567"
# the documented name rule (docs/MEDIA.md), written independently of the tools
NAME = re.compile(r'^(?![. ])[^/\\:*?"<>|\x00-\x1f\x7f]{1,59}(?<![ .])\.(?i:whm|mp3)$')


def rle_decode(b, w, h):
    """The documented RLE -> w*h*3 bytes, or None if it is not exactly that."""
    out = bytearray()
    i = 0
    for _ in range(h):
        x = 0
        while x < w:
            if i + 4 > len(b) or b[i] == 0 or b[i] > w - x:
                return None
            out += bytes(b[i + 1:i + 4]) * b[i]
            x += b[i]
            i += 4
    return bytes(out) if i == len(b) else None


def jpeg_decode(b, w, h):
    """A baseline JPEG of exactly w x h -> w*h*3 RGB bytes (Pillow), or None."""
    try:
        from PIL import Image
        im = Image.open(io.BytesIO(b))
        if im.format != "JPEG" or im.size != (w, h) or im.info.get("progressive"):
            return None
        return im.convert("RGB").tobytes()
    except Exception:
        return None


def opus_samples(p):
    """(0.76.0-rc4) one Opus packet's length in samples at 48 kHz, or -1 if
    its framing is invalid - RFC 6716 3.1-3.2, written from the RFC, apart
    from the firmware's check (main/whm_la_pkt.c) and libopus's parser"""
    if not p:
        return -1
    toc = p[0]
    cfg = toc >> 3
    if cfg >= 16:                              # CELT: 2.5 / 5 / 10 / 20 ms
        fs = (120, 240, 480, 960)[cfg & 3]
    elif cfg >= 12:                            # hybrid: 10 / 20 ms
        fs = (480, 960)[cfg & 1]
    else:                                      # SILK: 10 / 20 / 40 / 60 ms
        fs = (480, 960, 1920, 2880)[cfg & 3]
    n, i, code = len(p) - 1, 1, toc & 3

    def flen(i, n):
        if n < 1:
            return None, 0
        if p[i] < 252:
            return p[i], 1
        if n < 2:
            return None, 0
        return p[i] + 4 * p[i + 1], 2

    if code == 0:
        count, last = 1, n
    elif code == 1:
        if n % 2:
            return -1
        count, last = 2, n // 2
    elif code == 2:
        s, b = flen(i, n)
        if s is None or s > n - b:
            return -1
        count, last = 2, n - b - s
    else:
        if n < 1:
            return -1
        ch = p[i]
        i, n = i + 1, n - 1
        count = ch & 0x3F
        if count == 0 or fs * count > 5760:
            return -1
        if ch & 0x40:
            while True:
                if n <= 0:
                    return -1
                q = p[i]
                i, n = i + 1, n - 1
                n -= 254 if q == 255 else q
                if q != 255:
                    break
        if n < 0:
            return -1
        if ch & 0x80:
            last = n
            for _ in range(count - 1):
                s, b = flen(i, n)
                if s is None:
                    return -1
                n -= b
                if s > n:
                    return -1
                i += b
                last -= b + s
            if last < 0:
                return -1
        else:
            if n % count:
                return -1
            last = n // count
    return fs * count if last <= 1275 else -1


def build_opus_dec(dec):
    """(rc14) components/opus as a panel builds it, with tools/audio/
    opus_test.c, at the path dec: True if it built (cc on PATH)"""
    import os
    import subprocess
    root = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
    src, o = os.path.join(root, "main"), os.path.join(root, "components", "opus")
    cm = open(os.path.join(o, "CMakeLists.txt")).read()
    srcs = re.findall(r'"([^"]+\.c)"', cm[cm.index("SRCS"):cm.index("INCLUDE_DIRS")])
    cmd = ["cc", "-O2", "-w", "-DOPUS_BUILD", "-DFIXED_POINT", "-DDISABLE_FLOAT_API",
           "-DNONTHREADSAFE_PSEUDOSTACK", "-DENABLE_HARDENING", "-DCUSTOM_SUPPORT",
           '-DPACKAGE_VERSION="1.5.2"'] + ["-I" + os.path.join(o, d) for d in
                                          ("include", "whm", "celt", "silk", "src")] + \
          ["-I" + src, "-o", dec, os.path.join(root, "tools", "audio", "opus_test.c"),
           os.path.join(src, "whm_la_pkt.c")] + [os.path.join(o, x) for x in srcs] + ["-lm"]
    try:
        return subprocess.run(cmd, capture_output=True, text=True).returncode == 0
    except OSError:
        return False


def panel_pcm(dec, packets, skip=312):
    """the packets decoded by the panels' decoder (opus_test's raw mode: two
    channels): s16 stereo bytes, or b"" if it refused. The panel itself asks
    the decoder for ONE channel - the two mixed (docs/MEDIA.md, "The sound
    decoded as one channel": equal to their average to 48-73 dB) - which
    tone_amp takes as the average of the two slots here"""
    import os
    import subprocess
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        raw = os.path.join(d, "p.pk")
        with open(raw, "wb") as f:
            for pk in packets:
                f.write(bytes([len(pk) & 255, len(pk) >> 8]) + pk)
        r = subprocess.run([dec, "raw", raw, raw + ".s16", str(skip)], capture_output=True, text=True)
        return open(raw + ".s16", "rb").read() if r.returncode == 0 else b""


def tone_amp(pcm, f):
    """the amplitude of f Hz in what a panel's speaker gets of s16 stereo
    pcm - the two channels' average (Goertzel over a second, past the first
    half second): 0..32767"""
    import array
    import math
    a = array.array("h")
    a.frombytes(pcm[:len(pcm) // 4 * 4])
    x = [(l + r) / 2.0 for l, r in zip(a[0::2][24000:72000], a[1::2][24000:72000])]
    if len(x) < 4800:
        return 0.0
    w = 2 * math.cos(2 * math.pi * f / 48000)
    s1 = s2 = 0.0
    for v in x:
        s1, s2 = v + w * s1 - s2, s1
    return 2.0 * math.sqrt(max(0.0, s1 * s1 + s2 * s2 - w * s1 * s2)) / len(x)


def fake_tsf():
    """(rc9) the fake panels' shared show clock: one TSF for every fake
    panel in the process, as every panel on an AP shares the AP's"""
    import time
    return 10 ** 12 + int(time.monotonic() * 1e6)


class FakePanel:
    def __init__(self, page=b"", port=0, walk_page=b"", name="One"):
        self.page = page
        # (rc7) the direct lane: this panel's name, the peers it lists (name,
        # "host:port"), every stream POST's query as it came, and 'old': a
        # panel before rc7 (no /stream/peers, no direct)
        self.name = name
        self.strip = None           # (rc8) the columns it shows: 64 x strip (None: rc7)
        self.clock = False          # (rc9) GET /stream/clock: the shared TSF (False: rc8)
        self.tsf_off = 0            # (rc16) us: this panel's clock from the others' (another
                                    # access point's TSF)
        self.delay = 0.0            # (rc9) seconds every frame upload takes (a slow link)
        self.ring = None            # (rc10) (slots, ahead ms) GET /stream/clock says (None: rc9)
        # (rc11) THE STREAM: says "push 1" and takes POST /stream/push - records,
        # no reply a record; its lines (the counters) every 200 ms. stall[k]: the
        # lines are held that long from frame k on (a reply the air lost: the
        # frames go on); delay: every record is read that much later (a slow link)
        self.push = False
        self.streams = []           # a dict a stream: records, ended (why), lines
        self.push_break = set()     # frame indices at which its stream's connection drops
        self.rate = 0               # (rc11) a stream's records are read at this many bytes a
                                    #   second (a slow link: smaller frames get through)
        self.read_hold = {}         # (rc11) frame index -> seconds its stream is not read
                                    #   before that frame, once (a stall of the link itself)
        self.ends = []              # (rc11) the end records' TSF
        self.peers = []
        self.queries = []           # ("frame"|"sound", {query})
        self.old = False
        self.walk_page = walk_page  # (rc7) the firmware's /walk page
        self.walks = []             # (rc7) (verb, token ok) per /walk/<verb>
        self.frames = []            # (w, h, pts, ok, enc, bytes)
        self.sound = []             # (rc4) (sid, s, pts_us, n, skip, [packets], t)
        self.sound_bad = 0          # (rc4) bundles refused (not n 20 ms packets)
        self.no_sound = False       # (rc4) answer /stream/audio as an older firmware: 404
        # (rc12) /stream/volume: the panel's own speaker level ('mp3 vol'),
        # read (GET) and set (POST ?v=) with the token; None: a panel before
        # rc12 (404). vol_sets: every POST's (value, token ok); vol_fleet:
        # False answers "here" (the sync off: this panel alone)
        self.vol, self.vol_sets, self.vol_fleet = 70, [], True
        # (rc12) DEAF: while True this panel takes nothing and says nothing
        # (a stream's records are not read, its lines not written, a new
        # stream's or a request's answer waits) - a panel whose Wi-Fi went
        self.deaf = False
        self.last = None            # (rc2) the last good frame: (w, h, RGB bytes)
        self.last_body = None       # (rc3) and as it came: (enc, bytes)
        self.late = False           # (rc3) reply as a panel whose fan-out is late
        self.uploads = {}
        self.puts = 0               # PUT requests seen (bodies sent)
        self.preflights = 0
        self.full = False           # the card: 507 for any size
        self.token = TOKEN
        self.refuse = {}            # frame index -> (code, text)
        self.stall = {}             # frame index -> seconds
        self.lock = threading.Lock()
        fp = self

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            disable_nagle_algorithm = True  # (rc4) as the panels' stream lanes now

            def log_message(self, *a):
                pass

            def reply(self, code, body, ctype="text/plain"):
                b = body.encode() if isinstance(body, str) else body
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(b)))
                self.end_headers()
                self.wfile.write(b)

            def tok_ok(self):
                a = self.headers.get("Authorization", "")
                if a.lower().startswith("bearer "):
                    t = a[7:].strip()
                else:
                    q = dict(urllib.parse.parse_qsl(urllib.parse.urlparse(self.path).query))
                    t = q.get("t", "")
                return t.lower() == fp.token

            def refusal(self, name, size):
                if not self.tok_ok():
                    return 401, "token required - run 'http token' on the panel"
                if not NAME.match(name):
                    return 400, "name: 5..63 bytes ending .whm or .mp3"
                if size <= 0:
                    return 411, "Content-Length (the size)"
                if size > 64 * 1024 * 1024:
                    return 413, "over 64 MiB"
                if fp.full:
                    return 507, "the card is full for that size"
                return None

            def do_GET(self):
                u = urllib.parse.urlparse(self.path)
                if u.path == "/live":
                    return self.reply(200, fp.page, "text/html")
                if u.path == "/walk":
                    return self.reply(200, fp.walk_page, "text/html")
                if u.path.startswith("/walk/"):
                    ok = self.tok_ok()
                    with fp.lock:
                        fp.walks.append((u.path[6:], ok))
                    if not ok:
                        return self.reply(401, "token required - run 'http token' on the panel")
                    return self.reply(200, '{"ok":1}', "application/json")
                if u.path == "/stats":
                    return self.reply(200, json.dumps(fp.stats()), "application/json")
                if u.path == "/stream/clock" and fp.clock:          # (rc9) the TSF
                    if not self.tok_ok():
                        return self.reply(401, "token required - run 'http token' on the panel")
                    return self.reply(200, "tsf %d\n%s%s" % (
                        fake_tsf() + fp.tsf_off, "slots %d\nahead %d\n" % fp.ring if fp.ring else "",
                        "push 1\n" if fp.push else ""))
                if u.path == "/stream/volume" and fp.vol is not None:   # (rc12)
                    if not self.tok_ok():
                        return self.reply(401, "token required - run 'http token' on the panel")
                    return self.reply(200, "vol %d\n" % fp.vol)
                if u.path == "/stream/peers" and not fp.old:      # (rc7)
                    if not self.tok_ok():
                        return self.reply(401, "token required - run 'http token' on the panel")
                    return self.reply(200, "me %s\nfw 0.76.0-rc7\n%s%s" % (
                        fp.name, "strip %d\n" % fp.strip if fp.strip is not None else "",
                        "".join("peer %s %s 100\n" % pe for pe in fp.peers)))
                if u.path == "/upload":
                    q = dict(urllib.parse.parse_qsl(u.query))
                    fp.preflights += 1
                    try:
                        size = int(q.get("s", "0"))
                    except ValueError:
                        size = 0
                    r = self.refusal(q.get("n", ""), size)
                    return self.reply(*(r or (200, "ok - send the PUT")))
                self.reply(404, "no")

            def push_stream(self, q0):
                """(rc11) POST /stream/push: records until the end, its lines back"""
                import struct
                import time
                self.close_connection = True
                if not self.tok_ok():
                    return self.reply(401, "token required - run 'http token' on the panel")
                if not q0.get("via"):
                    return self.reply(400, "a stream takes via")
                while fp.deaf:                    # (rc12) no answer while deaf
                    time.sleep(0.05)
                st = {"records": 0, "ended": "", "lines": 0, "via": q0["via"]}
                with fp.lock:
                    fp.streams.append(st)
                c = dict.fromkeys(("seq", "f_ok", "f_dup", "f_late", "f_full", "f_bad", "f_other",
                                   "a_ok", "a_late", "a_bad"), 0)
                left, hold, last = [], 0.0, time.monotonic()
                self.wfile.write(("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: "
                                  "close\r\n\r\nwhm-push 1 %s strip %d\n" % (
                                      fp.name, fp.strip or 0)).encode())
                self.wfile.flush()

                def line(force=False):
                    nonlocal last, left
                    now = time.monotonic()
                    if fp.deaf or now < hold or (not force and now - last < 0.2):
                        return
                    self.wfile.write(("s %d f %d %d %d %d %d %d l %d %d %d a %d %d %d t %d\n" % (
                        c["seq"], c["f_ok"], c["f_dup"], c["f_late"], c["f_full"], c["f_bad"],
                        c["f_other"], len(left), min(left) if left else 0,
                        sum(left) // len(left) if left else 0, c["a_ok"], c["a_late"],
                        c["a_bad"], fake_tsf())).encode())
                    self.wfile.flush()
                    st["lines"] += 1
                    last, left = now, []
                try:
                    while True:
                        while fp.deaf:            # (rc12) nothing read while deaf
                            time.sleep(0.05)
                        h = self.rfile.read(32)
                        if len(h) < 32:
                            st["ended"] = "the sender closed"
                            break
                        mg, kind, fl, ln, due = struct.unpack_from("<2sBBIq", h)
                        if mg != b"WP" or fl or kind not in (0, 1, 2, 255) or ln > 131072:
                            st["ended"] = "not a record"
                            break
                        if fp.rate:               # a slow LINK: so many bytes a second,
                            body = b""            #   taken as they come
                            time.sleep(32.0 / fp.rate)
                            while len(body) < ln:
                                b = self.rfile.read(min(512, ln - len(body)))
                                if not b:
                                    break
                                body += b
                                time.sleep(len(b) / float(fp.rate))
                        else:
                            body = self.rfile.read(ln)
                        st["records"] += 1
                        if fp.delay:
                            time.sleep(fp.delay)
                        if kind == 255:
                            with fp.lock:
                                fp.ends.append(due)
                            st["ended"] = "the end"
                            break
                        if kind == 1:
                            with fp.lock:
                                hd = fp.read_hold.pop(len(fp.frames), 0)
                            if hd:
                                time.sleep(hd)
                            seq, pts, w, hh, x, e = struct.unpack_from("<IIHHHB", h, 16)
                            q = {"w": str(w), "h": str(hh), "pts": str(pts), "due": str(due),
                                 "e": "jpeg" if e == 1 else "rle", "via": q0["via"],
                                 "seq": str(seq), "_push": "1"}
                            if x != 0xFFFF:
                                q["x"] = str(x)
                            with fp.lock:
                                k = len(fp.frames)
                            code, txt = fp.take_frame(q, body, slow=False)
                            if k in fp.push_break:       # the connection drops: no line, no end
                                st["ended"] = "broke (the test)"
                                self.connection.close()
                                return
                            if fp.stall.get(k):   # its lines held: a reply the air lost
                                hold = time.monotonic() + fp.stall[k]
                            c["seq"] = seq
                            if code == 200:
                                c["f_ok"] += 1
                                left.append(q.get("_left", 0))
                            elif code == 503 and txt.startswith("late"):
                                c["f_late"] += 1
                                left.append(q.get("_left", 0))
                            else:
                                c["f_bad"] += 1
                        elif kind == 2:
                            sid, skip, n, s0 = struct.unpack_from("<IHHq", h, 16)
                            q = {"sid": str(sid), "s": str(s0), "pts": str(s0 * 1000000 // 48000),
                                 "n": str(n), "skip": str(skip), "due": str(due),
                                 "via": q0["via"], "_push": "1"}
                            code, txt = fp.take_sound(q, body)
                            c["a_ok" if code == 200 else "a_late" if code == 503 else "a_bad"] += 1
                        line()
                    hold = 0.0
                    line(force=True)
                    self.wfile.write(("end %s\n" % st["ended"]).encode())
                    self.wfile.flush()
                except OSError:
                    st["ended"] = st["ended"] or "the connection broke"

            def do_POST(self):
                u = urllib.parse.urlparse(self.path)
                q = dict(urllib.parse.parse_qsl(u.query))
                if u.path == "/stream/push" and fp.push:                # (rc11) the stream
                    return self.push_stream(q)
                body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                if u.path == "/stream/volume" and fp.vol is not None:   # (rc12)
                    ok = self.tok_ok()
                    with fp.lock:
                        fp.vol_sets.append((q.get("v"), ok))
                    if not ok:
                        return self.reply(401, "token required - run 'http token' on the panel")
                    if body or not (q.get("v") or "").isdigit() or int(q["v"]) > 100:
                        return self.reply(400, "POST /stream/volume?v=<0-100>, no body")
                    fp.vol = int(q["v"])
                    return self.reply(200, "vol %d %s\n" % (fp.vol, "fleet" if fp.vol_fleet else "here"))
                if u.path == "/stream/audio" and not fp.no_sound:       # (rc4) the sound
                    if not self.tok_ok():
                        return self.reply(401, "token required - run 'http token' on the panel")
                    return self.reply(*fp.take_sound(q, body))
                if u.path != "/stream/frame":
                    return self.reply(404, "no")
                if not self.tok_ok():
                    return self.reply(401, "token required - run 'http token' on the panel")
                import time
                while fp.deaf:                    # (rc12) no answer while deaf
                    time.sleep(0.05)
                self.reply(*fp.take_frame(q, body))

            def do_PUT(self):
                n = int(self.headers.get("Content-Length", "0"))
                fp.puts += 1
                body = self.rfile.read(n)
                name = urllib.parse.unquote(urllib.parse.urlparse(self.path).path[len("/media/"):])
                r = self.refusal(name, n)
                if r:
                    return self.reply(*r)
                fp.uploads[name] = body
                self.reply(201, "stored %s %d B" % (name, n))

        class S(http.server.ThreadingHTTPServer):
            def server_bind(self):
                # (rc11) a panel's TCP window is 11.5 KB (sdkconfig: LWIP_TCP_WND): what
                # it has not read stays with the sender. A socket of this computer
                # would take megabytes of a stream nobody reads
                import socket
                self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 5760)
                super().server_bind()

            def handle_error(self, request, client_address):
                import sys
                if isinstance(sys.exc_info()[1], (ConnectionError, TimeoutError)):
                    return              # a page reloaded mid-request: not a fault
                super().handle_error(request, client_address)

        self.srv = S(("127.0.0.1", port), H)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def take_sound(self, q, body):
        """a bundle, as POST /stream/audio takes it (or a stream's record):
        (code, text)"""
        import time
        fp = self
        try:
            sid, s0, pts, n = (int(q[k]) for k in ("sid", "s", "pts", "n"))
            skip = int(q.get("skip", "0"))
        except (KeyError, ValueError):
            return 400, "sid, s, pts, n"
        pk, i = [], 0
        while i + 2 <= len(body) and len(pk) < 10:
            ln = body[i] | body[i + 1] << 8
            pk.append(body[i + 2:i + 2 + ln])
            i += 2 + ln
        if i != len(body) or len(pk) != n or any(len(x) < 1 or len(x) > 1275 or
                                                 opus_samples(x) != 960 for x in pk):
            with fp.lock:
                fp.sound_bad += 1
            return 400, "the body is not n Opus packets of 20 ms at 48 kHz"
        if fp.clock and q.get("due"):                       # (rc10) its lead here
            q["_left"] = (int(q["due"]) - fake_tsf()) // 1000
        with fp.lock:
            fp.sound.append((sid, s0, pts, n, skip, pk, time.time()))
            fp.queries.append(("sound", q))
        if not fp.old and q.get("due"):                       # (rc7) a member
            left = (int(q["due"]) - fake_tsf()) // 1000 if fp.clock else 390
            if fp.clock and left < 0:                         # (rc9) as the panel
                return 503, "late: this sound is due in %+d ms" % left
            return 200, "ok sound %d packets, due %+d ms; here: playing; direct, via %s" % (
                n, left, q.get("via", ""))
        if not fp.old and q.get("direct") == "1":             # (rc7) the ingest
            return 200, "ok sound %d packets, due +400 ms; here: playing; tsf %d, direct: " \
                "nothing sent on" % (n, 10 ** 12 + pts)
        return 200, "ok sound %d packets, due +400 ms; here: playing; sent on" % n

    def take_frame(self, q, body, slow=True):
        """a frame, as POST /stream/frame takes it (or a stream's record):
        (code, text). slow: the reply waits out stall[k] and delay (a
        request's; a stream's lines are held by its own loop)"""
        import time
        fp = self
        with fp.lock:
            k = len(fp.frames)
            w, h = int(q.get("w", 0)), int(q.get("h", 0))
            enc = q.get("e", "rle")
            dec = jpeg_decode if enc == "jpeg" else rle_decode if enc == "rle" else None
            px = dec(body, w, h) if dec and 1 <= w <= 512 and 1 <= h <= 64 else None
            ok = px is not None
            if fp.clock and q.get("due"):                       # (rc10) its lead here
                q["_left"] = (int(q["due"]) - fake_tsf()) // 1000
            fp.frames.append((w, h, int(q.get("pts", -1)), ok, enc, len(body)))
            fp.queries.append(("frame", q))
            if ok:
                fp.last = (w, h, px)
                fp.last_body = (enc, body)
            code = fp.refuse.get(k)
            stall = fp.stall.get(k, 0)
        if slow and (stall or fp.delay):
            time.sleep(stall + fp.delay)
        if code:
            return code[0], code[1]
        if not ok:
            return 400, "the body is not %s of exactly w x h pixels" % (
                "a baseline JPEG" if enc == "jpeg" else "RLE")
        if not fp.old and q.get("due"):                           # (rc7) a member
            left = (int(q["due"]) - fake_tsf()) // 1000 if fp.clock else 390
            if fp.clock and left < 0:                             # (rc9) as the panel
                return 503, "late: due %+d ms here" % left
            return 200, "ok seq %s, due %+d ms, %s %d B queued; direct, via %s" % (
                q.get("seq"), left, enc, len(body), q.get("via", ""))
        if not fp.old and q.get("direct") == "1":                 # (rc7) the ingest
            return 200, "ok seq %d, due +400 ms, tsf %d, %s %d B queued; direct: nothing sent " \
                "on" % (k + 1, 10 ** 12 + 1000 * int(q.get("pts", 0)), enc, len(body))
        return 200, "ok seq %d, due +400 ms, %s %d B queued; last fan-out: unicast x1, %d ms, " \
            "due %+d ms" % (k + 1, enc, len(body), 420 if fp.late else 3, -20 if fp.late else 396)

    def stats(self):
        with self.lock:
            return {"frames": len(self.frames), "ok": sum(1 for f in self.frames if f[3]),
                    "sound": len(self.sound), "sound_bad": self.sound_bad}

    def close(self):
        self.srv.shutdown()
