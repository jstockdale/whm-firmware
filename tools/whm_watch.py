#!/usr/bin/env python3
"""whm_watch.py - watch every panel during a cast: each second, what each
panel drew, what it lost and why, and its sound.

    export WHM_TOKEN=<the fleet's write token>      # never on the command line
    python3 whm_watch.py --hosts 192.168.1.20,192.168.1.21,192.168.1.22 \
                         --names One,Two,Three [--csv watch.csv] [--duration 60]

It reads GET /stream/status (0.76.0-rc8 and later: the panel's 'media
status' and 'media sound') from every panel once a second and prints a line
a second, a second behind (it needs the next second to tell a cut from the
start or end of a cast):

    21:40:03  sent 20 | One 20 | Two 20 | Three 14 CUT: 6 never came | snd ok

- "sent": the frames the ingest (the first host) took that were due in that
  second (each is drawn a lead - ~0.4 s - after it arrives); each panel's
  number is the frames it drew on their lines ("14 of 20" when its own
  second held a different number).
- A panel that drew fewer says why, from its own counters: "late" (it came
  after its line), "missed its line" (it was there in time but not drawn -
  the display busy, or a newer frame due at once), "decode" (it would not
  decode), "clock"/"ahead" (its due was off), "full" (the ring was full),
  "dropped" (shape, sender, muted, dup, mismatch, other), and "never came"
  for the rest: the sender never got it there (whmcast's "past due before
  they went", a refusal, the air).
- CUT: a second mid-cast in which a panel drew under 3/4 of what was due
  (and at least 3 fewer); OFF: a panel whose media is off mid-cast (no frame
  for 3 s: it went back to its screen); "(no answer yet)": the panel did not
  answer within the second (a busy or stalled panel - itself a sign).
- The sound: "snd ok", or per panel the packets concealed (not there in
  time), late, refused, the re-arms (the stream started over: a gap) and the
  DMA descriptors played dry.

The CSV keeps every answer's raw counters, a row a panel a second. At the
end (Ctrl-C, or --duration) a summary per panel: frames due, drawn, lost by
reason, the seconds cut, the sound's losses, the worst decode and upload,
and how fast the panel answered. --json writes the same as JSON.
Polling costs each panel one small HTTP request a second.
Exit 0; 2 for bad arguments or no token.
"""
import argparse
import csv
import os
import re
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor, wait as fwait

PAT = {
    "state": (r"^media: (\w+)", (str,)),
    "lane": (r"^live:\s+sender (\S+), ring (\d+)/\d+, lead (-?\d+) ms, re-anchors (\d+)",
             (str, int, int, int)),
    "fr": (r"frags (\d+), frames ready (\d+) shown (\d+) skipped (\d+)", (int,) * 4),
    "drops": (r"drops: shape (\d+) clock (\d+) late (\d+) ahead (\d+) sender (\d+) muted (\d+) "
              r"noring (\d+) full (\d+) dup (\d+) mismatch (\d+) other (\d+)", (int,) * 11),
    "dec": (r"^frames: (\d+) jpeg, (\d+) rle shown; the last (\w+), (\d+) B, decoded in "
            r"([\d.]+) ms \(worst ([\d.]+)\)", (int, int, str, int, float, float)),
    "decdrop": (r"drops: decode (\d+)", (int,)),
    "ingest": (r"^ingest: (\d+) frames taken, the last \w+ (\d+) B, uploaded in ([\d.]+) ms "
               r"\(worst ([\d.]+)\)", (int, int, float, float)),
    "dstamp": (r"direct: (\d+) of them stamped here", (int,)),
    "din": (r"direct: (\d+) of them sent here", (int,)),
    "snd": (r"^sound: (\w+)", (str,)),
    "rearm": (r"(\d+) streams?, (\d+) re-arms", (int, int)),
    "pk": (r"packets: (\d+) in, (\d+) played, (\d+) concealed, (\d+) late, (\d+) twice, "
           r"(\d+) refused", (int,) * 6),
    "sdec": (r"decode ([\d.]+) ms a packet \(worst ([\d.]+)\) of its 20; on time ([+-]?[\d.]+) ms "
             r"\(worst ([\d.]+)\), ([+-]?\d+) ppm, (\d+) steps", (float, float, float, float, int, int)),
    "dry": (r"the DAC: (\d+) descriptors played unwritten", (int,)),
    # (0.76.0-rc9) the panel's own line, and the ingest's re-anchors by reason
    "panel": (r"^panel: up (\d+) s; internal RAM (\d+) B free \(least (\d+), largest (\d+)\); "
              r"PSRAM (\d+) KB free; RSSI (-?\d+)", (int,) * 6),
    "af": (r"allocations failed: (\d+) internal, (\d+) PSRAM", (int, int)),
    "rewhy": (r"re-anchored: start (\d+), pts back (\d+), pts jump (\d+), the sender late (\d+), "
              r"early (\d+); late stamps ridden out (\d+)(?:, pts jumps kept (\d+))?", (int,) * 7),
    # (0.76.0-rc11) where the live frames were decoded; the panel's own
    # transmissions (the Wi-Fi driver's result for every frame it sent),
    # its aggregation and Bluetooth; the stream (POST /stream/push) - its
    # counts are since that stream opened, not since boot
    "lines": (r"lines: (\d+) decoded ahead of their line, (\d+) on it"
              r"(?: \((\d+) of those came in the last \d+ ms before it\); (\d+) a line late)?",
              (int,) * 4),
    "air": (r"air: tx (\d+) sent, (\d+) failed[^;]*; ampdu tx (\w+) rx (\w+)[^;]*; "
            r"bluetooth ([\w, ]+);"
            # (rc12) the channel's width in use, the channel, and what the
            # access point did since boot (a panel before rc12 says none)
            r"(?: rssi -?\d+; (\d+) MHz \(ch (\d+)\)[^,]*, (\d+) channel changes, "
            r"(\d+) beacon timeouts)?", (int, int, str, str, str, int, int, int, int)),
    "push": (r"push: (\w+) from \S+, streams (\d+), records (\d+) \((\d+) KB\): frames (\d+) "
             r"taken, (\d+) had already, (\d+) late, (\d+) ring full, (\d+) bad, (\d+) other; "
             r"bundles (\d+) taken, (\d+) late, (\d+) refused", (str,) + (int,) * 12),
}
NAMES = {
    "state": ["state"], "lane": ["sender", "ring", "lead_ms", "reanchors"],
    "fr": ["frags", "ready", "shown", "skipped"],
    "drops": ["d_shape", "d_clock", "d_late", "d_ahead", "d_sender", "d_muted", "d_noring",
              "d_full", "d_dup", "d_mismatch", "d_other"],
    "dec": ["jpeg_n", "rle_n", "last_enc", "last_bytes", "dec_ms", "dec_worst_ms"],
    "decdrop": ["d_decode"], "ingest": ["in_n", "in_bytes", "in_ms", "in_worst_ms"],
    "dstamp": ["stamped"], "din": ["direct_in"], "snd": ["snd"], "rearm": ["streams", "rearms"],
    "pk": ["pk_in", "pk_played", "pk_concealed", "pk_late", "pk_twice", "pk_refused"],
    "sdec": ["sdec_ms", "sdec_worst_ms", "ontime_ms", "ontime_worst_ms", "ppm", "steps"],
    "dry": ["dry"],
    "panel": ["up_s", "ram_free", "ram_least", "ram_big", "psram_kb", "rssi"],
    "af": ["af_int", "af_ps"],
    "rewhy": ["re_start", "re_back", "re_jump", "re_late", "re_early", "late_kept", "jump_kept"],
    "lines": ["dec_ahead", "dec_online", "line_late", "line_missed"],
    "air": ["tx_ok", "tx_fail", "ampdu_tx", "ampdu_rx", "bluetooth", "width_mhz", "chan",
            "chan_changes", "bcn_timeouts"],
    "push": ["push", "push_streams", "push_recs", "push_kb", "pf_ok", "pf_dup", "pf_late",
             "pf_full", "pf_bad", "pf_other", "pa_ok", "pa_late", "pa_refused"],
}
COLS = [c for k in PAT for c in NAMES[k]]
COUNTERS = ["frags", "ready", "shown", "skipped", "d_shape", "d_clock", "d_late", "d_ahead",
            "d_sender", "d_muted", "d_noring", "d_full", "d_dup", "d_mismatch", "d_other",
            "d_decode", "in_n", "pk_in", "pk_played", "pk_concealed", "pk_late", "pk_twice",
            "pk_refused", "dry", "rearms", "reanchors", "af_int", "af_ps",
            # (rc9) why the ingest re-anchored, and what it rode out
            "re_start", "re_back", "re_jump", "re_late", "re_early", "late_kept", "jump_kept",
            # (rc11) the decode ahead; the panel's transmissions; streams opened
            "dec_ahead", "dec_online", "tx_ok", "tx_fail", "push_streams", "line_late",
            "line_missed",
            # (rc12) the access point moved or changed width; its beacons missed
            "chan_changes", "bcn_timeouts"]
REWHY = [("re_start", "start"), ("re_back", "pts back"), ("re_jump", "pts jump"),
         ("re_late", "the sender late"), ("re_early", "early"),
         ("late_kept", "late stamps ridden out"), ("jump_kept", "pts jumps kept")]


def parse(txt):
    d = {}
    for k, (rx, ty) in PAT.items():
        m = re.search(rx, txt, re.M)
        if m:
            for name, t, v in zip(NAMES[k], ty, m.groups()):
                if v is not None:                    # an optional group not there
                    d[name] = t(v)
    return d


def fetch(host, tok, timeout):
    """one GET /stream/status: (time it answered, ok, ms, parsed or the error)"""
    t0 = time.monotonic()
    rq = urllib.request.Request("http://%s/stream/status" % host,
                                headers={"Authorization": "Bearer " + tok})
    try:
        txt = urllib.request.urlopen(rq, timeout=timeout).read().decode("utf-8", "replace")
        return time.time(), True, (time.monotonic() - t0) * 1000, parse(txt)
    except urllib.error.HTTPError as e:
        return time.time(), False, (time.monotonic() - t0) * 1000, "HTTP %d" % e.code
    except OSError as e:
        return time.time(), False, (time.monotonic() - t0) * 1000, type(e).__name__


class Series:
    """the ingest's frames taken, cumulative, against time: what was sent
    between two instants (the frames are drawn a lead later)"""

    def __init__(self):
        self.p = []

    def add(self, t, v):
        self.p.append((t, v))

    def at(self, t):
        p = self.p
        if not p:
            return None
        if t <= p[0][0]:
            return p[0][1]
        if t >= p[-1][0]:
            return p[-1][1]
        lo, hi = 0, len(p) - 1
        while hi - lo > 1:
            m = (lo + hi) // 2
            if p[m][0] <= t:
                lo = m
            else:
                hi = m
        (t0, v0), (t1, v1) = p[lo], p[hi]
        return v0 + (v1 - v0) * (t - t0) / (t1 - t0) if t1 > t0 else v1


def pct(v, q):
    v = sorted(v)
    return v[min(len(v) - 1, int(q * (len(v) - 1) + 0.5))] if v else 0


SND = ("pk_concealed", "pk_late", "pk_refused", "dry", "rearms")
FRAMEC = ("frags", "ready", "shown", "in_n")       # a panel's restart: one of these back
SNDNAME = {"pk_concealed": "concealed", "pk_late": "late", "pk_refused": "refused", "dry": "dry",
           "rearms": "re-armed"}


def why_of(dd):
    return {"late": dd.get("d_late", 0), "missed its line": dd.get("skipped", 0),
            "decode": dd.get("d_decode", 0), "clock": dd.get("d_clock", 0),
            "ahead": dd.get("d_ahead", 0), "full": dd.get("d_full", 0) + dd.get("d_noring", 0),
            "dropped": sum(dd.get(k, 0) for k in ("d_shape", "d_sender", "d_muted", "d_dup",
                                                   "d_mismatch", "d_other"))}


def main():
    ap = argparse.ArgumentParser(description="watch every panel during a cast (0.76.0-rc8+)")
    ap.add_argument("--hosts", required=True, help="the panels' addresses, the ingest (One) first")
    ap.add_argument("--names", default="", help="their names, the same order (default: the hosts)")
    ap.add_argument("--interval", type=float, default=1.0)
    ap.add_argument("--duration", type=float, default=0, help="seconds; 0: until Ctrl-C")
    ap.add_argument("--csv", default="", help="every poll's raw counters")
    ap.add_argument("--summary", default="", help="also write the summary here")
    ap.add_argument("--json", default="", help="and the totals, as JSON")
    ap.add_argument("--quiet", action="store_true", help="no line a second, only the summary")
    a = ap.parse_args()
    tok = os.environ.get("WHM_TOKEN", "")
    if not re.fullmatch(r"[0-9a-fA-F]{24}", tok):
        print("whm_watch: export WHM_TOKEN=<the fleet's write token> first ('http token' on One)")
        return 2
    hosts = [h for h in a.hosts.split(",") if h]
    names = [n for n in a.names.split(",") if n] or hosts
    if len(names) != len(hosts) or a.interval < 0.2:
        print("whm_watch: --names must match --hosts; --interval at least 0.2")
        return 2
    cw = None
    if a.csv:
        cf = open(a.csv, "w", newline="")
        cw = csv.writer(cf)
        cw.writerow(["t", "panel", "ok", "poll_ms", "error"] + COLS)
    sent = {n: Series() for n in names}   # what each panel took (its in_n): (rc9) stamped
                                          # by the sender, One may miss what the others took
    prev = {n: None for n in names}       # (t, parsed)
    tot = {n: {"shown": 0, "exp": 0.0, "why": {}, "cut_s": 0, "off_s": 0, "secs": 0, "fail": 0,
               "lat": [], "snd": dict.fromkeys(SND, 0), "decw": 0.0, "inw": 0.0, "resets": 0}
           for n in names}
    lead = 0.4
    hist = []                             # the ticks not printed yet: (stamp, {name: row})
    t_end = (time.monotonic() + a.duration) if a.duration else None
    nxt = time.monotonic()
    print("whm_watch: %s - a line a second, a second behind (Ctrl-C ends it and prints the "
          "summary)" % ", ".join("%s %s" % (n, h) for n, h in zip(names, hosts)), flush=True)

    def finish(before, item, after):
        """print one tick's line; before/after: the ticks either side (None
        at the ends) - a cut is said only mid-cast, the edges of a cast
        being a second's arithmetic, not a loss"""
        stamp, rows = item
        parts, snd_bad, exp_one = [], [], None
        for n in names:
            row = rows.get(n)
            if row is None or row == "slow":
                parts.append("%s %s" % (n, "(no answer yet)" if row == "slow" else "?"))
                continue
            d, dd, exp, dur = row
            tt = tot[n]
            tt["secs"] += dur                     # seconds as they passed (--interval may be < 1)
            sh = dd.get("shown", 0)
            tt["shown"] += sh
            tt["exp"] += exp
            if exp_one is None:
                exp_one = exp
            tt["decw"] = max(tt["decw"], d.get("dec_worst_ms", 0.0))
            tt["inw"] = max(tt["inw"], d.get("in_worst_ms", 0.0))
            why = why_of(dd)
            for k, v in why.items():
                tt["why"][k] = tt["why"].get(k, 0) + v
            s = "%s %d" % (n, sh) if exp_one is None or abs(exp - exp_one) < 2.5 else \
                "%s %d of %d" % (n, sh, round(exp))
            miss = max(0, int(round(exp)) - sh)
            known = sum(why.values())
            if miss > known:
                why["never came"] = miss - known
            mid = all(x is not None and max([r[2] for r in x[1].values() if isinstance(r, tuple)]
                                            or [0]) >= 1 for x in (before, after))
            if mid and miss >= 3 and sh < 0.75 * exp:
                tt["cut_s"] += dur
                s += " CUT: " + ", ".join("%d %s" % (v, k) for k, v in why.items() if v)
            if mid and d.get("state") == "off":
                tt["off_s"] += dur
                s += " OFF"
            if "ram_free" in d:                   # (rc9) the panel's own line
                tt["ram_least"] = min(tt.get("ram_least", 1 << 30), d.get("ram_least", 1 << 30))
                tt["rssi"] = tt.get("rssi", []) + [d.get("rssi", 0)]
                if d["ram_free"] < 8192:
                    s += " RAM %.1f KB" % (d["ram_free"] / 1024.0)
            af = dd.get("af_int", 0) + dd.get("af_ps", 0)
            if af:
                tt["af"] = tt.get("af", 0) + af
                s += " ALLOC-FAILED %d" % af
            if dd.get("reanchors", 0):
                tt["re"] = tt.get("re", 0) + dd["reanchors"]
                s += " RE-ANCHORED"
            # (rc11) the panel's own transmissions that failed at the radio
            # (its retries ran out); frames decoded on their line (late by
            # the decode); a new stream opened mid-cast (the one before broke)
            for k in ("tx_ok", "tx_fail", "dec_ahead", "dec_online", "push_streams",
                      "line_late", "line_missed", "chan_changes", "bcn_timeouts"):
                if dd.get(k, 0) > 0:
                    tt[k] = tt.get(k, 0) + dd[k]
            if dd.get("tx_fail", 0) > 0:
                s += " TX-FAILED %d" % dd["tx_fail"]
            if dd.get("chan_changes", 0) > 0:      # (rc12)
                s += " CHANNEL-CHANGED"
            if dd.get("bcn_timeouts", 0) > 0:
                s += " BEACON-TIMEOUT %d" % dd["bcn_timeouts"]
            if "bluetooth" in d:
                tt["radio"] = "ampdu tx %s rx %s, bluetooth %s" % (
                    d.get("ampdu_tx"), d.get("ampdu_rx"), d.get("bluetooth"))
                if "width_mhz" in d:              # (rc12) a 40 MHz channel is said loudly
                    tt["radio"] += ", %d MHz on channel %d%s" % (
                        d["width_mhz"], d.get("chan", 0),
                        " (40 MHz on 2.4 GHz: the panel was told to - 'wifi width 20')"
                        if d["width_mhz"] == 40 else "")
            for k, _ in REWHY:                    # (rc9) why, and what it rode out
                if dd.get(k, 0) > 0:
                    tt.setdefault("rw", {})[k] = tt.get("rw", {}).get(k, 0) + dd[k]
            bad = {k: dd.get(k, 0) for k in SND if dd.get(k, 0) > 0}
            for k, v in bad.items():
                tt["snd"][k] += v
            if bad:
                snd_bad.append("%s %s" % (n, " ".join("%d %s" % (v, SNDNAME[k])
                                                      for k, v in bad.items())))
            parts.append(s)
        if not a.quiet:
            try:
                print("%s  sent %s | %s | snd %s" % (stamp, "?" if exp_one is None else
                                                     int(round(exp_one)), " | ".join(parts),
                                                     "; ".join(snd_bad) if snd_bad else "ok"),
                      flush=True)
            except BrokenPipeError:
                a.quiet = True

    try:
        ex = ThreadPoolExecutor(max_workers=len(hosts))
        fly = dict.fromkeys(names)        # a request still out: a slow panel is not asked twice
        while t_end is None or time.monotonic() < t_end:
            time.sleep(max(0.0, nxt - time.monotonic()))
            tick, nxt = nxt, nxt + a.interval
            if tick < time.monotonic() - a.interval:       # fell behind: start again from now
                nxt = time.monotonic() + a.interval
            for n, h in zip(names, hosts):
                if fly[n] is None:
                    fly[n] = ex.submit(fetch, h, tok, 6.0)
            fwait([f for f in fly.values() if f], timeout=max(0.1, tick + 0.85 * a.interval -
                                                              time.monotonic()))
            got = {}
            for n in names:
                if fly[n] is not None and fly[n].done():
                    got[n] = fly[n].result()
                    fly[n] = None
            for n, (t, ok, ms, d) in got.items():
                tot[n]["lat"].append(ms)
                if not ok:
                    tot[n]["fail"] += 1
                if cw:
                    cw.writerow([round(t, 3), n, int(ok), round(ms, 1), "" if ok else d] +
                                ([d.get(c, "") for c in COLS] if ok else [""] * len(COLS)))
            for n in names:
                g = got.get(n)
                if g and g[1] and "in_n" in g[3]:
                    sent[n].add(g[0], g[3]["in_n"])
                    if g[3].get("lead_ms", 0) > 0:
                        lead = max(0.2, min(1.5, g[3]["lead_ms"] / 1000.0))
            rows = {}
            for n in names:
                if n not in got:
                    continue
                t, ok, ms, d = got[n]
                pv = prev[n]
                if not ok:
                    continue
                prev[n] = (t, d)
                if pv is None:
                    continue
                tp, dp = pv
                dd = {c: d.get(c, 0) - dp.get(c, 0) for c in COUNTERS
                      if isinstance(d.get(c, 0), int) and isinstance(dp.get(c, 0), int)}
                if any(dd.get(c, 0) < 0 for c in FRAMEC):  # it restarted: from 0
                    tot[n]["resets"] += 1
                    dd = {c: max(0, d.get(c, 0)) for c in COUNTERS
                          if isinstance(d.get(c, 0), int)}
                for c in dd:                    # the sound's at a stream's end: the
                    if dd[c] < 0:               # wait to know it ended, taken back
                        if c in SND and hist and isinstance(hist[-1][1].get(n), tuple):
                            pdd = hist[-1][1][n][1]
                            pdd[c] = max(0, pdd.get(c, 0) + dd[c])
                        dd[c] = 0
                # what the panels took a lead ago: the median of three or more
                # (a panel catching up after a stall takes a burst), the most
                # of two
                xs = sorted(max(0.0, (sr.at(t - lead) or 0) - (sr.at(tp - lead) or 0))
                            for sr in sent.values() if sr.p)
                exp = (xs[len(xs) // 2] if len(xs) >= 3 else max(xs)) if xs else 0.0
                rows[n] = (d, dd, exp, t - tp)
            if not rows:
                continue
            for n in names:                     # asked, no answer yet: said as such
                if n not in rows and fly[n] is not None:
                    rows[n] = "slow"
            hist.append((time.strftime("%H:%M:%S"), rows))
            if len(hist) >= 3:
                finish(hist[-3], hist[-2], hist[-1])
                hist.pop(0)
            elif len(hist) == 2:
                finish(None, hist[0], hist[1])
    except KeyboardInterrupt:
        pass
    ex.shutdown(wait=False, cancel_futures=True)
    if len(hist) >= 2:
        finish(hist[-2], hist[-1], None)
    elif len(hist) == 1:
        finish(None, hist[0], None)
    js = {}
    out = ["whm_watch: the summary - what each panel was sent while watched (due a lead later), "
           "what it drew, and what it lost"]
    for n in names:
        tt = tot[n]
        why = {k: v for k, v in tt["why"].items() if v}
        never = int(round(tt["exp"])) - tt["shown"] - sum(why.values())
        if never > 2:                         # the edges' arithmetic: a frame or two
            why["never came"] = never
        lost = ", ".join("%d %s" % (v, k) for k, v in sorted(why.items(), key=lambda x: -x[1]))
        sd = tt["snd"]
        js[n] = {"sent": int(round(tt["exp"])), "drew": tt["shown"], "lost": why,
                 "cut_s": round(tt["cut_s"], 1), "secs": round(tt["secs"], 1),
                 "off_s": round(tt["off_s"], 1),
                 "resets": tt["resets"], "sound": dict(sd), "decode_worst_ms": tt["decw"],
                 "upload_worst_ms": tt["inw"], "answer_p95_ms": round(pct(tt["lat"], 0.95), 1),
                 "unanswered": tt["fail"], "ram_least": tt.get("ram_least"),
                 "alloc_failed": tt.get("af", 0), "reanchors": tt.get("re", 0),
                 "reanchor_why": dict(tt.get("rw", {})),
                 # (rc11)
                 "tx_sent": tt.get("tx_ok", 0), "tx_failed": tt.get("tx_fail", 0),
                 "decoded_ahead": tt.get("dec_ahead", 0), "decoded_on_line": tt.get("dec_online", 0),
                 "streams_opened": tt.get("push_streams", 0), "radio": tt.get("radio"),
                 "complete_in_the_lead": tt.get("line_late", 0),
                 "a_line_late": tt.get("line_missed", 0),
                 # (rc12)
                 "channel_changes": tt.get("chan_changes", 0),
                 "beacon_timeouts": tt.get("bcn_timeouts", 0)}
        out.append("  %-6s sent %d, drew %d; lost %s; %.0f of %.0f s cut%s%s" % (
            n, round(tt["exp"]), tt["shown"], lost or "none", tt["cut_s"], tt["secs"],
            ", %.0f s off" % tt["off_s"] if tt["off_s"] else "",
            ", restarted (%d)" % tt["resets"] if tt["resets"] else ""))
        out.append("         sound: %d concealed, %d late, %d refused, %d dry, %d re-arms; "
                   "decode worst %.1f ms%s; answered in %.0f ms (p95 %.0f, worst %.0f), "
                   "%d unanswered" % (
                       sd["pk_concealed"], sd["pk_late"], sd["pk_refused"], sd["dry"],
                       sd["rearms"], tt["decw"],
                       ", upload worst %.1f ms" % tt["inw"] if tt["inw"] else "",
                       pct(tt["lat"], 0.5), pct(tt["lat"], 0.95), max(tt["lat"]) if tt["lat"] else 0,
                       tt["fail"]))
        if "ram_least" in tt or tt.get("re") or tt.get("af") or tt.get("rw"):
            out.append("         the panel: internal RAM least %s since boot; RSSI %s; allocations "
                       "failed %d; re-anchored %d time(s) while watched%s" % (
                           "%d B" % tt["ram_least"] if "ram_least" in tt else "?",
                           "%d..%d" % (min(tt["rssi"]), max(tt["rssi"])) if tt.get("rssi") else "?",
                           tt.get("af", 0), tt.get("re", 0),
                           " (%s)" % ", ".join("%s %d" % (w, tt["rw"][k]) for k, w in REWHY
                                               if tt["rw"].get(k)) if tt.get("rw") else ""))
        if "radio" in tt:                 # (rc11)
            tx = tt.get("tx_ok", 0) + tt.get("tx_fail", 0)
            out.append("         the air: its own transmissions %d, %d failed at the radio%s; %s; "
                       "frames decoded ahead of their line %d, on it %d (%d complete in the "
                       "draw's lead), a line late %d; streams opened %d; while watched the "
                       "channel changed %d time(s), beacon timeouts %d" % (
                           tx, tt.get("tx_fail", 0),
                           " (%.2f%%)" % (100.0 * tt.get("tx_fail", 0) / tx) if tx else
                           " (none counted: no driver callback?)", tt["radio"],
                           tt.get("dec_ahead", 0), tt.get("dec_online", 0),
                           tt.get("line_late", 0), tt.get("line_missed", 0),
                           tt.get("push_streams", 0), tt.get("chan_changes", 0),
                           tt.get("bcn_timeouts", 0)))
    if a.summary:                          # the files first: a Ctrl-C may have taken the
        with open(a.summary, "w") as f:    # pipe this prints to (tee without -i)
            f.write("\n".join(out) + "\n")
    if a.json:
        import json
        with open(a.json, "w") as f:
            json.dump(js, f, indent=1)
    if cw:
        cf.close()
    try:
        print("\n".join(out), flush=True)
    except BrokenPipeError:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
