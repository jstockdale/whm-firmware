# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""THE SCREEN SIMULATOR (0.74.2-rc10): driving panels, and pictures.

A Panel is one simulator process (driver.c): one panel's own copy of
ui.c's statics, its own settings, its own world. A strip is n of them
given the same world and the same frame times, each told its place
('ui wander i n spd'); stitch() lays their glass side by side."""
import struct
import subprocess
import tempfile
import zlib

W = H = 64
FB = W * H * 3


class Panel:
    def __init__(self, exe):
        self.log = tempfile.TemporaryFile()
        self.p = subprocess.Popen([exe], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=self.log)

    def cmd(self, line):
        self.p.stdin.write((line + "\n").encode())
        self.p.stdin.flush()
        r = self.p.stdout.readline().decode().strip()
        if r != "OK":
            raise RuntimeError("panel refused %r: %r" % (line, r))

    def world(self, **kv):
        for k, v in kv.items():
            if isinstance(v, bool):
                v = int(v)
            self.cmd("w %s %s" % (k.replace("__", "."), v))

    def _frame(self, line):
        self.p.stdin.write((line + "\n").encode())
        self.p.stdin.flush()
        hdr = self.p.stdout.readline().decode().split()
        if len(hdr) != 3 or hdr[0] != "F":
            raise RuntimeError("bad frame reply %r to %r" % (hdr, line))
        n = int(hdr[2]) * H * 3
        fb = self.p.stdout.read(n)
        if len(fb) != n:
            raise RuntimeError("short frame")
        if int(hdr[1]):
            raise RuntimeError("%r called a loud stand-in:\n%s" % (
                line, self.logtext()[-2000:]))
        return fb

    def frame(self, scr, t, entering=False, tsf=True):
        return self._frame("f %s %d %d %d" % (scr, int(entering), t, int(tsf)))

    def text_frame(self, t, tsf=True):
        return self._frame("x %d %d" % (t, int(tsf)))

    def glass(self, w):
        self.cmd("glass %d" % w)

    def ask(self, line, tag):
        self.p.stdin.write((line + "\n").encode())
        self.p.stdin.flush()
        r = self.p.stdout.readline().decode().rstrip("\n")
        if not r.startswith(tag + " "):
            raise RuntimeError("bad reply %r to %r" % (r, line))
        return r[len(tag) + 1:]

    def console(self, line):
        """console.c's 'mp3' verb: (its return code, what it printed)"""
        self.p.stdin.write(("c " + line + "\n").encode())
        self.p.stdin.flush()
        hdr = self.p.stdout.readline().decode().split()
        if len(hdr) != 4 or hdr[0] != "C":
            raise RuntimeError("bad console reply %r to %r" % (hdr, line))
        out = self.p.stdout.read(int(hdr[3])).decode(errors="replace")
        if int(hdr[2]):
            raise RuntimeError("%r called a loud stand-in:\n%s" % (
                line, self.logtext()[-2000:]))
        return int(hdr[1]), out

    def setting(self, ty, key):
        v = self.ask("g %s %s" % (ty, key), "V")
        return None if v == "none" else v

    def look(self, tsf):
        return self.ask("look %d" % tsf, "L")

    def logtext(self):
        self.log.seek(0)
        return self.log.read().decode(errors="replace")

    def close(self):
        try:
            self.p.stdin.write(b"q\n")
            self.p.stdin.close()
        except OSError:
            pass
        self.p.wait()


def px(fb, x, y, w=W):
    i = (y * w + x) * 3
    return fb[i], fb[i + 1], fb[i + 2]


def stitch(fbs):
    """n panels' glass, left to right: rows of n*64 pixels"""
    n = len(fbs)
    out = bytearray(n * FB)
    for y in range(H):
        for k, fb in enumerate(fbs):
            out[(y * n * W + k * W) * 3:(y * n * W + (k + 1) * W) * 3] = \
                fb[y * W * 3:(y + 1) * W * 3]
    return bytes(out)


def crop(img, iw, x0, y0, w, h):
    rows = []
    for y in range(y0, y0 + h):
        rows.append(img[(y * iw + x0) * 3:(y * iw + x0 + w) * 3])
    return b"".join(rows)


def png(path, w, h, rgb, scale=1, led=False, gap=0, seams=0):
    """rgb: w*h*3. scale > 1 draws each pixel as a block - led=True as a lit
    LED in a dark cell, the way the glass reads in a photo; seams=n marks
    the panel edges of an n-panel strip with a 'gap'-pixel bezel."""
    if scale == 1 and not seams:
        raw = b"".join(b"\x00" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
        ow, oh = w, h
    else:
        pw = w // seams if seams else w
        ow = w * scale + (seams - 1) * gap if seams else w * scale
        oh = h * scale
        bg = (14, 14, 18) if led else (0, 0, 0)
        rows = []
        for y in range(h):
            for sy in range(scale):
                line = bytearray()
                for x in range(w):
                    if seams and x and x % pw == 0:
                        line += bytes((40, 40, 46)) * gap
                    r, g, b = rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]
                    for sx in range(scale):
                        lit = True
                        if led:
                            e = scale // 8 + 1
                            lit = e <= sx < scale - e and e <= sy < scale - e
                        line += bytes((r, g, b)) if lit else bytes(bg)
                rows.append(b"\x00" + bytes(line))
        raw = b"".join(rows)

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(
        ">IIBBBBB", ow, oh, 8, 2, 0, 0, 0)) + chunk(
        b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(data)
