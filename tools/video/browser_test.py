#!/usr/bin/env python3
"""The panel's own /live page in headless Chromium (Playwright).

The page is the firmware's: k_live_page is cut from main/http_svc.c and
run through the C preprocessor, so its limits are the ones whm_media.h
compiles in. Served from http://one.local (not a secure context, as a
panel serves it) it must say why screen share and camera are missing and
point at 'whmcast.py --serve'; served by 'whmcast.py --serve' on
http://localhost (a secure context) the camera and screen-share paths must
reach the encoder and the frames the panel, through the forwarder.
Refusals must show on the page. The write token (0.74.2): without it the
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
        n0 = fp.stats()["frames"]
        pg.set_input_files("#bf", clip)
        time.sleep(1.5)
        er = txt(pg, "#er")
        check(fp.stats()["frames"] == n0 and "REFUSED HTTP 401" in er and "token" in er,
              "no token: every frame is refused, and the page says so and where to get it: %r" % er[:90])
        pg.click("#bx")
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
        time.sleep(2.5)
        st = txt(pg, "#st")
        n1 = fp.stats()
        check(n1["frames"] - n0 >= 10 and n1["ok"] == n1["frames"] and st.startswith("live:"),
              "with the token the video-file path works there: %d frames, all valid RLE (%r)" %
              (n1["frames"] - n0, st[:60]))
        pg.evaluate("document.getElementById('ifps').value=100")
        time.sleep(0.5)
        fps = pg.evaluate("document.getElementById('ifps').value")
        check(fps == "30", "the fps box is clamped to 30 (typed 100, now %s)" % fps)
        k = len(fp.frames)
        fp.refuse = {k + 2: (413, "frame 99999 B > w*h*4 = 32768 B")}
        time.sleep(0.6)
        er = txt(pg, "#er")
        check("REFUSED HTTP 413" in er and "32768" in er,
              "a refusal shows on the page, and stays, with its status and reason: %r" % er[:80])
        fp.refuse = {}
        pg.click("#bx")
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
            n0 = fp.stats()["frames"]
            pg.click(btn)
            time.sleep(2.5)
            st = txt(pg, "#st")
            n1 = fp.stats()
            new = n1["frames"] - n0
            check(new >= 10 and n1["ok"] == n1["frames"] and st.startswith("live:"),
                  "%s reaches the encoder and, forwarded, the panel: %d frames, all valid (%r)" %
                  (what, new, st[:50]))
            pg.click("#bx")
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
