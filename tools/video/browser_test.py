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
frame the panel gets. The write token (0.74.2): without it the
page shows the 401 and where to get one; '#t=<token>' in the URL fills the
field, leaves the address bar and survives a reload (localStorage); the
--serve forwarder adds its own.
usage (repo root): python3 tools/video/browser_test.py [srcdir] [tools_dir]
Exit 0 = pass; 1 = a check failed; 2 = a dependency is missing."""
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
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
sys.path.insert(0, HERE)
from fake_panel import FakePanel  # noqa: E402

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
        n0 = fp.stats()["frames"]
        pg.set_input_files("#bf", clip)
        pg.wait_for_selector("#go:enabled", timeout=5000)
        pg.click("#go")
        time.sleep(2.5)
        st = txt(pg, "#st")
        n1 = fp.stats()
        check(n1["frames"] - n0 >= 10 and n1["ok"] == n1["frames"] and st.startswith("casting:"),
              "with the token the video-file path works there: %d frames, all valid RLE (%r)" %
              (n1["frames"] - n0, st[:60]))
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
            pg.click("#go")                 # (rc2) Stop casting
            time.sleep(0.3)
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
