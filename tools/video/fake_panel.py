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
        self.delay = 0.0            # (rc9) seconds every frame upload takes (a slow link)
        self.ring = None            # (rc10) (slots, ahead ms) GET /stream/clock says (None: rc9)
        self.peers = []
        self.queries = []           # ("frame"|"sound", {query})
        self.old = False
        self.walk_page = walk_page  # (rc7) the firmware's /walk page
        self.walks = []             # (rc7) (verb, token ok) per /walk/<verb>
        self.frames = []            # (w, h, pts, ok, enc, bytes)
        self.sound = []             # (rc4) (sid, s, pts_us, n, skip, [packets], t)
        self.sound_bad = 0          # (rc4) bundles refused (not n 20 ms packets)
        self.no_sound = False       # (rc4) answer /stream/audio as an older firmware: 404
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
                    return self.reply(200, "tsf %d\n%s" % (fake_tsf(), "slots %d\nahead %d\n" %
                                                           fp.ring if fp.ring else ""))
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

            def do_POST(self):
                u = urllib.parse.urlparse(self.path)
                q = dict(urllib.parse.parse_qsl(u.query))
                body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                if u.path == "/stream/audio" and not fp.no_sound:       # (rc4) the sound
                    if not self.tok_ok():
                        return self.reply(401, "token required - run 'http token' on the panel")
                    try:
                        sid, s0, pts, n = (int(q[k]) for k in ("sid", "s", "pts", "n"))
                        skip = int(q.get("skip", "0"))
                    except (KeyError, ValueError):
                        return self.reply(400, "sid, s, pts, n")
                    pk, i = [], 0
                    while i + 2 <= len(body) and len(pk) < 10:
                        ln = body[i] | body[i + 1] << 8
                        pk.append(body[i + 2:i + 2 + ln])
                        i += 2 + ln
                    if i != len(body) or len(pk) != n or any(len(x) < 1 or len(x) > 1275 or
                                                             opus_samples(x) != 960 for x in pk):
                        with fp.lock:
                            fp.sound_bad += 1
                        return self.reply(400, "the body is not n Opus packets of 20 ms at 48 kHz")
                    import time
                    if fp.clock and q.get("due"):                       # (rc10) its lead here
                        q["_left"] = (int(q["due"]) - fake_tsf()) // 1000
                    with fp.lock:
                        fp.sound.append((sid, s0, pts, n, skip, pk, time.time()))
                        fp.queries.append(("sound", q))
                    if not fp.old and q.get("due"):                       # (rc7) a member
                        left = (int(q["due"]) - fake_tsf()) // 1000 if fp.clock else 390
                        if fp.clock and left < 0:                         # (rc9) as the panel
                            return self.reply(503, "late: this sound is due in %+d ms" % left)
                        return self.reply(200, "ok sound %d packets, due %+d ms; here: playing; "
                                          "direct, via %s" % (n, left, q.get("via", "")))
                    if not fp.old and q.get("direct") == "1":             # (rc7) the ingest
                        return self.reply(200, "ok sound %d packets, due +400 ms; here: playing; "
                                          "tsf %d, direct: nothing sent on" % (n, 10 ** 12 + pts))
                    return self.reply(200, "ok sound %d packets, due +400 ms; here: playing; sent on" % n)
                if u.path != "/stream/frame":
                    return self.reply(404, "no")
                if not self.tok_ok():
                    return self.reply(401, "token required - run 'http token' on the panel")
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
                if stall or fp.delay:
                    import time
                    time.sleep(stall + fp.delay)
                if code:
                    return self.reply(code[0], code[1])
                if not ok:
                    return self.reply(400, "the body is not %s of exactly w x h pixels" %
                                      ("a baseline JPEG" if enc == "jpeg" else "RLE"))
                if not fp.old and q.get("due"):                           # (rc7) a member
                    left = (int(q["due"]) - fake_tsf()) // 1000 if fp.clock else 390
                    if fp.clock and left < 0:                             # (rc9) as the panel
                        return self.reply(503, "late: due %+d ms here" % left)
                    return self.reply(200, "ok seq %s, due %+d ms, %s %d B queued; direct, via %s" %
                                      (q.get("seq"), left, enc, len(body), q.get("via", "")))
                if not fp.old and q.get("direct") == "1":                 # (rc7) the ingest
                    return self.reply(200, "ok seq %d, due +400 ms, tsf %d, %s %d B queued; direct: "
                                      "nothing sent on" % (k + 1, 10 ** 12 + 1000 * int(q.get("pts", 0)),
                                                           enc, len(body)))
                self.reply(200, "ok seq %d, due +400 ms, %s %d B queued; last fan-out: unicast "
                           "x1, %d ms, due %+d ms" % (k + 1, enc, len(body),
                                                     420 if fp.late else 3,
                                                     -20 if fp.late else 396))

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
            def handle_error(self, request, client_address):
                import sys
                if isinstance(sys.exc_info()[1], (ConnectionError, TimeoutError)):
                    return              # a page reloaded mid-request: not a fault
                super().handle_error(request, client_address)

        self.srv = S(("127.0.0.1", port), H)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def stats(self):
        with self.lock:
            return {"frames": len(self.frames), "ok": sum(1 for f in self.frames if f[3]),
                    "sound": len(self.sound), "sound_bad": self.sound_bad}

    def close(self):
        self.srv.shutdown()
