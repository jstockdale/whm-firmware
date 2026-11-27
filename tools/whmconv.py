#!/usr/bin/env python3
"""whmconv.py - anything ffmpeg reads -> .whm, and .whm checking (docs/MEDIA.md).

  python3 tools/whmconv.py in.mp4 out.whm --size 128x64 --fps 12 [--loop]
  python3 tools/whmconv.py --check movie.whm         # the panel's own rules

Frames stream from one ffmpeg pipe (raw RGB at the target size and rate),
so a GIF keeps its own frame timing and nothing is decoded up front.
Limits are the firmware's: width 1..512 (8 panels), height 1..64,
0 < fps <= 60. Needs ffmpeg on PATH. Exit 0 ok, 1 refused/invalid,
2 bad arguments or missing dependency.
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys

MAX_W, MAX_H, MAX_FPS = 512, 64, 60
HDR = struct.Struct("<4sBBHHHII12x")          # 32 bytes, docs/MEDIA.md


def need_ffmpeg():
    if not shutil.which("ffmpeg"):
        sys.exit("whmconv: needs ffmpeg on PATH (apt install ffmpeg / brew install ffmpeg)")


def parse_size(s):
    try:
        w, h = (int(v) for v in s.lower().split("x"))
    except ValueError:
        raise SystemExit("bad --size %r (want WxH, e.g. 128x64)" % s)
    if not (1 <= w <= MAX_W and 1 <= h <= MAX_H):
        raise SystemExit("--size %dx%d outside 1..%d x 1..%d" % (w, h, MAX_W, MAX_H))
    return w, h


def rle(raw, w, h):
    """RGB888 row-RLE: runs [len 1..255, r, g, b] that end at each row."""
    out = bytearray()
    for y in range(h):
        row = raw[y * w * 3:(y + 1) * w * 3]
        px = [row[i:i + 3] for i in range(0, w * 3, 3)]
        x = 0
        while x < w:
            c = px[x]
            n = 1
            while x + n < w and n < 255 and px[x + n] == c:
                n += 1
            out.append(n)
            out += c
            x += n
    return bytes(out)


def frames_raw(path, w, h, fps):
    """Yield w*h*3 RGB frames at fps, as ffmpeg decodes them."""
    need_ffmpeg()
    p = subprocess.Popen(["ffmpeg", "-v", "error", "-i", path, "-vf",
                          "fps=%g,scale=%d:%d:flags=lanczos" % (fps, w, h),
                          "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
                         stdout=subprocess.PIPE)
    n = w * h * 3
    done = False
    try:
        while True:
            b = p.stdout.read(n)
            if len(b) < n:
                done = True
                break
            yield b
    finally:
        p.stdout.close()
        if not done:
            # the consumer stopped early (a refusal, Ctrl-C): ffmpeg dies of
            # the closed pipe, which is not a decode error - say nothing
            p.kill()
            p.wait()
        elif p.wait() != 0:
            raise SystemExit("whmconv: ffmpeg could not decode %s" % path)


def check(path):
    """The firmware's .whm rules (whm_media.c fp_open/fp_index), plus RLE."""
    d = open(path, "rb").read()
    if len(d) < 32:
        return "shorter than the 32 B header"
    magic, ver, flags, w, h, q, n, loop = HDR.unpack_from(d)
    if magic != b"WHMV":
        return "magic is not WHMV"
    if ver != 1:
        return "version %d (want 1)" % ver
    if not (1 <= w <= MAX_W and 1 <= h <= MAX_H):
        return "size %dx%d outside 1..%d x 1..%d" % (w, h, MAX_W, MAX_H)
    if not (1 <= q <= MAX_FPS * 256):
        return "fps_q8 %d outside 1..%d" % (q, MAX_FPS * 256)
    if not 1 <= n <= (1 << 18) or n > (len(d) - 32) // 8:
        return "frame count %d impossible for %d bytes" % (n, len(d))
    off, cap = 32, w * h * 4
    for i in range(n):
        if off + 4 > len(d):
            return "frame %d: no size word" % i
        sz = struct.unpack_from("<I", d, off)[0]
        if sz < 4 or sz % 4 or sz > cap or sz > len(d) - off - 4:
            return "frame %d: size %d invalid (4..%d, multiple of 4, inside the file)" % (i, sz, cap)
        p, x, y, k = d[off + 4:off + 4 + sz], 0, 0, 0
        while y < h:
            if k + 4 > sz or p[k] == 0 or p[k] > w - x:
                return "frame %d: RLE does not decode to %dx%d" % (i, w, h)
            x += p[k]
            k += 4
            if x == w:
                x, y = 0, y + 1
        if k != sz:
            return "frame %d: %d trailing bytes" % (i, sz - k)
        off += 4 + sz
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("inp", nargs="?")
    ap.add_argument("out", nargs="?")
    ap.add_argument("--size", default="128x64")
    ap.add_argument("--fps", type=float, default=12)
    ap.add_argument("--loop", action="store_true")
    ap.add_argument("--check", metavar="WHM", help="validate a .whm and exit")
    a = ap.parse_args()
    if a.check:
        if not os.path.isfile(a.check):
            print("whmconv: no such file: %s" % a.check, file=sys.stderr)
            sys.exit(2)
        why = check(a.check)
        print("%s: %s" % (a.check, why or "ok"))
        sys.exit(1 if why else 0)
    if not a.inp or not a.out:
        ap.error("need IN and OUT (or --check FILE)")
    w, h = parse_size(a.size)
    if not 0 < a.fps <= MAX_FPS:
        ap.error("--fps must be in (0, %d]" % MAX_FPS)
    if not os.path.exists(a.inp):
        print("whmconv: no such file: %s" % a.inp, file=sys.stderr)
        sys.exit(2)
    need_ffmpeg()
    tmp = a.out + ".part"
    n = 0
    try:
        with open(tmp, "wb") as f:
            f.write(b"\0" * 32)
            for raw in frames_raw(a.inp, w, h, a.fps):
                p = rle(raw, w, h)
                f.write(struct.pack("<I", len(p)))
                f.write(p)
                n += 1
            if not n:
                sys.exit("whmconv: %s gave no frames" % a.inp)
            f.seek(0)
            f.write(HDR.pack(b"WHMV", 1, 0, w, h, int(round(a.fps * 256)), n, 1 if a.loop else 0))
    except BaseException:
        try:                                  # no half-written .part left behind
            os.unlink(tmp)
        except OSError:
            pass
        raise
    os.replace(tmp, a.out)
    print(a.out, n, "frames", "%.1fKB" % (os.path.getsize(a.out) / 1024))


if __name__ == "__main__":
    main()
