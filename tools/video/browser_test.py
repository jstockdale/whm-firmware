#!/usr/bin/env python3
"""The panel's own /live page in headless Chromium (Playwright).

The page is the firmware's: k_live_page is cut from main/http_svc.c and
run through the C preprocessor, so its limits are the ones whm_media.h
compiles in. Served from http://one.local (not a secure context, as a
panel serves it) it must say why screen share and camera are missing and
point at 'whmcast.py --serve'; served by 'whmcast.py --serve' on
http://localhost (a secure context) the camera and screen-share paths must
reach the encoder and the frames the panel, through the forwarder.
Refusals must show on the page. (0.76.0-rc2) A source is previewed
until Start casting, and Stop and Start again work; the crop and zoom
(Fill, Fit, a drag, the wheel, the slider, 1 and 3 panels) decide the
frame the panel gets. (0.76.0-rc3) The page's JPEG encoder writes the
bytes libjpeg-turbo writes (Pillow, the same quality, 4:4:4) for any
size, quality and content; frames go as JPEG at quality 90 by default,
the slider sets the quality, 'lossless' sends RLE, the choice survives a
reload, and a late fan-out is reported. The write token (0.74.2): without it the
page shows the 401 and where to get one; '#t=<token>' in the URL fills the
field, leaves the address bar and survives a reload (localStorage); the
--serve forwarder adds its own. (0.76.0-rc4) The cast runs in a worker;
the sound: on plain http the page says it needs --serve and disables it;
via --serve a file's sound goes to the panel as Opus - 20 ms packets in
bundles, one stream, every sample counted, pts on the frames' clock, the
encoder's pre-skip said - and decoded (components/opus, as a panel decodes
it) it is the file's 440 Hz tone at its level; the page plays it here
delayed to meet the panels; 'on the panels' off stops it; a panel whose
firmware has no /stream/audio (404) turns it off, saying why. (0.76.0-rc5)
A film whose sound the browser cannot decode (DTS 5.1, AC-3): via --serve
the page says so, lends whmcast the file and plays its remux, and the
panel gets the film's tone at its level; the clock is the film's, a seek
lands where it should; an AAC film plays as it is; without ffmpeg the page
says that the browser decodes no sound from it.
usage (repo root): python3 tools/video/browser_test.py [srcdir] [tools_dir]
Exit 0 = pass; 1 = a check failed; 2 = a dependency is missing."""
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(HERE, "..", "..", "main")
TOOLS = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else os.path.join(HERE, "..")
try:
    from playwright.sync_api import sync_playwright
except ImportError:
    print("MISSING dependency: python playwright (pip install playwright; a Chromium for it)")
    sys.exit(2)
for t in ("cc", "ffmpeg"):
    if not shutil.which(t):
        print("MISSING dependency: %s" % t)
        sys.exit(2)
try:
    from PIL import Image
except ImportError:
    print("MISSING dependency: Pillow (pip install pillow) - the JPEG frames' reference")
    sys.exit(2)
import io
import random
sys.path.insert(0, HERE)
from fake_panel import FakePanel, panel_pcm, tone_amp  # noqa: E402

fails = 0


def check(cond, msg):
    global fails
    print(("  ok    " if cond else "  FAIL  ") + msg)
    if not cond:
        fails += 1


def live_page(src, name="k_live_page"):
    """k_live_page (or another page constant) exactly as the firmware
    compiles it."""
    c = open(os.path.join(src, "http_svc.c")).read()
    i = c.index("static const char %s[] =" % name)
    j, q = i, False                  # the declaration ends at the first ';'
    while True:                      # outside a string literal
        ch = c[j]
        if q and ch == "\\":
            j += 2
            continue
        if ch == '"':
            q = not q
        elif ch == ";" and not q:
            break
        j += 1
    j += 1
    pre = "".join(re.findall(r"^#define S_?\(x\).*\n", c[:i], re.M))
    with tempfile.TemporaryDirectory() as d:
        f = os.path.join(d, "page.c")
        open(f, "w").write('#include "whm_media.h"\n' + pre + c[i:j] + "\n")
        out = subprocess.run(["cc", "-E", "-P", "-I", src, "-I", os.path.join(HERE, "stubinc"), f],
                             capture_output=True, text=True, check=True).stdout
    body = out[out.index("%s[] =" % name) + len("%s[] =" % name):]
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', body)
    return "".join(bytes(p, "utf-8").decode("unicode_escape") for p in parts).encode()


def txt(pg, sel):
    """an element's text, or '' when this page has no such element"""
    e = pg.query_selector(sel)
    return e.inner_text() if e else ""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


page = live_page(SRC)
fp = FakePanel(page, walk_page=live_page(SRC, "WALK_PAGE"))
tmp = tempfile.mkdtemp()
clip = os.path.join(tmp, "clip.webm")
subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25",
                "-t", "3", "-c:v", "libvpx", "-y", clip], check=True)
split = os.path.join(tmp, "split.png")            # (rc2) red | blue, 400 x 200
subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=c=red:s=200x200", "-f", "lavfi",
                "-i", "color=c=blue:s=200x200", "-filter_complex", "hstack,format=rgb24",
                "-frames:v", "1", "-y", split], check=True)
# (rc4) the sound's clip - a 440 Hz tone at 0.3 - and the panels' decoder
clipa = os.path.join(tmp, "clipa.webm")
subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25", "-f", "lavfi",
                "-i", "sine=f=440:sample_rate=48000", "-af", "volume=0.6,aformat=channel_layouts=stereo",
                "-t", "6", "-c:v", "libvpx", "-c:a", "libopus", "-b:a", "192k", "-y", clipa], check=True)
ROOT = os.path.abspath(os.path.join(SRC, ".."))
dec = os.path.join(tmp, "opusdec")
OPUS_DEC = dec                    # (rc14) 'dec' is a result's name further down


def build_dec():
    """components/opus as a panel builds it, with tools/audio/opus_test.c"""
    cm = open(os.path.join(ROOT, "components", "opus", "CMakeLists.txt")).read()
    srcs = re.findall(r'"([^"]+\.c)"', cm[cm.index("SRCS"):cm.index("INCLUDE_DIRS")])
    o = os.path.join(ROOT, "components", "opus")
    cmd = ["cc", "-O2", "-w", "-DOPUS_BUILD", "-DFIXED_POINT", "-DDISABLE_FLOAT_API",
           "-DNONTHREADSAFE_PSEUDOSTACK", "-DENABLE_HARDENING", "-DCUSTOM_SUPPORT",
           '-DPACKAGE_VERSION="1.5.2"'] + ["-I" + os.path.join(o, d) for d in
                                          ("include", "whm", "celt", "silk", "src")] + \
          ["-I" + SRC, "-o", dec, os.path.join(ROOT, "tools", "audio", "opus_test.c"),
           os.path.join(SRC, "whm_la_pkt.c")] + [os.path.join(o, x) for x in srcs] + ["-lm"]
    return subprocess.run(cmd, capture_output=True, text=True).returncode == 0


def full_pack(snd):
    """(rc6) every bundle but the last fills the panel's two datagrams: its
    packets (u16 length each) pack, whole, into at most two of 1400 B
    (sync.c's WHM_LIVE_FRAG_PAY, packed as whole packets as the panel does)
    and the next bundle's first would not have fit too - or it holds 10"""
    def dgrams(pks):
        d, o = 1, 0
        for p in pks:
            ln = 2 + len(p)
            if o + ln > 1400 and o > 0:
                d, o = d + 1, 0
            o += ln
        return d
    return all(dgrams(x[5]) <= 2 and (len(x[5]) == 10 or dgrams(list(x[5]) + [snd[i + 1][5][0]]) > 2)
               for i, x in enumerate(snd[:-1]))


def tone(pcm):
    """(the strongest of 220/440/880/1000 Hz by Goertzel, the RMS) of s16 stereo"""
    import array
    import math
    a = array.array("h")
    a.frombytes(pcm[:len(pcm) // 4 * 4])
    x = a[0::2][48000 // 2:]                     # the left, past the first half second
    if len(x) < 4800:
        return 0, 0
    best, bp = 0, -1
    for f in (220, 440, 880, 1000):
        w = 2 * math.cos(2 * math.pi * f / 48000)
        s1 = s2 = 0.0
        for v in x[:48000]:
            s1, s2 = v + w * s1 - s2, s1
        p_ = s1 * s1 + s2 * s2 - w * s1 * s2
        if p_ > bp:
            best, bp = f, p_
    return best, math.sqrt(sum(v * v for v in x) / len(x))


have_dec = build_dec()
srv = None
try:
    args = ["--host-resolver-rules=MAP one.local 127.0.0.1", "--use-fake-device-for-media-stream",
            "--use-fake-ui-for-media-stream", "--auto-select-desktop-capture-source=Entire screen",
            "--autoplay-policy=no-user-gesture-required"]
    with sync_playwright() as pw:
        b = pw.chromium.launch(args=args)
        # ---- 1: as a panel serves it: http://one.local - no secure context
        pg = b.new_page()
        errs = []
        pg.on("pageerror", lambda e: errs.append(str(e)))
        pg.goto("http://one.local:%d/live" % fp.port)
        sec = pg.evaluate("window.isSecureContext")
        msg = txt(pg, "#sc")
        dis = pg.evaluate("[document.getElementById('bs').disabled, document.getElementById('bc').disabled]")
        print("  [1] http://one.local/live: secure=%s, message: %r" % (sec, msg[:110]))
        check(not sec and "secure context" in msg and "--serve" in msg and dis == [True, True],
              "plain http: the page says screen share/camera need a secure context, points at "
              "'whmcast.py --serve', and disables both buttons")
        snd = txt(pg, "#sn")
        sdis = pg.evaluate("['sp','sh','sbr'].map(i=>document.getElementById(i).disabled)")
        check("secure page" in snd and "--serve" in snd and sdis == [True, True, True],
              "(rc4) plain http: the sound is off, and the page says it needs --serve (%r)" % snd[:70])
        # (rc2) a source is picked first and previewed; Start sends
        n0 = fp.stats()["frames"]
        pg.set_input_files("#bf", clip)
        pg.wait_for_selector("#go:enabled", timeout=5000)
        time.sleep(0.8)
        check(fp.stats()["frames"] == n0 and txt(pg, "#go") == "Start casting",
              "(rc2) a file is previewed, not sent, until Start: %d frames before it" %
              (fp.stats()["frames"] - n0))
        pg.click("#go")
        time.sleep(1.5)
        er = txt(pg, "#er")
        check(fp.stats()["frames"] == n0 and "REFUSED HTTP 401" in er and "token" in er and
              txt(pg, "#go") == "Start casting",
              "no token: the frame is refused, the cast stops, and the page says so and where "
              "to get one: %r" % er[:90])
        pg.goto("http://one.local:%d/live#t=%s" % (fp.port, fp.token))
        tv = pg.evaluate("document.getElementById('it').value")
        url = pg.evaluate("location.href")
        check(tv == fp.token and "#" not in url, "'#t=<token>' fills the token field and leaves the "
              "address bar (%r)" % url)
        pg.goto("http://one.local:%d/live" % fp.port)
        tv = pg.evaluate("document.getElementById('it').value")
        check(tv == fp.token, "the token survives a reload (localStorage)")
        # ---- E (rc3): the page's JPEG encoder against libjpeg-turbo
        same = tot = 0
        diff = ""
        rnd = random.Random(76)
        for (w, h) in ((192, 64), (64, 64), (7, 9), (100, 37), (512, 64), (1, 1)):
            for kind in ("scene", "noise", "sat"):
                for q in (1, 50, 75, 90, 100):
                    if kind != "scene" and q not in (1, 90, 100):
                        continue
                    im = Image.new("RGB", (w, h))
                    pxs = im.load()
                    a = [rnd.uniform(-2, 2) for _ in range(6)]
                    for y in range(h):
                        for x in range(w):
                            if kind == "noise":
                                pxs[x, y] = (rnd.randrange(256), rnd.randrange(256), rnd.randrange(256))
                            elif kind == "sat":
                                pxs[x, y] = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 255),
                                             (0, 0, 0)][((x // 3) + (y // 2)) % 5]
                            else:
                                u, v = x / max(1, w - 1), y / max(1, h - 1)
                                pxs[x, y] = tuple(max(0, min(255, int(128 + 110 * (a[2 * c] * u - a[2 * c + 1] * v)
                                                                      + rnd.gauss(0, 6)))) for c in range(3))
                    ref = io.BytesIO()
                    im.save(ref, "JPEG", quality=q, subsampling=0)
                    rgba = list(im.convert("RGBA").tobytes())
                    got = bytes(pg.evaluate("([d,w,h,q])=>Array.from(jpegEnc(new Uint8ClampedArray(d),w,h,q,0))",
                                            [rgba, w, h, q]))
                    tot += 1
                    if got == ref.getvalue():
                        same += 1
                    elif not diff:
                        diff = " - first: %dx%d %s q%d, %d B vs %d B" % (w, h, kind, q, len(got),
                                                                         len(ref.getvalue()))
        check(same == tot, "(rc3) the page's JPEG encoder: %d of %d frames (sizes 1x1 to 512x64, "
              "quality 1-100, scenes, noise, saturated) the same bytes as libjpeg-turbo%s" %
              (same, tot, diff))
        n0 = fp.stats()["frames"]
        pg.set_input_files("#bf", clip)
        pg.wait_for_selector("#go:enabled", timeout=5000)
        pg.click("#go")
        time.sleep(2.5)
        st = txt(pg, "#st")
        n1 = fp.stats()
        check(n1["frames"] - n0 >= 10 and n1["ok"] == n1["frames"] and st.startswith("casting:"),
              "with the token the video-file path works there: %d frames, all valid (%r)" %
              (n1["frames"] - n0, st[:60]))
        encs = set(f[4] for f in fp.frames[n0:])
        jp = Image.open(io.BytesIO(fp.last_body[1])) if fp.last_body and fp.last_body[0] == "jpeg" else None
        check(encs == {"jpeg"} and jp is not None and all(x[1:3] == (1, 1) for x in jp.layer) and
              [round(v) for v in jp.quantization[0][:4]] == [3, 2, 2, 3] and "JPEG 90" in st,
              "(rc3) by default the frames are JPEG, quality 90, 4:4:4 (%s; %r)" % (encs, st[:80]))
        check(fp.last and fp.last[:2] == (192, 64), "(rc2) the default frame is the strip of "
              "three: %s" % (fp.last[:2] if fp.last else None,))
        pg.click("#go")
        time.sleep(0.4)
        n1 = fp.stats()["frames"]
        time.sleep(1.0)
        n2 = fp.stats()["frames"]
        check(n2 == n1 and txt(pg, "#go") == "Start casting" and "stopped" in txt(pg, "#st"),
              "(rc2) Stop: no frame after it (%d in 1 s), the button says Start casting" % (n2 - n1))
        pg.click("#go")
        time.sleep(1.0)
        check(fp.stats()["frames"] - n2 >= 5 and txt(pg, "#go") == "Stop casting",
              "(rc2) Start again: the frames go again (%d in 1 s) - no new pick of the file" %
              (fp.stats()["frames"] - n2))
        pg.fill("#ifps", "100")
        pg.dispatch_event("#ifps", "change")
        time.sleep(0.3)
        fps = pg.evaluate("document.getElementById('ifps').value")
        check(fps == "30", "the fps box is clamped to 30 (typed 100, now %s)" % fps)
        # (rc3) the picture: the quality, lossless, kept across a reload; a late fan-out

        def setq(v):
            pg.evaluate("(v=>{const q=document.getElementById('q');q.value=v;"
                        "q.dispatchEvent(new Event('input'));q.dispatchEvent(new Event('change'))})(%d)" % v)

        def mean_size(secs):
            time.sleep(0.4)
            k0 = len(fp.frames)
            time.sleep(secs)
            fs = fp.frames[k0:]
            return (sum(f[5] for f in fs) / len(fs) if fs else 0), set(f[4] for f in fs)
        setq(50)
        s50, e50 = mean_size(1.0)
        setq(100)
        s100, e100 = mean_size(1.0)
        check(e50 == e100 == {"jpeg"} and 0 < s50 < 0.7 * s100 and txt(pg, "#qv") == "100",
              "(rc3) the quality slider: JPEG at 50 is %.0f B a frame, at 100 %.0f B" % (s50, s100))
        pg.select_option("#enc", "rle")
        sr, er_ = mean_size(1.0)
        hid = pg.evaluate("document.getElementById('qr').classList.contains('hide')")
        check(er_ == {"rle"} and hid and "lossless" in txt(pg, "#st") and "~2 fps" in txt(pg, "#en"),
              "(rc3) 'lossless' sends RLE (%.0f B a frame), hides the quality and says what it costs"
              % sr)
        fp.late = True
        time.sleep(0.8)
        er = txt(pg, "#er")
        fp.late = False
        check("too late" in er and "use JPEG" in er, "(rc3) a late fan-out is reported on the page, "
              "with what to do: %r" % er[:90])
        time.sleep(0.5)
        check(txt(pg, "#er") == "", "(rc3) and cleared when the fan-out is on time again")
        pg.goto("http://one.local:%d/live" % fp.port)
        kept = pg.evaluate("[document.getElementById('enc').value,document.getElementById('q').value]")
        check(kept == ["rle", "100"], "(rc3) the picture survives a reload: %s" % kept)
        pg.select_option("#enc", "jpeg")
        setq(90)
        pg.set_input_files("#bf", clip)
        pg.wait_for_selector("#go:enabled", timeout=5000)
        pg.click("#go")
        time.sleep(1.0)
        k = len(fp.frames)
        fp.refuse = {k + 2: (413, "frame 99999 B > w*h*4 = 32768 B")}
        time.sleep(0.6)
        er = txt(pg, "#er")
        check("REFUSED HTTP 413" in er and "32768" in er and txt(pg, "#go") == "Start casting",
              "a refusal shows on the page, and stays, with its status and reason; a 413 stops "
              "the cast: %r" % er[:80])
        fp.refuse = {}
        # ---- C (rc2): the crop and zoom - an image, red on the left half,
        # blue on the right (400 x 200); the frames the panel gets
        pg.set_input_files("#bf", split)
        pg.wait_for_selector("#go:enabled", timeout=5000)
        pg.select_option("#pre", "64")
        time.sleep(0.3)
        pg.click("#bfill")
        pg.click("#go")

        def px(x, y):
            time.sleep(0.6)
            if not fp.last:
                return None
            w, h, b = fp.last
            i = (y * w + x) * 3
            return tuple(b[i:i + 3])

        def near(p, q):                 # ffmpeg's red is 253, its blue 254
            return p is not None and all(abs(u - v) <= 4 for u, v in zip(p, q))

        red, blue, blk = (255, 0, 0), (0, 0, 255), (0, 0, 0)
        a, c = px(8, 32), px(56, 32)
        check(fp.last[:2] == (64, 64) and near(a, red) and near(c, blue),
              "(rc2) 1 panel, Fill: the middle square of the picture - red left, blue right "
              "(%s, %s, %s)" % (fp.last[:2], a, c))
        pg.locator("#pv").scroll_into_view_if_needed()
        bb = pg.evaluate("(()=>{const r=document.getElementById('pv').getBoundingClientRect();"
                         "return [r.left,r.top,r.width,r.height]})()")
        cxp, cyp = bb[0] + bb[2] / 2, bb[1] + bb[3] / 2
        pg.mouse.move(cxp, cyp)
        pg.mouse.down()
        pg.mouse.move(bb[0] + 2, cyp, steps=6)
        pg.mouse.up()
        c = px(56, 32)
        check(near(c, red), "(rc2) the box dragged left: the left square, all red (%s; %s)" %
              (c, txt(pg, "#cr")))
        pg.click("#bfit")
        a, b2, c = px(32, 4), px(16, 32), px(48, 32)
        check(near(a, blk) and near(b2, red) and near(c, blue),
              "(rc2) Fit: the whole picture, black above and below (%s, %s, %s)" % (a, b2, c))
        cr0 = txt(pg, "#cr")
        pg.locator("#pv").scroll_into_view_if_needed()
        pg.mouse.move(cxp, cyp)
        pg.mouse.wheel(0, -600)
        time.sleep(0.3)
        cr1 = txt(pg, "#cr")
        w0 = int(re.search(r"box (\d+)", cr0).group(1)) if "box" in cr0 else 0
        w1 = int(re.search(r"box (\d+)", cr1).group(1)) if "box" in cr1 else 0
        check(0 < w1 < w0, "(rc2) the wheel zooms in: the box %d px wide, then %d" % (w0, w1))
        pg.select_option("#pre", "192")
        time.sleep(0.2)
        pg.click("#bfill")
        a, c = px(40, 32), px(150, 32)
        check(fp.last[:2] == (192, 64) and near(a, red) and near(c, blue),
              "(rc2) 3 panels, Fill: the picture's full width across the strip - red on the left "
              "half, blue on the right (%s, %s, %s)" % (fp.last[:2], a, c))
        pg.evaluate("document.getElementById('z').value=1000;"
                    "document.getElementById('z').dispatchEvent(new Event('input'))")
        cr2 = txt(pg, "#cr")
        w2 = int(re.search(r"box (\d+)", cr2).group(1)) if "box" in cr2 else 0
        check(w2 == 50, "(rc2) the zoom slider's end: 8 times in - the box 400/8 = 50 px wide "
              "(%r)" % cr2)
        pg.click("#go")
        pg.close()
        check(not errs, "no page errors (%s)" % errs[:2])
        # ---- W (rc7): the /walk page carries the write token - a fresh
        # browser (no token kept), then '#t=<token>', a reload, and /live's
        # field after it (one origin, one kept token)
        ctx = b.new_context()
        pg = ctx.new_page()
        errs = []
        pg.on("pageerror", lambda e: errs.append(str(e)))
        pg.goto("http://one.local:%d/walk" % fp.port)
        w0 = len(fp.walks)
        pg.click("text=jump")
        time.sleep(0.6)
        lt = txt(pg, "#lt")
        check(fp.walks[w0:] == [("jump", False)] and "REFUSED HTTP 401" in lt and "token" in lt,
              "/walk with no token: the press is refused, and the page says so and what to do: %r"
              % lt[:70])
        pg.goto("http://one.local:%d/walk#t=%s" % (fp.port, fp.token))
        tv = pg.evaluate("(document.getElementById('it')||{}).value")
        url = pg.evaluate("location.href")
        w0 = len(fp.walks)
        pg.click("text=jump")
        time.sleep(0.6)
        lt = txt(pg, "#lt")
        check(tv == fp.token and "#" not in url and fp.walks[w0:] == [("jump", True)] and
              lt.startswith("rt "), "'#t=<token>' fills the field, leaves the address bar, and "
              "the press goes with the token (%r)" % lt[:40])
        pg.goto("http://one.local:%d/walk" % fp.port)
        w0 = len(fp.walks)
        pg.click("text=right")
        time.sleep(0.6)
        check(fp.walks[w0:] == [("right", True)], "after a reload the press still carries it "
              "(localStorage)")
        pg.goto("http://one.local:%d/live" % fp.port)
        tv = pg.evaluate("document.getElementById('it').value")
        check(tv == fp.token, "/live finds the same token (one kept per panel)")
        check(not errs, "no /walk page errors (%s)" % errs[:2])
        ctx.close()
        # ---- 2: 'whmcast.py --serve' on localhost - a secure context
        port = free_port()
        srv = subprocess.Popen([sys.executable, "-I", os.path.join(TOOLS, "whmcast.py"), "--host",
                                "127.0.0.1:%d" % fp.port, "--serve", str(port), "--token", fp.token],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        up = False
        for _ in range(50):
            try:
                socket.create_connection(("127.0.0.1", port), 0.2).close()
                up = True
                break
            except OSError:
                if srv.poll() is not None:
                    break
                time.sleep(0.1)
        check(up, "'whmcast.py --serve %d' is serving%s" % (
            port, "" if up else ": " + (srv.stdout.read() if srv.poll() is not None else "")[-160:]))
        if not up:
            b.close()
            raise SystemExit(1)
        pg = b.new_page()
        errs = []
        pg.on("pageerror", lambda e: errs.append(str(e)))
        pg.goto("http://localhost:%d/live" % port)
        sec = pg.evaluate("window.isSecureContext")
        dis = pg.evaluate("[document.getElementById('bs').disabled, document.getElementById('bc').disabled]")
        check(sec and dis == [False, False], "via --serve: http://localhost is a secure context, "
              "both buttons live")
        for btn, what in (("#bc", "camera (fake device)"), ("#bs", "share screen")):
            pg.click(btn)
            pg.wait_for_selector("#go:enabled", timeout=5000)
            time.sleep(0.5)
            n0 = fp.stats()["frames"]
            pg.click("#go")
            time.sleep(2.5)
            st = txt(pg, "#st")
            n1 = fp.stats()
            new = n1["frames"] - n0
            check(new >= 10 and n1["ok"] == n1["frames"] and st.startswith("casting:"),
                  "%s reaches the encoder and, forwarded, the panel: %d frames, all valid (%r)" %
                  (what, new, st[:50]))
            print("    %s: %s" % (what, st[st.find("[here"):]))
            pg.click("#go")                 # (rc2) Stop casting
            time.sleep(0.3)
        # (rc4) THE SOUND: a file's tone, to the panel and here
        with fp.lock:
            fp.sound.clear()
        pg.set_input_files("#bf", clipa)
        pg.wait_for_selector("#go:enabled", timeout=5000)
        time.sleep(0.5)
        on = pg.evaluate("['sp','sh'].map(i=>document.getElementById(i).checked)")
        check(on == [True, True], "(rc4) via --serve the sound is on by default: to the panels, and here (%s)" % on)
        n0 = fp.stats()["frames"]
        pg.click("#go")
        time.sleep(4.0)
        dl = pg.evaluate("dly?dly.delayTime.value:-1")
        sn_ = txt(pg, "#sn")
        pg.click("#go")
        time.sleep(0.5)
        with fp.lock:
            snd = list(fp.sound)
            frs = list(fp.frames)
        fpts = [f[2] for f in frs[n0:] if f[3]]
        sids = {x[0] for x in snd}
        cont = all(snd[i + 1][1] == snd[i][1] + 960 * snd[i][3] for i in range(len(snd) - 1))
        steps = [(snd[i + 1][2] - snd[i][2]) / 1000.0 - 20.0 * snd[i][3] for i in range(len(snd) - 1)]
        jit = max((abs(x) for x in steps), default=99)
        skips = {x[4] for x in snd}
        print("    the sound: %d bundles, %d packets, sids %s, skip %s, pts step error <= %.1f ms; frames' "
              "pts %s..%s, sound's %s..%s ms; here: %s" % (
                  len(snd), sum(x[3] for x in snd), [hex(i) for i in sids], skips, jit,
                  fpts[:1], fpts[-1:], snd[0][2] // 1000 if snd else "-", snd[-1][2] // 1000 if snd else "-", sn_))
        npk = sum(x[3] for x in snd)
        check(npk >= 125 and len(sids) == 1 and cont and skips == {312} and fp.stats()["sound_bad"] == 0,
              "(rc4) the file's sound reaches the panel: %d packets of 20 ms Opus in %d bundles, one stream, "
              "every sample counted, the encoder's pre-skip (312) said" % (npk, len(snd)))
        check(len(snd) > 2 and full_pack(snd),
              "(rc6) every bundle fills the panel's two datagrams (1400 B of packets each) - the next packet "
              "would not have fit - or holds 10: %.1f packets a bundle" % (npk / max(1, len(snd))))
        check(snd and fpts and jit <= 25 and abs(snd[-1][2] / 1000.0 - fpts[-1]) < 600,
              "(rc4) its pts run on the frames' clock: each bundle 20 ms a packet after the last (within "
              "%.1f ms), the newest within 0.6 s of the newest frame's" % jit)
        if have_dec and snd:
            raw = os.path.join(tmp, "snd.pk")
            with open(raw, "wb") as f:
                for x in snd:
                    for pk in x[5]:
                        f.write(bytes([len(pk) & 255, len(pk) >> 8]) + pk)
            r = subprocess.run([dec, "raw", raw, raw + ".s16", "312"], capture_output=True, text=True)
            fq, rms = tone(open(raw + ".s16", "rb").read()) if r.returncode == 0 else (0, 0)
            ref = subprocess.run(["ffmpeg", "-v", "error", "-i", clipa, "-f", "s16le", "-ac", "2", "-ar", "48000",
                                  "-"], capture_output=True).stdout    # the file's own sound, its level
            want = tone(ref)[1]
            check(r.returncode == 0 and fq == 440 and abs(rms - want) < 0.25 * want,
                  "(rc4) decoded as a panel decodes it, it is the file's tone: %d Hz, RMS %.0f (the file's "
                  "%.0f) - %s" % (fq, rms, want, r.stdout.strip() or r.stderr.strip()[-80:]))
        else:
            check(False, "(rc4) the panels' decoder built here (cc, components/opus)")
        check(0.30 <= dl <= 0.60 and "delayed" in sn_,
              "(rc4) here, the sound is delayed to meet the panels': %.0f ms (the panel says due +400 ms) - %r"
              % (dl * 1000, sn_[:90]))
        # 'on the panels' off: no more bundles
        with fp.lock:
            fp.sound.clear()
        pg.evaluate("document.getElementById('sp').checked=false;document.getElementById('sp').dispatchEvent(new Event('change'))")
        pg.click("#go")
        time.sleep(2.0)
        nf = fp.stats()["frames"]
        pg.click("#go")
        time.sleep(0.3)
        with fp.lock:
            ns = len(fp.sound)
        check(ns == 0 and nf > n0, "(rc4) 'on the panels' off: the frames go (%d), the sound does not (%d)" % (nf - n0, ns))
        pg.evaluate("document.getElementById('sp').checked=true;document.getElementById('sp').dispatchEvent(new Event('change'))")
        # a panel without the sound (an older firmware: 404) - the page turns it off and says why
        fp.no_sound = True
        pg.click("#go")
        time.sleep(1.5)
        off = pg.evaluate("document.getElementById('sp').checked")
        why = txt(pg, "#sn")
        pg.click("#go")
        time.sleep(0.3)
        fp.no_sound = False
        check(not off and "firmware takes no sound" in why,
              "(rc4) a panel without /stream/audio (404): the page stops the sound and says why (%r)" % why[:80])
        # (the 404 above turned 'on the panels' off: on again, as a person would)
        pg.evaluate("document.getElementById('sp').checked=true;"
                    "document.getElementById('sp').dispatchEvent(new Event('change'))")
        # (0.76.0-rc12) THE VOLUME IS THE CAST'S: the slider scales what the
        # panels get (until rc12 only what played here) - at 50 the tone
        # reaches the panel at a quarter of its level (the slider's square)
        slide = ("(v=>{const e=document.getElementById('svol');e.value=v;"
                 "e.dispatchEvent(new Event('input'));e.dispatchEvent(new Event('change'))})(%d)")
        d0 = pg.evaluate("document.getElementById('svol').value")
        pg.evaluate(slide % 50)
        with fp.lock:
            fp.sound.clear()
        pg.click("#go")
        time.sleep(3.5)
        g50 = pg.evaluate("[vg?vg.gain.value:-1,gh?gh.gain.value:-1,document.getElementById('svolv').textContent]")
        pg.click("#go")
        time.sleep(0.5)
        with fp.lock:
            snd = list(fp.sound)
        pg.evaluate(slide % 100)             # as it was, and kept so (the films below)
        rms50 = 0
        if have_dec and snd:
            raw = os.path.join(tmp, "snd50.pk")
            with open(raw, "wb") as f:
                for x in snd[2:]:            # not the gain's 50 ms ramp at the start
                    for pk in x[5]:
                        f.write(bytes([len(pk) & 255, len(pk) >> 8]) + pk)
            r = subprocess.run([dec, "raw", raw, raw + ".s16", "312"], capture_output=True, text=True)
            fq50, rms50 = tone(open(raw + ".s16", "rb").read()) if r.returncode == 0 else (0, 0)
            check(fq50 == 440 and abs(rms50 - 0.25 * want) < 0.06 * want,
                  "(rc12) the volume slider is the cast's: at 50 the panel gets the tone at a quarter of "
                  "its level (the slider's square) - RMS %.0f of the file's %.0f (%.2f); until rc12 it "
                  "got all of it, whatever the slider said" % (rms50, want, rms50 / max(1.0, want)))
        else:
            check(False, "(rc12) the sound at half volume reached the panel and decodes (%d bundles)" % len(snd))
        check(d0 == "100" and abs(g50[0] - 0.25) < 0.01 and g50[1] == 1 and g50[2] == "50",
              "(rc12) ...one gain before the tap and the delay: the slider starts at 100 (the sound as "
              "it is), 50 is a gain of 0.25 for the panels and here alike, its number beside it (%s, %s)"
              % (d0, g50))
        # (rc12) THE PANELS' OWN SPEAKER LEVEL, the ceiling: shown as a
        # number, typed and Set - never a slider (the owner). The fake panel
        # has 70 saved; through --serve the token is whmcast's
        hv = pg.evaluate("[document.getElementById('hv').textContent,document.getElementById('hvi').value,"
                         "document.getElementById('hvi').type,document.getElementById('hvs').tagName]")
        row = pg.evaluate("document.getElementById('hv').parentElement.textContent")
        check(hv == ["70", "70", "number", "BUTTON"] and "panel speakers: max" in row and
              "ceiling" in row and "volume slider works under it" in row,
              "(rc12) the panels' own speaker level is on the page: 'panel speakers: max 70', a number "
              "field and a Set button, said to be the ceiling over the volume slider (%s; %r)" % (hv, row[:110]))
        n_set = len(fp.vol_sets)
        pg.fill("#hvi", "55")
        time.sleep(0.4)
        untouched = fp.vol == 70 and len(fp.vol_sets) == n_set     # typing alone sets nothing
        pg.click("#hvs")
        time.sleep(0.6)
        hv2 = [txt(pg, "#hv"), txt(pg, "#hvn")]
        check(untouched and fp.vol == 55 and fp.vol_sets[n_set:] == [("55", True)] and hv2[0] == "55" and
              "every panel" in hv2[1],
              "(rc12) ...typed and Set: nothing goes until Set; then POST /stream/volume?v=55 with the "
              "token, once, and the page shows the new level and that every panel took it (%s; sets %s)"
              % (hv2, [v for v, _ in fp.vol_sets[n_set:]]))
        pg.fill("#hvi", "150")
        pg.click("#hvs")
        time.sleep(0.4)
        bad = txt(pg, "#hvn")
        fp.vol_fleet = False
        pg.fill("#hvi", "60")
        pg.press("#hvi", "Enter")
        time.sleep(0.6)
        alone = txt(pg, "#hvn")
        fp.vol_fleet = True
        check("0 to 100" in bad and fp.vol == 60 and [v for v, _ in fp.vol_sets[n_set:]] == ["55", "60"] and
              "this panel only" in alone,
              "(rc12) ...150 is refused on the page (nothing sent: %r); Enter sets too; a panel whose sync "
              "is off sets itself alone, and the page says so (%r)" % (bad[:40], alone[:50]))
        fp.vol = None                        # a panel before rc12: 404
        pg.evaluate("hvAsk()")
        time.sleep(0.5)
        old = txt(pg, "#hvn")
        fp.vol = 70
        pg.evaluate("hvAsk()")
        time.sleep(0.5)
        check("before 0.76.0-rc12" in old and "mp3 fleet vol" in old and txt(pg, "#hv") == "70",
              "(rc12) ...a panel before rc12 (404): the page says so and names the console's way (%r)" % old[:80])
        # (rc5) FILMS WHOSE SOUND THE BROWSER CANNOT DECODE: whmcast converts it
        enc = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True, text=True).stdout
        films = ([("dts", "dca", "5.1", "mkv")] if " dca " in enc else []) + [("ac3", "ac3", "stereo", "mkv")]
        # (rc13) and an H.264 film in an MP4: the owner could not scrub one -
        # rc12's remux of it carried no length, and Chrome ran the playhead
        # from 0:00 after every seek (the picture frozen at the new place).
        # Here whmcast's remux says the length; section 4b: the page's own cure
        films.append(("ac3", "ac3", "stereo", "mp4"))
        for name, codec, lay, ext in films:
            film = os.path.join(tmp, "film_%s.%s" % (name, ext))
            subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25", "-f",
                            "lavfi", "-i", "sine=f=440:sample_rate=48000", "-af",
                            "volume=0.6,aformat=channel_layouts=%s" % lay, "-t", "12"] + (
                                ["-c:v", "libx264", "-pix_fmt", "yuv420p"] if ext == "mp4" else
                                ["-c:v", "libvpx-vp9"]) + [
                            "-g", "25", "-c:a", codec, "-strict", "-2", "-y", film], check=True)
            with fp.lock:
                fp.sound.clear()
            pg.set_input_files("#bf", film)
            pg.wait_for_selector("#go:enabled", timeout=8000)
            time.sleep(0.6)
            note, vs = txt(pg, "#fsn"), pg.evaluate("document.getElementById('v').src")
            pg.click("#go")
            time.sleep(4.0)
            ct = pg.evaluate("document.getElementById('v').currentTime")
            with fp.lock:
                snd = list(fp.sound)          # its level: before the seek's gap
            pg.evaluate("(()=>{const s=document.getElementById('seek');s.value=500;s.dispatchEvent(new Event('input'))})()")
            time.sleep(1.5)
            sk = pg.evaluate("[document.getElementById('v').src, document.getElementById('v').currentTime, "
                             "document.getElementById('tm').textContent]")
            pg.click("#go")
            time.sleep(0.3)
            check(name.upper() in note and "whmcast converts it" in note and "/media/play?" in vs,
                  "(rc5) a %s film via --serve: the page says the browser cannot decode its sound and plays "
                  "whmcast's remux (%r)" % (name.upper(), note[:90]))
            fq, rms, want = 0, 0, 1
            if have_dec and snd:
                raw = os.path.join(tmp, "film.pk")
                with open(raw, "wb") as f:
                    for x in snd:
                        for pk in x[5]:
                            f.write(bytes([len(pk) & 255, len(pk) >> 8]) + pk)
                r = subprocess.run([dec, "raw", raw, raw + ".s16", "312"], capture_output=True, text=True)
                fq, rms = tone(open(raw + ".s16", "rb").read()) if r.returncode == 0 else (0, 0)
                want = tone(subprocess.run(["ffmpeg", "-v", "error", "-i", film, "-af",       # downmixed in float,
                                            "aformat=sample_fmts=flt:channel_layouts=stereo",   # as a browser does
                                            "-f", "s16le", "-ar", "48000", "-"], capture_output=True).stdout)[1]
            check(sum(x[3] for x in snd) >= 125 and fq == 440 and abs(rms - want) < 0.15 * want,
                  "(rc5) ...and the panel gets the film's own sound: %d packets, %d Hz, RMS %.0f (the film's %.0f, "
                  "downmixed as a browser does)" % (sum(x[3] for x in snd), fq, rms, want))
            check(3.0 <= ct <= 5.5 and re.search(r"&t=6\.0\d\d&", sk[0]) and 6.0 <= sk[1] <= 8.5 and
                  sk[2].endswith("/ 0:12") and sk[2].startswith("0:0") and int(sk[2][3]) >= 6,
                  "(rc5) ...its clock is the film's (%s): %.1f s after 4 s; a seek to half restarts the remux "
                  "at 6 s and the playhead goes on from there (%.1f s 1.5 s later, %r)" % (
                      ext, ct, sk[1], sk[2]))
        aac = os.path.join(tmp, "film_aac.mkv")
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25", "-f", "lavfi",
                        "-i", "sine=f=440:sample_rate=48000", "-t", "4", "-c:v", "libvpx-vp9", "-c:a", "libopus",
                        "-y", aac], check=True)
        pg.set_input_files("#bf", aac)
        pg.wait_for_selector("#go:enabled", timeout=8000)
        time.sleep(3.0)
        check(pg.evaluate("document.getElementById('v').src").startswith("blob:") and not txt(pg, "#fsn"),
              "(rc5) a film the browser decodes (Opus): played as it is, nothing said")
        check(not errs, "no page errors (%s)" % errs[:2])
        # ---- 3: only its own page may push frames through it (review #14):
        # another site's page (Origin) or a rebound DNS name (Host) gets 403
        import urllib.request, urllib.error
        frame = bytes(64 * 64 * 3)
        for hdrs, what in (({"Origin": "http://evil.example"}, "another site's page"),
                           ({"Host": "rebound.example:%d" % port}, "a rebound DNS name")):
            n0 = fp.stats()["frames"]
            rq = urllib.request.Request("http://127.0.0.1:%d/stream/frame?w=64&h=64" % port,
                                        data=frame, method="POST", headers=hdrs)
            try:
                code = urllib.request.urlopen(rq, timeout=5).status
            except urllib.error.HTTPError as e:
                code = e.code
            except OSError:
                code = None
            check(code == 403 and fp.stats()["frames"] == n0,
                  "--serve refuses a frame from %s (got %s, panel saw %d)" %
                  (what, code, fp.stats()["frames"] - n0))
        # ---- 4: (rc5) --serve without ffmpeg: nothing converts, the page says why there is no sound
        port2 = free_port()
        srv2 = subprocess.Popen([sys.executable, "-I", os.path.join(TOOLS, "whmcast.py"), "--host",
                                 "127.0.0.1:%d" % fp.port, "--serve", str(port2), "--token", fp.token],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                env=dict(os.environ, PATH="/nonexistent"))
        try:
            for _ in range(50):
                try:
                    socket.create_connection(("127.0.0.1", port2), 0.2).close()
                    break
                except OSError:
                    time.sleep(0.1)
            pg2 = b.new_page()
            pg2.goto("http://localhost:%d/live" % port2)
            pg2.set_input_files("#bf", os.path.join(tmp, "film_%s.mkv" % films[0][0]))
            pg2.wait_for_selector("#go:enabled", timeout=8000)
            time.sleep(3.5)
            note = txt(pg2, "#fsn")
            check(pg2.evaluate("document.getElementById('v').src").startswith("blob:") and
                  "decodes no sound from this file" in note and "whmcast.py --serve converts" in note,
                  "(rc5) --serve without ffmpeg: the %s film plays as it is, and the page says the browser decodes "
                  "no sound from it (%r)" % (films[0][0].upper(), note[:80]))
            pg2.close()
        finally:
            srv2.terminate()
            srv2.wait()
        # ---- 4b: (0.76.0-rc13) THE CLOCK AT THE STREAM'S START, the page's own
        # cure: rc12's remux (no length in it: WHM_REMUX_NO_DURATION) of the
        # H.264 MP4 - after a seek the browser's clock runs from 0 with the
        # data at 6 s (shown first, the cure held off); the page puts the
        # clock at the first buffered time and the film plays on from there
        port2b = free_port()
        srv2b = subprocess.Popen([sys.executable, "-I", os.path.join(TOOLS, "whmcast.py"), "--host",
                                  "127.0.0.1:%d" % fp.port, "--serve", str(port2b), "--token", fp.token],
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                 env=dict(os.environ, WHM_REMUX_NO_DURATION="1"))
        try:
            for _ in range(50):
                try:
                    socket.create_connection(("127.0.0.1", port2b), 0.2).close()
                    break
                except OSError:
                    time.sleep(0.1)
            pg2 = b.new_page()
            pg2.goto("http://localhost:%d/live" % port2b)
            pg2.set_input_files("#bf", os.path.join(tmp, "film_ac3.mp4"))
            pg2.wait_for_selector("#go:enabled", timeout=8000)
            time.sleep(1.0)
            seek_half = ("(()=>{const s=document.getElementById('seek');s.value=500;"
                         "s.dispatchEvent(new Event('input'))})()")
            state = ("(()=>{const v=document.getElementById('v');return [v.currentTime,v.buffered.length?"
                     "v.buffered.start(0):-1,document.getElementById('tm').textContent,clkFix,v.duration===Infinity]})()")
            pg2.evaluate("clkFix=3")              # the cure held off: rc12's page
            pg2.evaluate(seek_half)
            time.sleep(0.25)
            pg2.evaluate("clkFix=3")              # (convSrc set it to 0 as the seek began)
            time.sleep(1.6)
            bad = pg2.evaluate(state)
            pg2.evaluate("(()=>{const s=document.getElementById('seek');s.value=0;"
                         "s.dispatchEvent(new Event('input'))})()")
            time.sleep(1.5)
            pg2.evaluate(seek_half)               # and with the cure
            time.sleep(1.9)
            good = pg2.evaluate(state)
            check(bad[4] and bad[0] < 3.0 and 5.5 <= bad[1] <= 6.1 and bad[2].startswith("0:0") and
                  int(bad[2][3]) < 3,
                  "(rc13) rc12's remux of an H.264 MP4 (no length in the stream), sought to 0:06, the page's "
                  "cure held off: the data is at %.1f s and the browser's clock runs from 0 (%.1f s, %r) - "
                  "the owner's 'the playhead still thinks it's starting from the beginning'" % (
                      bad[1], bad[0], bad[2]))
            check(good[4] and 6.0 <= good[0] <= 8.6 and 1 <= good[3] <= 3 and good[2].startswith("0:0") and
                  int(good[2][3]) >= 6,
                  "(rc13) ...and the page's cure: it puts the clock at the first buffered time (%d time(s)) "
                  "and the film plays on from the seek (%.1f s 1.7 s later, %r)" % (good[3], good[0], good[2]))
            pg2.close()
        finally:
            srv2b.terminate()
            srv2b.wait()
        # ---- 4c: (0.76.0-rc14) A FILM STILL DOWNLOADING, from the page: whmcast
        # --serve --media-dir lists the folder's films; the page picks the
        # one being written (a quarter there, the rest arriving over 12 s)
        # and plays whmcast's remux of it - on past what was there when it
        # began, to the panel too, saying how far the download has got
        mdir = os.path.join(tmp, "films")
        os.makedirs(mdir)
        long_ = os.path.join(tmp, "long.mkv")
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25", "-f",
                        "lavfi", "-i", "sine=f=440:sample_rate=48000", "-t", "24", "-c:v", "libx264", "-g",
                        "25", "-pix_fmt", "yuv420p", "-c:a", "ac3", "-y", long_], check=True)
        ldata = open(long_, "rb").read()
        gfile = open(os.path.join(mdir, "arriving.mkv"), "wb")
        gfile.write(ldata[:len(ldata) // 4])
        gfile.flush()

        def feed():
            off, n = len(ldata) // 4, max(1, int(len(ldata) * 0.75 / 120))
            while off < len(ldata):
                gfile.write(ldata[off:off + n])
                gfile.flush()
                off += n
                time.sleep(0.1)
            gfile.close()
        port2c = free_port()
        srv2c = subprocess.Popen([sys.executable, "-I", os.path.join(TOOLS, "whmcast.py"), "--host",
                                  "127.0.0.1:%d" % fp.port, "--serve", str(port2c), "--token", fp.token,
                                  "--media-dir", mdir], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 text=True)
        try:
            for _ in range(50):
                try:
                    socket.create_connection(("127.0.0.1", port2c), 0.2).close()
                    break
                except OSError:
                    time.sleep(0.1)
            pg2 = b.new_page()
            errs2 = []
            pg2.on("pageerror", lambda e: errs2.append(str(e)))
            pg2.goto("http://localhost:%d/live" % port2c)
            pg2.wait_for_selector("#dk:not(.hide)", timeout=5000)
            row = pg2.evaluate("[document.getElementById('dkn').textContent,"
                               "[...document.getElementById('dks').options].map(o=>o.textContent)]")
            threading.Thread(target=feed, daemon=True).start()
            n0 = fp.stats()["frames"]
            with fp.lock:
                fp.sound.clear()
            pg2.click("#dkp")
            pg2.wait_for_selector("#go:enabled", timeout=10000)
            note = txt(pg2, "#fsn")
            pg2.click("#go")
            time.sleep(3.0)
            tm_mid = txt(pg2, "#tm")
            pg2.evaluate("(()=>{const s=document.getElementById('seek');s.value=950;"
                         "s.dispatchEvent(new Event('input'))})()")     # beyond what is there: held inside it
            time.sleep(1.5)
            vs_seek = pg2.evaluate("document.getElementById('v').src")
            pg2.evaluate("(()=>{const s=document.getElementById('seek');s.value=0;"
                         "s.dispatchEvent(new Event('input'))})()")
            time.sleep(11.0)
            ct = pg2.evaluate("document.getElementById('v').currentTime")
            tm_end = txt(pg2, "#tm")
            pg2.click("#go")
            time.sleep(0.5)
            with fp.lock:
                npk = sum(x[3] for x in fp.sound)
            m = re.search(r"[?&]t=([\d.]+)", vs_seek)
            check(row[0] == "films" and len(row[1]) == 1 and row[1][0].startswith("arriving.mkv") and
                  "downloading" in row[1][0],
                  "(rc14) --media-dir on the page: the folder's name and its film, marked as downloading "
                  "(%r)" % (row,))
            check("Read from the disk by whmcast while it downloads" in note and "AC3" in note and
                  "converted to Opus" in note and "downloaded to about" in tm_mid and
                  fp.stats()["frames"] - n0 >= 60 and npk >= 300,
                  "(rc14) ...picked while a quarter of it is there: the page plays whmcast's remux and "
                  "casts it - %d frames and %d sound packets to the panel - and says how far the "
                  "download has got (%r; %r)" % (fp.stats()["frames"] - n0, npk, note[:70], tm_mid))
            check(m is not None and float(m.group(1)) < 21.0,
                  "(rc14) ...a seek to 95%% while less is there is held inside what has arrived "
                  "(the remux asked from %s s of 24, not 22.8)" % (m.group(1) if m else "?"))
            check(ct > 8.0 and "downloaded" not in tm_end and not errs2,
                  "(rc14) ...and it plays on past what was there when it began (a quarter: 6 s) - "
                  "%.1f s, 11 s after a seek back to the start; the download whole, the note gone (%r)" % (
                      ct, tm_end))
            pg2.close()
        finally:
            srv2c.terminate()
            srv2c.wait()
        # ---- 5: (0.76.0-rc7) THE DIRECT LANE via --serve: the page's frames
        # and sound go to One (the ingest, &direct=1) and from whmcast to Two
        # and Three themselves, due at One's tsf, via One, One's seq
        one = FakePanel(page, name="One")
        two, three = FakePanel(page, name="Two"), FakePanel(page, name="Three")
        one.peers = [("Two", "127.0.0.1:%d" % two.port), ("Three", "127.0.0.1:%d" % three.port)]
        for f in (two, three):
            f.token = one.token
        port3 = free_port()
        srv3 = subprocess.Popen([sys.executable, "-I", os.path.join(TOOLS, "whmcast.py"), "--host",
                                 "127.0.0.1:%d" % one.port, "--serve", str(port3), "--token", one.token],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        so3 = ""
        try:
            for _ in range(50):
                try:
                    socket.create_connection(("127.0.0.1", port3), 0.2).close()
                    break
                except OSError:
                    time.sleep(0.1)
            pg3 = b.new_page()
            errs3 = []
            pg3.on("pageerror", lambda e: errs3.append(str(e)))
            pg3.goto("http://localhost:%d/live" % port3)
            pg3.set_input_files("#bf", clipa)
            pg3.wait_for_selector("#go:enabled", timeout=5000)
            time.sleep(0.5)
            pg3.click("#go")
            time.sleep(4.0)
            pg3.click("#go")
            time.sleep(1.5)                 # the members' queues drain
            pg3.close()
        finally:
            srv3.terminate()
            try:
                so3 = srv3.communicate(timeout=10)[0]
            except subprocess.TimeoutExpired:
                srv3.kill()
        oq = [q for k, q in one.queries if k == "frame"]
        os3 = [q for k, q in one.queries if k == "sound"]
        good = len(oq) >= 20 and len(os3) >= 5 and all(q.get("direct") == "1" for q in oq + os3)
        why = "One: %d frames, %d bundles" % (len(oq), len(os3))
        for f in (two, three):
            fq = [q for k, q in f.queries if k == "frame"]
            fs = [q for k, q in f.queries if k == "sound"]
            seqs = {str(i + 1): q for i, q in enumerate(oq)}
            fr_ok = len(fq) >= len(oq) - 2 and all(
                q.get("via") == "One" and q.get("seq") in seqs and
                q.get("due") == str(10 ** 12 + 1000 * int(seqs[q.get("seq")].get("pts"))) and
                q.get("pts") == seqs[q.get("seq")].get("pts") and "direct" not in q for q in fq)
            sn_ok = len(fs) >= len(os3) - 1 and all(
                q.get("via") == "One" and "direct" not in q and
                any(a.get("s") == q.get("s") and q.get("due") == str(10 ** 12 + int(a.get("pts")))
                    for a in os3) for q in fs)
            good &= fr_ok and sn_ok and f.stats()["ok"] == f.stats()["frames"]
            why += "; %s: %d frames, %d bundles" % (f.name, len(fq), len(fs))
        check(good and not errs3 and "Traceback" not in so3,
              "(rc7) the page via --serve on a fleet that takes direct frames: One stamps (direct=1), "
              "whmcast sends Two and Three each frame and bundle itself, due at One's tsf, via One (%s)" % why)
        # (0.76.0-rc8) THE STRIPS: the panels say their columns; the page codes
        # each panel's 64 alone and sends them in one POST; whmcast gives each
        # panel its own - the ingest too - and the page says so
        for i, f in enumerate((one, two, three)):
            f.strip = i
            with f.lock:
                f.frames.clear(); f.sound.clear(); f.queries.clear()
        port4 = free_port()
        srv4 = subprocess.Popen([sys.executable, "-I", os.path.join(TOOLS, "whmcast.py"), "--host",
                                 "127.0.0.1:%d" % one.port, "--serve", str(port4), "--token", one.token],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        so4, stx = "", ""
        try:
            for _ in range(50):
                try:
                    socket.create_connection(("127.0.0.1", port4), 0.2).close()
                    break
                except OSError:
                    time.sleep(0.1)
            pg4 = b.new_page()
            errs4 = []
            pg4.on("pageerror", lambda e: errs4.append(str(e)))
            pg4.goto("http://localhost:%d/live" % port4)
            pg4.set_input_files("#bf", clipa)
            pg4.wait_for_selector("#go:enabled", timeout=5000)
            time.sleep(0.5)
            pg4.click("#go")
            time.sleep(3.0)
            stx = txt(pg4, "#st")
            pg4.click("#go")
            time.sleep(1.5)
            pg4.close()
        finally:
            srv4.terminate()
            try:
                so4 = srv4.communicate(timeout=10)[0]
            except subprocess.TimeoutExpired:
                srv4.kill()
        fq = {f.name: [q for k, q in f.queries if k == "frame"] for f in (one, two, three)}
        n1 = len(fq["One"])
        okq = n1 >= 15 and all(q.get("direct") == "1" and q.get("x") == "0" and q.get("w") == "64"
                               for q in fq["One"])
        for i, f in enumerate((two, three)):
            okq &= len(fq[f.name]) >= n1 - 2 and all(
                q.get("x") == str(64 * (i + 1)) and q.get("w") == "64" and q.get("via") == "One" and
                "due" in q and "direct" not in q for q in fq[f.name])
        dec = all(f.stats()["ok"] == f.stats()["frames"] for f in (one, two, three))
        check(okq and dec and "each panel its own strip" in stx and not errs4 and "Traceback" not in so4,
              "(rc8) strips via --serve: the page codes each panel's 64 columns alone; One gets its own "
              "(direct=1, x=0), Two and Three theirs (x=64, 128) with One's due - every one a valid "
              "frame of 64 x h; the page says so (%d, %d, %d frames; %r)" % (
                  n1, len(fq["Two"]), len(fq["Three"]), stx[:60]))
        # (0.76.0-rc9) THE SENDER KEEPS THE CLOCK, for the page too: every
        # panel answers GET /stream/clock - --serve stamps the page's frames
        # (and sound) on the fleet's clock and sends every panel, One too,
        # its strip with the due, via One and one seq; the page is answered
        # at once (it never waits for a panel)
        for i, f in enumerate((one, two, three)):
            f.strip, f.clock = i, True
            with f.lock:
                f.frames.clear(); f.sound.clear(); f.queries.clear()
        port5 = free_port()
        srv5 = subprocess.Popen([sys.executable, "-I", os.path.join(TOOLS, "whmcast.py"), "--host",
                                 "127.0.0.1:%d" % one.port, "--serve", str(port5), "--token", one.token],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        so5, st5, q5, snap5, sn5, spk = "", "", [], {}, {}, {}
        try:
            for _ in range(50):
                try:
                    socket.create_connection(("127.0.0.1", port5), 0.2).close()
                    break
                except OSError:
                    time.sleep(0.1)
            pg5 = b.new_page()
            errs5 = []
            pg5.on("pageerror", lambda e: errs5.append(str(e)))
            pg5.goto("http://localhost:%d/live" % port5)
            pg5.set_input_files("#bf", clipa)
            pg5.wait_for_selector("#go:enabled", timeout=5000)
            time.sleep(0.5)
            pg5.click("#go")
            time.sleep(3.0)
            st5 = txt(pg5, "#st")
            pg5.click("#go")
            time.sleep(1.5)
            snap5 = {}
            for f in (one, two, three):
                with f.lock:
                    snap5[f.name] = list(f.queries)
            # (0.76.0-rc12) THE PAGE KNOWS WHEN A PANEL STOPS: Two goes deaf
            # (its Wi-Fi) - whmcast still answers the page at once, and says
            # in its answer that Two has taken no frame; the page says so in
            # red; when Two is back the notice goes
            pg5.click("#go")
            time.sleep(2.5)
            q5 = [(txt(pg5, "#er"), txt(pg5, "#pill"))]
            two.deaf = True
            time.sleep(5.5)
            q5.append((txt(pg5, "#er"), txt(pg5, "#pill")))
            two.deaf = False
            for _ in range(60):                  # back: its stream opened again, or went on
                time.sleep(0.25)
                if not txt(pg5, "#er"):
                    break
            q5.append((txt(pg5, "#er"), txt(pg5, "#pill")))
            pg5.click("#go")
            time.sleep(1.0)
            # (0.76.0-rc14) THE STEREO ACROSS THE PANELS, from the page: the
            # box ticked, a coder a strip in the worker, each panel its own
            # one-channel stream by its place - 440 Hz (the clip's left) on
            # One alone, 880 Hz (its right) on Three alone, both at half on
            # Two, as every panel plays them with the box clear
            clip_lr = os.path.join(tmp, "clip_lr.webm")
            subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25", "-f",
                            "lavfi", "-i", "sine=f=440:sample_rate=48000", "-f", "lavfi", "-i",
                            "sine=f=880:sample_rate=48000", "-filter_complex",
                            "[1:a][2:a]join=inputs=2:channel_layout=stereo[a]", "-map", "0:v", "-map", "[a]",
                            "-t", "40", "-c:v", "libvpx", "-c:a", "libopus", "-b:a", "192k", "-y", clip_lr],
                           check=True)       # long: the film does not loop in a measured second
            pg5.set_input_files("#bf", clip_lr)
            pg5.wait_for_selector("#go:enabled", timeout=5000)
            time.sleep(0.5)
            for tick in (False, True):
                if tick:
                    pg5.check("#spx")
                for f in (one, two, three):
                    with f.lock:
                        f.sound.clear()
                pg5.click("#go")
                time.sleep(5.0)
                sn5[tick] = txt(pg5, "#sn")
                pg5.click("#go")
                time.sleep(1.2)
                for f in (one, two, three):
                    with f.lock:
                        sx = list(f.sound)
                    v = [p for x in sx for p in x[5]]
                    pcm = panel_pcm(OPUS_DEC, v) if have_dec and v else b""
                    # one stream, every sample counted: its ids, and the bundles not
                    # begun where the one before ended
                    whole = (len({x[0] for x in sx}), sum(1 for k in range(len(sx) - 1)
                                                         if sx[k + 1][1] != sx[k][1] + 960 * sx[k][3]))
                    spk[(tick, f.name)] = (len(v), all(p[0] & 4 for p in v) if v else None,
                                           tone_amp(pcm, 440), tone_amp(pcm, 880), whole)
            pg5.uncheck("#spx")
            pg5.close()
        finally:
            srv5.terminate()
            try:
                so5 = srv5.communicate(timeout=10)[0]
            except subprocess.TimeoutExpired:
                srv5.kill()
        fq = {f.name: [q for k, q in snap5.get(f.name, []) if k == "frame"] for f in (one, two, three)}
        n1 = len(fq["One"])
        okq = n1 >= 15
        for i, f in enumerate((one, two, three)):
            okq &= len(fq[f.name]) >= n1 - 2 and all(
                q.get("x") == str(64 * i) and q.get("w") == "64" and q.get("via") == "One" and
                "due" in q and "direct" not in q for q in fq[f.name])
        dues = {f.name: {q["seq"]: q["due"] for q in fq[f.name]} for f in (one, two, three)}
        same = all(dues[n].get(sq) == d for n in ("Two", "Three") for sq, d in dues["One"].items()
                   if sq in dues[n])
        dec = all(f.stats()["ok"] == f.stats()["frames"] for f in (one, two, three))
        check(okq and same and dec and "stamped" in st5 and
              "each panel its own strip" in st5 and not errs5 and "Traceback" not in so5,
              "(rc9) the page through --serve, stamped: every panel (One too) its strip with whmcast's "
              "due, via One, one seq and due across the panels; every one a valid frame (%d, %d, %d)"
              % (n1, len(fq["Two"]), len(fq["Three"])))
        if not (okq and same and dec and "stamped" in st5 and
                "each panel its own strip" in st5 and not errs5 and "Traceback" not in so5):
            print("    okq %s same %s dec %s stamped-said %s strip-said %s errs %s; st %r; out %r" % (
                okq, same, dec, "stamped" in st5, "each panel its own strip" in st5,
                errs5[:2], st5[:120], so5[-600:]))
        # (0.76.0-rc10) the page's lead: 1000 ms by default (what the
        # panels' ring holds at the page's 30 fps - rc9's 600 lost every
        # frame behind the bench's 1.0-1.5 s holds); the frames reach every
        # panel that far ahead
        lv = sorted(int(q["_left"]) for f in (one, two, three) for q in fq[f.name] if "_left" in q)
        lm = lv[len(lv) // 2] if lv else None
        # (the proxy's own lines are lost with it - killed, its stdout still
        # buffered - so the lead is judged where it lands, +-30 ms for the
        # clock whmcast fits to the panels'). (rc11) and 30 ms more above:
        # the stream takes a frame to its panel at once - rc10's request a
        # frame cost each some 20 ms of its lead, which hid that the cast's
        # first frame, the page's slowest, sets the anchor that much ahead
        # (1017-1020 ms here, 1061 beside the other gates). Since rc11 the
        # second frame sets it again when it is over 30 ms off; under that it
        # stays (the ring has 133 ms to spare at the page's 30 fps)
        check(lm is not None and 970 <= lm <= 1060,
              "(rc10) the page through --serve: its frames reach every panel 1000 ms ahead, the "
              "frames setting the anchor (the median %s ms; rc9: 600, and ~220 more when the sound "
              "came first; --lead 600 for a camera)" % lm)
        check(len(q5) == 3 and q5[0] == ("", "casting") and
              "NOT SHOWING: no frames taken by Two for" in q5[1][0] and "One" not in q5[1][0] and
              "Three" not in q5[1][0] and q5[1][1] == "panels quiet" and q5[2] == ("", "casting") and
              "Two takes no frames" in so5 and "Two takes frames again" in so5,
              "(rc12) the page knows when a panel stops: Two deaf for 5.5 s - whmcast's answer names it, "
              "the page says NOT SHOWING in red and 'panels quiet', One and Three are not named; Two "
              "back, the notice goes (%r -> %r -> %r)" % tuple((e[:60], pl) for e, pl in (q5 + [("", "")] * 3)[:3]))
        full = 2.0 * spk.get((False, "Two"), (0, 0, 0, 0))[2] or 1.0   # a tone alone on its side
        near = lambda v, w: abs(v - w) < 0.15 * full                   # noqa: E731
        g = lambda t, n: spk.get((t, n), (0, None, -1e9, -1e9, (0, 0)))   # noqa: E731
        check(all(g(False, n)[0] >= 150 and g(False, n)[1] is True and near(g(False, n)[2], full / 2) and
                  near(g(False, n)[3], full / 2) for n in ("One", "Two", "Three")) and
              "stereo across" not in sn5.get(False, "x"),
              "(rc14) the box clear: every panel the one two-channel stream - 440 and 880 Hz each at "
              "half on all three, as before (%s)" % ", ".join(
                  "%s %.0f/%.0f" % (n, g(False, n)[2], g(False, n)[3]) for n in ("One", "Two", "Three")))
        check(all(g(True, n)[0] >= 150 and g(True, n)[1] is False and g(True, n)[4] == (1, 0)
                  for n in ("One", "Two", "Three")) and
              near(g(True, "One")[2], full) and near(g(True, "One")[3], 0) and
              near(g(True, "Two")[2], full / 2) and near(g(True, "Two")[3], full / 2) and
              near(g(True, "Three")[2], 0) and near(g(True, "Three")[3], full) and
              "(stereo across 3 panels)" in sn5.get(True, ""),
              "(rc14) 'stereo across the panels' ticked: each panel its own one-channel stream from the "
              "page - One the left (440 Hz) alone, Three the right (880 Hz) alone, Two both at half; "
              "one stream each, every sample counted; the page says so (440/880 Hz: %s; full %.0f; "
              "streams and breaks %s; %r)" % (", ".join(
                  "%s %.0f/%.0f" % (n, g(True, n)[2], g(True, n)[3]) for n in ("One", "Two", "Three")),
                  full, [g(True, n)[4] for n in ("One", "Two", "Three")], sn5.get(True, "")[:60]))
        for f in (one, two, three):
            f.strip, f.clock = None, False
            f.close()
        b.close()
except SystemExit:
    pass
finally:
    if srv:
        srv.terminate()
        srv.wait()
    fp.close()
    shutil.rmtree(tmp, ignore_errors=True)
print("PAGE: %s" % ("ALL PASS" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)
