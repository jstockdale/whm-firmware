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
clock (--sound off to leave it). Uploads ask the panel first (GET
/upload), so a refusal never costs the transfer. Exit 0 ok, 1 the panel
refused or the link failed, 2 bad arguments or a missing dependency.
"""
import argparse
import http.client
import io
import http.server
import os
import re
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
    """(0.76.0-rc4) the file's sound beside the frames: bundles of five 20 ms
    packets, each POSTed when its last sample is due on the cast's clock (as
    the page sends them), pts on the frames' clock - packet j at j * 20 ms -
    on a connection of its own."""

    def __init__(self, host, tok, path, kbps, t0):
        super().__init__(daemon=True)
        self.p, self.tok, self.t0 = Panel(host), tok, t0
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
        while not self.stop_.is_set():
            pk = []
            for x in self.src:
                pk.append(x)
                if len(pk) == 5:
                    break
            if not pk:
                return
            at = self.t0 + (j + len(pk)) * 0.020         # its last sample's time
            wait = at - time.monotonic()
            if wait > 0 and self.stop_.wait(wait):
                return
            body = b"".join(bytes([len(x) & 255, len(x) >> 8]) + x for x in pk)
            st, txt = self.p.req("POST", "/stream/audio?sid=%d&s=%d&pts=%d&n=%d&skip=%d" % (
                self.sid, j * 960, j * 20000, len(pk), self.skip), body=body, headers=auth(self.tok))
            self.sent += 1
            if st == 200:
                self.ok += 1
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


def cast(host, frames, w, h, fps, tokens, codec="jpeg", quality=90, sound=None):
    tok = tokens.get(host)
    if not tok:
        return 1
    p = Panel(host)
    t0 = time.monotonic()
    snd = None
    if sound:                                  # (path, kbps): the file's sound
        snd = Sound(host, tok, sound[0], sound[1], t0)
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
        st, txt = p.req("POST", "/stream/frame?w=%d&h=%d&pts=%d&e=%s" % (w, h, int(k * 1000 / fps), e),
                        body=body, headers=auth(tok))
        sent += 1
        k += 1
        if st == 200:
            ok += 1
            streak = 0
            last = txt
            nbytes += len(body)
            if ok % max(1, int(fps * 5)) == 1:
                print("whmcast: %d frames, %.1f KB a frame, %s" % (ok, nbytes / ok / 1024, txt))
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
            return 1
        streak += 1
        print("whmcast: frame %d not taken (%s) - %s" % (k - 1, "HTTP %d" % st if st else "no reply", txt))
        if streak >= 10:
            print("whmcast: giving up - 10 frames in a row failed")
            if snd:
                snd.stop_.set()
            return 1
    if snd:
        snd.stop_.set()
        snd.join(2)
    print("whmcast: done - %d sent, %d accepted, %d skipped (late)%s%s%s" %
          (sent, ok, skipped, ", %.1f KB a frame" % (nbytes / ok / 1024) if ok else "",
           "; last: " + last if last else "", snd.summary() if snd else ""))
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


def serve(host, port, tokens):
    tok = tokens.get(host)
    if not tok:
        return 1
    p = Panel(host)
    st, page = p.req("GET", "/live")
    if st != 200:
        print("whmcast: %s gave no /live page (%s %s)" % (host, st or "", page))
        return 1
    lock = threading.Lock()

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
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(b)))
            self.end_headers()
            self.wfile.write(b)

        def do_GET(self):
            if urllib.parse.urlparse(self.path).path in ("/", "/live"):
                self.reply(200, "text/html", page)
            else:
                self.reply(404, "text/plain", "only /live here")

        def do_POST(self):
            u = urllib.parse.urlparse(self.path)
            n = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(n)
            # ONLY ITS OWN PAGE (0.74.2 review #14): this server adds the token,
            # so any web page in the browser could POST frames through it. A
            # browser names the page's origin; it must be this server (and
            # the Host header must be it too - a rebound DNS name is not).
            mine = ("localhost:%d" % port, "127.0.0.1:%d" % port)
            org = self.headers.get("Origin")
            if self.headers.get("Host", "") not in mine or (
                    org is not None and org not in ["http://" + h for h in mine]):
                return self.reply(403, "text/plain",
                                  "whmcast --serve takes frames only from its own page")
            if u.path not in ("/stream/frame", "/stream/audio"):   # (rc4) the sound
                return self.reply(404, "text/plain", "only /stream/frame and /stream/audio here")
            hd = auth(tok)                   # the page's own token wins
            if self.headers.get("Authorization"):
                hd = {"Authorization": self.headers["Authorization"]}
            with lock:                       # one panel connection, in order
                code, txt = p.req("POST", self.path, body=body, headers=hd)
            self.reply(code or 502, "text/plain", txt if code else "panel unreachable: " + txt)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), H)
    print("whmcast: serving %s's cast page - open http://localhost:%d/live" % (host, port))
    print("         (frames and sound go to http://%s/stream/ with the token; Ctrl-C ends)" % host)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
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
        ap.error("cast and serve take one --host (the ingest panel fans out)")
    if a.serve:
        sys.exit(serve(hosts[0], a.serve, tokens))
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
                      a.quality, snd))
    sys.exit(cast(hosts[0], screen_frames(w, h), w, h, fps, tokens, a.codec, a.quality))


if __name__ == "__main__":
    main()
