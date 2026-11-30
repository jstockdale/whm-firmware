#!/usr/bin/env python3
"""The host tools against a stand-in panel (tools/video/fake_panel.py):
whmcast.py takes the write token (--token, $WHM_TOKEN, or `ssh <host> http
token`), surfaces refusals with a message and a non-zero exit, survives a
slow reply, clamps fps, (0.76.0-rc3) casts JPEG at quality 90 by default -
4:4:4, the bytes libjpeg-turbo writes - or RLE with --codec rle, and says so
when the panel's fan-out is late; asks before it uploads (a refusal costs no
transfer), uploads names with spaces and refuses the ones a panel would;
whmconv.py keeps GIF frame timing, writes files its --check (the
firmware's rules) accepts, and leaves no traceback or .part behind.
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


def run(tool, *args, timeout=120, env=None):
    e = dict(os.environ)
    e.pop("WHM_TOKEN", None)
    e.update(env or {})
    p = subprocess.run([sys.executable, "-I", os.path.join(TOOLS, tool)] + list(args),
                       capture_output=True, text=True, timeout=timeout, env=e)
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
    rc5, out5 = run("whmconv.py", "--check", os.path.join(tmp, "nope.whm"))
    check(rc5 == 2 and "no such file" in out5 and "Traceback" not in out5,
          "whmconv --check on a missing file: exit 2, no traceback")
    junk = os.path.join(tmp, "junk.mp4")
    open(junk, "wb").write(b"this is not a video" * 50)
    rc6, out6 = run("whmconv.py", junk, os.path.join(tmp, "junk.whm"))
    check(rc6 == 1 and not os.path.exists(os.path.join(tmp, "junk.whm.part")),
          "whmconv on undecodable input: exit 1 and no .part left behind")

    clip = os.path.join(tmp, "clip.mp4")
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25",
                    "-t", "3", "-pix_fmt", "yuv420p", "-y", clip], check=True)
    fp = FakePanel()
    host = "127.0.0.1:%d" % fp.port
    TOK = fp.token
    # a stand-in ssh on PATH: `ssh <host> http token` prints the token
    bindir = os.path.join(tmp, "bin")
    os.mkdir(bindir)
    fake_ssh = os.path.join(bindir, "ssh")
    open(fake_ssh, "w").write("#!/bin/sh\n"
                              "for a; do last=\"$a\"; done\n"
                              "[ \"$last\" = \"http token\" ] && echo %s && exit 0\n"
                              "echo \"ssh: no\" >&2; exit 255\n" % TOK)
    os.chmod(fake_ssh, 0o755)
    nossh = os.path.join(bindir, "nossh")
    os.mkdir(nossh)
    PATH_SSH = {"PATH": bindir + os.pathsep + os.environ.get("PATH", "")}
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10", "--token", TOK)
    st = fp.stats()
    encs = set(f[4] for f in fp.frames)
    check(rc == 0 and st["ok"] >= 25 and st["ok"] == st["frames"] and encs == {"jpeg"},
          "whmcast --file --token: %d frames, all valid JPEG at 128x64, exit %d" % (st["ok"], rc))
    # (rc3) the JPEG is quality 90, 4:4:4 - what Pillow writes for that frame
    import io
    enc_, body = fp.last_body or ("", b"")
    jp = Image.open(io.BytesIO(body)) if body else None
    q90 = [round(x) for x in jp.quantization[0][:4]] if jp else []
    sub = jp.layer if jp else None
    check(jp is not None and q90 == [3, 2, 2, 3] and all(s[1:3] == (1, 1) for s in sub),
          "(rc3) the frames are JPEG quality 90 (luma table %s...) and 4:4:4 (sampling %s)" %
          (q90, [s[1:3] for s in sub] if sub else None))
    sizes90 = [f[5] for f in fp.frames]
    check(not fp.sound and "has no sound" in out,
          "(rc4) a clip without sound sends none, and says so (%r)" % out.strip().split("; ")[-1][:70])
    # (rc4) a clip with sound: the sound goes too, Opus, beside the frames
    clipa = os.path.join(tmp, "clipa.mp4")
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25",
                    "-f", "lavfi", "-i", "sine=f=440:sample_rate=44100", "-t", "3", "-pix_fmt", "yuv420p",
                    "-c:a", "aac", "-shortest", "-y", clipa], check=True)
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clipa, "--fps", "10", "--token", TOK)
    snd = list(fp.sound)
    cont = all(snd[i + 1][1] == snd[i][1] + 960 * snd[i][3] and
               snd[i + 1][2] == snd[i][2] + 20000 * snd[i][3] for i in range(len(snd) - 1))
    check(rc == 0 and len(snd) >= 25 and cont and {x[4] for x in snd} == {312} and
          len({x[0] for x in snd}) == 1 and fp.stats()["sound_bad"] == 0 and "sound: " in out,
          "(rc4) whmcast --file sends the file's sound: %d bundles of 20 ms Opus packets, one stream, "
          "every sample counted, pts 20 ms a packet, pre-skip 312 (%s)" % (
              len(snd), out.strip().split("; sound: ")[-1][:60]))
    # each bundle goes when its last sample is due on the cast's clock: never ahead of the frames
    fp.sound.clear()
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clipa, "--fps", "10", "--token", TOK,
                  "--sound", "off")
    check(rc == 0 and not fp.sound and fp.stats()["ok"] >= 25, "(rc4) --sound off: the frames only")
    fp.no_sound = True
    rc, out = run("whmcast.py", "--host", host, "--file", clipa, "--fps", "10", "--token", TOK)
    fp.no_sound = False
    check(rc == 0 and fp.stats()["ok"] >= 25 and "takes no sound" in out,
          "(rc4) a panel without /stream/audio (404): the frames go on, whmcast says why the sound does not")
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10", "--token", TOK,
                  "--quality", "50")
    sizes50 = [f[5] for f in fp.frames]
    check(rc == 0 and sizes50 and sum(sizes50) / len(sizes50) < 0.7 * sum(sizes90) / len(sizes90),
          "(rc3) --quality 50: smaller frames (%.0f B a frame, at 90 %.0f B)" % (
              sum(sizes50) / max(1, len(sizes50)), sum(sizes90) / max(1, len(sizes90))))
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10", "--token", TOK,
                  "--codec", "rle")
    st = fp.stats()
    check(rc == 0 and st["ok"] >= 25 and st["ok"] == st["frames"] and
          set(f[4] for f in fp.frames) == {"rle"},
          "(rc3) --codec rle: %d frames, all valid RLE (lossless), exit %d" % (st["ok"], rc))
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--token", TOK, "--quality", "0")
    check(rc == 2 and "1..100" in out and not fp.frames, "(rc3) --quality 0 is refused before "
          "anything is sent (exit %d)" % rc)
    fp.late = True
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10", "--token", TOK,
                  "--codec", "rle")
    fp.late = False
    check(rc == 0 and "too late" in out and "use --codec jpeg" in out,
          "(rc3) a panel whose fan-out is late: whmcast says the other panels drop those frames, "
          "and what to do")
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10",
                  env={"WHM_TOKEN": TOK})
    check(rc == 0 and fp.stats()["ok"] >= 25, "...and with $WHM_TOKEN (exit %d)" % rc)
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10", env=PATH_SSH)
    check(rc == 0 and fp.stats()["ok"] >= 25 and "over ssh" in out,
          "...and with neither: it asks the panel over ssh ('http token') (exit %d)" % rc)
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10",
                  env={"PATH": nossh + os.pathsep + "/usr/bin:/bin"})
    check(rc == 1 and "http token" in out and not fp.frames and "Traceback" not in out,
          "no token and no way to get one: exit 1, says where the token comes from, sends nothing")
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10",
                  "--token", "fedcba9876543210fedcba98")
    check(rc == 1 and "401" in out and "http token" in out and "Traceback" not in out
          and "could not decode" not in out,
          "a wrong token: the 401 and where to get the right one, exit 1, no ffmpeg traceback")
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--token", "nothex")
    check(rc != 0 and "24 hex" in out, "a malformed --token is refused before anything is sent")
    fp.frames.clear()
    fp.refuse = {4: (413, "frame 40000 B > w*h*4 = 32768 B")}
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10", "--token", TOK)
    check(rc == 1 and "REFUSED" in out and "413" in out and "32768" in out,
          "a refusal stops whmcast with the panel's reason and exit 1")
    fp.frames.clear()
    fp.refuse = {}
    fp.stall = {3: 2.0}
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "10", "--token", TOK)
    st = fp.stats()
    check(rc == 0 and "skipped" in out and st["ok"] < 30,
          "a 2 s stall: whmcast skips the late frames and carries on (%d sent, exit %d)" % (st["ok"], rc))
    fp.stall = {}
    fp.frames.clear()
    rc, out = run("whmcast.py", "--host", host, "--file", clip, "--fps", "100", "--token", TOK)
    pts = [f[2] for f in fp.frames]
    step = min(b - a for a, b in zip(pts, pts[1:])) if len(pts) > 1 else 0
    check("clamped to 30" in out and step >= 33, "--fps 100 is clamped to 30 (pts step %d ms)" % step)

    up = os.path.join(tmp, "clip1.whm")
    shutil.copy(whm, up)
    rc, out = run("whmcast.py", "--host", host, "--upload", up, "--token", "fedcba9876543210fedcba98")
    check(rc == 1 and "401" in out and "http token" in out and fp.puts == 0 and fp.preflights == 1,
          "upload with a wrong token: refused at the preflight, no body sent, says how to get the token")
    rc, out = run("whmcast.py", "--host", "%s,%s" % (host, host), "--upload", up, "--token", TOK)
    check(rc == 0 and fp.uploads.get("clip1.whm") == open(up, "rb").read() and fp.puts == 2,
          "upload to two hosts with the token: 201 each, the bytes arrive whole")
    odd = os.path.join(tmp, "My Clip.whm")
    shutil.copy(whm, odd)
    rc, out = run("whmcast.py", "--host", host, "--upload", odd, env=PATH_SSH)
    check(rc == 0 and fp.uploads.get("My Clip.whm") == open(odd, "rb").read(),
          "'My Clip.whm' (a space) uploads under its own name, token over ssh (exit %d)" % rc)
    bad_name = os.path.join(tmp, "a:b.whm")
    shutil.copy(whm, bad_name)
    n0 = fp.puts
    rc, out = run("whmcast.py", "--host", host, "--upload", bad_name, "--token", TOK)
    check(rc != 0 and fp.puts == n0 and "rename" in out,
          "a name the panel would refuse (':') is refused locally, before any upload")
    rc, out = run("whmcast.py", "--host", host, "--upload", bad, "--token", TOK)
    check(rc != 0 and "not a valid .whm" in out, "an invalid .whm is refused locally")
    fp.full = True
    n0 = fp.puts
    rc, out = run("whmcast.py", "--host", host, "--upload", up, "--token", TOK)
    check(rc == 1 and "507" in out and fp.puts == n0, "a full card: the preflight's 507, and no transfer")
    fp.full = False
    fp.close()
finally:
    shutil.rmtree(tmp, ignore_errors=True)
print("TOOLS: %s" % ("ALL PASS" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)
