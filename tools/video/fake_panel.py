#!/usr/bin/env python3
"""A localhost stand-in for one panel's HTTP surface, for the host-tool and
page tests (tools/video/tools_test.py, browser_test.py). It is NOT the
firmware: the firmware's own handlers are exercised by the C harness. It
serves a given /live page, decodes every POST /stream/frame with an
independent decoder of the documented RLE (docs/MEDIA.md), and stores
PUT /media/<name> while its upload window is open. Scripted refusals and
stalls let the tests check that clients surface them."""
import http.server
import json
import threading
import urllib.parse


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


class FakePanel:
    def __init__(self, page=b"", port=0):
        self.page = page
        self.frames = []            # (w, h, pts, ok)
        self.uploads = {}
        self.window = False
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

            def do_GET(self):
                if self.path.startswith("/live"):
                    return self.reply(200, fp.page, "text/html")
                if self.path == "/stats":
                    return self.reply(200, json.dumps(fp.stats()), "application/json")
                self.reply(404, "no")

            def do_POST(self):
                u = urllib.parse.urlparse(self.path)
                q = dict(urllib.parse.parse_qsl(u.query))
                body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                if u.path != "/stream/frame":
                    return self.reply(404, "no")
                with fp.lock:
                    k = len(fp.frames)
                    w, h = int(q.get("w", 0)), int(q.get("h", 0))
                    ok = 1 <= w <= 512 and 1 <= h <= 64 and rle_decode(body, w, h) is not None
                    fp.frames.append((w, h, int(q.get("pts", -1)), ok))
                    code = fp.refuse.get(k)
                    stall = fp.stall.get(k, 0)
                if stall:
                    import time
                    time.sleep(stall)
                if code:
                    return self.reply(code[0], code[1])
                if not ok:
                    return self.reply(400, "the body is not RLE of exactly w x h pixels")
                self.reply(200, "ok seq %d, due +400 ms, unicast x1" % (k + 1))

            def do_PUT(self):
                n = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(n)
                name = urllib.parse.unquote(self.path[len("/media/"):])
                if not fp.window:
                    return self.reply(403, "upload window closed - run 'media recv' on this panel")
                fp.uploads[name] = body
                self.reply(201, "stored %s %d B" % (name, n))

        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), H)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def stats(self):
        with self.lock:
            return {"frames": len(self.frames), "ok": sum(1 for f in self.frames if f[3])}

    def close(self):
        self.srv.shutdown()
