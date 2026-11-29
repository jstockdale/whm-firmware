# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""THE SCREEN SIMULATOR (0.74.2-rc10): the checks.

usage: check.py <simulator> <png dir> <show-epoch 0|1> <span 0|1> <src dir>
(run_screens.sh builds the simulator and runs this).

HOME   the status row (the owner: "balanced"): the four labels' ink with
       equal margins and gaps within a pixel of each other, as designed
       (3 | 4 3 3 | 3), nothing off the glass, each dot 3x3 under the
       middle of its label, green or red as the panel's state.
TEXT   'text --span': n panels side by side are, pixel for pixel, the
       same frame drawn once on a glass the strip's width (the ORACLE: the
       same code without the slicing) - scale 1 and 2, 200 scroll steps.
MUSIC  'mp3 span on' and 'mp3 layout wall', in a fleet show, n = 2, 3, 5:
       - the stitched panels against the oracle, at the lead-in, the
         downbeat, the scroll's holds and steps, its wrap, the pause
         (rows the per-panel sync line reaches are left out while it is
         drawn; the paused show has none and is compared whole);
       - each panel's art = the panel's own art layout;
       - the scroll: at each phase the line is the start frame moved by
         exactly the pace's offset (1.2 s hold, 45 ms a pixel, 1.2 s
         hold, again; widths from main/gfx5x7.c's own font table);
         a line that fits is centred; the bar's fill and colour and the
         time readout follow the show's clock, not the unit's player;
       - a panel that starts late draws the frames the others drew;
       - before the downbeat, and while this unit has not opened the
         show's track, the line and the bar are not drawn;
       - each panel its own (span off, solo, a strip of 1, no fleet
         clock; the wall solo is the full layout), pixel for pixel;
       - 'mp3 span'/'layout' save what they set; the status look line.
A frame that reaches anything outside ui.c the simulator does not model
fails (its loud stand-ins)."""
import calendar
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sxlib import Panel, png, stitch  # noqa: E402

EXE, OUT = sys.argv[1], sys.argv[2]
EPOCH, SPAN = sys.argv[3] == "1", sys.argv[4] == "1"
SRC = sys.argv[5]
FAILS = []
NPASS = [0]


def check(name, ok, detail=""):
    if ok:
        NPASS[0] += 1
        print("PASS " + name)
    else:
        FAILS.append(name)
        print("FAIL " + name + (" - " + detail if detail else ""))
    return ok


# ---------------------------------------------------------------- the font
def font_widths():
    """main/gfx5x7.c's metrics_init, from its own table: ink width per
    glyph; digits forced to 5 (tabular), space 3"""
    src = open(os.path.join(SRC, "gfx5x7.c")).read()
    body = src[src.index("k_font[95 * GLYPH_ROWS] = {"):]
    body = body[:body.index("};")]
    vals = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", body)]
    assert len(vals) == 95 * 8, len(vals)
    wid = {}
    for gi in range(95):
        ch = chr(0x20 + gi)
        bits = 0
        for r in range(8):
            bits |= vals[gi * 8 + r]
        if "0" <= ch <= "9":
            wid[ch] = 5
        elif bits == 0:
            wid[ch] = 3
        else:
            first = next(c for c in range(5) if bits & (0x80 >> c))
            last = next(c for c in range(4, -1, -1) if bits & (0x80 >> c))
            wid[ch] = last - first + 1
    return wid


FW = font_widths()


def text_w(s, sc):
    if not s:
        return 0
    return (sum(FW.get(c, FW["?"]) + 1 for c in s) - 1) * sc


# ------------------------------------------------------------ frame helpers
def at(img, iw, x, y):
    i = (y * iw + x) * 3
    return tuple(img[i:i + 3])


def rows_equal(a, aw, ax0, b, bw, bx0, w, rows):
    """a[ax0:ax0+w] == b[bx0:bx0+w] on every row; first difference or None"""
    for y in rows:
        ra = a[(y * aw + ax0) * 3:(y * aw + ax0 + w) * 3]
        rb = b[(y * bw + bx0) * 3:(y * bw + bx0 + w) * 3]
        if ra != rb:
            for x in range(w):
                if ra[x * 3:x * 3 + 3] != rb[x * 3:x * 3 + 3]:
                    return (x, y, tuple(ra[x * 3:x * 3 + 3]),
                            tuple(rb[x * 3:x * 3 + 3]))
    return None


def ink_cols(img, iw, x0, x1, y0, y1, bg=(0, 0, 0)):
    return [x for x in range(x0, x1)
            if any(at(img, iw, x, y) != bg for y in range(y0, y1 + 1))]


def segments(cols, gap=3):
    """runs of ink columns; a new run where the next column is >= gap
    columns on (>= gap - 1 empty columns between)"""
    segs = []
    for x in cols:
        if segs and x - segs[-1][1] < gap:
            segs[-1][1] = x
        else:
            segs.append([x, x])
    return segs


# --------------------------------------------------------------------- HOME
C_HINT = (110, 110, 130)
DOT_OK, DOT_BAD = (40, 220, 40), (220, 50, 40)
UTC0 = calendar.timegm((2026, 11, 28, 15, 38, 0)) * 1000000
T_HOME = 7_200_000_000


def home_panel(**over):
    p = Panel(EXE)
    p.cmd("s str node One")
    w = dict(upoff=3_600_000_000 - T_HOME, walloff=UTC0 - T_HOME, sd=1,
             imu=1, env=1, rtc=1, sta=1, con=1, ip="192.168.1.20", ts=2,
             brole=1, bfresh=2, baage=0)
    w.update(over)
    p.world(**w)
    return p


def check_home():
    p = home_panel()
    p.frame("home", T_HOME, entering=True)
    fb = p.frame("home", T_HOME + 5_000_000)          # past the green pulse
    png(os.path.join(OUT, "home.png"), 64, 64, fb, scale=8, led=True)
    labs = segments(ink_cols(fb, 64, 0, 64, 46, 52))
    dots = segments(ink_cols(fb, 64, 0, 64, 55, 57))
    names = ("SD", "RTC", "IMU", "T")
    if not check("HOME four labels and four dots", len(labs) == 4 and
                 len(dots) == 4, "labels %r dots %r" % (labs, dots)):
        p.close()
        return
    lm, rm = labs[0][0], 63 - labs[3][1]
    gaps = [labs[i + 1][0] - labs[i][1] - 1 for i in range(3)]
    check("HOME margins equal (%d | %d)" % (lm, rm), lm == rm and lm > 0,
          "left %d right %d" % (lm, rm))
    check("HOME gaps within a pixel of each other %r" % gaps,
          max(gaps) - min(gaps) <= 1, "gaps %r (rc9: 8 4 2)" % gaps)
    check("HOME as designed: 3 | 4 3 3 | 3", (lm, gaps, rm) == (3, [4, 3, 3], 3),
          "%d | %r | %d" % (lm, gaps, rm))
    widths = [s[1] - s[0] + 1 for s in labs]
    want = [text_w(n, 1) for n in names]
    check("HOME every label whole on the glass (widths %r)" % widths,
          widths == want and labs[3][1] < 63,
          "widths %r want %r (rc9 ran T's crossbar off the glass)" % (widths, want))
    ok = True
    for (l0, l1), (d0, d1) in zip(labs, dots):
        full = all(at(fb, 64, x, y) == DOT_OK
                   for x in range(d0, d1 + 1) for y in range(55, 58))
        ok &= d1 - d0 == 2 and full and (d0 + d1) == (l0 + l1)
    check("HOME each dot 3x3, green, under the middle of its label", ok,
          "labels %r dots %r" % (labs, dots))
    inks = {at(fb, 64, x, y) for x in range(64) for y in range(46, 53)} - {(0, 0, 0)}
    check("HOME labels in the hint colour", inks == {C_HINT}, repr(inks))
    p.world(sd=0, rtc=0)
    fb2 = p.frame("home", T_HOME + 6_000_000)
    got = [at(fb2, 64, (d0 + d1) // 2, 56) for d0, d1 in dots]
    check("HOME a missing card and RTC: red dots, the rest green",
          got == [DOT_BAD, DOT_BAD, DOT_OK, DOT_OK], repr(got))
    png(os.path.join(OUT, "home_sd_rtc_down.png"), 64, 64, fb2, scale=8, led=True)
    p.close()


# --------------------------------------------------------------------- TEXT
def check_text(n, msg, size, speed):
    ps = []
    for i in range(n):
        q = Panel(EXE)
        q.cmd("ui wander %d %d 40" % (i, n))
        q.cmd("ui textcfg 1 %d 4 %d" % (size, speed))
        q.cmd("ui text " + msg)
        ps.append(q)
    o = Panel(EXE)
    o.glass(n * 64)
    o.cmd("ui wander 0 %d 40" % n)
    o.cmd("ui textcfg 1 %d 4 %d" % (size, speed))
    o.cmd("ui text " + msg)
    bad = None
    t0 = 9_000_000_000
    step = 1_000_000 // speed            # one pixel of scroll a frame
    for k in range(200):
        t = t0 + k * step
        st = stitch([q.text_frame(t) for q in ps])
        of = o.text_frame(t)
        d = rows_equal(st, n * 64, 0, of, n * 64, 0, n * 64, range(64))
        if d:
            bad = (k, d)
            png(os.path.join(OUT, "text_seam_fail_%d_%d.png" % (n, size)),
                n * 64, 64, st, scale=6, led=True, gap=3, seams=n)
            break
    check("TEXT --span, %d panels, size %d: the panels are one frame (200 "
          "steps)" % (n, size), bad is None,
          "step %d: strip x %d, y %d: panels %r, one frame %r (rc9: the "
          "block straddling a seam lost its right half)" % ((bad[0],) + bad[1])
          if bad else "")
    for q in ps + [o]:
        q.close()


# -------------------------------------------------------------------- MUSIC
T0 = 5_000_000_000            # the show's downbeat, on the fleet clock
DUR = 355
LONG = "Bohemian Rhapsody (Remastered 2011)"
SHORT = "Bohemian Rhapsody"
ARTIST = "Queen"
BG = (6, 6, 12)
TRACK = (13, 13, 22)
RUNC, HOLDC = (70, 255, 110), (255, 190, 40)
LAYS = {0: "full", 1: "art", 2: "info", 3: "wall"}


def show_world(title=LONG, artist=ARTIST, active=True, paused=False,
               here=True, ppos=0, start=0):
    w = dict(upoff=1_000_000 - T0, walloff=UTC0 - T0, sd=1,
             mst=1 if active else 0, midx=3, mcount=8, title=title,
             artist=artist, pos=2, dur=DUR, art=5,
             show__active=active, show__master=False, show__locked=active,
             show__beacons=40, show__paused=paused, show__track="queen.mp3",
             show__conductor="One", show__ppos=ppos)
    if EPOCH:
        w.update(show__epoch=T0, show__start=start, show__here=here)
    return w


BOOTS = [0]


def mk_panel(idx, n, lay, ovl, span, world, glass=64, boot=None):
    """a panel as after a boot with these settings stored - each booted at
    its own moment (its own uptime: what depends on it is not the fleet's);
    boot=k: the k-th boot's moment (one panel, two settings, compared)"""
    p = Panel(EXE)
    if glass != 64:
        p.glass(glass)
    for k, v in (("wand_idx", idx), ("wand_n", n), ("mus_lay", lay),
                 ("mus_ovl", ovl), ("mus_span", span)):
        p.cmd("s u8 %s %d" % (k, v))
    p.world(**world)
    if boot is None:
        BOOTS[0] += 1
        boot = BOOTS[0]
    p.world(upoff=world["upoff"] + boot * 37_123_457)
    return p


def mk_pair(a_args, b_args, world):
    """the same panel (the same boot) under two settings"""
    BOOTS[0] += 1
    return (mk_panel(*a_args, world, boot=BOOTS[0]),
            mk_panel(*b_args, world, boot=BOOTS[0]))


class Strip:
    """n panels (span on) and the oracle: one glass the width of what they
    span (the wall's: the panels after the art) drawing the same frame"""

    def __init__(self, n, lay, ovl, world, span=1):
        self.n, self.lay = n, lay
        self.ps = [mk_panel(i, n, lay, ovl, span, world) for i in range(n)]
        if lay == 3:
            self.ox, gw = 64, (n - 1) * 64
            self.o = mk_panel(1, n, lay, ovl, span, world, glass=gw)
        else:
            self.ox, gw = 0, n * 64
            self.o = mk_panel(0, n, lay, ovl, span, world, glass=gw)
        self.ow = gw

    def world(self, **kv):
        for p in self.ps + [self.o]:
            p.world(**kv)

    def frame(self, t, tsf=True):
        st = stitch([p.frame("music", t, tsf=tsf) for p in self.ps])
        return st, self.o.frame("music", t, tsf=tsf)

    def close(self):
        for p in self.ps + [self.o]:
            p.close()


def cmp_rows(lay, ovl, synced):
    """the rows the strip's one display owns (the per-panel sync line, at
    y >= 57, is each panel's own: left out while a show draws it)"""
    if lay in (2, 3):
        return range(0, 56 if synced else 64)
    if lay == 1 and not ovl:
        return range(0)
    return range(49, 57 if synced else 64)


def line_geom(lay, vw):
    """(x, y, w, scale) of the line whose scroll is checked, on the strip"""
    if lay in (2, 3):
        x0 = 64 if lay == 3 else 0
        return x0 + 1, 6, vw - x0 - 2, 2
    return 1, 50, vw - 2, 1


def sched_off(ms, over):
    hold, per = 1200, 45
    run = over * per
    q = ms % (hold + run + hold)
    return 0 if q < hold else (q - hold) // per if q < hold + run else over


def check_music(n, lay, ovl=1):
    tag = "MUSIC %s%s, %d panels" % (LAYS[lay], "" if ovl or lay != 1 else
                                     " (no overlay)", n)
    vw = n * 64
    s = Strip(n, lay, ovl, show_world())
    rows = cmp_rows(lay, ovl, True)
    lx, ly, lw, lsc = line_geom(lay, vw)
    line = LONG if lay in (2, 3) else LONG + " - " + ARTIST
    tw = text_w(line, lsc)
    over = max(0, tw - lw)
    hold, per = 1200, 45
    period = hold + over * per + hold
    times = [T0 - 700_000, T0 - 1, T0, T0 + 600_000, T0 + 1_199_999,
             T0 + 1_200_000]
    times += [T0 + (hold + per * k + 7) * 1000 for k in range(0, over + 1, max(1, over // 23))]
    times += [T0 + (hold + over * per + 600) * 1000, T0 + (period + 300) * 1000,
              T0 + 200_000_000, T0 + 9_000_000, T0 + 9_999_999, T0 + 10_000_000,
              T0 + DUR * 1_000_000, T0 + 400_000_000]
    bad, frames = None, {}
    for t in times:
        st, of = s.frame(t)
        frames[t] = (st, of)
        d = rows_equal(st, vw, s.ox, of, s.ow, 0, s.ow, rows)
        if d and not bad:
            bad = (t - T0, d)
            png(os.path.join(OUT, "music_fail_%s_%d.png" % (LAYS[lay], n)),
                vw, 64, st, scale=5, led=True, gap=3, seams=n)
    check(tag + ": the panels are one frame at every phase", bad is None,
          "t-T0 %d us: strip x %d (from %d), y %d: panels %r, one frame %r"
          % ((bad[0], bad[1][0] + s.ox, s.ox) + bad[1][1:]) if bad else "")
    if lay != 1 or ovl:
        st, of = frames[T0 + 9_000_000]
        png(os.path.join(OUT, "music_%s%s_%d.png" % (LAYS[lay], "" if ovl else
                                                     "_noovl", n)),
            vw, 64, st, scale=5, led=True, gap=3, seams=n)
    # the art: each panel's own, as its own art layout draws it
    ref = mk_panel(0, 1, 1, 0, 0, show_world())
    rf = ref.frame("music", T0 + 9_000_000)
    ref.close()
    st = frames[T0 + 9_000_000][0]
    art_rows = {0: range(0, 49), 1: range(0, 49 if ovl else 57),
                2: range(0), 3: range(0, 57)}[lay]
    panels = [0] if lay == 3 else range(n)
    d = None
    for k in panels:
        d = d or rows_equal(st, vw, k * 64, rf, 64, 0, 64, art_rows)
    check(tag + ": the art is each panel's own art layout's", d is None, repr(d))
    if lay == 1 and not ovl:
        s.close()
        return
    # the lead-in: no line, no bar - all of the line's rows the background
    for t in (T0 - 700_000, T0 - 1):
        st, of = frames[t]
        lit = [x for x in range(s.ox, vw) for y in rows
               if at(st, vw, x, y) != BG]
        if lit:
            break
    check(tag + ": the lead-in draws no line and no bar", not lit,
          "%d lit pixels, first at strip x %d" % (len(lit), lit[0]) if lit else "")
    # the scroll (on the oracle - the panels are it). The start frame is the
    # line at its start (its ink from the area's left edge); every later
    # frame is a frame already checked, moved left by exactly the pace's
    # difference between them, and by no other (each against the checked
    # frame nearest below it: wide overlap, never a column or two)
    ref_t = T0 + 600_000
    rf = frames[ref_t][1]
    lrows = range(ly, ly + 7 * lsc)
    ox0 = lx - s.ox
    ok, why = True, ""
    cols = ink_cols(rf, s.ow, 0, s.ow, ly, ly + 7 * lsc - 1, bg=BG)
    if over == 0:
        want = lx + (lw - tw) // 2 - s.ox
        ok = cols and cols[0] == want and cols[-1] == want + tw - 1
        why = "ink %r..%r, want %d..%d" % (cols[:1], cols[-1:], want, want + tw - 1)
    else:
        ok = bool(cols) and cols[0] == ox0
        why = "the start frame's ink from %r, the area's edge %d" % (cols[:1], ox0)
        done = [(0, rf)]                       # (offset, frame), checked
        for t in sorted(x for x in times if x >= T0):
            if not ok:
                break
            ms = (t - T0) // 1000
            off = sched_off(ms, over)
            of = frames[t][1]
            r_off, r_fr = max((d for d in done if d[0] <= off),
                              key=lambda d: d[0])
            if off - r_off > lw // 2:
                ok, why = False, "no checked frame within %d px of %d" % (lw // 2, off)
                break
            for d in (off - r_off - 1, off - r_off, off - r_off + 1):
                if d < 0:
                    continue
                span = lw - d - 4
                same = rows_equal(of, s.ow, ox0 + 2, r_fr, s.ow, ox0 + 2 + d,
                                  span, lrows) is None
                if same != (d == off - r_off):
                    ok, why = False, ("t-T0 %d ms: %d px on from the frame at "
                                      "%d? %s (the pace says %d)" % (
                                          ms, d, r_off, same, off - r_off))
                    break
            done.append((off, of))
    check(tag + ": the line %s (%d px, %d px to show)" % (
        "is centred" if over == 0 else "keeps the reading pace", tw, lw), ok, why)
    # the bar: its fill from the show's clock (the player says 2 s)
    if lay in (2, 3):
        x0 = 64 if lay == 3 else 0
        bx, by, bw = x0 + 2, 40, vw - x0 - 4
    else:
        bx, by, bw = 2, 60, vw - 4
    t = T0 + 200_000_000
    of = frames[t][1]
    fw = bw * 200_000 // (DUR * 1000)
    fill = [x for x in range(bx, bx + bw) if at(of, s.ow, x - s.ox, by + 1) == RUNC]
    track = [x for x in range(bx, bx + bw) if at(of, s.ow, x - s.ox, by + 1) == TRACK]
    if lay in (2, 3):
        ok = fill == list(range(bx, bx + fw)) and len(track) == bw - fw
    else:                               # the sync line covers its first ~50
        ok = (at(of, s.ow, bx + fw - 1 - s.ox, by + 1) == RUNC and
              at(of, s.ow, bx + fw - s.ox, by + 1) == TRACK and
              fill and fill[-1] == bx + fw - 1)
    check(tag + ": the bar is the show's 200 s of %d s: %d of %d px" % (DUR, fw, bw),
          ok, "fill %s..%s, track %d px" % (fill[:1], fill[-1:], len(track)))
    # past the track's end (a follower waiting for the next): the bar full,
    # the readout held at the end
    of = frames[T0 + 400_000_000][1]
    full = all(at(of, s.ow, x - s.ox, by + 1) in (RUNC, (80, 220, 100))
               for x in range(max(bx, 50 + s.ox), bx + bw))
    if lay in (2, 3):
        a, b, c = (frames[T0 + x][1] for x in (9_000_000, 9_999_999, 10_000_000))
        trows = range(48, 56)
        ok = (rows_equal(a, s.ow, 0, b, s.ow, 0, s.ow, trows) is None and
              rows_equal(b, s.ow, 0, c, s.ow, 0, s.ow, trows) is not None)
        check(tag + ": the time readout ticks on the show's clock", ok)
        e = frames[T0 + DUR * 1_000_000][1]
        full = full and rows_equal(e, s.ow, 0, of, s.ow, 0, s.ow, trows) is None
    check(tag + ": past the track's end: the bar full%s" % (
        ", the readout held at the end" if lay in (2, 3) else ""), full)
    s.close()
    # a panel that starts late draws the frames the others drew
    k = n - 1
    late_t = [T0 + 12_000_000 + j * 433_333 for j in range(12)]
    a = mk_panel(k, n, lay, ovl, 1, show_world())
    for t in [T0 - 900_000] + [T0 + j * 250_000 for j in range(48)]:
        a.frame("music", t)
    b = mk_panel(k, n, lay, ovl, 1, show_world())
    d = None
    for t in late_t:
        fa, fb = a.frame("music", t), b.frame("music", t)
        if fa != fb:
            d = t - T0
            break
    check(tag + ": a panel that starts late draws the same frames", d is None,
          "first difference at t-T0 %s us" % d)
    a.close()
    b.close()


def check_music_states(n=3):
    vw = n * 64
    # paused: no sync line - the whole glass is the one display's; the bar
    # amber at the paused spot; the line still drawn
    w = show_world(active=False, paused=True, ppos=120_000_000)
    for lay in (0, 2, 3):
        s = Strip(n, lay, 1, w)
        bad = None
        for t in (T0 + 30_000_000, T0 + 30_000_000 + 1_300_000):
            st, of = s.frame(t)
            d = rows_equal(st, vw, s.ox, of, s.ow, 0, s.ow, cmp_rows(lay, 1, False))
            bad = bad or d
        x0 = 64 if lay == 3 else 0
        bx, by, bw = (x0 + 2, 40, vw - x0 - 4) if lay in (2, 3) else (2, 60, vw - 4)
        fw = bw * 120_000 // (DUR * 1000)
        fill = [x for x in range(bx, bx + bw) if at(of, s.ow, x - s.ox, by) == HOLDC]
        check("MUSIC paused %s, %d panels: one frame, the whole glass; the bar "
              "amber at the paused 2:00" % (LAYS[lay], n),
              bad is None and fill == list(range(bx, bx + fw)),
              "difference %r; fill %d px, want %d" % (bad, len(fill), fw))
        s.close()
    # a unit whose own player lags the show (stopped a moment in the
    # handover, its byte count elsewhere): the one display does not follow it
    for lay in (0, 2, 3):
        s = Strip(n, lay, 1, show_world())
        s.ps[1].world(mst=0, pos=77)
        bad = None
        for t in (T0 + 9_000_000, T0 + 9_999_999, T0 + 200_000_000):
            st, of = s.frame(t)
            bad = bad or rows_equal(st, vw, s.ox, of, s.ow, 0, s.ow,
                                    cmp_rows(lay, 1, True))
        check("MUSIC %s, %d panels, one unit's own player stopped and "
              "elsewhere: still one frame" % (LAYS[lay], n), bad is None,
              repr(bad))
        s.close()
    # here = 0: this unit has not opened the show's track - no line, no bar
    w = show_world(here=False)
    for lay in (0, 2):
        s = Strip(n, lay, 1, w)
        st, of = s.frame(T0 + 9_000_000)
        rows = cmp_rows(lay, 1, True)
        lit = [x for x in range(vw) for y in rows if at(st, vw, x, y) != BG]
        check("MUSIC %s, %d panels, the show's track not open here: no line, "
              "no bar" % (LAYS[lay], n), not lit, "%d lit" % len(lit))
        s.close()


def same_frames(pa, pb, times, tsf=True):
    for t in times:
        fa, fb = pa.frame("music", t, tsf=tsf), pb.frame("music", t, tsf=tsf)
        if fa != fb:
            return t - T0
    return None


def check_music_own():
    times = [T0 - 500_000] + [T0 + j * 377_777 for j in range(40)]
    solo = show_world(active=False, paused=False)
    for lay in (0, 1, 2, 3):
        a, b = mk_pair((1, 3, lay, 1, 1), (1, 3, lay, 1, 0), solo)
        d = same_frames(a, b, times)
        check("MUSIC solo, %s, span on: each panel its own (= span off)"
              % LAYS[lay], d is None, "differs at t-T0 %s" % d)
        a.close()
        b.close()
    a, b = mk_pair((1, 3, 3, 1, 1), (1, 3, 0, 1, 1), solo)
    d = same_frames(a, b, times)
    check("MUSIC solo, wall: the full layout", d is None, "differs at %s" % d)
    a.close()
    b.close()
    for lay in (0, 2, 3):
        a, b = mk_pair((0, 1, lay, 1, 1), (0, 1, lay if lay != 3 else 0, 1, 0),
                       show_world())
        d = same_frames(a, b, times)
        check("MUSIC in a show, a strip of 1, %s span on: its own (= %s span "
              "off)" % (LAYS[lay], LAYS[lay if lay != 3 else 0]), d is None,
              "differs at %s" % d)
        a.close()
        b.close()
        a, b = mk_pair((1, 3, lay, 1, 1), (1, 3, lay if lay != 3 else 0, 1, 0),
                       show_world())
        d = same_frames(a, b, times, tsf=False)
        check("MUSIC in a show, no fleet clock, %s span on: its own" % LAYS[lay],
              d is None, "differs at %s" % d)
        a.close()
        b.close()
    # the wall spans whatever span says
    a, b = mk_pair((1, 3, 3, 1, 0), (1, 3, 3, 1, 1), show_world())
    d = same_frames(a, b, times)
    check("MUSIC the wall spans with span off too", d is None, "differs at %s" % d)
    a.close()
    b.close()


def check_music_api():
    if not SPAN:
        check("MUSIC 'mp3 span' and 'mp3 layout wall' exist (ui.h)", False,
              "this tree has no whm_ui_music_span")
        return
    p = Panel(EXE)
    p.cmd("ui wander 1 3 40")
    p.cmd("ui span 1")
    p.cmd("ui layout 3 -1")
    got = (p.setting("u8", "mus_span"), p.setting("u8", "mus_lay"))
    check("MUSIC 'mp3 span on' and 'mp3 layout wall' are saved", got == ("1", "3"),
          repr(got))
    p.world(**show_world(active=False))
    l_solo = p.look(T0)
    p.world(**show_world())
    l_show = p.look(T0)
    l_noclk = p.look(0)
    p.cmd("ui span 0")
    p.cmd("ui layout 0 -1")
    l_off = p.look(T0)
    p.close()
    want = [
        (l_show, "music: layout wall, art overlay on, span on - one display "
                 "across 3 panels (this is 2 of 3), the art on the first"),
        (l_solo, "music: layout wall, art overlay on, span on - not now: no "
                 "fleet show here - each panel its own (the full layout "
                 "meanwhile)"),
        (l_noclk, "music: layout wall, art overlay on, span on - not now: no "
                  "fleet clock (TSF) (the full layout meanwhile)"),
        (l_off, "music: layout full, art overlay on, span off")]
    bad = [(g, w) for g, w in want if g != w]
    check("MUSIC 'mp3 status' says the look and why", not bad, repr(bad[:1]))
    q = Panel(EXE)
    q.cmd("ui wander 0 1 40")
    q.cmd("ui span 1")
    q.world(**show_world())
    l1 = q.look(T0)
    q.close()
    check("MUSIC 'mp3 status' on a strip of 1", l1 == (
        "music: layout full, art overlay on, span on - not now: 'wander' "
        "makes this a strip of 1 panel"), repr(l1))


LOOK_SOLO = ("music: layout %s, art overlay on, span %s - not now: no fleet "
             "show here - each panel its own%s\n")


def check_console():
    """console.c's own 'mp3' verb (extracted): the words, the answers, what
    they save, and that a panel set from the console draws what a panel
    booted with those settings draws"""
    p = Panel(EXE)
    p.cmd("ui wander 1 3 40")
    p.world(me="Two", tsf=T0, **show_world(active=False))   # on the fleet clock, solo
    want = [
        ("mp3 span on", 0, "music span: on (saved)\n" +
         LOOK_SOLO % ("full", "on", ""), ("1", None)),
        ("mp3 span maybe", 1, "mp3 span <on|off>\n", ("1", None)),
        ("mp3 span", 0, LOOK_SOLO % ("full", "on", ""), ("1", None)),
        ("mp3 layout wall", 0, "music layout: wall (saved)\n" +
         LOOK_SOLO % ("wall", "on", " (the full layout meanwhile)"), ("1", "3")),
        ("mp3 layout tiles", 1, "mp3 layout <full|art|info|wall>\n", ("1", "3")),
        ("mp3 layout", 0, LOOK_SOLO % ("wall", "on", " (the full layout "
                                       "meanwhile)"), ("1", "3")),
        ("mp3 span off", 0, "music span: off (saved)\n" + LOOK_SOLO % (
            "wall", "off", " (the full layout meanwhile)"), ("0", "3")),
        ("mp3 layout full", 0, "music layout: full (saved)\nmusic: layout "
         "full, art overlay on, span off\n", ("0", "0")),
    ]
    for line, rc_w, out_w, (sp_w, lay_w) in want:
        rc, out = p.console(line)
        got = (p.setting("u8", "mus_span"), p.setting("u8", "mus_lay"))
        check("CONSOLE '%s': answers, returns %d, saves span %s layout %s" % (
            line, rc_w, sp_w, lay_w), rc == rc_w and out == out_w and
            got == (sp_w, lay_w), "rc %d, %r, saved %r" % (rc, out, got))
    rc, out = p.console("mp3 help")
    check("CONSOLE 'mp3 help' shows span and the wall",
          rc == 0 and "mp3 span on|off" in out and
          "mp3 layout full|art|info|wall" in out, out[-400:])
    rc, out = p.console("mp3 status")
    check("CONSOLE 'mp3 status' ends with the look line", rc == 0 and
          out.endswith("music: layout full, art overlay on, span off\n"),
          out[-300:])
    # a broadcast fleet line ('fleet mp3 span on' from One) sets every unit -
    # it is no show verb: nobody conducts it
    p.world(line__ctx=1, line__bc=1, line__org="One")
    rc, out = p.console("mp3 span on")
    check("CONSOLE 'fleet mp3 span on' from One sets this unit too",
          rc == 0 and out.startswith("music span: on (saved)\n") and
          p.setting("u8", "mus_span") == "1", "rc %d %r" % (rc, out))
    p.world(line__ctx=0, line__bc=0)
    # set from the console, it draws what a panel booted so draws
    p.console("mp3 layout info")
    p.world(**show_world())
    q = mk_panel(1, 3, 2, 1, 1, show_world())
    d = None
    for t in (T0 + 1_000_000, T0 + 9_000_000, T0 + 21_000_000):
        if p.frame("music", t) != q.frame("music", t):
            d = t - T0
            break
    check("CONSOLE 'mp3 span on', 'mp3 layout info': the one display, as a "
          "panel booted with them draws it", d is None, "differs at %s" % d)
    p.close()
    q.close()


def main():
    os.makedirs(OUT, exist_ok=True)
    check_console()
    check_home()
    for n in (2, 3):
        for size in (1, 2):
            check_text(n, "THE QUICK BROWN FOX JUMPS OVER THE LAZY DOG 0123", size, 30)
    for n in (2, 3, 5):
        for lay in (0, 1, 2, 3):
            check_music(n, lay)
    check_music(3, 1, ovl=0)
    check_music_states()
    check_music_own()
    check_music_api()
    print("SCREENS: %d checks passed, %d failed%s" % (
        NPASS[0], len(FAILS), "" if not FAILS else ": " + "; ".join(FAILS[:6])))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
