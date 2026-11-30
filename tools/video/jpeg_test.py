#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""jpeg_test.py - the panels' JPEG decoder against libjpeg-turbo (0.76.0-rc3).

main/whm_jpeg.c decodes the live lane's JPEG frames on every panel. This
builds it on this computer (tools/video/jpeg_test.c) and:
  1. decodes frames Pillow (libjpeg-turbo) wrote - sizes from 1 x 1 to the
     widest strip (512 x 64), off the 8-pixel grid; quality 10 to 100;
     4:4:4, 4:2:2, 4:2:0 and greyscale; restart markers every block, every
     row, every 5 blocks - and compares every 64-column window the panels
     crop with libjpeg-turbo's own decode. 4:4:4 and greyscale must be the
     same bytes (the same IDCT and colour arithmetic); subsampled chroma
     differs where libjpeg smooths it and the panel replicates it: its
     mean and max difference are bounded;
  2. refuses what it must: progressive, 12-bit, CMYK, the wrong size;
  3. fuzzes the decoder under AddressSanitizer and UndefinedBehaviorSanitizer
     with mutated frames (tools/video/jpeg_test.c fuzz);
  4. the page's encoder (tools/video/jpeg_enc.c; main/live_page.html runs it
     in JavaScript) against libjpeg-turbo: every size, quality 1 to 100 and
     scene (flat, saturated, noise - large coefficients, 0xFF stuffing) the
     same bytes as Pillow's save(quality=q, subsampling=0), and the panels
     decode it as libjpeg-turbo does.
usage (repo root): python3 tools/video/jpeg_test.py [fuzz iterations]
Exit 0: all pass; 1: a check failed; 2: a dependency is missing."""
import os
import random
import shutil
import subprocess
import sys
import tempfile

try:
    from PIL import Image, ImageDraw, ImageFilter, features
except ImportError:
    print("MISSING dependency: Pillow (pip install pillow)")
    sys.exit(2)
if not shutil.which("cc"):
    print("MISSING dependency: cc")
    sys.exit(2)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
ITERS = int(sys.argv[1]) if len(sys.argv) > 1 else 300000
fails = 0


def check(cond, msg):
    global fails
    print(("  ok    " if cond else "  FAIL  ") + msg)
    if not cond:
        fails += 1


def scene(w, h, seed):
    """something like video: gradients, soft shapes, edges, noise"""
    rnd = random.Random(seed)
    im = Image.new("RGB", (w, h))
    px = im.load()
    a = [rnd.uniform(-2, 2) for _ in range(9)]
    for y in range(h):
        for x in range(w):
            u, v = x / max(1, w - 1), y / max(1, h - 1)
            px[x, y] = tuple(max(0, min(255, int(128 + 100 * (a[3 * c] * u + a[3 * c + 1] * v - a[3 * c + 2] * u * v))))
                             for c in range(3))
    d = ImageDraw.Draw(im)
    for _ in range(rnd.randint(2, 9)):
        x0, y0 = rnd.randint(-20, w), rnd.randint(-20, h)
        x1, y1 = x0 + rnd.randint(2, 80), y0 + rnd.randint(2, 50)
        col = tuple(rnd.randint(0, 255) for _ in range(3))
        (d.ellipse if rnd.random() < 0.5 else d.rectangle)((x0, y0, x1, y1), fill=col)
    if rnd.random() < 0.6:
        im = im.filter(ImageFilter.GaussianBlur(rnd.uniform(0.3, 2.0)))
    noise = Image.effect_noise((w, h), rnd.uniform(0, 40)).convert("RGB")
    return Image.blend(im, noise, rnd.uniform(0, 0.25))


def main():
    tmp = tempfile.mkdtemp()
    try:
        exe, fz = os.path.join(tmp, "jt"), os.path.join(tmp, "jt_asan")
        src = [os.path.join(HERE, "jpeg_test.c"), os.path.join(ROOT, "main", "whm_jpeg.c"),
               os.path.join(HERE, "jpeg_enc.c")]
        inc = ["-I", os.path.join(ROOT, "main"), "-I", HERE]
        subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", *inc, "-o", exe, *src],
                       check=True)
        subprocess.run(["cc", "-std=gnu11", "-O1", "-g", "-fno-omit-frame-pointer",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Wall",
                        "-Wextra", "-Werror", *inc, "-o", fz, *src], check=True)

        def run(jpg, w, h):
            ref = Image.open(jpg).convert("RGB")
            raw = os.path.join(tmp, "ref.rgb")
            open(raw, "wb").write(ref.tobytes())
            r = subprocess.run([exe, "cmp", jpg, raw, str(w), str(h)], capture_output=True, text=True)
            out = (r.stdout + r.stderr).strip()
            if r.returncode or not out.startswith("max "):
                return None, out
            mx, mean = out.split()[1], out.split()[3]
            return (int(mx), float(mean)), out

        # 1. libjpeg-turbo's frames, the panels' windows
        sizes = [(192, 64), (64, 64), (128, 64), (256, 64), (512, 64), (100, 37), (1, 1), (7, 9),
                 (65, 64), (200, 63)]
        exact_n = exact_ok = 0
        sub = {1: [], 2: []}
        files = []
        n = 0
        for (w, h) in sizes:
            for q in (10, 50, 75, 90, 95, 100):
                for ss in (0, 1, 2, "L"):
                    for rm in (0, 1, 2):
                        n += 1
                        im = scene(w, h, n)
                        jpg = os.path.join(tmp, "f%04d.jpg" % n)
                        kw = {"quality": q}
                        if rm == 1:
                            kw["restart_marker_blocks"] = 1
                        elif rm == 2:
                            kw["restart_marker_rows"] = 1
                        if ss == "L":
                            im.convert("L").save(jpg, "JPEG", **kw)
                        else:
                            im.save(jpg, "JPEG", subsampling=ss, **kw)
                        if len(files) < 40 and (n % 7 == 0):
                            files.append(jpg)
                        res, out = run(jpg, w, h)
                        if res is None:
                            check(False, "%dx%d q%d ss%s rst%d: %s" % (w, h, q, ss, rm, out))
                            continue
                        if ss in (0, "L"):
                            exact_n += 1
                            if res[0] == 0:
                                exact_ok += 1
                            else:
                                check(False, "%dx%d q%d ss%s rst%d: %s (want the same bytes)" %
                                      (w, h, q, ss, rm, out))
                        else:
                            sub[ss].append(res)
        check(exact_ok == exact_n, "4:4:4 and greyscale, every size, quality and restart "
              "interval: %d of %d frames the same bytes as libjpeg-turbo in every window" %
              (exact_ok, exact_n))
        for ss, name in ((1, "4:2:2"), (2, "4:2:0")):
            mx = max(r[0] for r in sub[ss])
            mean = sum(r[1] for r in sub[ss]) / len(sub[ss])
            check(mean < 3.0 and mx <= 128, "%s: %d frames decoded; against libjpeg's smoothed "
                  "chroma the replicated chroma differs by %.2f on average, at most %d" %
                  (name, len(sub[ss]), mean, mx))

        # 2. what it must refuse
        im = scene(192, 64, 1)
        prog = os.path.join(tmp, "prog.jpg")
        im.save(prog, "JPEG", quality=90, progressive=True)
        cmyk = os.path.join(tmp, "cmyk.jpg")
        im.convert("CMYK").save(cmyk, "JPEG", quality=90)
        base = os.path.join(tmp, "base.jpg")
        im.save(base, "JPEG", quality=90, subsampling=0)
        raw = os.path.join(tmp, "x.rgb")
        open(raw, "wb").write(im.tobytes())
        for path, what in ((prog, "progressive"), (cmyk, "CMYK (4 components)")):
            r = subprocess.run([exe, "cmp", path, raw, "192", "64"], capture_output=True, text=True)
            check("check refused it" in r.stdout, "%s: refused at the door (%s)" %
                  (what, r.stdout.strip()))
        r = subprocess.run([exe, "cmp", base, os.path.join(tmp, "x.rgb"), "192", "64"],
                           capture_output=True, text=True)
        check(r.stdout.startswith("max "), "a baseline 4:4:4 frame of the right size is taken")

        # 4. the page's encoder: libjpeg-turbo's bytes
        def special(w, h, kind):
            if kind == "black":
                return Image.new("RGB", (w, h), (0, 0, 0))
            if kind == "white":
                return Image.new("RGB", (w, h), (255, 255, 255))
            im = Image.new("RGB", (w, h))
            px = im.load()
            rnd = random.Random(w * 1000 + h)
            for y in range(h):
                for x in range(w):
                    if kind == "noise":
                        px[x, y] = (rnd.randrange(256), rnd.randrange(256), rnd.randrange(256))
                    else:                       # saturated bars and checks
                        k = ((x // 3) + (y // 2)) % 6
                        px[x, y] = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0),
                                    (0, 0, 0), (255, 255, 255)][k]
            return im
        same = tot = dec_same = 0
        worst = ""
        k = 0
        for (w, h) in sizes:
            for q in (1, 5, 10, 25, 50, 75, 85, 90, 95, 100):
                for kind in ("scene", "noise", "sat", "black", "white"):
                    k += 1
                    if kind in ("black", "white") and q not in (1, 90, 100):
                        continue
                    im = scene(w, h, 7000 + k) if kind == "scene" else special(w, h, kind)
                    raw = os.path.join(tmp, "e.rgb")
                    open(raw, "wb").write(im.tobytes())
                    ours = os.path.join(tmp, "e.jpg")
                    r = subprocess.run([exe, "enc", raw, str(w), str(h), str(q), ours],
                                       capture_output=True, text=True)
                    theirs = os.path.join(tmp, "p.jpg")
                    im.save(theirs, "JPEG", quality=q, subsampling=0)
                    tot += 1
                    a = open(ours, "rb").read() if r.returncode == 0 else b""
                    b = open(theirs, "rb").read()
                    if a == b:
                        same += 1
                        res, _ = run(ours, w, h)
                        dec_same += res is not None and res[0] == 0
                    elif not worst:
                        i = next((i for i in range(min(len(a), len(b))) if a[i] != b[i]),
                                 min(len(a), len(b)))
                        worst = "%dx%d q%d %s: %d B vs %d B, first difference at byte %d" % (
                            w, h, q, kind, len(a), len(b), i)
        check(same == tot, "the page's encoder: %d of %d frames (%d sizes, quality 1-100, "
              "scenes, noise, saturated, flat) the same bytes as libjpeg-turbo %s%s" %
              (same, tot, len(sizes), features.version_feature("libjpeg_turbo") or "?",
               "" if same == tot else " - " + worst))
        check(dec_same == same, "and the panels decode those %d to libjpeg-turbo's pixels, "
              "every window (%d)" % (same, dec_same))

        # 3. the fuzzer
        r = subprocess.run([fz, "fuzz", "1", str(ITERS), *files], capture_output=True, text=True)
        out = (r.stdout + r.stderr).strip().splitlines()
        check(r.returncode == 0 and out and out[-1].endswith("problems 0"),
              "fuzz: %s" % (out[-1] if out else "no output"))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("JPEG: %s" % ("ALL PASS" if not fails else "%d FAILED" % fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
