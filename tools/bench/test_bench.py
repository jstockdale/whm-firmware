#!/usr/bin/env python3
"""test_bench.py - whm_bench.py against a model of the fleet (no hardware).

The model answers One's console the way the firmware does - the same print
formats, copied from main/*.c - and takes the bench's datagrams and HTTP
requests by rc9's rules: the door of the fleet link (sync.c), the pin store
(crypto_id.c), the seal, /fw and the token (http_svc.c). It runs on a clock
20 times fast. A run against the faithful model must end with no FAIL; each
planted fault - the model behaving as a broken or older firmware would -
must be caught by the very checks named for it, and only by those.

  python3 tools/bench/test_bench.py           # every case; exit 0 = as expected
  python3 tools/bench/test_bench.py clean replay-runs
"""
import os
import random
import re
import shutil
import struct
import sys
import tempfile
import threading
import time as _time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import whm_bench as wb  # noqa: E402

K = 20.0                                  # the model's clock runs this fast


class VTime:
    """time.time() runs K times fast; sleep() K times short"""

    def __init__(self, real):
        self.real = real
        self.r0 = real.time()

    def time(self):
        return self.r0 + (self.real.time() - self.r0) * K

    def sleep(self, s):
        self.real.sleep(max(0.0, s) / K)

    def __getattr__(self, n):
        return getattr(self.real, n)


VT = VTime(_time)
wb.time = VT
ME_IP = "127.0.0.9"                       # "this computer"
PALS = ["classic", "blue", "green", "red", "rainbow", "purple", "ember", "prism"]
PATTERNS = ["corners", "red", "green", "blue", "white", "gradient", "gray", "checker", "sweep",
            "cycle", "wander", "walker", "media", "fire"]
FIRE_DEMOS = ["healthy", "flash", "big", "epic", "flashpan", "dyinglight", "rare"]
SCREENS = ["home", "clock", "timer", "stopwatch", "music", "level", "env", "net", "sys", "sd",
           "vu", "life", "oracle"]


def ts():
    t = VT.time()
    return "[%s.%03d] " % (_time.strftime("%H:%M:%S", _time.localtime(t)), int(t * 1000) % 1000)


def later(dt, fn, *a):
    threading.Timer(dt / K, fn, a).start()


class Panel:
    def __init__(self, name, ip):
        self.name, self.ip = name, ip
        self.seed = os.urandom(32)
        self.pk = wb.ed_public(self.seed)
        self.xpk = os.urandom(32)
        self.up0 = VT.time() - 3600
        self.rst, self.fw, self.key, self.strict = "sw", wb.VERSION, 1, 1
        self.role, self.anchor = "member", wb.PANELS[0]
        self.pins = {}                    # name -> [pk, xpk, signed]
        self.pend = {}                    # name -> dict(pk, xst, heard, last)
        self.show, self.prev = "pattern:walker", "screen:home"
        self.trust = dict(unsigned=0, unapproved=0, badsig=0, replay=0, unchecked=0)
        self.ring, self.maxn = {}, {}
        self.speed, self.life = 1.0, "classic"
        self.walk_typed = 0               # (0.75.0) inputs typed here ('walk lat')
        # (rc10) the music screen's look; Two's is not the factory one, so
        # putting each panel's back is checked panel by panel
        self.mlay, self.movl, self.mspan = ("info" if name == wb.PANELS[1] else
                                            "full"), "on", "off"
        self.down_until = 0.0
        self.said = {}
        # (0.76.0) the fire's settings (fire.c); Two's not the factory ones,
        # so putting each panel's back is checked panel by panel
        self.fire = dict(mode="each", span="on", frame="on", names="on", rot=None, rate="5",
                         demo="off")
        if name == wb.PANELS[1]:
            self.fire.update(frame="off", demo="rare", rate="40")
        self.fsrc = None

    def up(self):
        return VT.time() >= self.down_until

    def say_ok(self, kind):
        """the firmware says each kind of refusal once in 10 s"""
        now = VT.time()
        if now - self.said.get(kind, -99) < 10.0:
            return False
        self.said[kind] = now
        return True

    def brief(self):
        return ("brief: fw=%s up=%d rst=%s role=%s anchor=%s key=%d strict=%d pins=%d/%d "
                "heap=120/98 tsf=1 rssi=-55 show=%s" %
                (self.fw, VT.time() - self.up0, self.rst, self.role, self.anchor, self.key,
                 self.strict, len(self.pins), len(self.pend), self.show))

    def trust_line(self):
        t = self.trust
        return ("trust:  unsigned=%d not approved=%d bad signature=%d replay=%d unchecked "
                "(flood)=%d | pins %d approved, %d pending | for the watch=0 | strict auto "
                "(on: keyed)" % (t["unsigned"], t["unapproved"], t["badsig"], t["replay"],
                                 t["unchecked"], len(self.pins), len(self.pend)))


class Fleet:
    def __init__(self, faults):
        self.f = set(faults)
        self.p = {}
        for i, n in enumerate(wb.PANELS):
            self.p[n] = Panel(n, "127.0.0.%d" % (i + 1))
        for a in self.p.values():
            for b in self.p.values():
                if a is not b:
                    a.pins[b.name] = [b.pk, b.xpk, True]
        self.one = self.p[wb.PANELS[0]]
        self.show_on = False                       # a fleet music show plays
        self.one.role = "member" if "not-anchor" in self.f else "anchor"
        if "not-anchor" in self.f:
            self.one.anchor = wb.PANELS[1]
            for q in self.p.values():
                q.anchor = wb.PANELS[1]
            self.p[wb.PANELS[1]].role = "anchor"
        if "wrong-version" in self.f:
            self.p[wb.PANELS[2]].fw = "0.74.2-rc8"
        self.token = os.urandom(12).hex()
        self.con = None
        self.udp = None
        self.seq = 5000
        self.alive = True
        self.walk_step = 1000
        self.heard = {}                   # names heard announcing (for the wraps)
        threading.Thread(target=self.air, daemon=True).start()

    # -- what the fleet sends that this computer hears ----------------------
    def hear(self, b, ip, dst="255.255.255.255"):
        if self.udp and "deaf" not in self.f:     # deaf: a firewall on the laptop
            self.udp.take(b, ip, dst)

    def air(self):
        tick = 0
        while self.alive:
            for q in self.p.values():
                if not q.up():
                    continue
                if q is self.one or tick % 5 == 0:
                    self.hear(wb.mk_ann(q.name, 0x81 if q.role == "anchor" else 2, 0, tick), q.ip)
                if (q.role == "anchor" and tick % 3 == 0) or tick % 15 == 0:
                    self.hear(wb.mk_ident(q.name, q.pk, q.xpk, seed=q.seed), q.ip)
            a = [q for q in self.p.values() if q.role == "anchor"]
            if a and tick % 3 == 1:
                for to in list(self.p) + list(self.heard):
                    if to == a[0].name:
                        continue
                    ok = to in a[0].pins or ("wrap-pending" in self.f and to in a[0].pend)
                    if ok and (to in self.p or VT.time() - self.heard[to] < 30):
                        w = wb.MAGIC + bytes([2, 14, 0, 0]) + wb.fstr(a[0].name, 16) + \
                            wb.fstr(to, 16) + os.urandom(72)
                        self.hear(w, a[0].ip)
            tick += 1
            VT.sleep(1.0)

    # -- One's console -----------------------------------------------------------
    def say(self, *lines):
        for t in lines:
            self.con.emit(t)

    def console(self, line):
        line = line.strip()
        if not line:
            return
        if line.startswith("fleet ") or line == "fleet":
            self.fleet_cmd(line[6:].strip())
            return
        out = self.run(self.one, line, None)
        for t in out:
            self.say(t)

    def fleet_cmd(self, rest):
        if self.one.role != "anchor":
            self.say("fleet: this node is a follower - only the anchor/conductor commands the fleet",
                     "       ('sync anchor' to claim, or run this from the anchor's console)")
            return
        target = None
        if rest.startswith("@"):
            target, rest = rest.split(None, 1)
            target = target[1:]
        self.seq += 1
        nonce = int(VT.time() * 1e6)
        b = wb.mk_signed(self.one.seed, self.one.name, target or "", rest, self.seq, nonce)
        self.hear(b, self.one.ip)
        if target:
            self.say("sent to %s" % target)
        for q in self.p.values():
            if q is self.one:
                continue
            self.door(q, b, self.one.ip, sender_is_one=True)
        if not target:
            def local():
                self.say("%sfleet: exec '%s' (+3ms vs deadline)" % (ts(), rest))
                for t in self.run(self.one, rest, self.one.name):
                    self.say(t)
            later(0.3, local)

    # -- a panel runs a line -----------------------------------------------------------
    def run(self, q, line, org):
        """the lines it prints; org: the panel whose fleet line it is"""
        a = line.split()
        v, args = a[0], a[1:]
        fleet = org is not None and org != q.name
        if v == "status" and args[:1] == ["brief"]:
            return [q.brief()]
        if v == "status":
            return ["status: %s | fw %s | up 1h00m" % (q.name, q.fw),
                    "sync:   mode auto | role %s | prio 200 | anchor %s" % (q.role, q.anchor),
                    "fleet:  2 peers heard | %s x2" % q.fw,
                    "walker: step %d | OWNER | cam 12.00 | x 3.00" % self.walk_step,
                    "whlink: idle",
                    "ident:  fp %s | pins %d approved, %d pending | seal keyed STRICT" %
                    (wb.fp16(q.pk), len(q.pins), len(q.pend)),
                    "audio:  %s" % ("mp3 CONDUCTING 'one.mp3' - beaconing phase at 2 Hz"
                                     if self.show_on and q is self.one else "- | idle"),
                    "mem:    int 120K free (min 98K, largest 60K)",
                    "net:    %s | rssi -55 | tsf locked" % q.ip]
        if v == "sync" and args[:1] == ["status"]:
            others = [p for p in self.p.values() if p is not q]
            return ["sync:      %s" % q.role,
                    "unicast:   %d peers (live video fan-out): %s" %
                    (len(others), " ".join("%s@%s" % (p.name, p.ip) for p in others)),
                    "lead:   120 ms (adaptive)",
                    "%sfleet:  exec=1 q=0 | drop: ver=0 size=0 dup=0 self=0 full=0 | refused "
                    "unsigned=%d" % (ts(), q.trust["unsigned"]),
                    q.trust_line()]
        if v == "sync" and args[:1] == ["anchor"]:
            for p in self.p.values():
                p.role = "member"
                p.anchor = q.name
            q.role = "anchor"
            return ["sync: claiming the anchor"]
        if v == "keys":
            return self.keys(q, args, fleet, org)
        if v == "mp3" and args[:1] in (["layout"], ["span"], ["fleet"]):
            return self.mp3(q, args)
        if v == "fire":
            return self.fire(q, args, fleet)
        if v == "secure":
            return ["secure: fleet key PRESENT | strict auto - on (keyed)",
                    "        fleet lines: signed by an approved panel, or refused ('keys')"]
        if v == "http":
            if fleet:
                return ["http: not over the fleet link - run it at the panel (USB, or: ssh "
                        "<panel> http token)", "#rc 1"] if "token-over-fleet" not in self.f \
                    else [self.token]
            if args[:1] == ["token"]:
                return [self.token]
            return ["http: port 80 - GET / /manifest /media/<f> /live /walk /fw",
                    "token: the fleet's (from the fleet key - every member takes it)"]
        if v == "pattern":
            if not args:
                return ["pattern: %s" % q.show.split(":")[1] if q.show.startswith("pattern:")
                        else "pattern: off", "usage: pattern <cycle corners ...|off>"]
            if args[0] in PATTERNS:
                if not q.show.startswith("pattern:"):
                    q.prev = q.show
                q.show = "pattern:" + args[0]
                return []
            return ["unknown pattern; one of: ...", "#rc 1"]
        if v == "screen":
            if args[:1] == ["list"]:
                return ["auto next home clock timer stopwatch music level env net sys sd vu life"]
            if args[:1] == ["auto"]:
                q.show = "auto:home"
                return []
            if args and args[0] in SCREENS:
                q.show = "screen:" + args[0]
                return []
            return ["unknown screen; one of: ...", "#rc 1"]
        if v == "text":
            if args == ["clear"]:
                if q.show == "text":
                    q.show = q.prev
                return ["overlay cleared"] if getattr(q, "ovl", False) else []
            if args and args[0] == "--over":
                q.ovl = True
                return ["overlay on (rides above any screen/pattern) - 'text clear' removes"]
            if q.show != "text":
                q.prev = q.show
            q.show = "text"
            return ["showing on panel - BOOT button or 'text clear' to exit"]
        if v == "life":
            if not args:
                return ["life palette: %s" % q.life,
                        "usage: life <pal|next|reset>  pals: " + " ".join(PALS),
                        "(on the life screen: 2TAP cycles palette, HOLD reseeds)"]
            if args[0] == "next":
                q.life = PALS[(PALS.index(q.life) + 1) % len(PALS)]
                return ["life palette: %s" % q.life]
            if args[0] in PALS:
                q.life = args[0]
                q.show = "screen:life"
                return ["life palette: %s" % q.life]
        if v == "walk":
            if not args:
                return ["walk: refs ok=100 snap=0 stale=0",
                        "walk: %.2fx (target %.2fx), cam=12.00 - 'walk speed <-2..2>', 0 pauses, "
                        "negative reverses" % (q.speed, q.speed)]
            if args[0] == "speed":
                was, q.speed = q.speed, float(args[1])
                # (0.75.0) the speed asked for; the tip only at the panel's own console.
                # 'speed-says-old': rc13's line - the target before the change applied
                said = was if "speed-says-old" in self.f else q.speed
                return ["walk: slewing to %.2fx%s" % (said, "" if org is not None else
                        " (tip: 'fleet walk speed' keeps panels lock-step)")]
            if args[0] == "lat":
                # (0.75.0) the ring keeps the last 64 inputs typed here, each timed at the
                # frame that applies it; 'slow-input': rc13's stamp, 1-2 steps on
                n = min(64, q.walk_typed)
                med, p95, mx = (50, 68, 73) if "slow-input" in self.f else (27, 44, 50)
                return ["walk lat: n=%d median=%dms p95=%dms max=%dms (input sent here -> applied "
                        "here; law: <=33ms median, one frame)" % (n, med if n else 0,
                                                                   p95 if n else 0, mx if n else 0),
                        "net:      n=8 median=3.1ms p95=5.0ms max=6.2ms (one-way, ...)"]
            if args[0] == "stats":
                return ["walk stats: the states this panel drew the walker enter since boot"]
            if args[0] == "bench":
                later(0.2, self.say, "[B] fill 312 us | pixel: set_pixel 120 ns, wk_px 0 ns, direct 0 ns")
                return ["walk bench: the display task times its primitives at its next frame - "
                        "one [B] line (that frame comes ~0.1 s late)"]
            if args[0] in ("to", "l", "r", "left", "right", "stop", "jump", "auto") and org is None:
                q.walk_typed += 1                  # an input typed at this panel: timed
            if args[0] == "to":
                if not re.match(r"^-?\d+$", args[1]):
                    return ["walk: seek %s @step %d" % (args[1], self.walk_step), "#rc 0"]
                return ["walk: seek %s @step %d" % (args[1], self.walk_step)]
            if args[0] in ("l", "r", "left", "right", "stop", "jump", "auto"):
                return ["walk: %s @step %d (fleet-wide, ~<=33ms)" % (args[0], self.walk_step)]
        if v == "ota":
            if args[:1] == ["status"] or not args:
                return ["running:  ota_0  whm_bringup v%s (built today)" % q.fw]
            host = args[0].lstrip("@").split(".")[0]
            if host.lower() == q.name.lower():
                return ["ota: I am the source - skipping (the source never re-flashes from itself)"]
            return ["ota: already at %s (source %s runs the same) - skipping; 'ota %s force' "
                    "re-pulls" % (q.fw, host, args[0].lstrip("@"))]
        if v == "reboot":
            q.down_until = VT.time() + 25.0
            q.up0 = q.down_until
            q.rst = "sw"
            if "reboot-loses-pins" in self.f:
                q.pins = {}
                q.key = 0
            q.ring, q.maxn = {}, {}
            return ["rebooting..."]
        if v == "tsf":
            return ["tsf: %d us (locked)" % int(VT.time() * 1e6),
                    "drift vs local crystal: +1.2 ppm over last 2s window"]
        simple = {
            "help": ["commands:", "  help [cmd]                        this list"],
            "wifi": ["mode:      STA", "ssid:      TestNet", "connected: yes"],
            "sensors": ["imu:  unavailable", "env:  unavailable", "rtc:  unavailable"],
            "rtc": ["rtc: unavailable"], "ntp": ["ntp:      enabled", "server:   pool.ntp.org"],
            "tz": ["tz: PST8PDT (pacific)"], "name": ["node name: %s" % q.name],
            "clock": ["clock: 24-hour display ('clock 12|24' to set)", "clock label: (timezone name)",
                      "usage: clock label <text> | clock label tz | clock label off"],
            "vol": ["vol: 40 (beep/chime/tone; 'mp3 vol' is separate)"],
            "timer": ["timer:   05:00 of 05:00 (stopped)", "default: 05:00 (NVS)"],
            "stopwatch": ["stopwatch: 00:00.00 (stopped)"],
            "wander": ["wander: panel 1 of 3, 30 px/s"],
            "sd": ["card: 29.7 GB, 28.1 GB free"], "media": ["media: 1 file", "  clip.whm 1234 KB"],
            "ble": ["ble: link idle"], "ssh": ["ssh: listening on :22, 1 authorized key(s)"],
            "mem": ["mem: internal free=120 KB largest=60 KB min-ever=98 KB",
                    "mem: psram    free=8000 KB largest=7000 KB min-ever=7900 KB"],
            "sysinfo": ["whm:      %s" % q.fw, "idf:      v5.5.2", "uptime:   3600.000s", "reset:    3"],
            "mp3": ["mp3: 2 tracks", "  [1] one.mp3", "  [2] two.mp3"],
            "tone": [], "chime": [], "audio": [],
        }
        if v == "mem" and args[:1] == ["tasks"]:
            return ["mem: 3 tasks (stack high-water = bytes never used):",
                    "  whm_ui           hw= 1808 B prio=5", "  fleet_exec       hw= 1360 B prio=4",
                    "  whm_repl         hw= 1040 B prio=3"]
        if v == "media" and args[:1] == ["status"]:
            return ["media: off | ring 0/16"]
        if v == "ssh" and args[:1] == ["keys"]:
            return ["authorized keys (SD):", "  1: ssh-ed25519 ...zG3xErestzDV"]
        if v in simple:
            return list(simple[v])
        return ["unknown command '%s'" % v]

    # -- (0.76.0) the fire: fire.c's lines ------------------------------------------
    def fire_mode(self, q):
        f = q.fire
        return ("fire: %s, span %s, frame %s, names %s, rotate %s, full blaze at %s MB/s, demo %s"
                % (f["mode"], f["span"], f["frame"], f["names"],
                   ("every %s s" % f["rot"]) if f["rot"] else "off", f["rate"], f["demo"]))

    def fire_brief(self, q):
        names = list(self.p)
        i, n = names.index(q.name), len(names)
        src = self.one.fsrc and self.one.up()
        sec = int(VT.time())
        if q.fire["demo"] != "off":
            frm, live, role = "-", 7, "-"
            shows = "1/%d" % n if q.fire["mode"] == "one" else "%d/1" % (i + 1)
            dig = "d%07x" % (sec & 0xfffffff)
        elif src:
            frm, live, role = self.one.name, 2, ("src" if q is self.one else "-")
            if q.fire["mode"] == "one":
                shows = "1/%d" % n
            else:                                # 2 torrents, 3 panels: the first two
                shows = "1/2" if i < 2 else "2/1"
            dig = "%08x" % ((sec * 2654435761) & 0xffffffff)
            if "fire-apart" in self.f and q.name == names[-1]:
                dig = "%08x" % ((sec * 2654435761 + 1) & 0xffffffff)
        else:
            frm, live, role, shows, dig = "-", 0, "-", "embers", "811c9dc5"
        return ("fire brief: dig=%s seq=%d-%d from=%s live=%d shows=%s stale=0 role=%s demo=%s "
                "mode=%s ms=2.31" % (dig, max(0, sec % 100000 - 15), sec % 100000, frm, live, shows,
                                     role, q.fire["demo"], q.fire["mode"]))

    def fire(self, q, args, fleet):
        f = q.fire
        if not args or args[0] == "status":
            out = [self.fire_mode(q)]
            if q.fsrc:
                out.append("fire: source %s - polling: 2 live, last answer 0.4 s ago (12 polls, "
                           "0 failed)" % q.fsrc)
            out.append("fire: holding seq 1-16, digest 0badf00d")
            return out
        v, a = args[0], args[1] if len(args) > 1 else None
        if v == "brief":
            return [self.fire_brief(q)]
        if v == "settings":
            return [self.fire_mode(q)]
        if v == "time":
            return ["fire time: n=300 ms all 4.2/7.9 body 0.1/0.2 flames 1.3/2.1 sparks 0.4/0.9 "
                    "coals 0.1/0.2 smoke 1.2/3.1 name 0.0/0.1 copy 1.0/1.1 rest 0.1/0.3"]
        if v in ("one", "each"):
            f["mode"] = v
        elif v in ("span", "frame", "names") and a in ("on", "off"):
            if not (v == "frame" and a == "off" and f["frame"] == "on" and
                    "fire-settings-stick" in self.f and q.name == wb.PANELS[1]):
                f[v] = a                         # stick: Two's furnace, once on, stays
        elif v == "rotate" and a:
            f["rot"] = None if a == "off" else a
        elif v == "maxrate" and a:
            f["rate"] = a
        elif v == "demo":
            f["demo"] = "all" if a in (None, "all") else a if a in FIRE_DEMOS + ["off"] else f["demo"]
        elif v == "source" and a:
            q.fsrc = None if a == "off" else a
        else:
            return ["fire: no '%s' - 'fire help'" % v, "#rc 1"]
        return [self.fire_mode(q)]

    def look(self, q):
        """(rc10) the look line 'mp3 layout' and 'mp3 span' end on"""
        b = "music: layout %s, art overlay %s, span %s" % (q.mlay, q.movl, q.mspan)
        if q.mspan == "off" and q.mlay != "wall":
            return b
        wall = q.mlay == "wall"
        if not self.show_on or "not-one-display" in self.f:
            return b + " - not now: no fleet show here - each panel its own%s" % (
                " (the full layout meanwhile)" if wall else "")
        n = len(wb.PANELS)
        return b + " - one display across %d panels (this is %d of %d)%s" % (
            n, wb.PANELS.index(q.name) + 1, n, ", the art on the first" if wall else "")

    def mp3(self, q, args):
        if args[0] == "fleet":
            if args[1:2] == ["play"]:
                self.show_on = True
                return ["fleet: [1] 'one.mp3' on every unit, downbeat in 750ms - this unit "
                        "conducts"]
            if args[1:2] == ["stop"]:
                self.show_on = False
                return ["fleet: stopped on every unit"]
            return ["mp3 fleet: unknown '%s'" % " ".join(args[1:]), "#rc 1"]
        if len(args) == 1:
            return [self.look(q)]
        if args[0] == "layout":
            if args[1] not in ("full", "art", "info", "wall"):
                return ["mp3 layout <full|art|info|wall>", "#rc 1"]
            if not ("layout-sticks" in self.f and q.mlay == "wall"):
                q.mlay = args[1]
            return ["music layout: %s (saved)" % args[1], self.look(q)]
        if args[1] not in ("on", "off"):
            return ["mp3 span <on|off>", "#rc 1"]
        if "span-ignored" not in self.f:
            q.mspan = args[1]
        return ["music span: %s (saved)" % args[1], self.look(q)]

    def keys(self, q, args, fleet, org):
        if args[:1] == ["forget"] and len(args) >= 2:
            nm = args[1]
            was = 2 if nm in q.pins else 1 if nm in q.pend else 0
            q.pins.pop(nm, None)
            q.pend.pop(nm, None)
            if was == 0:
                return ["keys: no pin or pending identity named %s" % nm]
            if was == 1:
                out = ["keys: %s dropped from pending - heard, never approved here, so it never "
                       "had the fleet key: no new key (it comes back while it keeps announcing)" % nm]
                if "forget-rekeys" in self.f:
                    out = ["keys: %s forgotten" % nm,
                           "keys: a new fleet key for the panels still approved, and telling the fleet"]
                    self.token = os.urandom(12).hex()
                return out
            self.token = os.urandom(12).hex()
            return ["keys: %s forgotten" % nm,
                    "keys: a new fleet key for the panels still approved, and telling the fleet"]
        out = ["me: %s fp %s" % (q.name, wb.fp16(q.pk)), "pk: %s" % q.pk.hex(),
               "approved (%d of 8) - their signed lines run here; keywraps go to and come "
               "from them:" % len(q.pins)]
        for nm, (pk, xpk, sg) in q.pins.items():
            out.append("  %-15s fp %s  exchange key: %s" %
                       (nm, wb.fp16(pk), "signed" if sg else "stored (rc8; its signed IDENT confirms it)"))
        out.append("pending (%d) - heard, NOT trusted; compare each fp with 'keys' on that panel "
                   "itself:" % len(q.pend))
        for nm, d in q.pend.items():
            out.append("  %-15s fp %s  heard %dx, last %ds ago, %s" %
                       (nm, wb.fp16(d["pk"]), d["heard"], VT.time() - d["last"],
                        "signed" if d["xst"] == 2 else "unsigned (rc8)"))
            out.append("      keys approve %s %s" % (nm, wb.fp16(d["pk"])))
        return out

    # -- the door: a fleet line arrives at a panel --------------------------------------
    def door(self, q, b, src, sender_is_one=False):
        if not q.up():
            return
        frm, target, line = wb.cstr(b[12:28]), wb.cstr(b[28:44]), wb.cstr(b[52:212])
        if frm == q.name:
            return                                  # its own echo
        if len(b) == 212:
            if "unsigned-runs" in self.f:
                return self.accept(q, frm, target, line)
            q.trust["unsigned"] += 1
            if q is self.one and q.say_ok("unsigned"):
                self.say("%sfleet: REFUSED an unsigned line from '%s' at %s: '%s' - every fleet "
                         "line runs signed (rc9)" % (ts(), frm, src, line[:60]))
            return
        if frm not in q.pins:
            q.trust["unapproved"] += 1
            if q is self.one and q.say_ok("unapproved"):
                self.say("%sfleet: a line from %s (%s) DROPPED - %s is not approved here ('keys'; "
                         "'keys approve %s <fp>')" % (ts(), frm, src, frm, frm))
            return
        nonce = struct.unpack("<q", b[212:220])[0]
        ring = q.ring.setdefault(frm, [])
        if nonce in ring:
            return                                  # a copy: silent
        if not wb.ed_verify(q.pins[frm][0], b[:220], b[220:284]):
            q.trust["badsig"] += 1
            if q is self.one and q.say_ok("badsig"):
                self.say("%sfleet: BAD SIGNATURE on a line from %s (%s) - DROPPED" % (ts(), frm, src))
            return
        now = int(VT.time() * 1e6)
        lo = min(ring) if len(ring) == 8 else -(1 << 62)
        mx = q.maxn.get(frm, 0)
        if nonce > now + 10000000 or nonce < now - 10000000 or (mx and nonce < mx - 2000000) or \
                nonce < lo:
            if "replay-runs" not in self.f:
                q.trust["replay"] += 1
                return
        ring.append(nonce)
        del ring[:-8]
        q.maxn[frm] = max(mx, nonce)
        self.accept(q, frm, target, line)

    def accept(self, q, frm, target, line):
        if target and target.lower() != q.name.lower():
            return
        out = self.run(q, line, frm)
        rc = 0
        if out and out[-1].startswith("#rc "):
            rc = int(out[-1][4:])
            out = out[:-1]
        last = out[-1] if out else "(printed nothing)"
        if frm != self.one.name:
            return
        if "lost-answer" in self.f and random.random() < 0.05:
            return
        msg = "%s[%s] %s -> %s%s" % (ts(), q.name, line[:47], "rc %d: " % rc if rc else "", last)
        if "addr-moves" in self.f and VT.time() < getattr(self, "spoofed", 0):
            self.hear(b"WHML" + bytes([2, 19]) + bytes(262), q.ip, ME_IP)
            return
        later(0.3 + random.random() * 0.3, self.say, msg)

    # -- what this computer sends ---------------------------------------------------------
    def rx(self, b, ip):
        q = [p for p in self.p.values() if p.ip == ip]
        if not q or not q[0].up():
            return
        q = q[0]
        typ, n = b[5], len(b)
        if typ == 3 and n in (212, 284):
            self.door(q, b, ME_IP)
        elif typ == 13 and n in (88, 152):
            self.ident(q, b)
        elif typ == 1 and n == 62:
            nm, role, prio = wb.cstr(b[10:26]), b[6], b[7]
            self.heard[nm] = VT.time()
            if role & 0x80 and prio == 255 and "claim-taken" in self.f and q is not self.one:
                q.anchor = nm
            if nm == self.one.name:
                self.spoofed = VT.time() + 20.0       # the address moved, until its TTL
        elif typ in (6, 7, 11) and n in (96, 44):
            what = {6: "DJ", 7: "NYE", 11: "wkinput"}[typ]
            if "unsealed-taken" in self.f:
                q.show = "text" if typ == 7 else q.show
                return
            if q is self.one and q.say_ok("unsealed"):
                self.say("%sSEAL: UNSEALED %s DROPPED (this panel has the fleet key: sealed only)"
                         % (ts(), what))

    def ident(self, q, b):
        nm, pk, xpk = wb.cstr(b[8:24]), b[24:56], b[56:88]
        sig = b[88:152] if len(b) == 152 else None
        if nm == q.name:
            return
        if nm in q.pins:
            p = q.pins[nm]
            if pk != p[0]:
                if q is self.one and q.say_ok("mismatch"):
                    self.say("%sidentity: MISMATCH for %s! approved fp %s, this IDENT %s - REJECTED "
                             "('keys forget %s' only if you re-keyed it on purpose)" %
                             (ts(), nm, wb.fp16(p[0]), wb.fp16(pk), nm))
                return
            if xpk == p[1]:
                return
            if not sig:
                if "xpk-adopt" in self.f:
                    p[1], p[2] = xpk, False
                    self.adopted = True
                    return
                if q is self.one and q.say_ok("xref"):
                    self.say("%sidentity: an unsigned IDENT for %s carries another exchange key - "
                             "ignored (rc9 takes one only signed by %s's own key)" % (ts(), nm, nm))
                return
            if not wb.ed_verify(pk, b[:88], sig):
                if q is self.one and q.say_ok("idbad"):
                    self.say("%sidentity: a signed IDENT for %s (fp %s) fails its signature - ignored"
                             % (ts(), nm, wb.fp16(pk)))
                return
            if not getattr(self, "adopted", False):
                p[1], p[2] = xpk, True
            return
        if sig and not wb.ed_verify(pk, b[:88], sig):
            return
        d = q.pend.get(nm)
        if d and d["pk"] == pk:
            d["heard"] += 1
            d["last"] = VT.time()
            return
        q.pend[nm] = dict(pk=pk, xst=2 if sig else 1, heard=1, last=VT.time())
        if q is self.one and q.say_ok("idnew"):
            self.say("%sidentity: %s fp %s heard%s - not approved here; 'keys approve %s %s' once "
                     "that matches 'keys' on %s itself" % (ts(), nm, wb.fp16(pk),
                                                           "" if sig else " (an unsigned rc8 IDENT)",
                                                           nm, wb.fp16(pk), nm))

    # -- HTTP -----------------------------------------------------------------------------------
    def http(self, method, url, token=None, body=None, headers=None, limit=65536, timeout=8):
        path = url.split("/", 3)[3] if url.count("/") >= 3 else ""
        path = "/" + path
        ok = token == self.token
        if path in ("/", "/manifest", "/walk", "/live") and method == "GET":
            return 200, {}, b"{}" if path == "/manifest" else b"<html>"
        if path.startswith("/walk/"):
            return (200, {}, b'{"ok":1,"act":4}') if ok else (401, {}, b"token required")
        if path == "/stream/frame" or (path.startswith("/media/") and method == "PUT"):
            return (401, {}, b"the write token") if not ok else (200, {}, b"")
        if path == "/fw":
            if ok or "fw-open" in self.f:
                return 200, {}, b"\xe9" + os.urandom(min(limit, 1024) - 1)
            self.say("fw: refused %s - not an approved panel with the fleet key here, and no token"
                     % ME_IP)
            return 401, {}, b"the firmware is for this fleet's own panels"
        return 404, {}, b""


class FakeConsole(wb.Console):
    def __init__(self, fleet, label, logpath, rep):
        self.port, self.label, self.rep = "model", label, rep
        self.log = open(logpath, "a", buffering=1)
        self.lines, self.lk, self.drops, self.crashes = [], threading.Lock(), [], []
        self.alive, self.buf, self.s = True, b"", None
        self.fleet = fleet
        fleet.con = self

    def emit(self, text):
        self._keep(text.encode())

    def send(self, line):
        self.sent = line.strip()
        self.log.write("%s | >>> %s\n" % (self._stamp(), line))
        self.emit("%s> %s" % (self.fleet.one.name, line))        # the echo, behind a prompt
        threading.Thread(target=self.fleet.console, args=(line,), daemon=True).start()

    def close(self):
        self.alive = False


class FakeUdp(wb.Udp):
    def __init__(self, fleet, logpath, me_ip):
        self.me_ip = me_ip
        self.log = open(logpath, "a", buffering=1)
        self.lk = threading.Lock()
        self.idents, self.ips, self.lines, self.wraps, self.fres, self.counts = {}, {}, [], [], [], {}
        self.seen = {}
        self.why, self.pktinfo, self.rx, self.alive = "", True, object(), True
        self.fleet = fleet
        fleet.udp = self

    def send(self, b, ip):
        self.log.write("%.3f tx %d B type %d -> %s\n" % (VT.time(), len(b), b[5], ip))
        self.fleet.rx(b, ip)
        return True


# what each planted fault must make the bench say FAIL (the checks' ids)
CASES = {
    "clean": set(),
    "not-anchor": set(),                    # the bench claims the anchor and goes on
    "lost-answer": set(),                   # a member's answer lost: asked again
    "deaf": set(),                          # the laptop hears nothing: skipped, not failed
    "wrong-version": {"B01", "H02"},
    "token-over-fleet": {"B08"},
    "unsigned-runs": {"C01", "C02", "C05"},
    "replay-runs": {"C06"},
    "xpk-adopt": {"C08", "C09", "C14"},
    "wrap-pending": {"C15"},
    "forget-rekeys": {"C16", "C17"},
    "claim-taken": {"C18"},
    "addr-moves": {"C19"},
    "unsealed-taken": {"C20", "C21", "C22"},
    "fw-open": {"C32"},
    "reboot-loses-pins": {"I02", "J01", "K01"},   # its anchor's lines run no more
    # (rc10) the music screen's look
    "span-ignored": {"F06"},                # 'mp3 span on' answers, sets nothing
    "layout-sticks": {"F10"},               # the wall stays: the look not put back
    # (0.75.0) 'walk speed 1.5' says the speed it had (rc13)
    "speed-says-old": {"E13"},
    # (0.75.0) an input stamped 1-2 steps on, as until 0.75.0
    "slow-input": {"E10"},
    "music": set(),                         # --music: a show, the one display
    "not-one-display": {"F08"},             # --music: in the show, each its own
    # (0.76.0) the fire
    "fire-apart": {"J04", "J07"},           # Three holds other snapshots
    "fire-settings-stick": {"J10"},         # Two's furnace, once on, stays on
}
MUSIC_CASES = {"music", "not-one-display"}


def one_case(name):
    fl = Fleet({name} - {"clean", "music"})
    out = tempfile.mkdtemp(prefix="whm-bench-test-")
    wb.Console = lambda port, label, logpath, rep: FakeConsole(fl, label, logpath, rep)
    wb.Udp = lambda logpath, me_ip: FakeUdp(fl, logpath, me_ip)
    wb.http = fl.http
    wb.find_port = lambda mac: "model" if mac == wb.ONE_MAC else None
    wb.resolve = lambda host: {"%s.local" % p.name.lower(): p.ip for p in fl.p.values()}.get(
        host.lower(), fl.one.ip if host == wb.ONE_HOST else None)
    wb.my_ip_towards = lambda ip: ME_IP
    args = wb.argparse.Namespace(port=None, watch=[], out=out, only=set(), skip=set(), ask=False,
                                 media=False, music=name in MUSIC_CASES, no_reboot=False,
                                 fire_source="http://127.0.0.1:8673",
                                 no_udp=False,
                                 no_ssh=True, known_hosts="kh")
    real_stdout = sys.stdout
    sys.stdout = open(os.path.join(out, "stdout.txt"), "w")
    try:
        b = wb.Bench(args)
        rc = b.run()
    finally:
        sys.stdout.close()
        sys.stdout = real_stdout
        fl.alive = False
    fails = {r[1] for r in b.rep.rows if r[0] == "FAIL"}
    want = CASES[name]
    good = fails == want and (rc == 1) == bool(want)
    print("  %s  %-18s FAIL %s%s" % ("ok  " if good else "BAD ", name,
                                     ",".join(sorted(fails)) or "none",
                                     "" if good else "   (want %s; rc %d) - see %s" %
                                     (",".join(sorted(want)) or "none", rc, out)))
    if good:
        shutil.rmtree(out, ignore_errors=True)
    return good


def console_case():
    """the real Console over a pseudo-terminal: the prompt, the echo, a colour
    code, the line editor's carriage returns, a result line, a '[W] ... ->'
    line that is no result, and the write token kept out of the log"""
    import pty  # noqa: F401  (POSIX)
    m, s = os.openpty()
    d = tempfile.mkdtemp(prefix="whm-bench-pty-")
    rep = wb.Report(os.path.join(d, "r.txt"), False)
    so, sys.stdout = sys.stdout, open(os.devnull, "w")
    try:
        c = wb.Console(os.ttyname(s), "pty", os.path.join(d, "pty.log"), rep)
    finally:
        sys.stdout = so

    def panel():
        buf = b""
        while True:
            try:
                buf += os.read(m, 1024)
            except OSError:
                return
            while b"\r" in buf:
                line, buf = buf.split(b"\r", 1)
                os.write(m, b"\rOne> " + line + b"\r\n")
                if line == b"status brief":
                    os.write(m, b"brief: fw=%s up=12 rst=sw role=anchor anchor=One key=1 strict=1 "
                             b"pins=2/0 heap=120/98 tsf=1 rssi=-55 show=pattern:walker\r\n" %
                             wb.VERSION.encode())
                    os.write(m, b"\x1b[0;32mI (1234) whm_sync: hello\x1b[0m\r\n")
                    os.write(m, b"One> [13:00:00.123] [Two] status brief -> rc 2: brief: fw=x\r\n")
                    os.write(m, b"[W] step=12 -> or=3\r\n0123456789abcdef01234567\r\n")
    threading.Thread(target=panel, daemon=True).start()
    L, h = c.run("status brief", until=wb.BRIEF, timeout=3)
    _time.sleep(0.5)
    L = c.since(0)
    c.close()
    log = open(os.path.join(d, "pty.log")).read()
    good = (L[:2] == ["status brief", L[1]] and h and wb.brief_of(h.string)["role"] == "anchor" and
            "I (1234) whm_sync: hello" in L and
            wb.results(L, "status brief") == {"Two": (2, "brief: fw=x")} and
            "0123456789abcdef01234567" in L and "0123456789abcdef01234567" not in log)
    print("  %s  %-18s %s" % ("ok  " if good else "BAD ", "console (pty)", "" if good else repr(L)))
    shutil.rmtree(d, ignore_errors=True)
    return good


def main():
    if not wb.ed_selftest():
        print("the EdDSA self-test fails")
        return 1
    names = sys.argv[1:] or ["console"] + list(CASES)
    bad = 0
    for n in names:
        if n == "console":
            bad += not console_case()
            continue
        if n not in CASES:
            print("no case %s" % n)
            return 2
        bad += not one_case(n)
    print("BENCH TOOL TESTS: %s" % ("ALL PASS" if not bad else "%d FAILED" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
