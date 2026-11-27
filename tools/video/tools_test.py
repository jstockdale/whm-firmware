#!/usr/bin/env python3
"""The host tools against a stand-in panel (tools/video/fake_panel.py):
whmcast.py surfaces refusals with a message and a non-zero exit, survives a
slow reply, clamps fps, uploads only names the panel accepts and says what
to do on 403; whmconv.py keeps GIF frame timing and writes files its
--check (the firmware's rules) accepts.
usage (repo root): python3 tools/video/tools_test.py [tools_dir]
Exit 0 = all pass; 1 = a check failed; 2 = a dependency is missing."""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(HERE, "..")
sys.path.insert(0, HERE)
for mod in ("PIL",):
    try:
        __import__(mod)
    except ImportError:
        print("MISSING dependency: python module %s (pip install pillow)" % mod)
        sys.exit(2)
if not shutil.which("ffmpeg"):
    print("MISSING dependency: ffmpeg")
    sys.exit(2)
from fake_panel import FakePanel  # noqa: E402
from PIL import Image  # noqa: E402

fails = 0


def check(cond, msg):
    global fails
    print(("  ok    " if cond else "  FAIL  ") + msg)
    if not cond:
        fails += 1


def run(tool, *args, timeout=120):
    p = subprocess.run([sys.executable, "-I", os.path.join(TOOLS, tool)] + list(args),
                       capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout + p.stderr


tmp = tempfile.mkdtemp()
try:
    # a GIF whose frames last 100, 300 and 600 ms: at 10 fps that is 1+3+6 frames
    gif = os.path.join(tmp, "timing.gif")
    ims = [Image.new("RGB", (64, 32), c) for c in ((255, 0, 0), (0, 255, 0), (0, 0, 255))]
    ims[0].save(gif, save_all=True, append_images=ims[1:], duration=[100, 300, 600], loop=0)
    whm = os.path.join(tmp, "timing.whm")
    rc, out = run("whmconv.py", gif, whm, "--size", "128x64", "--fps", "10")
    n = int.from_bytes(open(whm, "rb").read()[12:16], "little") if rc == 0 else 0
    check(rc == 0 and 9 <= n <= 11, "whmconv keeps GIF frame timing: 100/300/600 ms at 10 fps "
          "-> %d frames (want ~10)" % n)
    rc2, out2 = run("whmconv.py", "--check", whm)
    check(rc2 == 0, "whmconv --check accepts what whmconv wrote: %s" % out2.strip())
    bad = os.path.join(tmp, "bad.whm")
    d = bytearray(open(whm, "rb").read())
    d[32:36] = (0xFFFFFFF4).to_bytes(4, "little")
    open(bad, "wb").write(d)
    rc3, out3 = run("whmconv.py", "--check", bad)
    check(rc3 == 1 and "frame 0" in out3, "whmconv --check refuses a crafted frame size: %s" % out3.strip())
    rc4, out4 = run("whmconv.py", gif, whm, "--size", "640x64")
    check(rc4 != 0 and "outside" in out4, "whmconv refuses 640 px (> 512, the 8-panel canvas)")

    clip = os.path.join(tmp, "clip.mp4")
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25",
                    "-t", "3", "-pix_fmt", "yuv420p", "-y", clip], check=True)
    fp = FakePanel()
    host = "127.0.0.1:%d" % fp.port
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10")
    st = fp.stats()
    check(rc == 0 and st["ok"] >= 25 and st["ok"] == st["frames"],
          "whmcast --file: %d frames, all valid RLE at 128x64, exit %d" % (st["ok"], rc))
    fp.frames.clear()
    fp.refuse = {4: (413, "frame 40000 B > w*h*4 = 32768 B")}
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10")
    check(rc == 1 and "REFUSED" in out and "413" in out and "32768" in out,
          "a refusal stops whmcast with the panel's reason and exit 1")
    fp.frames.clear()
    fp.refuse = {}
    fp.stall = {3: 2.0}
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10")
    st = fp.stats()
    check(rc == 0 and "skipped" in out and st["ok"] < 30,
          "a 2 s stall: whmcast skips the late frames and carries on (%d sent, exit %d)" % (st["ok"], rc))
    fp.stall = {}
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "100")
    pts = [f[2] for f in fp.frames]
    step = min(b - a for a, b in zip(pts, pts[1:])) if len(pts) > 1 else 0
    check("clamped to 30" in out and step >= 33, "--fps 100 is clamped to 30 (pts step %d ms)" % step)

    up = os.path.join(tmp, "clip1.whm")
    shutil.copy(whm, up)
    rc, out = run("whmcast.py", "--host", host, "--upload", up)
    check(rc == 1 and "media recv" in out, "upload with the window closed: exit 1, says to "
          "run 'media recv'")
    fp.window = True
    rc, out = run("whmcast.py", "--host", "%s,%s" % (host, host), "--upload", up)
    check(rc == 0 and fp.uploads.get("clip1.whm") == open(up, "rb").read(),
          "upload to two hosts inside the window: 201 each, the bytes arrive whole")
    odd = os.path.join(tmp, "My Clip.whm")
    shutil.copy(whm, odd)
    n0 = len(fp.uploads)
    rc, out = run("whmcast.py", "--host", host, "--upload", odd)
    check(rc != 0 and len(fp.uploads) == n0 and "rename" in out,
          "a name the panel would refuse is refused locally, before any upload")
    rc, out = run("whmcast.py", "--host", host, "--upload", bad)
    check(rc != 0 and "not a valid .whm" in out, "an invalid .whm is refused locally")
    fp.close()
finally:
    shutil.rmtree(tmp, ignore_errors=True)
print("TOOLS: %s" % ("ALL PASS" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)
