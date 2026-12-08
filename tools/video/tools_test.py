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
(0.76.0-rc5) whmcast --serve converts a file's sound the browser cannot
decode: the page lends it the file (each range read asked of the page),
ffprobe says what it holds, /media/play remuxes it from a time - the
picture copied, the sound stereo Opus, the file's own timestamps - and
only its own page (Host, Origin) may use any of it.
usage (repo root): python3 tools/video/tools_test.py [tools_dir]
Exit 0 = all pass; 1 = a check failed; 2 = a dependency is missing."""
import os
import re
import collections
import shutil
import subprocess
import struct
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
from fake_panel import FakePanel, build_opus_dec, panel_pcm, tone_amp  # noqa: E402
from PIL import Image  # noqa: E402

fails = 0



def full_pack(snd):
    """(rc6) every bundle but the last fills the panel's two datagrams (1400 B
    of whole packets each, as sync.c packs them), or holds 10"""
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
    npk = sum(x[3] for x in snd)
    check(rc == 0 and npk >= 125 and cont and {x[4] for x in snd} == {312} and
          len({x[0] for x in snd}) == 1 and fp.stats()["sound_bad"] == 0 and "sound: " in out,
          "(rc4) whmcast --file sends the file's sound: %d packets of 20 ms Opus in %d bundles, one "
          "stream, every sample counted, pts 20 ms a packet, pre-skip 312 (%s)" % (
              npk, len(snd), out.strip().split("; sound: ")[-1][:60]))
    check(len(snd) > 2 and full_pack(snd),
          "(rc6) every bundle fills the panel's two datagrams (1400 B of packets each) - the next packet "
          "would not have fit - or holds 10: %.1f packets a bundle" % (npk / max(1, len(snd))))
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
    # ---- (rc5) --serve's /media/*: a file the page lends, its probe, its remux
    import http.client
    import json
    import socket
    import threading
    import time
    port = fp.port + 1 if fp.port < 65000 else 40123
    with socket.socket() as so:
        so.bind(("127.0.0.1", 0))
        port = so.getsockname()[1]
    e = dict(os.environ)
    e.pop("WHM_TOKEN", None)
    srv = subprocess.Popen([sys.executable, "-I", "-u", os.path.join(TOOLS, "whmcast.py"), "--host", host,
                            "--serve", str(port), "--token", TOK], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, env=e)
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), 0.2).close()
            break
        except OSError:
            time.sleep(0.1)
    OWN = {"Host": "localhost:%d" % port}

    def hreq(m, path, body=None, hd=None, tmo=60):
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=tmo)
        c.request(m, path, body=body, headers=dict(OWN, **(hd or {})))
        r = c.getresponse()
        return r.status, r.read(), r

    def lend(path, fid, asked):
        """the page's part: each read whmcast asks for, answered from the file"""
        fh = open(path, "rb")
        while True:
            try:
                st, b, _ = hreq("GET", "/media/need?id=" + fid)
            except (OSError, http.client.HTTPException):    # --serve ended
                return
            j = json.loads(b or b"{}")
            if st != 200 or j.get("end"):
                return
            for q in j["q"]:
                fh.seek(q["off"])
                asked.append((q["off"], q["len"]))
                hreq("POST", "/media/give?id=%s&q=%d" % (fid, q["q"]), fh.read(q["len"]))

    def lent(path):
        st, b, _ = hreq("POST", "/media/open", json.dumps({"size": os.path.getsize(path), "name": "x"}).encode(),
                        {"Origin": "http://localhost:%d" % port, "Content-Type": "application/json"})
        fid = json.loads(b)["id"] if st == 200 else ""
        asked = []
        threading.Thread(target=lend, args=(path, fid, asked), daemon=True).start()
        return fid, asked

    st, b, _ = hreq("GET", "/media/hello")
    check(st == 200 and json.loads(b).get("ffmpeg") is True, "(rc5) --serve: /media/hello says it can convert (%s)"
          % b.decode()[:60])
    enc = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True, text=True).stdout
    films = [("ac3", "ac3", 2, "mkv")] + ([("dts", "dca", 6, "mkv")] if " dca " in enc else [])
    # (rc13) and the same film as an MP4: no DURATION tags in it for
    # ffmpeg's Matroska muxer to take the remux's length from
    films.append(("ac3", "ac3", 2, "mp4"))
    for name, codec, ch, ext in films:
        film = os.path.join(tmp, "film_%s.%s" % (name, ext))
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25", "-f", "lavfi",
                        "-i", "sine=f=440:sample_rate=48000", "-af",
                        "aformat=channel_layouts=%s" % ("5.1" if ch == 6 else "stereo"), "-t", "6", "-c:v",
                        "libx264", "-g", "25", "-c:a", codec, "-strict", "-2", "-y", film], check=True)
        fid, asked = lent(film)
        st, b, _ = hreq("GET", "/media/probe?id=" + fid)
        pj = json.loads(b) if st == 200 else {}
        au = (pj.get("audio") or [{}])[0]
        check(pj.get("ok") and pj.get("convert") and au.get("codec") == name and au.get("ch") == ch and
              abs(pj.get("duration", 0) - 6) < 0.2 and pj.get("video") == "h264",
              "(rc5) the probe of a %s %d-channel film it was lent: %s" % (name.upper(), ch, b.decode()[:150]))
        data = open(film, "rb").read()
        sz = len(data)
        for rg, want, code in (("bytes=100-199", data[100:200], 206), ("bytes=%d-" % (sz - 7), data[-7:], 206),
                               ("bytes=-50", data[-50:], 206), ("bytes=%d-" % sz, b"", 416)):
            st, b, r = hreq("GET", "/media/f/" + fid, hd={"Range": rg})
            check(st == code and b == want, "(rc5) a lent file read as ffmpeg reads it: %s -> %d, %d bytes, "
                  "the file's own%s" % (rg, st, len(b), " (%s)" % r.getheader("Content-Range") if code == 206 else ""))
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
        c.request("GET", "/media/play?id=%s&t=2&a=0" % fid, headers=OWN)
        r = c.getresponse()
        out = b""
        t0 = time.time()
        while len(out) < (1 << 20) and time.time() - t0 < 10:
            x = r.read1(65536)
            if not x:
                break
            out += x
        c.close()
        mkv = os.path.join(tmp, "remux_%s.mkv" % name)
        open(mkv, "wb").write(out)
        pr = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "stream=codec_name,channels",
                             "-of", "csv=p=0", mkv], capture_output=True, text=True).stdout.split()
        pts = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "a", "-show_entries",
                              "packet=pts_time", "-read_intervals", "%+#1", "-of", "csv=p=0", mkv],
                             capture_output=True, text=True).stdout.split()
        # (rc13) THE REMUX SAYS HOW LONG THE FILM IS: without a
        # Duration in its header Chrome takes the stream for a live one and
        # runs its clock from 0 whatever the first timestamp (the owner: "It
        # seeks but the playhead still thinks it's starting from the
        # beginning"). From an MP4 rc12's remux had none
        hd_dur = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=duration", "-of",
                                 "csv=p=0", mkv], capture_output=True, text=True).stdout.strip()
        check(hd_dur not in ("", "N/A") and abs(float(hd_dur) - 6.0) < 0.2,
              "(rc13) /media/play of a %s film from an %s: the remux's header says the film's "
              "length (%s s) - the browser's clock starts at the stream's own first time, not at 0" % (
                  name.upper(), ext.upper(), hd_dur or "none"))
        check(r.status == 200 and r.getheader("Content-Type") == "video/x-matroska" and pr == ["h264", "opus,2"] and
              pts and abs(float(pts[0]) - 2.0) < 0.05,
              "(rc5) /media/play from 2 s: Matroska, the picture copied, the sound stereo Opus, its clock the "
              "film's (%s; first sound at %s s)" % (pr, pts[:1]))
        ranges = sorted(set(asked))
        check(ranges and sum(n for _, n in ranges) <= 3 * sz + (4 << 20),
              "(rc5) what was asked of the page: %d reads, %.1f MB of a %.1f MB film" % (
                  len(asked), sum(n for _, n in asked) / 1e6, sz / 1e6))
        st, b, _ = hreq("POST", "/media/close?id=" + fid, b"", {"Origin": "http://localhost:%d" % port})
        st2, b2, _ = hreq("GET", "/media/probe?id=" + fid)
        check(st == 200 and st2 == 404, "(rc5) closed by its page: no longer lent (%d)" % st2)
    aac = os.path.join(tmp, "film_aac.mkv")
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25", "-f", "lavfi",
                    "-i", "sine=f=440:sample_rate=48000", "-t", "3", "-c:v", "libx264", "-c:a", "aac", "-y", aac],
                   check=True)
    fid, _ = lent(aac)
    st, b, _ = hreq("GET", "/media/probe?id=" + fid)
    check(st == 200 and json.loads(b).get("convert") is False,
          "(rc5) an AAC film: nothing to convert - the browser plays it as it is (%s)" % b.decode()[:90])
    bad = []
    for m, pth, hd in (("GET", "/media/hello", {"Origin": "http://evil.example"}),
                       ("GET", "/media/hello", {"Host": "evil.example:%d" % port}),
                       ("POST", "/media/open", {"Origin": "http://evil.example"}),
                       ("GET", "/media/f/" + fid, {"Host": "rebound.example:%d" % port, "Range": "bytes=0-9"}),
                       ("GET", "/media/play?id=%s&t=0&a=0" % fid, {"Origin": "http://evil.example"})):
        st, _, _ = hreq(m, pth, b'{"size":5}' if m == "POST" else None, hd)
        bad.append(st)
    check(bad == [403] * 5, "(rc5) /media/* only for its own page: a foreign Origin or a rebound Host -> %s" % bad)
    st, _, _ = hreq("GET", "/media/probe?id=" + "0" * 32)
    check(st == 404, "(rc5) an id it never lent: 404")
    # (0.76.0-rc12) the panels' own speaker level through --serve: the
    # page's GET and POST /stream/volume go to the panel with whmcast's
    # token - from its own page only, and only v, a number 0..100
    n_set = len(fp.vol_sets)
    v0 = hreq("GET", "/stream/volume", None, {"Origin": "http://localhost:%d" % port})
    v1 = hreq("POST", "/stream/volume?v=42", b"", {"Origin": "http://localhost:%d" % port})
    v2 = hreq("GET", "/stream/volume")
    ref = [hreq(m, pth, b"" if m == "POST" else None, hd)[0] for m, pth, hd in (
        ("POST", "/stream/volume?v=10", {"Origin": "http://evil.example"}),
        ("GET", "/stream/volume", {"Host": "evil.example:%d" % port}),
        ("POST", "/stream/volume?v=101", None), ("POST", "/stream/volume?v=-1", None),
        ("POST", "/stream/volume?v=4x", None), ("POST", "/stream/volume", None))]
    check(v0[0] == 200 and v0[1] == b"vol 70" and v1[0] == 200 and v1[1] == b"vol 42 fleet" and
          v2[1] == b"vol 42" and fp.vol == 42 and fp.vol_sets[n_set:] == [("42", True)] and
          ref == [403, 403, 400, 400, 400, 400],
          "(rc12) --serve passes the page's /stream/volume to the panel with the token (70 read, 42 "
          "set and read back; the panel saw one set, its token good); a foreign Origin or a rebound "
          "Host is refused, and so is anything but v=0..100 - nothing of those reached the panel (%s)" % ref)
    srv.terminate()
    so_ = srv.communicate(timeout=10)[0]
    check("Traceback" not in so_, "(rc5) --serve: no traceback (%r)" % so_[-120:])

    # ---- (0.76.0-rc14) A FILE STILL DOWNLOADING: --media-dir. whmcast reads
    # the folder's films from the disk itself (a browser refuses every read
    # of a file that changed after it was picked): the page picks one by its
    # name in the folder's listing, and one still being written plays on as
    # it arrives. The folder here: a whole film, one in a folder of its own,
    # an MP4 cut short (its index, at the end, not there), one growing as a
    # download does - and what must NOT be reached: a text file, a hidden
    # one, a link out of the folder
    sys.path.insert(0, TOOLS)
    import whmcast as wcd                   # noqa: E402
    mdir = os.path.join(tmp, "films")
    os.makedirs(os.path.join(mdir, "sub"))
    long_ = os.path.join(tmp, "long.mkv")
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x80:rate=25", "-f", "lavfi",
                    "-i", "sine=f=440:sample_rate=48000", "-t", "24", "-c:v", "libx264", "-g", "25", "-pix_fmt",
                    "yuv420p", "-c:a", "ac3", "-y", long_], check=True)
    whole = os.path.join(mdir, "whole.mkv")
    shutil.copy(os.path.join(tmp, "film_ac3.mkv"), whole)
    subprocess.run(["ffmpeg", "-v", "error", "-i", whole, "-c:v", "copy", "-c:a", "aac", "-movflags",
                    "+faststart", "-y", os.path.join(mdir, "sub", "aac.mp4")], check=True)
    # an MP4 whose index (moov) is at its end, cut before it: the file type,
    # then the first part of the media data (this ffmpeg writes the index
    # first for a small file: taken out here, as a download's first part of
    # an MP4 not made "fast start" is)
    cut = os.path.join(mdir, "cut.mp4")
    data = open(os.path.join(tmp, "film_ac3.mp4"), "rb").read()
    boxes, bo = {}, 0
    while bo + 8 <= len(data):
        bn, bt = struct.unpack(">I4s", data[bo:bo + 8])
        if bn < 8:
            break
        boxes[bt] = data[bo:bo + bn]
        bo += bn
    open(cut, "wb").write(boxes.get(b"ftyp", b"") + boxes.get(b"mdat", b"")[:len(data) * 6 // 10])
    open(os.path.join(mdir, "notes.txt"), "w").write("not a film")
    shutil.copy(whole, os.path.join(mdir, ".hidden.mkv"))
    outside = os.path.join(tmp, "outside.mkv")
    shutil.copy(whole, outside)
    os.symlink(outside, os.path.join(mdir, "out.mkv"))
    for pth in (whole, os.path.join(mdir, "sub", "aac.mp4"), cut):
        os.utime(pth, (time.time() - 300, time.time() - 300))     # not written to just now
    ldata = open(long_, "rb").read()
    grow = os.path.join(mdir, "growing.mkv")
    gf = open(grow, "wb")
    gf.write(ldata[:len(ldata) // 4])
    gf.flush()
    feed_s = 12.0

    def feed():
        off, n = len(ldata) // 4, max(1, int(len(ldata) * 0.75 / (feed_s * 10)))
        while off < len(ldata):
            gf.write(ldata[off:off + n])
            gf.flush()
            off += n
            time.sleep(0.1)
        gf.close()
    with socket.socket() as so:
        so.bind(("127.0.0.1", 0))
        dport = so.getsockname()[1]
    srvd = subprocess.Popen([sys.executable, "-I", "-u", os.path.join(TOOLS, "whmcast.py"), "--host", host,
                             "--serve", str(dport), "--token", TOK, "--media-dir", mdir],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=e)
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", dport), 0.2).close()
            break
        except OSError:
            time.sleep(0.1)
    DOWN = {"Host": "localhost:%d" % dport}

    def dreq(m, path, body=None, hd=None, tmo=60):
        c = http.client.HTTPConnection("127.0.0.1", dport, timeout=tmo)
        c.request(m, path, body=body, headers=dict(DOWN, **(hd or {})))
        r = c.getresponse()
        return r.status, r.read()

    def dopen(name, hd=None):
        st, b = dreq("POST", "/media/open", json.dumps({"disk": name}).encode(),
                     dict({"Content-Type": "application/json"}, **(hd or {})))
        return st, (json.loads(b).get("id") if st == 200 else b.decode()[:60])

    def dplay(fid, t, secs=60):
        """the remux from t, read to its end (or secs): (its bytes, how long it took)"""
        c = http.client.HTTPConnection("127.0.0.1", dport, timeout=secs)
        c.request("GET", "/media/play?id=%s&t=%s&a=0" % (fid, t), headers=DOWN)
        r, out, t0 = c.getresponse(), b"", time.time()
        try:
            while time.time() - t0 < secs:
                x = r.read1(65536)
                if not x:
                    break
                out += x
        except OSError:
            pass
        c.close()
        return out, time.time() - t0

    def probe_of(out, name):
        mk = os.path.join(tmp, name)
        open(mk, "wb").write(out)
        cod = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "stream=codec_name", "-of", "csv=p=0",
                              mk], capture_output=True, text=True).stdout.split()
        pts = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v", "-show_entries",
                              "packet=pts_time", "-of", "csv=p=0", mk], capture_output=True,
                             text=True).stdout.split()
        dur = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=duration", "-of", "csv=p=0",
                              mk], capture_output=True, text=True).stdout.strip()
        return cod, [float(x) for x in pts if x not in ("", "N/A")], dur
    st, b = dreq("GET", "/media/hello")
    st2, b2 = dreq("GET", "/media/dir")
    ls = json.loads(b2).get("files", []) if st2 == 200 else []
    names = sorted(x["name"] for x in ls)
    check(st == 200 and json.loads(b).get("dir") == "films" and
          names == ["cut.mp4", "growing.mkv", os.path.join("sub", "aac.mp4"), "whole.mkv"] and
          [x["name"] for x in ls if x.get("growing")] == ["growing.mkv"] and mdir not in b.decode() + b2.decode(),
          "(rc14) --media-dir: the page is told the folder's own name and its films - the folder's and "
          "one level under it, the one being written marked - and not the text file, the hidden one, "
          "the link out of it, or the folder's path (%s)" % names)
    ref = [dopen("out.mkv")[0], dopen("../outside.mkv")[0], dopen(outside)[0], dopen("notes.txt")[0],
           dopen(".hidden.mkv")[0], dopen("whole.mkv", {"Origin": "http://evil.example"})[0]]
    check(ref == [404, 404, 404, 404, 404, 403],
          "(rc14) ...only a film of that listing opens, by its name there: the link out, a path up or "
          "from the root, the text file, the hidden film -> 404; another site's page -> 403 (%s)" % ref)
    st, wid = dopen("whole.mkv")
    st, b = dreq("GET", "/media/probe?id=%s" % wid)
    pj = json.loads(b) if st == 200 else {}
    out, took = dplay(wid, 2)
    cod, vpts, dur = probe_of(out, "disk_whole.mkv")
    check(pj.get("ok") and pj.get("disk") and pj.get("convert") and not pj.get("copy") and
          not pj.get("growing") and abs(pj.get("duration", 0) - 6) < 0.2 and cod == ["h264", "opus"] and
          vpts and 1.0 <= vpts[0] <= 2.05 and vpts[-1] > 5.5 and dur not in ("", "N/A") and
          abs(float(dur) - 6) < 0.2,
          "(rc14) a whole film read from the disk: probed, and its remux from 2 s as a lent film's - "
          "the picture copied, AC-3 to Opus, the film's own clock and length (%s; %.1f..%.1f s; %s s)" % (
              cod, vpts[0] if vpts else -1, vpts[-1] if vpts else -1, dur))
    st, aid = dopen(os.path.join("sub", "aac.mp4"))
    st, b = dreq("GET", "/media/probe?id=%s" % aid)
    pa = json.loads(b) if st == 200 else {}
    out, took = dplay(aid, 0)
    cod, vpts, dur = probe_of(out, "disk_aac.mkv")
    check(pa.get("ok") and pa.get("copy") and cod == ["h264", "aac"] and vpts and vpts[-1] > 5.5,
          "(rc14) ...a film in a folder of its own, its sound one the browser decodes (AAC): the sound "
          "as it is (%s)" % cod)
    st, cid = dopen("cut.mp4")
    st, b = dreq("GET", "/media/probe?id=%s" % cid)
    pc = json.loads(b) if st == 200 else {}
    check(st == 200 and not pc.get("ok") and pc.get("why"),
          "(rc14) ...an MP4 cut short (its index, at the end, not there): the probe says it cannot "
          "be read (%r) - it starts once it is whole" % str(pc.get("why"))[:60])
    # the growing one: a quarter of it there, the rest arriving over 12 s
    threading.Thread(target=feed, daemon=True).start()
    time.sleep(0.5)
    st, gid = dopen("growing.mkv")
    st, b = dreq("GET", "/media/probe?id=%s" % gid)
    pg_ = json.loads(b) if st == 200 else {}
    t0 = time.time()
    st416, _ = dreq("GET", "/media/f/%s" % gid, hd={"Range": "bytes=%d-" % (len(ldata) - 64)})
    t416 = time.time() - t0
    st, b = dreq("GET", "/media/have?id=%s" % gid)
    h0 = json.loads(b) if st == 200 else {}
    check(pg_.get("ok") and pg_.get("growing") and abs(pg_.get("duration", 0) - 24) < 0.5 and
          pg_.get("size") == len(ldata) and 0 < pg_.get("have", 0) < len(ldata) * 0.6 and
          h0.get("growing") and h0.get("size") == len(ldata),
          "(rc14) a film still downloading (a quarter there): probed all the same - 24 s long, still "
          "growing, %d of its %d bytes there (the whole size from the file's own first bytes)" % (
              pg_.get("have", -1), len(ldata)))
    check(st416 == 416 and t416 < 2.0,
          "(rc14) ...a read that begins beyond what is there fails at once (%s in %.1f s): ffmpeg's "
          "look for the index at the file's end does not wait for the download" % (st416, t416))
    out, took = dplay(gid, 0, 60)
    cod, vpts, dur = probe_of(out, "disk_grow.mkv")
    st, b = dreq("GET", "/media/have?id=%s" % gid)
    h1 = json.loads(b) if st == 200 else {}
    check(cod == ["h264", "opus"] and vpts and vpts[-1] > 23.0 and took > feed_s * 0.6 and
          h1.get("have") == len(ldata) and not h1.get("growing"),
          "(rc14) ...played from its start while it arrives: the remux goes on into what the download "
          "brings - to %.1f s of 24, waiting %.0f s for it (a quarter, ~6 s, was there at the start); "
          "then the file is whole and said so" % (vpts[-1] if vpts else -1, took))
    # what is there of a sparse file (pieces out of order): to its first hole
    sp_ = os.path.join(tmp, "sparse.mkv")
    with open(sp_, "wb") as f:
        f.write(ldata[:200000])
        f.truncate(len(ldata))
    d_ = wcd.Disk(sp_, "sparse.mkv")
    hole = d_.have()
    check(wcd.ebml_total(long_) == len(ldata) and wcd.ebml_total(os.path.join(tmp, "film_ac3.mp4")) == 0 and
          d_.size == len(ldata) and (200000 <= hole <= 200000 + 65536 or hole == len(ldata)),
          "(rc14) a Matroska file says its whole size in its first bytes (%d; an MP4 does not); of a "
          "sparse file - a torrent's, pieces out of order - what is there is its first run of data "
          "(%d of %d%s)" % (len(ldata), hole, len(ldata),
                            "" if hole < len(ldata) else ": this filesystem reports no holes"))
    srvd.terminate()
    sod = srvd.communicate(timeout=10)[0]
    check("Traceback" not in sod and "reading the page's pick from --media-dir itself - it is still being "
          "written" in sod, "(rc14) --media-dir: no traceback, and whmcast says what it reads (%r)" % sod[-100:])
    fp.close()

    # (rc7) THE DIRECT LANE: whmcast sends every panel its copy itself, the
    # ingest (One) stamps each frame's and bundle's due and sends nothing on
    one, two, three = FakePanel(name="One"), FakePanel(name="Two"), FakePanel(name="Three")
    one.peers = [("Two", "127.0.0.1:%d" % two.port), ("Three", "127.0.0.1:%d" % three.port)]
    oh = "127.0.0.1:%d" % one.port

    def direct_cast(*extra):
        for f in (one, two, three):
            with f.lock:
                f.frames.clear(); f.sound.clear(); f.queries.clear()
        return run("whmcast.py", "--host", oh, "--file", clipa, "--fps", "10", "--token", TOK, *extra)

    rc, out = direct_cast()
    oq = [q for k, q in one.queries if k == "frame"]
    ok_one = len(oq) >= 25 and all(q.get("direct") == "1" and "due" not in q for q in oq)
    # each member's frames: One's, the same bytes, due = One's tsf for its pts, via One, its seq
    def same_frames(f):
        fq = [q for k, q in f.queries if k == "frame"]
        if len(fq) != len(oq):
            return False, "%d frames of One's %d" % (len(fq), len(oq))
        for i, (a, b) in enumerate(zip(oq, fq)):
            if (b.get("via") != "One" or b.get("pts") != a.get("pts") or b.get("seq") != str(i + 1) or
                    b.get("due") != str(10 ** 12 + 1000 * int(a.get("pts"))) or "direct" in b):
                return False, "frame %d: %s" % (i, b)
        bo = [x[5] for x in one.frames]
        bm = [x[5] for x in f.frames]
        return bo == bm, "every one, as One had it"
    r2, w2 = same_frames(two)
    r3, w3 = same_frames(three)
    check(rc == 0 and ok_one and r2 and r3 and "direct: One stamps" in out,
          "(rc7) whmcast sends every panel its frames itself: One %d with direct=1; Two and Three "
          "each One's frames, their due One's tsf, via One, One's seq (Two: %s; Three: %s)" %
          (len(oq), w2, w3))
    os_ = [q for k, q in one.queries if k == "sound"]
    snd_ok = len(os_) > 5 and all(q.get("direct") == "1" for q in os_)
    for f in (two, three):
        fs = [q for k, q in f.queries if k == "sound"]
        snd_ok &= len(fs) == len(os_) and all(
            b.get("via") == "One" and b.get("due") == str(10 ** 12 + int(a.get("pts"))) and
            b.get("s") == a.get("s") and "direct" not in b for a, b in zip(os_, fs))
        snd_ok &= [x[5] for x in f.sound] == [x[5] for x in one.sound]
    check(rc == 0 and snd_ok, "(rc7) ...and its sound: every bundle to One (direct=1) and to Two and "
          "Three, each due at One's tsf for it, via One, the same packets (%d bundles)" % len(os_))
    check("direct to Two" in out and "Three" in out.split("direct to")[-1],
          "(rc7) whmcast's last line says what each panel took (%r)" % out.strip().splitlines()[-1][-110:])
    # a panel before rc7 in the fleet: the ingest relays, as before
    three.old = True
    rc, out = direct_cast()
    oq = [q for k, q in one.queries if k == "frame"]
    check(rc == 0 and oq and not any("direct" in q for q in oq) and not two.frames and
          not three.frames and "is before 0.76.0-rc7" in out,
          "(rc7) a panel before rc7 (404 on /stream/peers): One relays as before, nothing sent to "
          "the others, and whmcast says why (%r)" % [l for l in out.splitlines() if "cast goes" in l][:1])
    three.old = False
    rc, out = direct_cast("--relay")
    oq = [q for k, q in one.queries if k == "frame"]
    check(rc == 0 and oq and not any("direct" in q for q in oq) and not two.frames,
          "(rc7) --relay: only to One, as before")
    one.old = True                  # the ingest itself before rc7
    rc, out = direct_cast()
    check(rc == 0 and not two.frames and "before 0.76.0-rc7" in out,
          "(rc7) an ingest before rc7: relayed, and said")
    one.old = False
    # a member that refuses (a wrong token there): whmcast stops sending to it, says so, casts on
    two.token = "f" * 24
    rc, out = direct_cast()
    check(rc == 0 and not two.frames and not three.frames and "answered HTTP 401" in out,
          "(rc7) a member that refuses the token at the probe: the ingest relays, and whmcast says "
          "which and why")
    two.token = TOK
    # a member that cannot take them mid-cast (it does not hear One now):
    # the cast goes back to the relay - One sends every frame on again
    two.refuse = {5: (409, "via names no panel this one hears now (its fresh peers: 'sync status' "
                          "there) - the sender sends through the ingest then")}
    rc, out = direct_cast()
    two.refuse = {}
    oq = [q for k, q in one.queries if k == "frame"]
    nd = [q.get("direct") == "1" for q in oq]
    back = nd and nd[0] and not nd[-1] and nd == sorted(nd, reverse=True)
    check(rc == 0 and back and "from here" in out and "then relayed" in out and
          len([q for k, q in two.queries if k == "frame"]) <= 8,
          "(rc7) a member that stops hearing the ingest mid-cast: from the next frame One relays "
          "again (direct=1 on %d of One's %d), and whmcast says so" % (sum(nd), len(nd)))
    # (0.76.0-rc8) THE STRIPS: every panel says which columns it shows; each
    # is sent only its own - the ingest too - the same pixels as the whole
    # frame's columns (RLE: exact), nothing to a panel off the canvas, and
    # whole frames when one panel says nothing (before rc8)
    for i, f in enumerate((one, two, three)):
        f.strip = i
    rc, out = direct_cast("--size", "192x64", "--codec", "rle")
    fq = {f.name: [q for k, q in f.queries if k == "frame"] for f in (one, two, three)}
    shape = all(q.get("w") == "64" and q.get("x") == str(64 * i) for i, f in enumerate((one, two, three))
                for q in fq[f.name])
    order = all(q.get("direct") == "1" for q in fq["One"]) and all(
        "due" in q and q.get("via") == "One" for f in (two, three) for q in fq[f.name])
    seqs = [q.get("seq") for q in fq["Two"]] == [str(i + 1) for i in range(len(fq["One"]))]
    lastpx = {f.name: (f.last, fq[f.name][-1].get("pts")) for f in (one, two, three)}
    check(rc == 0 and len(fq["One"]) >= 25 and shape and order and seqs and
          "each its own strip (One 0, Two 1, Three 2)" in out,
          "(rc8) strips: every panel is sent only its 64 columns (w=64, x=64 x its strip) - the "
          "ingest with direct=1, the others with One's due and seq (One %d frames)" % len(fq["One"]))
    rc, out = direct_cast("--size", "192x64", "--codec", "rle", "--relay")
    w0, h0, px0 = one.last
    pts0 = [q for k, q in one.queries if k == "frame"][-1].get("pts")
    same = w0 == 192 and all(
        lp[1] == pts0 and lp[0][0] == 64 and lp[0][2] == b"".join(
            px0[(y * 192 + 64 * i) * 3:(y * 192 + 64 * i + 64) * 3] for y in range(64))
        for i, lp in enumerate(lastpx.values()))
    check(rc == 0 and same, "(rc8) ...each strip's pixels are its columns of the whole frame "
          "(the last frame, RLE, against the same cast relayed whole: pts %s)" % pts0)
    rc, out = direct_cast("--size", "128x64")
    fq = {f.name: [q for k, q in f.queries if k == "frame"] for f in (one, two, three)}
    check(rc == 0 and fq["One"] and fq["Two"] and not fq["Three"] and
          all(q.get("x") == "64" for q in fq["Two"]),
          "(rc8) a canvas two panels wide: Three's columns are off it - nothing sent to Three; "
          "Two its strip (One %d, Two %d, Three %d)" % (len(fq["One"]), len(fq["Two"]), len(fq["Three"])))
    three.strip = None                 # a panel before rc8: whole frames, as rc7
    rc, out = direct_cast("--size", "192x64")
    fq = {f.name: [q for k, q in f.queries if k == "frame"] for f in (one, two, three)}
    check(rc == 0 and fq["Three"] and all(q.get("w") == "192" and "x" not in q
                                          for f in (one, two, three) for q in fq[f.name]),
          "(rc8) a panel that does not say its strip (before rc8): every panel gets the whole "
          "frame, as in rc7")
    for f in (one, two, three):
        f.strip = None
    # (rc8) a panel that stalls: what waits for it goes only while its due can
    # be met - Two stalls 1 s on its 6th frame (its due ~0.4 s), the frames
    # queued behind it pass their due and are dropped, not sent late; Three
    # gets every one; whmcast says each panel's figures and the reason
    two.stall = {5: 1.0}
    rc, out = direct_cast()
    two.stall = {}
    f2 = len([q for k, q in two.queries if k == "frame"])
    f1 = len([q for k, q in one.queries if k == "frame"])
    f3 = len([q for k, q in three.queries if k == "frame"])
    m = re.search(r"Two (\d+) frames, (\d+) past due before they went", out)
    check(rc == 0 and m and int(m.group(2)) >= 5 and f2 + int(m.group(2)) == f1 and f3 == f1 and
          "Two: a frame's upload" in out and "due left as it took it" in out,
          "(rc8) a panel that stalls 1 s: the frames whose due passed while they waited are dropped, "
          "not sent late (%s of %d); the others' unharmed (Three %d); each panel's upload times and "
          "due left said" % (m.group(2) if m else "?", f1, f3))
    # (rc8) a name looked up once: localhost:<port> - its address said, kept
    rc, out = run("whmcast.py", "--host", "localhost:%d" % one.port, "--file", clipa, "--fps", "10",
                  "--token", TOK, "--relay")
    check(rc == 0 and out.count("whmcast: localhost is 127.0.0.1") == 1,
          "(rc8) whmcast looks the panel's name up once and keeps the address (it says so once: %r)" %
          [l for l in out.splitlines() if "localhost is" in l][:2])
    # (rc8) a member's refusal turns the lane to the relay on its own thread
    # (Fleet.fail) - here while a frame's strips are being coded. The
    # ingest's strip still goes with direct=1, as decided for that frame;
    # through fleet.path() it went without (the lane said relay by then), the
    # ingest refused a strip on the relay (400) and whmcast ended the cast.
    # whmcast's own cast() with a stand-in panel and fleet.
    import contextlib
    import importlib.util
    import io as _io
    spec = importlib.util.spec_from_file_location("whmcast_rc8", os.path.join(TOOLS, "whmcast.py"))
    wm = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(wm)
    posts, fl_ = [], []

    class StubPanel:
        def __init__(self, host, timeout=5):
            pass

        def req(self, method, path, body=None, headers=None, retry=True):
            posts.append(path)
            if "x=" in path and "direct=1" not in path:
                return 400, "a strip (x=) goes only on the direct lane"
            return 200, "ok seq %d, due +400 ms, tsf 1000, rle %d B queued" % (len(posts), len(body))

    class StubFleet:
        def __init__(self, host, tok, want=True, fps=10, quality=90):
            self.direct, self.strips, self.strip, self.me = True, True, 0, "One"
            self.stamped = False             # (rc9) the ingest stamps here
            self.split = ""                  # (rc16) one clock
            fl_.append(self)

        def say(self):
            return "direct (a stand-in)"

        def path(self, pth):
            return pth + "&direct=1" if self.direct else pth

        def strip_set(self, w):
            return [0, 1, 2]

        def frame(self, *a, **k):
            pass

        def close(self, wait=2.0):
            pass

        def summary(self):
            return ""

        def figures(self):
            return ""

    real_strip = wm.strip_frame

    def strip_then_fail(*a, **k):        # a member refuses as the first strip is coded
        if fl_ and fl_[0].direct and len(posts) == 0:
            fl_[0].direct = False
        return real_strip(*a, **k)

    wm.Panel, wm.Fleet, wm.strip_frame = StubPanel, StubFleet, strip_then_fail
    buf = _io.StringIO()
    with contextlib.redirect_stdout(buf):
        rc = wm.cast("one", [bytes(192 * 64 * 3)] * 3, 192, 64, 10, {"one": TOK}, codec="rle")
    check(rc == 0 and len(posts) == 3 and "x=0" in posts[0] and "&direct=1" in posts[0] and
          all("x=" not in q and "direct=1" not in q for q in posts[1:]),
          "(rc8) a member refusing while a frame's strips are coded: the ingest's strip still goes "
          "with direct=1, the next frames whole and relayed, the cast goes on (%r)" %
          [q.split("?")[1][:60] for q in posts])
    # ---- (0.76.0-rc9) THE SENDER KEEPS THE CLOCK: every panel answers GET
    # /stream/clock - whmcast stamps every frame's and bundle's due on it and
    # sends every panel, One too, its own strip and the sound, via One (One's
    # own name), the seq its own; nothing goes with direct=1
    for i, f in enumerate((one, two, three)):
        f.clock, f.strip = True, i
    rc, out = direct_cast("--size", "192x64")
    fq = {f.name: [q for k, q in f.queries if k == "frame"] for f in (one, two, three)}
    sq = {f.name: [q for k, q in f.queries if k == "sound"] for f in (one, two, three)}
    n1 = len(fq["One"])
    same_seq = all([q.get("seq") for q in fq["One"]] == [q.get("seq") for q in fq[n]] and
                   [q.get("due") for q in fq["One"]] == [q.get("due") for q in fq[n]] for n in fq)
    shape = all(q.get("via") == "One" and "direct" not in q and q.get("x") == str(64 * i) and
                q.get("w") == "64" for i, n in enumerate(("One", "Two", "Three")) for q in fq[n])
    # the dues on one anchor: due - pts*1000 the same for every frame and bundle
    anch = {int(q["due"]) - 1000 * int(q["pts"]) for n in fq for q in fq[n]} | \
        {int(q["due"]) - int(q["pts"]) for n in sq for q in sq[n]}
    check(rc == 0 and n1 >= 25 and shape and same_seq and len(anch) == 1 and
          sq["One"] and sq["Two"] and sq["Three"] and "stamped: whmcast keeps the clock" in out and
          "each its own strip (One 0, Two 1, Three 2)" in out,
          "(rc9) stamped: every panel (One too) is sent its strip with whmcast's due, via One, one seq "
          "for all; the sound to every panel; frames and sound on one anchor (%d frames; anchors %d)" %
          (n1, len(anch)))
    m = re.search(r"done - (\d+) sent, (\d+) accepted, (\d+) skipped", out)
    check(rc == 0 and m and int(m.group(3)) <= 1 and "the fleet's clock to within" in out,
          "(rc9) ...the clock asked of the panels, the pace kept (%s)" % (m.group(0) if m else out[-200:]))
    # One stalls 1 s on its 6th frame: Two and Three are sent every frame, the
    # sender keeps its pace; One drops what passed its due
    one.stall = {5: 1.0}
    rc, out = direct_cast("--size", "192x64", "--lead", "400")
    one.stall = {}
    fq = {f.name: [q for k, q in f.queries if k == "frame"] for f in (one, two, three)}
    m = re.search(r"done - (\d+) sent, (\d+) accepted, (\d+) skipped", out)
    sent = int(m.group(1)) if m else -1
    check(rc == 0 and m and int(m.group(3)) <= 1 and len(fq["Two"]) == sent and
          len(fq["Three"]) == sent and len(fq["One"]) < sent and "One" in out and
          "past due before they went" in out,
          "(rc9) One stalls 1 s: Two and Three are sent all %d frames, the sender keeps its pace; One "
          "drops what passed its due (%d sent to it)" % (sent, len(fq["One"])))
    # adaptive quality: Two's link slow (every upload 0.12 s at 10 fps): its
    # quality falls to --qmin, the others' stay; the figures say so
    two.delay = 0.12
    rc, out = direct_cast("--size", "192x64", "--qmin", "40", "--lead", "1000")
    two.delay = 0.0
    mt = re.search(r"Two: .*quality (\d+)\.\.(\d+)", out)
    m3 = re.search(r"Three: .*quality (\d+)\.\.(\d+)", out)
    sz = {f.name: [r[5] for r in f.frames] for f in (two, three)}
    late2 = sum(sz["Two"][-10:]) / max(1, len(sz["Two"][-10:]))
    late3 = sum(sz["Three"][-10:]) / max(1, len(sz["Three"][-10:]))
    check(rc == 0 and mt and m3 and int(mt.group(1)) == 40 and int(m3.group(1)) >= 80 and
          late2 < late3,
          "(rc9) adaptive quality: Two's slow link takes its quality down to --qmin (%s), Three's "
          "stays (%s); Two's last frames %.0f B, Three's %.0f B" % (
              "quality %s..%s" % mt.groups() if mt else "?",
              "quality %s..%s" % m3.groups() if m3 else "?", late2, late3))
    # ...and one stall is not a slow link: Two stalls 1 s once (lead 400 ms):
    # the frames queued behind it pass their due - one step down, not one a
    # frame (they were coded before the step); its uploads otherwise quick
    two.stall = {5: 1.0}
    rc, out = direct_cast("--size", "192x64", "--qmin", "40", "--lead", "400")
    two.stall = {}
    mt = re.search(r"Two: .*quality (\d+)\.\.(\d+)", out)
    md = re.search(r"Two \d+ frames(?:, (\d+) late)?(?:, (\d+) past due before they went)?", out)
    behind = sum(int(x or 0) for x in md.groups()) if md else 0
    check(rc == 0 and mt and behind >= 3 and int(mt.group(1)) >= 80,
          "(rc9) one stall is not a slow link: Two stalled 1 s, %d frames late or past due behind "
          "it, its quality one step down at most (%s)" % (
              behind, "quality %s..%s" % mt.groups() if mt else "?"))
    # a panel before rc9 (no clock): rc8's direct lane, One stamps - and said
    three.clock = False
    rc, out = direct_cast()
    oq = [q for k, q in one.queries if k == "frame"]
    check(rc == 0 and oq and all(q.get("direct") == "1" for q in oq) and
          "before 0.76.0-rc9 (no /stream/clock)" in out,
          "(rc9) a panel before rc9: One stamps, as in rc8, and whmcast says why")
    three.clock = True
    rc, out = direct_cast("--clock", "ingest")
    oq = [q for k, q in one.queries if k == "frame"]
    check(rc == 0 and oq and all(q.get("direct") == "1" for q in oq) and "direct: One stamps" in out,
          "(rc9) --clock ingest: rc8's way on an rc9 fleet")
    # --log: a row for every frame and bundle to every panel
    lg = os.path.join(tmp, "cast.csv")
    rc, out = direct_cast("--log", lg)
    rows = open(lg).read().splitlines() if os.path.exists(lg) else []
    names = {r.split(",")[1] for r in rows[1:] if r.count(",") > 3}
    check(rc == 0 and len(rows) > 60 and rows[0].startswith("t,panel,kind,k,pts_ms,seq,quality") and
          names == {"One", "Two", "Three"},
          "(rc9) --log: a CSV row for every frame and bundle to every panel (%d rows)" % len(rows))
    # ---- (0.76.0-rc10) THE CUSHION AND THE HOLDS. rc9's bench: every
    # panel's replies held 1.0-1.5 s at a time, all panels at once; rc9's
    # 800 ms lead lost every frame behind a hold, and its adaptive quality
    # took each hold for a slow link. The lead now fits the panels' ring
    # (slots and ahead from GET /stream/clock, rc10; rc9's 34 and 1500
    # when it does not say), the sound goes its own lead ahead, and a hold
    # moves no quality
    def leads(f, kind):
        v = sorted(int(q["_left"]) for k, q in f.queries if k == kind and "_left" in q)
        return v[len(v) // 2] if v else None
    for f in (one, two, three):
        f.ring = (34, 1500)
    rc, out = direct_cast("--size", "192x64")
    lf = [leads(f, "frame") for f in (one, two, three)]
    ls = [leads(f, "sound") for f in (one, two, three)]
    check(rc == 0 and "lead 1300 ms, the sound's 1300" in out and
          all(x is not None and 1200 <= x <= 1310 for x in lf + ls),
          "(rc10) the lead fits the panels' ring: 1300 ms at 10 fps, and the frames and the sound "
          "reach every panel that far ahead (frames %s ms, sound %s ms, the median)" % (lf, ls))
    rc, out = direct_cast("--size", "192x64", "--fps", "30")
    check(rc == 0 and "lead 1000 ms, the sound's 1300" in out,
          "(rc10) ...at 30 fps 1000 ms (30 of the ring's 34 slots), the sound still 1300")
    two.ring = (20, 1500)
    rc, out = direct_cast("--size", "192x64", "--fps", "20")
    two.ring = (34, 1500)
    check(rc == 0 and "lead 800 ms, the sound's 1300" in out,
          "(rc10) ...a panel whose ring is smaller (20 slots) sets the fleet's: 800 ms at 20 fps")
    for f in (one, two, three):
        f.ring = None
    rc, out = direct_cast("--size", "192x64", "--fps", "20")
    check(rc == 0 and "lead 1300 ms, the sound's 1300" in out,
          "(rc10) ...an rc9 panel (it does not say its ring): rc9's 34 slots, 1300 ms at 20 fps")
    # every panel held 1 s at once, twice: the lead rides it out, the
    # quality stays where it was
    for f in (one, two, three):
        f.ring, f.stall = (34, 1500), {5: 1.0, 15: 1.0}
    rc, out = direct_cast("--size", "192x64")
    for f in (one, two, three):
        f.stall = {}
    m = re.search(r"done - (\d+) sent, (\d+) accepted", out)
    got = {f.name: len([q for k, q in f.queries if k == "frame"]) for f in (one, two, three)}
    qs = re.findall(r"whmcast:   (\w+): .*?quality (\d+)\.\.(\d+)", out)
    hl = re.findall(r"(\d+) held replies ridden out", out)
    check(rc == 0 and m and all(v == int(m.group(1)) for v in got.values()) and
          "past due before they went" not in out and len(qs) == 3 and
          all(int(lo) == 90 for _, lo, _ in qs) and len(hl) == 3,
          "(rc10) every panel held 1 s at once, twice: every frame reached every panel (%s of %s), "
          "none past due, the quality stays (%s), the holds counted as holds (%s)" % (
              got, m.group(1) if m else "?", ", ".join("%s %s..%s" % x for x in qs), hl))
    # the byte cap: from the link (latency + bytes / bandwidth), not the
    # whole upload; none while the sizes do not vary
    sys.path.insert(0, TOOLS)
    import whmcast as wc                    # noqa: E402
    mb = wc.Member.__new__(wc.Member)
    c1 = l1 = b1 = None
    mb.cap = "-"
    if hasattr(mb, "fit_link"):             # (a whmcast before rc10 has none: FAIL)
        mb.fit = collections.deque(((b, 15.0 + b / 250.0) for b in range(1000, 7001, 250)),
                                   maxlen=48)
        mb.cap = mb.lat_ms = mb.bw = None
        mb.fit_link(50.0)
        c1, l1, b1 = mb.cap, mb.lat_ms, mb.bw
        mb.fit = collections.deque(((3000, 27.0 + (i % 3)) for i in range(20)), maxlen=48)
        mb.fit_link(50.0)
    check(c1 and 6000 <= c1 <= 6500 and l1 is not None and 14 <= l1 <= 16 and mb.cap is None,
          "(rc10) the byte cap from the link: 15 ms + 4 ms a KB at 20 fps - %s B (latency %.1f ms, "
          "%.0f B a ms); sizes that do not vary: no cap (%s)" % (c1, l1 or -1, b1 or -1, mb.cap))
    # ---- (0.76.0-rc11) THE STREAM. The owner's rc9 and rc10 probes: the
    # panels took the frames on time and their replies did not always come
    # back - a lost one came again only when the panel's TCP timer fired,
    # 1.0-1.5 s later, hold after hold, and whmcast waited for each. To
    # panels that say "push 1" whmcast opens one upload each (POST
    # /stream/push) and writes records into it; nothing is waited for
    def reset_push(on=True):
        for f in (one, two, three):
            f.push, f.stall, f.delay, f.push_break = on, {}, 0.0, set()
            f.rate, f.read_hold = 0, {}
            with f.lock:
                f.streams.clear(); f.ends.clear()
    reset_push()
    rc, out = direct_cast("--size", "192x64")
    m = re.search(r"done - (\d+) sent, (\d+) accepted", out)
    sent = int(m.group(1)) if m else -1
    fq = {f.name: [q for k, q in f.queries if k == "frame"] for f in (one, two, three)}
    sq = {f.name: [q for k, q in f.queries if k == "sound"] for f in (one, two, three)}
    shape = all(len(v) == sent and all(
        q.get("_push") == "1" and q["w"] == "64" and q["h"] == "64" and q["via"] == "One" and
        q["x"] == str(64 * i) and q["e"] == "jpeg" for q in v)
        for i, v in enumerate(fq.values()))
    same = all([(q["seq"], q["due"], q["pts"]) for q in v] ==
               [(q["seq"], q["due"], q["pts"]) for q in fq["One"]] for v in fq.values())
    last_due = max(int(q["due"]) for q in fq["One"]) if fq["One"] else 0
    check(rc == 0 and "streams (one upload a panel, no reply waited for)" in out and m and
          int(m.group(2)) == sent and shape and same and
          all(len(f.streams) == 1 and f.streams[0]["ended"] == "the end" for f in (one, two, three)) and
          all(len(v) >= 5 and all(q.get("_push") == "1" for q in v) for v in sq.values()),
          "(rc11) the stream: to panels that say \"push 1\" whmcast opens one upload each and "
          "writes its frames and sound as records - every panel its strip with whmcast's due, via "
          "One, one seq (%d frames, %s bundles a panel, one stream each, ended tidily)" % (
              sent, sorted({len(v) for v in sq.values()})))
    check(all(len(f.ends) == 1 and last_due < f.ends[0] <= last_due + 200000 for f in (one, two, three))
          and len({f.ends[0] for f in (one, two, three)}) == 1,
          "(rc11) ...its last record says when the cast is over: one TSF for every panel, a frame "
          "after the last one's due (%s ms after)" % sorted({(f.ends[0] - last_due) // 1000 if f.ends
                                                            else None for f in (one, two, three)}))
    lf = [leads(f, "frame") for f in (one, two, three)]
    check(all(x is not None and 1200 <= x <= 1310 for x in lf) and
          len(re.findall(r"streamed - \d+ records in 1 stream; a frame waited", out)) == 3 and
          "due left as the panel took them" in out,
          "(rc11) ...the frames reach every panel the lead ahead (%s ms), and each panel's line "
          "says its stream's figures" % lf)
    # THE STALL ITSELF: every panel's lines back held 1.5 s, three times -
    # the request's way loses the frames behind each hold; the stream none
    reset_push()
    for f in (one, two, three):
        f.stall = {3: 1.5, 12: 1.5, 21: 1.5}
    rc, out = direct_cast("--size", "192x64")
    m = re.search(r"done - (\d+) sent, (\d+) accepted", out)
    got_s = {f.name: len([q for k, q in f.queries if k == "frame"]) for f in (one, two, three)}
    ok_s = rc == 0 and m and all(v == int(m.group(1)) for v in got_s.values()) and \
        "past due before they went" not in out
    rc2, out2 = direct_cast("--size", "192x64", "--transport", "request")
    m2 = re.search(r"done - (\d+) sent, (\d+) accepted", out2)
    got_r = {f.name: len([q for k, q in f.queries if k == "frame"]) for f in (one, two, three)}
    check(ok_s and m2 and "sends a request a frame (--transport request)" in out2 and
          "past due before they went" in out2 and
          all(v <= int(m2.group(1)) - 5 for v in got_r.values()),
          "(rc11) the replies held 1.5 s, three times, on every panel: the stream brings every "
          "frame to every panel (%s of %s, none past due); a request a frame (--transport request, "
          "rc10's way) loses those behind each hold (%s of %s)" % (
              got_s, m.group(1) if m else "?", got_r, m2.group(1) if m2 else "?"))
    # (a link slower than the cast: the virtual fleet's cast shapes Two's own
    # link - tools/vfleet. A fake that READS slowly is no slow link: its
    # backlog is the reader's, its acknowledgements come in bursts)
    # A HICCUP IS NOT A SLOW LINK EITHER (the owner's rc11 probe): at 20 fps
    # Two takes nothing for 280 ms before every eighth frame - a retry
    # burst, a round trip of a few hundred ms; under the 300 ms of a stall.
    # Each time five frames queue and the queue empties again: no frame is
    # lost, and the quality stays where it was. rc11 took the waits (over
    # 90% of the frame interval, their average too) for a slow link and
    # went down a step each time it could (this cast: 80..90; on the
    # owner's network 35 within a second, and there it stayed)
    reset_push()
    two.read_hold = dict((k, 0.28) for k in range(6, 56, 8))
    for f in (one, two, three):
        with f.lock:
            f.frames.clear(); f.sound.clear(); f.queries.clear()
    rc, out = run("whmcast.py", "--host", oh, "--file", clipa, "--fps", "20", "--token", TOK,
                  "--size", "192x64")
    two.read_hold = {}
    qs = dict((n, (int(lo), int(hi))) for n, lo, hi in
              re.findall(r"whmcast:   (\w+): .*?quality (\d+)\.\.(\d+)", out))
    lt = [int(q["_left"]) for k, q in two.queries if k == "frame" and "_left" in q]
    m = re.search(r"done - (\d+) sent", out)
    sent = int(m.group(1)) if m else -1
    wt = re.search(r"Two: streamed - .*?a frame waited \d+ ms to go \(p95 (\d+), worst (\d+)\)", out)
    check(rc == 0 and len(lt) == sent and lt and min(lt) > 800 and qs.get("Two") == (90, 90) and
          wt and int(wt.group(2)) >= 100 and not re.search(r"Two \d+ frames, \d+ (late|past)", out),
          "(rc11b) a hiccup is not a slow link: at 20 fps Two takes nothing for 280 ms before "
          "every eighth frame - the frames queue (the longest wait %s ms) and the queue empties: "
          "every frame reaches it (%d of %d, the least due left %s ms), none dropped here, the "
          "quality %s" % (wt.group(2) if wt else "?", len(lt), sent, min(lt) if lt else "?",
                          "%d..%d" % qs.get("Two", (0, 0))))
    # A STALL IS NOT A SLOW LINK (the review of 2026-12-01, F1): Two takes
    # nothing for 1.2 s, once - the stream rides it out (the frames behind
    # it arrive with less left, all in time), and every frame AFTER it goes
    # as before: none dropped here, the quality where it was. rc11's first
    # guard read the way there off the frames that had sat the stall out,
    # and dropped the 1.5 s after it
    reset_push()
    two.read_hold = {8: 1.2}
    rc, out = direct_cast("--size", "192x64")
    two.read_hold = {}
    qs = dict((n, (int(lo), int(hi))) for n, lo, hi in
              re.findall(r"whmcast:   (\w+): .*?quality (\d+)\.\.(\d+)", out))
    lt = [int(q["_left"]) for k, q in two.queries if k == "frame" and "_left" in q]
    m = re.search(r"done - (\d+) sent", out)
    sent = int(m.group(1)) if m else -1
    check(rc == 0 and len(lt) >= sent - 1 and sum(1 for x in lt if x < 0) == 0 and
          qs.get("Two") == (90, 90) and lt and min(lt) < 400 and lt[-1] > 1200 and
          "long waits ridden out" in out and not re.search(r"Two \d+ frames, \d+ (late|past)", out),
          "(rc11) a stall is not a slow link: Two takes nothing for 1.2 s - the frames behind it "
          "arrive with less left (the least %s ms), none late, and those after it go as before "
          "(%d of %d reached it, the last with %s ms left; quality %s, the stall counted and "
          "ridden out)" % (min(lt) if lt else "?", len(lt), sent, lt[-1] if lt else "?",
                           "%d..%d" % qs.get("Two", (0, 0))))
    # a stream that breaks: a new one, the cast goes on
    reset_push()
    three.push_break = {10}
    rc, out = direct_cast("--size", "192x64")
    n3 = len([q for k, q in three.queries if k == "frame"])
    m = re.search(r"done - (\d+) sent", out)
    check(rc == 0 and m and len(three.streams) == 2 and n3 >= int(m.group(1)) - 3 and
          len(one.streams) == 1 and re.search(r"Three: streamed - \d+ records in 2 streams", out),
          "(rc11) Three's stream breaks at its 11th frame: whmcast opens another and the cast "
          "goes on (%d of %s frames reached it, 2 streams; One's 1)" % (n3, m.group(1) if m else "?"))
    # a panel before rc11: the requests' way for the fleet, and said
    reset_push()
    two.push = False
    rc, out = direct_cast("--size", "192x64")
    check(rc == 0 and "sends a request a frame (1 of 3 panels are before 0.76.0-rc11 (no stream))"
          in out and not one.streams and not three.streams and
          len([q for k, q in two.queries if k == "frame"]) >= 25,
          "(rc11) a panel before rc11 in the fleet: a request a frame to every panel, as rc10, "
          "and whmcast says why")
    # the records themselves
    r1 = wc.push_record("frame", "/stream/frame?w=64&h=64&pts=1500&e=jpeg&x=128&due=1000000123456"
                        "&via=One&seq=77", b"abc")
    r2 = wc.push_record("sound", "/stream/audio?sid=4000000000&s=96000&pts=2000000&n=10&skip=312"
                        "&due=1000000999999&via=One", b"wxyz")
    r3 = wc.push_record("frame", "/stream/frame?w=192&h=64&pts=0&e=rle&due=5&via=One&seq=1", b"")
    check(len(r1) == 35 and r1[:4] == b"WP\x01\x00" and
          struct.unpack_from("<IqIIHHHBB", r1, 4) == (3, 1000000123456, 77, 1500, 64, 64, 128, 1, 0)
          and r1[32:] == b"abc" and
          struct.unpack_from("<2sBBIqIHHq", r2) == (b"WP", 2, 0, 4, 1000000999999, 4000000000, 312,
                                                   10, 96000) and
          struct.unpack_from("<HB", r3, 28) == (0xFFFF, 0) and
          wc.push_end(123) == b"WP\xff\x00" + bytes(4) + struct.pack("<q", 123) + bytes(16),
          "(rc11) a record is its 32-byte header and its payload: a frame's (seq, pts, w, h, its "
          "strip's column - 0xFFFF the whole frame - JPEG or RLE), a sound's (sid, skip, packets, "
          "the first sample), the end's (when)")
    # (0.76.0-rc12) --volume: the file's sound scaled before it is encoded,
    # by the page slider's law (its square) - whmcast's own ffmpeg arguments,
    # and what they do to the clip's tone on this ffmpeg
    import array
    import math
    cmds, real_popen = [], subprocess.Popen

    def spy(cmd, *a, **k):
        cmds.append(list(cmd))
        return real_popen(cmd, *a, **k)

    def level(extra):
        pcm = subprocess.run(["ffmpeg", "-v", "error", "-i", clipa, "-vn"] + extra +
                             ["-f", "s16le", "-ac", "2", "-ar", "48000", "-"], capture_output=True).stdout
        x = array.array("h")
        x.frombytes(pcm[:len(pcm) // 2 * 2])
        return math.sqrt(sum(v * v for v in x) / max(1, len(x)))
    wc.subprocess.Popen = spy
    try:
        npk = []
        for v in (100, 50):
            wc.VOLUME = v
            npk.append(sum(1 for _ in wc.ogg_opus(clipa, 128)) - 1)
    finally:
        wc.subprocess.Popen, wc.VOLUME = real_popen, 100
    af = [c[c.index("-af") + 1] if "-af" in c else None for c in cmds]
    l100, l50 = level([]), level(["-af", af[1]] if len(af) == 2 and af[1] else [])
    rc, out = run("whmcast.py", "--host", oh, "--file", clipa, "--token", TOK, "--volume", "101")
    check(af == [None, "volume=0.2500"] and min(npk) >= 140 and npk[0] == npk[1] and
          abs(l50 - 0.25 * l100) < 0.02 * l100 and rc != 0 and "--volume is 0..100" in out and
          wc.volume_gain(0) == 0 and wc.volume_gain(100) == 1,
          "(rc12) --volume 50: ffmpeg scales the file's sound to a quarter before Opus (the slider's "
          "square: %s; the tone's level %.0f of %.0f, %d packets as at 100 where nothing is added); "
          "101 is refused" % (af, l50, l100, npk[1] if len(npk) > 1 else -1))
    # (rc12) QUIET: a panel that takes no frame while frames go to it - by
    # its own word (a stream's counts, a request's 200), counted from the
    # cast's first frame, nothing with no cast on, never by the sound
    mq = wc.Member("Q", "127.0.0.1:9", TOK)
    mq.dead = "the test"                    # put() counts and queues nothing
    q0 = mq.quiet()
    mq.put("sound", "/stream/audio?x", b"", 0.0)
    q1 = mq.quiet()
    mq.put("frame", "/stream/frame?x", b"", 0.0)
    q2 = mq.quiet()
    mq.took_t -= 4.2                        # 4.2 s on: frames still going, none taken
    mq.put("frame", "/stream/frame?x", b"", 0.0)
    q3, say3 = mq.quiet(), wc.quiet_say(mq)
    with mq.cv:
        mq.s_cur = {"kind": "s", "f_ok": 1}
        mq.s_counts()                       # its stream says it took one
    q4, say4 = mq.quiet(), wc.quiet_say(mq)
    mq.took_t -= 9.0
    mq.fed_t -= 2.5                         # and the cast over for 2.5 s
    q5 = mq.quiet()
    mq.put("frame", "/stream/frame?x", b"", 0.0)    # the next cast: from its first frame
    q6 = mq.quiet()
    check(q0 == 0 and q1 == 0 and q2 < 0.1 and 4.2 <= q3 < 4.4 and say3 == " - NO FRAME TAKEN for 4 s"
          and q4 < 0.1 and say4 == "" and q5 == 0 and q6 < 0.1 and wc.QUIET_S == 3.0,
          "(rc12) a quiet panel: nothing before a cast or for the sound alone; 4.2 s of frames and "
          "none taken is said (%r); its stream's count moving ends it; a cast over is no quiet, and "
          "the next counts from its first frame (%.1f %.1f %.1f %.1f %.1f %.1f %.1f)" % (
              say3, q0, q1, q2, q3, q4, q5, q6))
    # (0.76.0-rc14) THE STEREO ACROSS THE PANELS, a file's cast (--spread):
    # each panel its own stream, one channel, mixed for its place - the left
    # end the left channel, the right end the right, the middle both, as
    # every panel plays without it. The clip: 440 Hz on the left, 880 Hz on
    # the right. Decoded as a panel decodes it (components/opus, built here)
    reset_push()
    clip_lr = os.path.join(tmp, "clip_lr.mkv")
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=192x64:rate=25", "-f", "lavfi",
                    "-i", "sine=f=440:sample_rate=48000", "-f", "lavfi", "-i", "sine=f=880:sample_rate=48000",
                    "-filter_complex", "[1:a][2:a]join=inputs=2:channel_layout=stereo[a]", "-map", "0:v",
                    "-map", "[a]", "-t", "4", "-c:v", "ffv1", "-c:a", "flac", "-y", clip_lr], check=True)
    dec = os.path.join(tmp, "opusdec")
    have_dec = build_opus_dec(dec)

    def lr_cast(*extra):
        for f in (one, two, three):
            with f.lock:
                f.frames.clear(); f.sound.clear(); f.queries.clear()
        rc, out = run("whmcast.py", "--host", oh, "--file", clip_lr, "--fps", "10", "--token", TOK,
                      "--size", "192x64", *extra)
        pk = dict((f.name, [p for x in f.sound for p in x[5]]) for f in (one, two, three))
        amp = {}
        for n, v in pk.items():
            pcm = panel_pcm(dec, v) if have_dec and v else b""
            amp[n] = (tone_amp(pcm, 440), tone_amp(pcm, 880))
        return rc, out, pk, amp
    rc0, out0, pk0, amp0 = lr_cast()
    rc1, out1, pk1, amp1 = lr_cast("--spread")
    full = 2.0 * amp0["Two"][0] if amp0["Two"][0] else 1.0     # a tone alone on its side: twice its half
    near = lambda v, w: abs(v - w) < 0.12 * full               # noqa: E731
    check(have_dec, "(rc14) the panels' decoder built here (cc, components/opus)")
    check(rc0 == 0 and pk0["One"] and pk0["One"] == pk0["Two"] == pk0["Three"] and
          all(p[0] & 4 for p in pk0["One"]) and all(near(a, full / 2) and near(b, full / 2)
                                                    for a, b in amp0.values())
          and "stereo across" not in out0,
          "(rc14) without --spread every panel gets the one two-channel stream and plays the mix of "
          "both, as before: 440 and 880 Hz each at half (%s)" % ", ".join(
              "%s %.0f/%.0f" % (n, a, b) for n, (a, b) in amp0.items()))
    check(rc1 == 0 and all(pk1[n] and not any(p[0] & 4 for p in pk1[n]) for n in pk1) and
          len(pk1["One"]) == len(pk1["Two"]) == len(pk1["Three"]) and
          near(amp1["One"][0], full) and near(amp1["One"][1], 0) and
          near(amp1["Two"][0], full / 2) and near(amp1["Two"][1], full / 2) and
          near(amp1["Three"][0], 0) and near(amp1["Three"][1], full) and
          "the stereo across the panels: One 100% L + 0% R, Two 50% L + 50% R, Three 0% L + 100% R" in out1
          and "(the stereo across the panels)" in out1,
          "(rc14) --spread: each panel its own one-channel stream, mixed for its place - One the left "
          "(440 Hz) alone, Three the right (880 Hz) alone, Two both at half, as it played before "
          "(440/880 Hz: %s; full is %.0f)" % (", ".join("%s %.0f/%.0f" % (n, a, b)
                                                         for n, (a, b) in amp1.items()), full))
    s1 = dict((f.name, [(x[1], x[3]) for x in f.sound]) for f in (one, two, three))
    check(s1["One"] and s1["One"] == s1["Two"] == s1["Three"] and
          len(set(x[0] for f in (one, two, three) for x in f.sound)) == 1,
          "(rc14) ...the three streams on one sample clock: the same stream id, each bundle the same "
          "first sample and count on every panel (%d bundles)" % len(s1["One"]))
    # (rc16) TWO CLOCKS: Two and Three on another access point (the owner's
    # split, 310 s apart) - whmcast says so and casts nothing
    two.tsf_off = three.tsf_off = -310461000
    rc5, out5, pk5, amp5 = lr_cast()
    two.tsf_off = three.tsf_off = 0
    check(rc5 == 1 and "THE PANELS ARE ON TWO CLOCKS: Two is -310.5 s, Three is -310.5 s from One's" in out5
          and "whm_split_check.sh" in out5 and not any(pk5.values()) and
          not any(f.frames for f in (one, two, three)),
          "(rc16) panels on two access points' clocks (Two and Three 310 s from One): whmcast says "
          "which and by how much, and sends no frame and no sound (exit 1)")
    rc6, out6, pk6, amp6 = lr_cast()
    check(rc6 == 0 and "TWO CLOCKS" not in out6 and pk6["One"] and pk6["One"] == pk6["Two"],
          "(rc16) ...and on one clock again it casts as before")
    for f in (one, two, three):
        f.strip = None
    rc2, out2, pk2, amp2 = lr_cast("--spread")
    for i, f in enumerate((one, two, three)):
        f.strip = i
    check(rc2 == 0 and pk2["One"] and pk2["One"] == pk2["Two"] == pk2["Three"] and
          all(p[0] & 4 for p in pk2["One"]) and "--spread: the panels show no strips" in out2,
          "(rc14) --spread where the panels show no strips: whmcast says so, and every panel gets "
          "the mono mix as before")
    check(wc.spread_gains(0, [0]) == (0.5, 0.5) and wc.spread_gains(0, [0, 1]) == (1.0, 0.0) and
          wc.spread_gains(1, [0, 1]) == (0.0, 1.0) and
          [round(a, 3) for a, _ in (wc.spread_gains(i, range(4)) for i in range(4))] == [1.0, 0.667, 0.333, 0.0]
          and wc.spread_gains(5, [2, 5, 9]) == (0.5, 0.5) and wc.spread_gains(7, [0, 1, 2]) == (0.5, 0.5)
          and all(abs(sum(wc.spread_gains(i, range(n))) - 1.0) < 1e-9 for n in range(1, 9) for i in range(n)),
          "(rc14) the law: a panel's place by its strip's rank, evenly spaced - 2 panels L and R; 4: "
          "100, 67, 33, 0% of the left; one panel, or a strip not among them, the mono mix; the two "
          "gains sum to 1 for any count")
    reset_push(False)
    for f in (one, two, three):
        f.clock, f.strip = False, None
    for f in (one, two, three):
        f.close()
finally:
    shutil.rmtree(tmp, ignore_errors=True)
print("TOOLS: %s" % ("ALL PASS" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)
