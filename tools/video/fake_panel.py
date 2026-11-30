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


class FakePanel:
    def __init__(self, page=b"", port=0, walk_page=b""):
        self.page = page
        self.walk_page = walk_page  # (rc7) the firmware's /walk page
        self.walks = []             # (rc7) (verb, token ok) per /walk/<verb>
        self.frames = []            # (w, h, pts, ok, enc, bytes)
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
                    fp.frames.append((w, h, int(q.get("pts", -1)), ok, enc, len(body)))
                    if ok:
                        fp.last = (w, h, px)
                        fp.last_body = (enc, body)
                    code = fp.refuse.get(k)
                    stall = fp.stall.get(k, 0)
                if stall:
                    import time
                    time.sleep(stall)
                if code:
                    return self.reply(code[0], code[1])
                if not ok:
                    return self.reply(400, "the body is not %s of exactly w x h pixels" %
                                      ("a baseline JPEG" if enc == "jpeg" else "RLE"))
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
            return {"frames": len(self.frames), "ok": sum(1 for f in self.frames if f[3])}

    def close(self):
        self.srv.shutdown()
