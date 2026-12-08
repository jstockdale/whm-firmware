#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""vfleet.py - THE VIRTUAL FLEET (0.74.2-rc11): the real firmware, on virtual
panels, on a virtual LAN, driven by the real bench.

Each panel is one process running the firmware's own main/*.c (app_main,
the console, the fleet link, the HTTP server, the screens, the walker, the
settings, the media and music code) built for this computer, over a
runtime that plays ESP-IDF and the board (tools/vfleet/rt, tools/vfleet/inc:
FreeRTOS on threads, NVS on a file, Wi-Fi as a link on a bridge, the HUB75
glass as a file, the SD card as a folder, the clocks with each panel's own
crystal error and one shared TSF). Each panel has a network namespace of
its own - its 127.0.0.1, its wlan0 on the fleet's bridge, broadcasts that
reach every panel and the bench, the sender too - and a USB console: a pty
the bench opens as it would /dev/ttyACM0 (unplugged and plugged again
when the panel resets, as USB re-enumerates).

  python3 tools/vfleet/vfleet.py build             # compile the virtual panel
  sudo python3 tools/vfleet/vfleet.py provision    # a new fleet: names, Wi-Fi, the anchor, keys
  sudo python3 tools/vfleet/vfleet.py up           # run the fleet until Ctrl-C
  sudo python3 tools/vfleet/vfleet.py bench        # provision if new, the bench (A-D), coverage
  sudo python3 tools/vfleet/vfleet.py bench --only A,B -- --ask
  sudo python3 tools/vfleet/vfleet.py reboot       # the anchor reboots alone: the fleet whole? (rc13)
  sudo python3 tools/vfleet/vfleet.py cast         # whmcast to the fleet, direct and relayed (0.76.0-rc7)
  python3 tools/vfleet/vfleet.py cover             # coverage of the runs so far
  python3 tools/vfleet/vfleet.py reset             # forget the panels (NVS, SD, flash, coverage)

Root is needed for the namespaces (or unprivileged user namespaces, where
the system allows them); nothing outside them changes: the fleet's bridge,
links, routes and its /etc/hosts (one.local ...) live in a namespace of
their own and vanish with it. Everything it writes is under STATE.

What a virtual panel is not (see tools/vfleet/README.md): no radio timing,
loss or power save (the LAN is perfect unless Panel.link takes one down); no
HUB75 driver or brownouts (the glass holds the colours the firmware drew);
no flash or SD timing; one host's threads for two cores, priorities not
enforced; heap figures from a model calibrated to the bench log; stack
high-water marks measured on this computer's frames; no Bluetooth; SSH and
album art not yet (slice 3, slice 2).
"""
# ==================== EDIT IF NEEDED ====================
PANELS = ["One", "Two", "Three"]      # the fleet; the first is the anchor (USB in the bench)
SUBNET = "10.77.0"                    # panels .11, .12, ...; the bench computer .2
PPM = [11.5, -7.25, 3.75]             # each panel's crystal error (the TSF drift 'tsf' shows)
WIFI_SSID = "vfleet"                  # what each panel joins (any SSID works: one AP)
WIFI_PASS = "vfleet-pass"             # the virtual AP checks no password
TZ = "PST8PDT,M3.2.0,M11.1.0"         # the bench panels' zone
IDF_DIRS = ["$IDF_PATH", "~$SUDO_USER/esp-idf-v5.5.2", "~/esp-idf-v5.5.2", "/home/*/esp-idf-v5.5*"]
                                      # ESP-IDF 5.5 (headers and a few sources): the first found
BRIDGE = "vfbr0"
# ========================================================
import argparse
import datetime
import hashlib
import json
import os
import pty
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import termios
import threading
import time
import tty
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
STATE = os.path.join(REPO, "build", "vfleet")
BENCH = os.path.join(REPO, "tools", "bench", "whm_bench.py")
FW_IMAGE = os.path.join(REPO, "build", "whm_bringup.bin")
PARTITIONS = os.path.join(REPO, "partitions.csv")
SDKCONFIG_H = os.path.join(REPO, "build", "config", "sdkconfig.h")

EXIT_OFF, EXIT_SW, EXIT_PANIC, EXIT_TASK_WDT, EXIT_INT_WDT, EXIT_FATAL = 0, 75, 76, 77, 78, 79
RESET_OF_EXIT = {EXIT_SW: "SW", EXIT_PANIC: "PANIC", EXIT_TASK_WDT: "TASK_WDT", EXIT_INT_WDT: "INT_WDT"}

# the firmware's sources, built as they are (main/CMakeLists.txt less the
# drivers this runtime plays: display_hal.cpp - rt/vf_display.c - and
# whlink_glue.c - rt/vf_stubs.c)
FW_SOURCES = ["bringup_main", "console", "sync", "http_svc", "ui", "whm_media", "ota", "storage_test",
              "sensors_test", "audio_test", "mp3_player", "monocypher", "gfx5x7", "tz_table", "whm_defer",
              "whm_nap", "settings", "crypto_id", "timesync", "wifi_tsf",
              "fire_core", "fire",                       # (0.76.0) the fire
              "whm_jpeg", "whm_color",                   # (0.76.0-rc3) video
              "whm_la_pkt"]                              # (0.76.0-rc4) the live sound
IDF_SOURCES = ["esp_http_server/src/httpd_main", "esp_http_server/src/httpd_parse",
               "esp_http_server/src/httpd_sess", "esp_http_server/src/httpd_txrx",
               "esp_http_server/src/httpd_uri", "esp_http_server/src/util/ctrl_sock",
               "http_parser/http_parser", "json/cJSON/cJSON", "console/commands", "console/split_argv"] + \
              ["console/argtable3/" + a for a in
               ("argtable3", "arg_cmd", "arg_date", "arg_dbl", "arg_dstr", "arg_end", "arg_file",
                "arg_hashtable", "arg_int", "arg_lit", "arg_rem", "arg_rex", "arg_str", "arg_utils")]
IDF_HELPERS = ["esp_common/include/" + h for h in ("esp_check.h", "esp_compiler.h", "esp_idf_version.h",
                                                   "esp_bit_defs.h", "esp_types.h", "esp_macros.h",
                                                   "esp_assert.h")]
CFLAGS = ["-m32", "-msse2", "-mfpmath=sse", "-D_GNU_SOURCE", "-D_TIME_BITS=64", "-D_FILE_OFFSET_BITS=64",
          "-std=gnu17", "-O2", "-g", "-fno-strict-aliasing", "-ffp-contract=off", "-fno-omit-frame-pointer",
          "-Wall", "-Wno-unused-parameter"]
# the runtime's own sources: glibc's stdio as it is (inc/stdio.h gives the
# firmware's and IDF's sources newlib's - a stdout per task)
RT_FLAGS = ["-DVF_RUNTIME"]
# the firmware's calls the runtime answers in its place (objcopy renames them
# in the firmware's objects): the clock, the file system, the heap, abort
FW_RENAMES = {"__gettimeofday64": "vf_gettimeofday", "__settimeofday64": "vf_settimeofday",
              "__time64": "vf_time", "__clock_gettime64": "vf_clock_gettime", "fopen64": "vf_fopen",
              "opendir": "vf_opendir", "__stat64_time64": "vf_stat", "__lstat64_time64": "vf_lstat",
              "mkdir": "vf_mkdir", "rmdir": "vf_rmdir", "rename": "vf_rename", "unlink": "vf_unlink",
              "remove": "vf_remove", "access": "vf_access", "open64": "vf_open", "usleep": "vf_usleep",
              "sleep": "vf_sleep", "abort": "vf_abort", "__assert_fail": "vf___assert_fail",
              "exit": "vf_exit_called"}
MALLOC_RENAMES = {"malloc": "vf_malloc", "calloc": "vf_calloc", "realloc": "vf_realloc", "free": "vf_free",
                  "strdup": "vf_strdup", "strndup": "vf_strndup"}
IDF_RENAMES = {"abort": "vf_abort", "__assert_fail": "vf___assert_fail", "exit": "vf_exit_called"}
# what must not reach the host from the firmware's objects (the build checks)
FW_FORBIDDEN = {"fopen", "fopen64", "open", "open64", "opendir", "stat", "stat64", "__stat64_time64", "lstat",
                "mkdir", "rmdir", "rename", "unlink", "remove", "access", "truncate", "gettimeofday",
                "__gettimeofday64", "time", "__time64", "settimeofday", "__settimeofday64", "clock_gettime",
                "__clock_gettime64", "malloc", "calloc", "realloc", "free", "strdup", "strndup", "abort",
                "__assert_fail", "exit", "_exit", "system", "usleep", "sleep", "nanosleep", "chdir",
                "realpath", "freopen", "freopen64", "scandir", "scandir64",
                # the process's stdout: a task's own is inc/stdio.h's
                "stdout", "printf", "vprintf", "puts", "putchar", "__printf_chk", "__vprintf_chk"}


def say(*a):
    print("vfleet:", *a, flush=True)


def die(msg, code=2):
    print("vfleet: " + msg, file=sys.stderr, flush=True)
    sys.exit(code)


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, **kw)


# ---------------------------------------------------------------------------
# dependencies, up front
# ---------------------------------------------------------------------------
def find_idf():
    import glob
    for d in IDF_DIRS:
        p = os.path.expanduser(os.path.expandvars(d))
        for c in sorted(glob.glob(p)) if "*" in p else [p]:
            if "$" not in c and os.path.isfile(os.path.join(c, "components", "esp_http_server", "src",
                                                            "httpd_main.c")):
                return c
    return None


def need_tools(names):
    miss = [n for n in names if not shutil.which(n)]
    if miss:
        die("needs %s (Ubuntu: sudo apt install %s)" % (", ".join(miss), " ".join(
            {"gcc": "gcc-multilib", "objcopy": "binutils", "nm": "binutils", "gcov": "gcc",
             "addr2line": "binutils", "ip": "iproute2", "unshare": "util-linux",
             "nsenter": "util-linux", "mount": "mount"}.get(n, n) for n in miss)))


def check_build_deps():
    need_tools(["gcc", "objcopy", "nm", "gcov"])
    t = os.path.join(STATE, "probe")
    os.makedirs(t, exist_ok=True)
    src = os.path.join(t, "m32.c")
    with open(src, "w") as f:
        f.write("#include <stdio.h>\n#include <pthread.h>\nint main(void){return sizeof(long) == 4 ? 0 : 1;}\n")
    r = subprocess.run(["gcc", "-m32", "-D_TIME_BITS=64", "-D_FILE_OFFSET_BITS=64", src, "-o",
                        os.path.join(t, "m32"), "-lpthread"], capture_output=True, text=True)
    if r.returncode:
        die("gcc cannot build 32-bit programs (the panels are 32-bit, as the ESP32-S3): "
            "sudo apt install gcc-multilib\n" + r.stderr[-400:])
    idf = find_idf()
    if not idf:
        die("ESP-IDF 5.5 not found (tried %s) - set IDF_PATH" % ", ".join(IDF_DIRS))
    for s in IDF_SOURCES:
        if not os.path.isfile(os.path.join(idf, "components", s + ".c")):
            die("ESP-IDF at %s has no components/%s.c (5.5 needed)" % (idf, s))
    for f in (SDKCONFIG_H, FW_IMAGE, PARTITIONS):
        if not os.path.isfile(f):
            die("%s is missing - build the firmware first (idf.py build): the virtual panel takes "
                "its configuration and its OTA image from that build" % os.path.relpath(f, REPO))
    return idf


# ---------------------------------------------------------------------------
# build
# ---------------------------------------------------------------------------
def write_if_changed(path, text):
    old = None
    if os.path.exists(path):
        with open(path) as f:
            old = f.read()
    if old != text:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)


def gen_config(idf, b):
    """the firmware's own sdkconfig.h, its *PASSWORD* values replaced (the
    virtual panel needs none, and its binary and logs must hold none); an
    IPv4-only variant for IDF's HTTP server (a host may have no IPv6); IDF's
    plain header helpers"""
    with open(SDKCONFIG_H) as f:
        src = f.read()
    out = re.sub(r'#define (\w*PASSWORD\w*) "[^"\n]*"', r'#define \1 "vfleet-password"', src)
    write_if_changed(os.path.join(b, "cfg", "sdkconfig.h"),
                     "/* the firmware's sdkconfig.h for the virtual fleet: every *PASSWORD* value replaced */\n" + out)
    write_if_changed(os.path.join(b, "cfg_ip4", "sdkconfig.h"),
                     "/* IDF's objects in the virtual fleet: IPv4 only */\n#include_next <sdkconfig.h>\n"
                     "#undef CONFIG_LWIP_IPV6\n")
    for h in IDF_HELPERS:
        with open(os.path.join(idf, "components", h)) as f:
            write_if_changed(os.path.join(b, "idfinc", os.path.basename(h)), f.read())


def version():
    with open(os.path.join(REPO, "version.txt")) as f:
        return f.read().strip()


def deps_newer(obj, dep):
    """the object is out of date: missing, or a file its .d names is newer"""
    if not os.path.exists(obj) or not os.path.exists(dep):
        return True
    t = os.path.getmtime(obj)
    with open(dep) as f:
        text = f.read().replace("\\\n", " ")
    files = text.split(":", 1)[1].split() if ":" in text else []
    return any(not os.path.exists(p) or os.path.getmtime(p) > t for p in files)


def objcopy_renames(obj, renames):
    args = ["objcopy"]
    for a, b in sorted(renames.items()):
        args += ["--redefine-sym", "%s=%s" % (a, b)]
    run(args + [obj])


def build(jobs=None, quiet=False):
    idf = check_build_deps()
    b = STATE
    gen_config(idf, b)
    comp = os.path.join(idf, "components")
    ver = version()
    inc = ["-I" + os.path.join(HERE, "inc"), "-I" + os.path.join(b, "idfinc"),
           "-I" + os.path.join(comp, "console"), "-I" + os.path.join(comp, "esp_http_server", "include"),
           "-I" + os.path.join(comp, "esp_http_server", "src"),
           "-I" + os.path.join(comp, "esp_http_server", "src", "port", "esp32"),
           "-I" + os.path.join(comp, "esp_http_server", "src", "util"), "-I" + os.path.join(comp, "http_parser"),
           "-I" + os.path.join(comp, "json", "cJSON"), "-I" + os.path.join(b, "cfg"),
           "-I" + os.path.join(REPO, "main"), "-I" + os.path.join(REPO, "components", "whssh", "include"),
           "-I" + os.path.join(REPO, "components", "whpad", "include"),
           "-I" + os.path.join(REPO, "components", "opus", "include")]   # (rc4) opus.h
    vdef = '-DWHM_VERSION_STR="%s"' % ver
    stamp = hashlib.sha256(json.dumps([CFLAGS, RT_FLAGS, inc, vdef, FW_RENAMES, MALLOC_RENAMES]).encode()).hexdigest()[:16]
    stamp_f = os.path.join(b, "obj", "flags.stamp")
    force = not os.path.exists(stamp_f) or open(stamp_f).read() != stamp
    units = []      # (src, obj, flags, renames)
    for s in FW_SOURCES:
        units.append((os.path.join(REPO, "main", s + ".c"), os.path.join(b, "obj", "fw", s + ".o"),
                      CFLAGS + ["--coverage"] + inc + [vdef], dict(FW_RENAMES, **MALLOC_RENAMES)))
    for s in IDF_SOURCES:
        units.append((os.path.join(comp, s + ".c"), os.path.join(b, "obj", "idf", os.path.basename(s) + ".o"),
                      CFLAGS + ["-w", "-I" + os.path.join(b, "cfg_ip4")] + inc, dict(IDF_RENAMES, **MALLOC_RENAMES)))
    # (0.76.0-rc4) libopus, the decoder, as the panel builds it (components/opus)
    oc = os.path.join(REPO, "components", "opus")
    cm = open(os.path.join(oc, "CMakeLists.txt")).read()
    for s in re.findall(r'"([^"]+\.c)"', cm[cm.index("SRCS"):cm.index("INCLUDE_DIRS")]):
        units.append((os.path.join(oc, s), os.path.join(b, "obj", "opus", s.replace("/", "_")[:-2] + ".o"),
                      CFLAGS + ["-w", "-DOPUS_BUILD", "-DFIXED_POINT", "-DDISABLE_FLOAT_API",
                                "-DNONTHREADSAFE_PSEUDOSTACK", "-DENABLE_HARDENING", "-DCUSTOM_SUPPORT",
                                '-DPACKAGE_VERSION="1.5.2"'] +
                      ["-I" + os.path.join(oc, d) for d in ("include", "whm", "celt", "silk", "src")],
                      dict(MALLOC_RENAMES)))
    for s in sorted(os.listdir(os.path.join(HERE, "rt"))):
        if s.endswith(".c"):
            units.append((os.path.join(HERE, "rt", s), os.path.join(b, "obj", "rt", s[:-2] + ".o"),
                          CFLAGS + RT_FLAGS + inc + [vdef], None))
    todo = [u for u in units if force or deps_newer(u[1], u[1][:-2] + ".d")]
    errors = []
    lock = threading.Lock()

    def one(u):
        src, obj, flags, ren = u
        os.makedirs(os.path.dirname(obj), exist_ok=True)
        r = subprocess.run(["gcc"] + flags + ["-MMD", "-MF", obj[:-2] + ".d", "-c", src, "-o", obj],
                           capture_output=True, text=True)
        if r.returncode == 0 and ren:
            try:
                objcopy_renames(obj, ren)
            except subprocess.CalledProcessError as e:
                r = e
        with lock:
            if r.returncode:
                errors.append((src, (r.stderr or "")[-3000:]))
                try:
                    os.unlink(obj)
                except OSError:
                    pass
            elif r.stderr and r.stderr.strip() and not quiet:
                print(r.stderr.rstrip())
    import concurrent.futures
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs or os.cpu_count() or 2) as ex:
        list(ex.map(one, todo))
    if errors:
        for src, err in errors:
            print("---- %s\n%s" % (os.path.relpath(src, REPO), err))
        die("build failed (%d of %d units)" % (len(errors), len(todo)), 1)
    with open(stamp_f, "w") as f:
        f.write(stamp)
    # nothing of the firmware's reaches the host's clock, files or heap
    fw_objs = [u[1] for u in units if u[1].startswith(os.path.join(b, "obj", "fw"))]
    nm = subprocess.run(["nm", "-u"] + fw_objs, capture_output=True, text=True, check=True).stdout
    leaks = sorted({l.split()[-1] for l in nm.splitlines() if l.strip().startswith("U ")} & FW_FORBIDDEN)
    if leaks:
        die("the firmware's objects still call the host directly: %s - add them to FW_RENAMES" %
            ", ".join(leaks), 1)
    out = os.path.join(b, "vpanel")
    objs = [u[1] for u in units]
    if todo or not os.path.exists(out) or any(os.path.getmtime(o) > os.path.getmtime(out) for o in objs):
        run(["gcc", "-m32", "-no-pie", "-rdynamic", "--coverage", "-o", out] + objs + ["-lpthread", "-lm"])
        # a fresh build: last runs' counters no longer match its objects
        shutil.rmtree(os.path.join(b, "gcov"), ignore_errors=True)
        if not quiet:
            say("built %s (%s; %d units compiled)" % (os.path.relpath(out, REPO), ver, len(todo)))
    elif not quiet:
        say("%s is up to date (%s)" % (os.path.relpath(out, REPO), ver))
    return out


# ---------------------------------------------------------------------------
# the namespaces: the fleet's LAN (this process, the bench computer) and one
# per panel
# ---------------------------------------------------------------------------
def pdeathsig():
    """a child that dies with this process"""
    try:
        import ctypes
        ctypes.CDLL("libc.so.6", use_errno=True).prctl(1, signal.SIGKILL)   # PR_SET_PDEATHSIG
    except Exception:
        pass


def enter_lan():
    """re-run this command in a network and mount namespace of its own: its
    bridge, its /etc/hosts; the host's own network is never touched"""
    if os.environ.get("VFLEET_INNER") == "1":
        return
    need_tools(["ip", "unshare", "nsenter", "mount"])
    env = dict(os.environ, VFLEET_INNER="1")
    base = ["unshare", "--net", "--mount", "--fork", "--propagation", "private", "--kill-child"]
    if os.geteuid() != 0:
        base = ["unshare", "--user", "--map-root-user"] + base[1:]
    args = base + ["--", sys.executable, os.path.abspath(__file__)] + sys.argv[1:]
    try:
        os.execvpe(args[0], args, env)
    except OSError as e:
        die("cannot enter a namespace (%s) - run with sudo" % e)


def ip(*a, ns_pid=None):
    cmd = (["nsenter", "--net=/proc/%d/ns/net" % ns_pid, "--"] if ns_pid else []) + ["ip"] + list(a)
    run(cmd, stdout=subprocess.DEVNULL)


def lan_up(names, run_dir):
    ip("link", "set", "lo", "up")
    ip("link", "add", BRIDGE, "type", "bridge")
    ip("addr", "add", "%s.2/24" % SUBNET, "dev", BRIDGE)
    ip("link", "set", BRIDGE, "up")
    hosts = os.path.join(run_dir, "hosts")
    with open(hosts, "w") as f:
        f.write("127.0.0.1 localhost\n%s.2 bench\n" % SUBNET)
        for i, n in enumerate(names):
            f.write("%s.%d %s.local %s\n" % (SUBNET, 11 + i, n.lower(), n.lower()))
    run(["mount", "--bind", hosts, "/etc/hosts"])


# ---------------------------------------------------------------------------
# a panel: its namespace, its process, its USB console
# ---------------------------------------------------------------------------
# ANOTHER ACCESS POINT (the owner's split, 2026-12-08: One the anchor of
# itself, Three the anchor of Two, one fleet key). The panels named in
# $VFLEET_OTHER_AP (a comma list) hear a second access point strongest and
# join through it - the same LAN, another radio, so ANOTHER TSF (it started
# 37 s later: vf.h). Those in $VFLEET_AP_DEAF hear only their own (a move to
# the other cannot be). Read at each spawn, so a test sets them as it goes.
def other_ap():
    return set(x for x in os.environ.get("VFLEET_OTHER_AP", "").split(",") if x)


def ap_deaf():
    return set(x for x in os.environ.get("VFLEET_AP_DEAF", "").split(",") if x)


class Panel:
    def __init__(self, fleet, i, name):
        self.fleet, self.i, self.name = fleet, i, name
        self.dir = os.path.join(STATE, "panels", name)
        os.makedirs(self.dir, exist_ok=True)
        self.ip = "%s.%d" % (SUBNET, 11 + i)
        self.mac = "02:57:48:4d:00:%02x" % (i + 1)
        self.ppm = PPM[i % len(PPM)]
        self.holder = None
        self.proc = None
        self.master = self.slave = None
        self.tty_link = os.path.join(fleet.run_dir, "tty", name)
        self.boots = self._boots()
        self.lines = []                     # (t, text): what it printed this run
        self.lk = threading.Lock()
        self.partial = b""
        self.log = open(os.path.join(fleet.run_dir, "%s.console.log" % name), "a", buffering=1)
        self.errlog_path = os.path.join(fleet.run_dir, "%s.stderr.log" % name)
        self.stopping = False
        self.resets = []                    # (t, reason)
        self._sup = None                    # the watcher (start, _supervise)
        self.dropped = 0

    def _boots(self):
        try:
            with open(os.path.join(self.dir, "boots")) as f:
                return int(f.read().strip() or 0)
        except (OSError, ValueError):
            return 0

    def netns(self):
        self.holder = subprocess.Popen(["unshare", "--net", "--", "sleep", "infinity"], preexec_fn=pdeathsig)
        mine = os.readlink("/proc/self/ns/net")
        for _ in range(200):
            try:
                if os.readlink("/proc/%d/ns/net" % self.holder.pid) != mine:
                    break
            except OSError:
                pass
            time.sleep(0.01)
        else:
            die("%s: its namespace did not come up" % self.name)
        host_end = "vfh%d" % self.i
        ip("link", "add", host_end, "type", "veth", "peer", "name", "wlan0", "netns", str(self.holder.pid))
        ip("link", "set", host_end, "master", BRIDGE)
        ip("link", "set", host_end, "up")
        p = self.holder.pid
        ip("link", "set", "lo", "up", ns_pid=p)
        ip("addr", "add", "%s/24" % self.ip, "brd", "%s.255" % SUBNET, "dev", "wlan0", ns_pid=p)
        ip("link", "set", "wlan0", "up", ns_pid=p)
        ip("route", "add", "default", "dev", "wlan0", ns_pid=p)

    def link(self, up):
        """the panel's 'radio': down, it loses its access point (beacon timeout)"""
        ip("link", "set", "vfh%d" % self.i, "up" if up else "down")

    # -- the USB console --------------------------------------------------
    def plug(self):
        self.master, self.slave = pty.openpty()
        tty.setraw(self.slave)
        attrs = termios.tcgetattr(self.slave)
        attrs[3] &= ~termios.ECHO
        termios.tcsetattr(self.slave, termios.TCSANOW, attrs)
        os.set_blocking(self.master, False)
        name = os.ttyname(self.slave)
        os.makedirs(os.path.dirname(self.tty_link), exist_ok=True)
        tmp = self.tty_link + ".new"
        try:
            os.unlink(tmp)
        except OSError:
            pass
        os.symlink(name, tmp)
        os.replace(tmp, self.tty_link)

    def unplug(self):
        try:
            os.unlink(self.tty_link)
        except OSError:
            pass
        for fd in (self.master, self.slave):
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass
        self.master = self.slave = None

    # -- the process ------------------------------------------------------
    def start(self, reset="POWERON"):
        """power the panel on: its process, and the one thread that watches
        it for the panel's whole life and restarts it on a reset (rc12)"""
        self.stopping = False
        self._spawn(reset)
        if not (self._sup and self._sup.is_alive()):
            self._sup = threading.Thread(target=self._supervise, daemon=True)
            self._sup.start()

    def _spawn(self, reset):
        self.boots += 1
        with open(os.path.join(self.dir, "boots"), "w") as f:
            f.write("%d\n" % self.boots)
        gcov = os.path.join(STATE, "gcov", self.name)
        os.makedirs(gcov, exist_ok=True)
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "TZ": "UTC0", "GCOV_PREFIX": gcov,
               "GCOV_PREFIX_STRIP": "0", "LANG": "C"}
        cmd = ["nsenter", "--net=/proc/%d/ns/net" % self.holder.pid, "--", self.fleet.vpanel,
               "--dir", self.dir, "--name", self.name, "--index", str(self.i), "--mac", self.mac,
               "--tsf-epoch-ns", str(self.fleet.tsf_epoch), "--reset", reset, "--ppm", str(self.ppm),
               "--boots", str(self.boots), "--fw-image", FW_IMAGE, "--partitions", PARTITIONS]
        other, deaf = other_ap(), ap_deaf()
        if other:                              # (rc16) the network has two access points
            cmd += ["--aps", "2", "--ap", "1" if self.name in other else "0"]
            if self.name in deaf:
                cmd += ["--ap-hear", "2" if self.name in other else "1"]
        err = open(self.errlog_path, "ab")
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err,
                                     env=env, preexec_fn=pdeathsig, bufsize=0)
        err.close()
        self.note("===== boot %d (reset %s)" % (self.boots, reset))
        threading.Thread(target=self._out, args=(self.proc,), daemon=True).start()
        threading.Thread(target=self._in, args=(self.proc,), daemon=True).start()

    def note(self, s):
        self.log.write("%s | %s\n" % (stamp(), s))

    def _keep(self, raw):
        txt = raw.decode("utf-8", "replace").replace("\r", "")
        now = time.time()
        with self.lk:
            self.lines.append((now, txt))
        self.log.write("%s | %s\n" % (stamp(now), txt))

    def _out(self, proc):
        """the panel's stdout: to its log, and to the USB port as the
        device's driver sends it (LF -> CRLF); dropped when no one reads
        and the port's buffer is full, as USB-Serial-JTAG drops"""
        fd = proc.stdout.fileno()
        while True:
            try:
                b = os.read(fd, 4096)
            except OSError:
                b = b""
            if not b:
                break
            self.partial += b
            while b"\n" in self.partial:
                ln, self.partial = self.partial.split(b"\n", 1)
                self._keep(ln)
            m = self.master
            if m is not None:
                data = b.replace(b"\n", b"\r\n")
                try:
                    os.write(m, data)
                except BlockingIOError:
                    self.dropped += len(data)
                except OSError:
                    pass
        if self.partial:
            self._keep(self.partial)
            self.partial = b""

    def _in(self, proc):
        """the USB port's bytes to the panel's stdin (CR -> LF: the device's
        driver, ESP_LINE_ENDINGS_CR)"""
        while proc.poll() is None:
            m = self.master
            if m is None:
                time.sleep(0.05)
                continue
            try:
                r, _, _ = select.select([m], [], [], 0.2)
            except (OSError, ValueError):
                time.sleep(0.05)
                continue
            if not r:
                continue
            try:
                b = os.read(m, 4096)
            except (BlockingIOError, InterruptedError):
                continue
            except OSError:
                time.sleep(0.05)
                continue
            if not b:
                continue
            try:
                proc.stdin.write(b.replace(b"\r", b"\n"))
                proc.stdin.flush()
            except (BrokenPipeError, OSError, ValueError):
                break

    def send(self, line):
        """a line typed at the console by the runner itself"""
        self.note(">>> " + line)
        try:
            self.proc.stdin.write(line.encode() + b"\n")
            self.proc.stdin.flush()
        except (BrokenPipeError, OSError, AttributeError):
            pass

    def mark(self):
        with self.lk:
            return len(self.lines)

    def since(self, m):
        with self.lk:
            return [t for _, t in self.lines[m:]]

    def wait(self, rx, m, timeout):
        rx = re.compile(rx)
        end = time.time() + timeout
        while time.time() < end:
            for t in self.since(m):
                h = rx.search(t)
                if h:
                    return h
            time.sleep(0.05)
        return None

    def cmd(self, line, until, timeout=6.0):
        m = self.mark()
        self.send(line)
        return self.wait(until, m, timeout)

    # ONE WATCHER, FOR LIFE (rc12): a restart is started from this thread.
    # A child's PR_SET_PDEATHSIG (pdeathsig, above) fires when the THREAD
    # that started it ends (prctl(2)); until rc12 each restart came from the
    # dying process's own watcher thread, which ended right after - so every
    # panel reset (a 'reboot', a panic, a watchdog) was killed (SIGKILL) as
    # it booted, again and again (found probing an anchor's reboot)
    def _supervise(self):
        while True:
            proc = self.proc
            code = proc.wait()
            reason = RESET_OF_EXIT.get(code)
            if self.stopping or self.fleet.stopping:
                return
            if code == EXIT_OFF:
                self.note("===== powered off")
                return
            if code == EXIT_FATAL:
                self.note("===== the RUNTIME failed (not the firmware) - see %s" % self.errlog_path)
                say("%s: the virtual panel's runtime failed - %s" % (self.name, self.errlog_path))
                return
            if reason is None:
                reason = "PANIC"
                self.note("===== the process ended by %s - a crash the panic handler did not catch" %
                          ("signal %d" % -code if code < 0 else "exit %d" % code))
            self.resets.append((time.time(), reason))
            self.note("===== reset: %s - USB unplugged, the panel restarts" % reason)
            # the USB device goes away with the chip, and comes back as it boots
            self.unplug()
            time.sleep(0.4)
            if self.stopping or self.fleet.stopping:
                return
            self.plug()
            self._spawn(reason)

    def power_off(self):
        """the panel off, its namespace kept (start() powers it on again)"""
        self.stopping = True
        p = self.proc
        if p and p.poll() is None:
            p.send_signal(signal.SIGTERM)
            try:
                p.wait(8)
            except subprocess.TimeoutExpired:
                p.kill()
        self.unplug()

    def stop(self):
        self.power_off()
        if self.holder and self.holder.poll() is None:
            self.holder.kill()

    def glass(self):
        """(flips, uptime_us, tsf_us, rgb): what the panel shows now"""
        path = os.path.join(self.dir, "glass.bin")
        for _ in range(50):
            try:
                with open(path, "rb") as f:
                    b = f.read()             # the sequence (offset 8) is read before the pixels
                    seq2 = struct.unpack("<I", os.pread(f.fileno(), 4, 8))[0]   # ... and again after
            except (OSError, struct.error):
                return None
            if len(b) < 64 or b[:8] != b"VFGLASS1":
                return None
            seq, w, h, flips = struct.unpack_from("<IIII", b, 8)
            up, tsf = struct.unpack_from("<QQ", b, 24)
            if seq % 2 == 0 and seq2 == seq:     # no flip began while it was read
                return flips, up, tsf, b[64:64 + w * h * 3]
            time.sleep(0.002)
        return None


def stamp(t=None):
    t = time.time() if t is None else t
    return "%s.%03d" % (time.strftime("%H:%M:%S", time.localtime(t)), int(t * 1000) % 1000)


# ---------------------------------------------------------------------------
# the fleet
# ---------------------------------------------------------------------------
class Fleet:
    def __init__(self, names, vpanel, run_dir):
        self.names, self.vpanel, self.run_dir = names, vpanel, run_dir
        os.makedirs(run_dir, exist_ok=True)
        self.tsf_epoch = time.monotonic_ns() - 3_600_000_000_000   # the AP has been up an hour
        self.stopping = False
        self.panels = [Panel(self, i, n) for i, n in enumerate(names)]

    def up(self):
        lan_up(self.names, self.run_dir)
        for p in self.panels:
            p.netns()
            p.plug()
        for p in self.panels:
            p.start("POWERON")
            time.sleep(0.15)        # not all in the same instant (a real fleet never is)

    def stop(self):
        self.stopping = True
        for p in self.panels:
            p.stop()

    def panel(self, name):
        for p in self.panels:
            if p.name.lower() == name.lower():
                return p
        return None

    def wait_prompt(self, timeout=20):
        """every panel has started its console (its first prompt)"""
        end = time.time() + timeout
        for p in self.panels:
            if not p.wait(r"WHM console - up/down for history", 0, max(0.1, end - time.time())):
                return p.name
        return None


# ---------------------------------------------------------------------------
# provisioning: what a person does at each new panel's console
# ---------------------------------------------------------------------------
BRIEF = re.compile(r"brief: fw=(?P<fw>\S+) up=(?P<up>\d+) rst=(?P<rst>\S+) role=(?P<role>\S+) "
                   r"anchor=(?P<anchor>\S+) key=(?P<key>\d) strict=(?P<strict>\d) "
                   r"pins=(?P<pins>\d+)/(?P<pend>\d+)")


def provisioned_path():
    return os.path.join(STATE, "provisioned.json")


def fleet_ready(fleet, timeout=60):
    """One answers 'fleet status brief' for every panel: anchor One, keyed,
    strict, every other panel approved"""
    one = fleet.panels[0]
    end = time.time() + timeout
    last = {}
    while time.time() < end:
        m = one.mark()
        one.send("fleet status brief")
        time.sleep(2.5)
        got = {}
        for t in one.since(m):
            r = re.search(r"\[(\w+)\] status brief -> (?:rc -?\d+: )?(.*)$", t)
            if r:
                b = BRIEF.search(r.group(2))
                if b:
                    got[r.group(1)] = b.groupdict()
            b = BRIEF.search(t)
            if b and t.startswith("brief:"):
                got[one.name] = b.groupdict()
        last = got
        ok = all(n in got and got[n]["anchor"] == one.name and got[n]["key"] == "1" and
                 got[n]["strict"] == "1" and int(got[n]["pins"]) == len(fleet.panels) - 1
                 for n in fleet.names)
        if ok:
            return True, got
        time.sleep(1.0)
    if one.name not in last:
        # 'fleet' runs only on the anchor: say what One is instead
        h = one.cmd("status brief", r"^brief: .*", 5)
        b = BRIEF.search(h.group(0)) if h else None
        if b:
            last[one.name] = b.groupdict()
    return False, {n: "%s/%s key=%s strict=%s pins=%s" % (g["role"], g["anchor"], g["key"], g["strict"], g["pins"])
                   for n, g in last.items()}


def provision(fleet):
    """what README's 'A new panel' has a person do at each console: name,
    zone, Wi-Fi, 'sync auto', its place in the strip; the first panel made
    the anchor ('sync anchor' - an election alone picks whichever panel's
    timer runs out first); then the keys: each member approves the
    anchor, the anchor approves each member (docs/SECURITY.md)"""
    names = fleet.names
    say("provisioning a new fleet: %s" % ", ".join(names))
    for i, p in enumerate(fleet.panels):
        steps = [("name %s" % p.name, r"node name: %s" % p.name),
                 ("tz %s" % TZ, r"^tz|timezone"),
                 ("wifi join %s %s" % (WIFI_SSID, WIFI_PASS), r"joining"),
                 ("sync auto", r"sync|auto"),
                 ("wander %d %d" % (i, len(fleet.panels)), r"^wander: panel %d of %d" % (i + 1, len(fleet.panels)))]
        for line, rx in steps:
            if not p.cmd(line, rx, 8):
                die("%s: no answer to '%s'" % (p.name, line.split()[0]), 1)
    # every panel on the LAN with its address
    for p in fleet.panels:
        if not p.wait(r"STA got IP: %s" % re.escape(p.ip), 0, 30):
            die("%s did not get its address %s" % (p.name, p.ip), 1)
    one = fleet.panels[0]
    if not one.cmd("sync anchor", r"anchoring \(prio", 8):
        die("%s: no answer to 'sync anchor'" % one.name, 1)
    time.sleep(3.0)
    fps = {}
    for p in fleet.panels:
        h = p.cmd("keys", r"^me: %s fp ([0-9a-f]{16})" % p.name, 8)
        if not h:
            die("%s: no fingerprint in 'keys'" % p.name, 1)
        fps[p.name] = h.group(1)
    say("fingerprints: %s" % fps)
    # each panel must have heard the others' IDENT (every 15 s) to approve them
    time.sleep(16.0)
    for p in fleet.panels[1:]:
        if not p.cmd("keys approve %s %s" % (one.name, fps[one.name]), r"keys: ", 8):
            die("%s: 'keys approve %s' got no answer" % (p.name, one.name), 1)
    for p in fleet.panels[1:]:
        if not one.cmd("keys approve %s %s" % (p.name, fps[p.name]), r"keys: ", 8):
            die("%s: 'keys approve %s' got no answer" % (one.name, p.name), 1)
    ok, got = fleet_ready(fleet, 90)
    if not ok:
        die("the fleet did not come together: %s" % got, 1)
    with open(provisioned_path(), "w") as f:
        json.dump({"panels": names, "fingerprints": fps, "when": time.strftime("%Y-%m-%d %H:%M:%S")}, f, indent=1)
    say("provisioned: %s" % {n: "%s/%s pins %s" % (g["role"], g["anchor"], g["pins"]) for n, g in got.items()})


# ---------------------------------------------------------------------------
# what the panels show: a strip of their glasses as a PNG
# ---------------------------------------------------------------------------
def png(path, w, h, rgb, scale=4):
    rows = []
    for y in range(h):
        line = bytearray(b"\x00")
        row = rgb[y * w * 3:(y + 1) * w * 3]
        for x in range(w):
            line += row[x * 3:x * 3 + 3] * scale
        rows.extend([bytes(line)] * scale)
    W, H = w * scale, h * scale

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(b"".join(rows), 6)) + chunk(b"IEND", b""))


def snapshot(fleet, path):
    """every panel's glass, side by side (a 2-pixel bezel between)"""
    gl = [p.glass() for p in fleet.panels]
    if any(g is None for g in gl):
        return False
    w, h, gap = 64, 64, 2
    W = w * len(gl) + gap * (len(gl) - 1)
    out = bytearray()
    for y in range(h):
        for k, g in enumerate(gl):
            if k:
                out += bytes((40, 40, 46)) * gap
            out += g[3][y * w * 3:(y + 1) * w * 3]
    png(path, W, h, bytes(out))
    return True


# ---------------------------------------------------------------------------
# coverage
# ---------------------------------------------------------------------------
def coverage(report_dir=None, quiet=False):
    """line and function coverage of the firmware's sources, every panel's
    runs together (counters add across boots and panels)"""
    gdir = os.path.join(STATE, "gcov")
    obj_fw = os.path.join(STATE, "obj", "fw")
    if not os.path.isdir(gdir):
        say("no coverage yet (run 'bench' or 'up' first)")
        return None
    lines = {}       # file -> {line: count}
    funcs = {}       # file -> {name: count}
    for pname in sorted(os.listdir(gdir)):
        d = os.path.join(gdir, pname) + obj_fw
        if not os.path.isdir(d):
            continue
        for s in FW_SOURCES:
            gcda = os.path.join(d, s + ".gcda")
            gcno = os.path.join(obj_fw, s + ".gcno")
            if not os.path.exists(gcda) or not os.path.exists(gcno):
                continue
            work = os.path.join(STATE, "cov-work", pname)
            os.makedirs(work, exist_ok=True)
            shutil.copy(gcno, os.path.join(work, s + ".gcno"))
            shutil.copy(gcda, os.path.join(work, s + ".gcda"))
            r = subprocess.run(["gcov", "--json-format", "--stdout", "-o", work,
                                os.path.join(REPO, "main", s + ".c")], capture_output=True, text=True,
                               cwd=work)
            for doc in r.stdout.splitlines():
                if not doc.strip().startswith("{"):
                    continue
                j = json.loads(doc)
                for fobj in j.get("files", []):
                    fn = os.path.relpath(fobj["file"], REPO) if os.path.isabs(fobj["file"]) else fobj["file"]
                    if not fn.startswith("main/"):
                        continue
                    L = lines.setdefault(fn, {})
                    for ln in fobj.get("lines", []):
                        L[ln["line_number"]] = L.get(ln["line_number"], 0) + ln["count"]
                    F = funcs.setdefault(fn, {})
                    for fu in fobj.get("functions", []):
                        F[fu["name"]] = F.get(fu["name"], 0) + fu["execution_count"]
    if not lines:
        say("no coverage data found")
        return None
    rows = []
    tl = th = tf = tfh = 0
    for fn in sorted(lines):
        L, F = lines[fn], funcs.get(fn, {})
        n, hit = len(L), sum(1 for c in L.values() if c > 0)
        fn_n, fn_hit = len(F), sum(1 for c in F.values() if c > 0)
        rows.append((fn, hit, n, fn_hit, fn_n))
        tl, th, tf, tfh = tl + n, th + hit, tf + fn_n, tfh + fn_hit
    out = ["coverage of the firmware (main/), every panel and boot of these runs together:",
           "  %-24s %7s %7s %6s   %s" % ("file", "lines", "of", "%", "functions")]
    for fn, hit, n, fh, fnn in rows:
        out.append("  %-24s %7d %7d %5.1f%%   %d/%d" % (fn, hit, n, 100.0 * hit / max(n, 1), fh, fnn))
    out.append("  %-24s %7d %7d %5.1f%%   %d/%d" % ("ALL", th, tl, 100.0 * th / max(tl, 1), tfh, tf))
    text = "\n".join(out)
    if not quiet:
        print(text)
    if report_dir:
        os.makedirs(report_dir, exist_ok=True)
        with open(os.path.join(report_dir, "coverage.txt"), "w") as f:
            f.write(text + "\n")
            f.write("\nfunctions never run:\n")
            for fn in sorted(funcs):
                for name, c in sorted(funcs[fn].items()):
                    if c == 0:
                        f.write("  %s: %s\n" % (fn, name))
        with open(os.path.join(report_dir, "coverage.json"), "w") as f:
            json.dump({"files": {fn: {"lines_hit": h, "lines": n, "functions_hit": fh, "functions": fnn}
                                 for fn, h, n, fh, fnn in rows},
                       "total": {"lines_hit": th, "lines": tl, "functions_hit": tfh, "functions": tf}},
                      f, indent=1)
    return th, tl


# ---------------------------------------------------------------------------
# the commands
# ---------------------------------------------------------------------------
def new_run_dir(tag):
    d = os.path.join(STATE, "runs", time.strftime("%Y%m%d-%H%M%S") + "-" + tag)
    os.makedirs(d, exist_ok=True)
    return d


def start_fleet(tag, provision_if_needed=True):
    vp = build(quiet=True)
    enter_lan()                  # (re-runs this command inside the namespaces)
    run_dir = new_run_dir(tag)
    fleet = Fleet(PANELS, vp, run_dir)

    def on_term(sig, frame):
        fleet.stop()
        sys.exit(130)
    signal.signal(signal.SIGTERM, on_term)
    fleet.up()
    late = fleet.wait_prompt(30)
    if late:
        fleet.stop()
        die("%s did not start its console (see %s)" % (late, run_dir), 1)
    if provision_if_needed and not os.path.exists(provisioned_path()):
        provision(fleet)
    return fleet


def cmd_build(a):
    build(a.jobs)


def cmd_up(a):
    fleet = start_fleet("up", provision_if_needed=not a.no_provision)
    say("the fleet is up - %s" % ", ".join("%s %s (console %s)" % (p.name, p.ip, p.tty_link) for p in fleet.panels))
    say("attach: python3 -m serial.tools.miniterm %s 115200 (from any shell); the LAN: "
        "sudo nsenter --net=/proc/%d/ns/net --mount=/proc/%d/ns/mnt bash" %
        (fleet.panels[0].tty_link, os.getpid(), os.getpid()))
    say("Ctrl-C stops it")
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        pass
    fleet.stop()


def cmd_bench(a):
    fleet = start_fleet("bench")
    out = os.path.join(fleet.run_dir, "bench")
    ok, got = fleet_ready(fleet, 25)
    if not ok:
        # after a power-up the election picks whichever panel's timer runs
        # out first; the bench makes One the anchor itself (A03)
        say("not every panel says One is its anchor yet (%s) - the bench claims it (A03)" % got)
    ttys = [p.tty_link for p in fleet.panels]
    cmd = [sys.executable, BENCH, "--port", ttys[0]]
    for t in ttys[1:]:
        cmd += ["--watch", t]
    cmd += ["--out", out, "--known-hosts", os.path.join(fleet.run_dir, "known_hosts")]
    if a.only:
        cmd += ["--only", a.only]
    if "--no-ssh" not in a.rest:
        cmd += ["--no-ssh"]          # SSH: slice 3
    cmd += a.rest
    say("the bench: %s" % " ".join(os.path.relpath(c, REPO) if c.startswith(REPO) else c for c in cmd))
    looks = os.path.join(fleet.run_dir, "looks")
    os.makedirs(looks, exist_ok=True)
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
    stack_warn = False
    for line in p.stdout:
        sys.stdout.write(line)
        m = re.match(r"^(LOOK|LISTEN)\s+(\S+)", line)
        if m:
            snapshot(fleet, os.path.join(looks, "%s-%s.png" % (m.group(2), time.strftime("%H%M%S"))))
        stack_warn |= line.startswith("WARN  A15")
    rc = p.wait()
    if stack_warn:
        say("A15 (stack headroom) reads this computer's frames, not the device's: i386 GCC inlines "
            "differently - the main task's whm_id_init is a 2.2 KB frame here, 240 B on the ESP32-S3 "
            "(tools/vfleet/README.md, 'Stacks')")
    snapshot(fleet, os.path.join(fleet.run_dir, "end.png"))
    fleet.stop()
    for pn in fleet.panels:
        if pn.resets:
            say("%s reset during the run: %s" % (pn.name, ", ".join(r for _, r in pn.resets)))
    coverage(fleet.run_dir)
    say("the run: %s (bench exit %d)" % (fleet.run_dir, rc))
    sys.exit(rc)


def cmd_provision(a):
    if os.path.exists(provisioned_path()):
        say("already provisioned (%s) - 'reset' first for a new fleet" % provisioned_path())
        return
    fleet = start_fleet("provision")
    fleet.stop()


# ---------------------------------------------------------------------------
# a panel that reboots alone (rc13): the fleet whole after it?
# ---------------------------------------------------------------------------
def briefs_of(fleet):
    out = {}
    for p in fleet.panels:
        h = p.cmd("status brief", r"(?:^|> )brief: .*", 5)
        b = BRIEF.search(h.group(0)) if h else None
        out[p.name] = b.groupdict() if b else None
    return out


def key_marks(fleet):
    """each panel's write token, hashed: the token comes from the fleet key,
    so equal marks are one key (the token itself is never printed)"""
    out = {}
    for p in fleet.panels:
        h = p.cmd("http token", r"(?:^|> )([0-9a-fA-F]{24})$", 5)
        out[p.name] = hashlib.sha256(h.group(1).encode()).hexdigest()[:8] if h else None
    return out


REBOOT_LINES = re.compile(r"promoted to anchor|stepping down|taking over from|key minted|"
                          r"fleet key (received|updated)|a keyed fleet is here|no keywrap in")


def cmd_reboot(a):
    """for each hold: power the fleet up, wait for one keyed anchor, let it
    settle, then 'reboot' the panel (the anchor unless --panel) and hold its
    link down that many seconds after the restart - the time a board takes
    back onto Wi-Fi - then watch; the fleet is WHOLE when one panel is the
    anchor, every brief names it, and every panel holds the one key"""
    holds = [float(x) for x in a.holds.split(",") if x.strip()]
    vp = build(quiet=True)
    enter_lan()
    if not os.path.exists(provisioned_path()):
        die("provision the fleet first: vfleet.py provision", 1)
    fleet = Fleet(PANELS, vp, new_run_dir("reboot"))

    def on_term(sig, frame):
        fleet.stop()
        sys.exit(130)
    signal.signal(signal.SIGTERM, on_term)
    lan_up(fleet.names, fleet.run_dir)
    for p in fleet.panels:
        p.netns()
    split = 0
    for hold in holds:
        for p in fleet.panels:
            p.plug()
        for p in fleet.panels:
            p.start("POWERON")
            time.sleep(0.15)
        late = fleet.wait_prompt(30)
        if late:
            fleet.stop()
            die("%s did not start its console (see %s)" % (late, fleet.run_dir), 1)
        tgt, end = None, time.time() + 40
        while time.time() < end and not tgt:
            bs = briefs_of(fleet)
            anchors = [n for n, b in bs.items() if b and b["role"] == "anchor"]
            if len(anchors) == 1 and all(b and b["key"] == "1" for b in bs.values()):
                tgt = fleet.panel(a.panel if a.panel != "anchor" else anchors[0])
            else:
                time.sleep(2)
        if not tgt:
            fleet.stop()
            die("hold %g s: no single keyed anchor after the power-up (%s)" % (hold, bs), 1)
        time.sleep(15)                      # steady: every claim verified
        marks = {p.name: p.mark() for p in fleet.panels}
        r0 = len(tgt.resets)
        t0 = time.time()
        tgt.send("reboot")
        while len(tgt.resets) == r0 and time.time() - t0 < 10:
            time.sleep(0.01)
        t_rst = time.time()
        if hold > 0:
            tgt.link(False)
            time.sleep(hold)
            tgt.link(True)
        time.sleep(max(0.0, a.watch - (time.time() - t_rst)))
        bs, km = briefs_of(fleet), key_marks(fleet)
        anchors = [n for n, b in bs.items() if b and b["role"] == "anchor"]
        whole = (len(anchors) == 1 and all(b and b["anchor"] == anchors[0] and b["key"] == "1"
                                           for b in bs.values()) and
                 len(set(km.values())) == 1 and None not in km.values())
        split += not whole
        say("hold %g s: %s rebooted, its link down %g s after - %s: anchors %s, one key: %s" %
            (hold, tgt.name, hold, "WHOLE" if whole else "SPLIT", anchors or "none",
             "yes" if len(set(km.values())) == 1 and None not in km.values() else "NO"))
        for p in fleet.panels:
            for t in p.since(marks[p.name]):
                if REBOOT_LINES.search(t):
                    say("    %-6s %s" % (p.name, t.strip()[:140]))
        for p in fleet.panels:
            p.power_off()
        time.sleep(1)
    fleet.stop()
    say("the run: %s - %d of %d whole" % (fleet.run_dir, len(holds) - split, len(holds)))
    sys.exit(1 if split else 0)


# ---------------------------------------------------------------------------
# the fire, end to end (0.76.0)
# ---------------------------------------------------------------------------
FIRE_DIR = os.path.join(REPO, "tools", "fire")
FIRE_TORRENTS = [               # Transmission's own fields; a "script" moves with time
    {"id": 1, "name": "alpha-ramps-up.iso", "sizeWhenDone": 5900000000, "status": 4,
     "pieceSize": 4194304, "peersConnected": 50, "webseedsSendingToUs": 0,
     "peersGettingFromUs": 0, "rateUpload": 0, "activityAgo": 0.5,
     "script": {"percentDone": [[0, 0.095], [600, 0.9]],
                "rateDownload": [[0, 1.0e6], [15, 1.05e6], [20, 3.0e7], [30, 4.0e7]],
                "peersSendingToUs": [[0, 48], [600, 48]]}},
    {"id": 2, "name": "beta-trickles.mkv", "sizeWhenDone": 2000000000, "status": 4,
     "pieceSize": 1048576, "peersConnected": 5, "webseedsSendingToUs": 0,
     "peersGettingFromUs": 0, "rateUpload": 0, "activityAgo": 1,
     "script": {"percentDone": [[0, 0.6], [600, 0.62]], "rateDownload": [[0, 2.0e5]],
                "peersSendingToUs": [[0, 3]]}},
    {"id": 3, "name": "gamma-seeding.flac", "sizeWhenDone": 300000000, "status": 6,
     "percentDone": 1.0, "pieceSize": 262144, "peersConnected": 6, "rateDownload": 0,
     "peersSendingToUs": 0, "webseedsSendingToUs": 0, "peersGettingFromUs": 4,
     "rateUpload": 500000, "activityAgo": 1},
    {"id": 4, "name": "delta-paused.txt", "sizeWhenDone": 5000, "status": 0, "percentDone": 0.3,
     "pieceSize": 16384, "peersConnected": 0, "rateDownload": 0, "peersSendingToUs": 0,
     "webseedsSendingToUs": 0, "peersGettingFromUs": 0, "rateUpload": 0, "activityAgo": 600},
    {"id": 5, "name": "eps-finished.zip", "sizeWhenDone": 7000, "status": 0, "percentDone": 1.0,
     "pieceSize": 16384, "peersConnected": 0, "rateDownload": 0, "peersSendingToUs": 0,
     "webseedsSendingToUs": 0, "peersGettingFromUs": 0, "rateUpload": 0, "activityAgo": 900},
]
FIRE_LIVE = 3                   # moving now or within a minute: 1, 2, 3
FIRE_LINE = {
    "polling": re.compile(r"fire: source \S+ - polling: (\d+) live"),
    "older": re.compile(r"fire: source \S+ - polling: \d+ live \(an older server"),
    "notpoll": re.compile(r"fire: source \S+ - not polling"),
    "following": re.compile(r"fire: following (\S+)'s fire - (\d+) live"),
    "dead": re.compile(r"its server is not answering: embers"),
    "holding": re.compile(r"fire: holding seq (\d+)-(\d+), digest ([0-9a-f]{8})"),
    "torrent": re.compile(r"fire: this panel shows torrent (\d+) of the snapshot, on (\d+) panel"),
    "embers": re.compile(r"fire: this panel shows embers"),
    "demo": re.compile(r"fire: demo - "),
    "drawing": re.compile(r"fire: drawing ([\d.]+) ms a frame"),
    "answered": re.compile(r"fire: source \S+ - polling: .*last answer ([\d.]+) s ago"),
}


def _sync_status(p):
    """a panel's 'sync status', as lines"""
    m = p.mark()
    p.send("sync status")
    time.sleep(1.3)
    return [t for t in p.since(m)]


def _ap_of(lines):
    for t in lines:
        r = re.search(r"^ap:\s+(\.\.:[0-9a-f]{2}:[0-9a-f]{2}) .*?(\d+) moves?, (\d+) refused", t)
        if r:
            return r.group(1), int(r.group(2)), int(r.group(3)), "pinned" in t
    return None, 0, 0, False


def cmd_split(a):
    """(0.76.0-rc16) ONE NETWORK, TWO ACCESS POINTS - the owner's split,
    2026-12-08: One the anchor of itself, Three the anchor of Two, one key,
    two clocks. Each case powers the fleet up with some panels hearing the
    second access point strongest (another TSF), and the fleet is WHOLE when
    One is the only anchor, every brief names it, every panel holds the key
    and every panel is on One's access point with none elsewhere:
      1 One alone on the second - Two and Three move to it
      2 the fleet whole on the first, then Two and Three power-cycle and
        come back on the second (the owner's) - they move back to One's
      3 Three on the second and hearing nothing else - it stays and says
        so, once (the back-off holds); One and Two are a fleet
      4 after 1: Two loses the second for good (not heard; its link drops)
        - three failed pinned joins, then the strongest; the second heard
        again, it moves back after the back-off"""
    vp = build(quiet=True)
    enter_lan()
    if not os.path.exists(provisioned_path()):
        die("provision the fleet first: vfleet.py provision", 1)
    fleet = Fleet(PANELS, vp, new_run_dir("split"))

    def on_term(sig, frame):
        fleet.stop()
        sys.exit(130)
    signal.signal(signal.SIGTERM, on_term)
    lan_up(fleet.names, fleet.run_dir)
    for p in fleet.panels:
        p.netns()
    bad = 0

    def line(ok, what, detail=""):
        nonlocal bad
        bad += 0 if ok else 1
        say("%s  %s%s" % ("ok  " if ok else "FAIL", what, (" - " + detail) if detail else ""))

    def off_files(clear=True):
        for p in fleet.panels:
            for i in (0, 1):
                try:
                    os.unlink(os.path.join(p.dir, "ap%d.off" % i))
                except OSError:
                    pass

    def power_up(other, deaf=""):
        os.environ["VFLEET_OTHER_AP"] = other
        os.environ["VFLEET_AP_DEAF"] = deaf
        off_files()
        marks = {p.name: p.mark() for p in fleet.panels}
        for p in fleet.panels:
            p.plug()
        for p in fleet.panels:
            p.start("POWERON")
            time.sleep(0.15)
        late = fleet.wait_prompt(30)
        if late:
            fleet.stop()
            die("%s did not start its console (see %s)" % (late, fleet.run_dir), 1)
        return marks

    def power_down():
        for p in fleet.panels:
            p.power_off()
        time.sleep(1.0)

    def look():
        bs = briefs_of(fleet)
        st = {p.name: _sync_status(p) for p in fleet.panels}
        aps = {n: _ap_of(l) for n, l in st.items()}
        els = {n: [t for t in l if t.startswith("elsewhere:")] for n, l in st.items()}
        return bs, aps, els

    def whole(bs, aps, els, who=None, apart=False):
        who = who or fleet.names
        one = fleet.names[0]
        return (all(bs[n] and bs[n]["anchor"] == one and bs[n]["key"] == "1" for n in who) and
                [n for n in who if bs[n]["role"] == "anchor"] == [one] and
                len(set(aps[n][0] for n in who)) == 1 and aps[one][0] and
                (apart or not any(els[n] for n in who)))

    def wait_whole(timeout, who=None, apart=False):
        end, t0 = time.time() + timeout, time.time()
        while True:
            bs, aps, els = look()
            if whole(bs, aps, els, who, apart):
                return True, time.time() - t0, bs, aps, els
            if time.time() > end:
                return False, time.time() - t0, bs, aps, els
            time.sleep(2)

    def told(bs, aps):
        return "; ".join("%s %s->%s on %s (%d moved, %d refused)" % (
            n, bs[n]["role"] if bs[n] else "?", bs[n]["anchor"] if bs[n] else "?", aps[n][0], aps[n][1],
            aps[n][2]) for n in fleet.names)

    one, two, three = fleet.panels[0], fleet.panels[1], fleet.panels[2]
    # ---- 1. One alone on the second ----
    mk = power_up("One")
    ok, t, bs, aps, els = wait_whole(75)
    line(ok and aps["One"][1] == 0 and aps["Two"][1] == 1 and aps["Three"][1] == 1,
         "1 One alone on the second access point: Two and Three move to it, One the only anchor",
         "%.0f s; %s" % (t, told(bs, aps)))
    said = [t_ for t_ in two.since(mk["Two"]) if "FLEET: 'One' (prio" in t_ and "moving there" in t_]
    line(len(said) == 1, "1 Two says why it moves, once", (said[-1][-130:] if said else "no such line"))
    # ---- 4. Two loses the second for good ----
    if ok:
        m = two.mark()
        open(os.path.join(two.dir, "ap1.off"), "w").close()
        two.link(False)
        time.sleep(4)
        two.link(True)
        h = two.wait(r"does not answer - joining the strongest", m, 40)
        h2 = two.wait(r"on access point \.\.:45:54", m, 20) if h else None
        fails = len([t_ for t_ in two.since(m) if "STA disconnected (reason" in t_])
        line(bool(h and h2), "4 Two's pinned access point gone: after failed joins it takes the strongest",
             "%d disconnects said, each with its reason" % fails)
        h3 = two.wait(r"no move to the fleet's access point \.\.:a2:02: not heard from here", m, 40)
        line(bool(h3), "4 ... and says the fleet's is not heard from here (it stays on its own)")
        bs, aps, els = look()
        line(bool(els["Two"]) and bool(els["One"]),
             "4 ... 'sync status' on both sides names the panel elsewhere",
             (els["Two"][0][:110] if els["Two"] else "nothing on Two"))
        os.unlink(os.path.join(two.dir, "ap1.off"))
        ok4, t, bs, aps, els = wait_whole(130)
        line(ok4, "4 the access point heard again: Two moves back after the back-off, the fleet whole",
             "%.0f s; %s" % (t, told(bs, aps)))
    power_down()
    # ---- 2. the owner's: whole, then Two and Three come back on the second ----
    mk = power_up("")
    ok, t, bs, aps, els = wait_whole(60)
    line(ok, "2 one access point: the fleet whole, nobody moved",
         "%.0f s; %s" % (t, told(bs, aps)))
    os.environ["VFLEET_OTHER_AP"] = "Two,Three"
    for p in (two, three):
        p.power_off()
    time.sleep(1.5)
    for p in (two, three):
        p.plug()
        p.start("POWERON")
    late = fleet.wait_prompt(30)
    if late:
        fleet.stop()
        die("%s did not start its console (see %s)" % (late, fleet.run_dir), 1)
    time.sleep(6)
    bs, aps, els = look()
    line(aps["Two"][0] == "..:a2:02" and aps["Three"][0] == "..:a2:02" and aps["One"][0] == "..:45:54",
         "2 Two and Three power-cycled: back on the second access point, One on the first",
         told(bs, aps))
    ok, t, bs, aps, els = wait_whole(75)
    line(ok and aps["One"][1] == 0 and aps["One"][0] == "..:45:54",
         "2 ... they move to One's, One stays and is the only anchor",
         "%.0f s; %s" % (t, told(bs, aps)))
    power_down()
    # ---- 3. Three on the second, hearing nothing else ----
    mk = power_up("Three", "Three")
    ok, t, bs, aps, els = wait_whole(60, who=["One", "Two"], apart=True)
    line(ok and bool(els["One"]), "3 Three on the second, deaf to the first: One and Two are a fleet, and "
         "say Three is elsewhere",
         "%.0f s; %s" % (t, told(bs, aps)))
    h = three.wait(r"no move to the fleet's access point \.\.:45:54: not heard from here", mk["Three"], 45)
    line(bool(h), "3 Three says the fleet's access point is not heard from here")
    time.sleep(25)
    tries = len([t_ for t_ in three.since(mk["Three"]) if "moving there (try" in t_])
    bs, aps, els = look()
    line(tries == 1 and aps["Three"][2] == 1 and bool(els["Three"]) and aps["Three"][0] == "..:a2:02",
         "3 ... once in its first minute (the back-off), and stays where it is",
         "%d tries; %s" % (tries, told(bs, aps)))
    fleet.stop()
    say("SPLIT: %s" % ("ALL PASS" if not bad else "%d FAILED" % bad))
    sys.exit(1 if bad else 0)


def _free_port():
    import socket
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def _wait_port(host, port, timeout=10.0):
    import socket
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection((host, port), 0.3).close()
            return True
        except OSError:
            time.sleep(0.1)
    return False


def fire_status(fleet):
    """every panel's 'fire' at once: a fleet line runs on every panel at one
    moment; each panel's own console has the whole answer"""
    one = fleet.panels[0]
    marks = {p.name: p.mark() for p in fleet.panels}
    one.send("fleet fire")
    time.sleep(2.5)
    out = {}
    for p in fleet.panels:
        st = {}
        for t in p.since(marks[p.name]):
            for k, rx in FIRE_LINE.items():
                h = rx.search(t)
                if h:
                    st[k] = h.groups() if h.groups() else True
        out[p.name] = st
    return out


def fire_same(fleet, tries=6):
    """the panels hold the same snapshots: equal digests over the same seqs
    (a beacon landing between two panels' answers is retried)"""
    last = None
    for _ in range(tries):
        st = fire_status(fleet)
        h = [st[p.name].get("holding") for p in fleet.panels]
        last = st
        if all(h) and len(set(h)) == 1:
            return True, st
        if all(h) and len({x[:2] for x in h}) > 1:
            continue                        # a beacon between: again
        time.sleep(0.5)
    return False, last


def cmd_fire(a):
    """THE FIRE, END TO END: Naomi's server (tools/fire/naomi/srv-api-
    torrents) over a stand-in Transmission (tools/fire/fake_transmission.py:
    five torrents, three live), and the fleet: One polls, Two and Three
    follow; one fire, one per panel, rotation; the daemon down and back; her
    original server (one torrent), then hers again; the demo; a daemon slow
    to answer"""
    fleet = start_fleet("fire")
    ok_ready, got = fleet_ready(fleet, 60)
    if not ok_ready:
        say("the fleet is not ready: %s" % got)
    procs = []
    fails = []
    tport, sport = _free_port(), 8673
    cred = ("vfleet", "test-only-%d" % os.getpid())
    tj = os.path.join(fleet.run_dir, "torrents.json")
    with open(tj, "w") as f:
        json.dump(FIRE_TORRENTS, f)
    fake = subprocess.Popen([sys.executable, "-I", os.path.join(FIRE_DIR, "fake_transmission.py"),
                             "--port", str(tport), "--user", cred[0], "--password", cred[1],
                             "--torrents", tj], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    procs.append(fake)

    def server(which):
        env = dict(os.environ, TR_HOST="127.0.0.1", TR_PORT=str(tport), TR_RPC_USER=cred[0],
                   TR_RPC_PASS=cred[1], FIREPLACE_HOST="0.0.0.0", FIREPLACE_PORT=str(sport))
        env.pop("TR_TORRENT", None)
        pr = subprocess.Popen([sys.executable, "-I", os.path.join(FIRE_DIR, "naomi", which,
                               "server", "server.py")], env=env, cwd="/",
                              stdout=subprocess.DEVNULL, stderr=open(os.path.join(
                                  fleet.run_dir, "server-%s.log" % which), "a"))
        procs.append(pr)
        return pr

    def check(ok, what):
        say(("PASS  " if ok else "FAIL  ") + what)
        if not ok:
            fails.append(what)

    def ctl(path, obj):
        import urllib.request
        req = urllib.request.Request("http://127.0.0.1:%d%s" % (tport, path),
                                     data=json.dumps(obj).encode())
        urllib.request.urlopen(req, timeout=5).read()

    def shot(name):
        snapshot(fleet, os.path.join(fleet.run_dir, "fire-%s.png" % name))

    try:
        if not _wait_port("127.0.0.1", tport):
            die("the stand-in Transmission did not start", 1)
        srv = server("srv-api-torrents")
        if not _wait_port("127.0.0.1", sport):
            die("Naomi's server did not start (see %s)" % fleet.run_dir, 1)
        one = fleet.panels[0]
        n = len(fleet.panels)
        for i, p in enumerate(fleet.panels):
            p.cmd("wander %d %d" % (i, n), r"wander", 5)
        for line in ("fire demo off", "fire each", "fire span on", "fire frame on",
                     "fire names on", "fire rotate off", "fire maxrate 5"):
            one.cmd("fleet " + line, r"fire: ", 5)
            time.sleep(0.6)
        url = "http://%s.2:%d" % (SUBNET, sport)
        one.cmd("fire source " + url, r"fire: ", 5)
        one.cmd("fleet pattern fire", r"pattern", 5)
        time.sleep(8)

        # F1-F3: one source, the same fire everywhere, a torrent a panel
        same, st = fire_same(fleet)
        s1 = st[one.name]
        check(s1.get("polling") == (str(FIRE_LIVE),),
              "F1 One polls Naomi's server: %s live of %d torrents (%s)" %
              (s1.get("polling", ("none",))[0], len(FIRE_TORRENTS), s1.get("polling")))
        check(all(st[p.name].get("following") == (one.name, str(FIRE_LIVE)) for p in fleet.panels),
              "F1 every panel follows One's fire, %d live (%s)" %
              (FIRE_LIVE, {p.name: st[p.name].get("following") for p in fleet.panels}))
        check(same, "F2 the same snapshots on every panel (%s)" %
              {p.name: st[p.name].get("holding") for p in fleet.panels})
        shows = [st[p.name].get("torrent") for p in fleet.panels]
        check(all(shows) and len({x[0] for x in shows}) == n and all(x[1] == "1" for x in shows),
              "F3 'fire each': a live torrent a panel (%s)" % shows)
        shot("each")

        # F4: one fire across the strip
        one.cmd("fleet fire one", r"fire: ", 5)
        time.sleep(3)
        same, st = fire_same(fleet)
        shows = [st[p.name].get("torrent") for p in fleet.panels]
        check(same and all(x == ("1", str(n)) for x in shows),
              "F4 'fire one': the liveliest torrent across all %d panels (%s)" % (n, shows))
        shot("one-span")

        # F5: rotation - every panel the same torrent, and it changes
        one.cmd("fleet fire rotate 5", r"fire: ", 5)
        seen = []
        for _ in range(4):
            time.sleep(2.6)
            st = fire_status(fleet)
            shows = [st[p.name].get("torrent") for p in fleet.panels]
            seen.append(shows[0][0] if all(shows) and len(set(shows)) == 1 else None)
        check(None not in seen and len(set(seen)) >= 2,
              "F5 'fire rotate 5': all panels the same torrent, turning (%s)" % seen)
        one.cmd("fleet fire rotate off", r"fire: ", 5)
        one.cmd("fleet fire each", r"fire: ", 5)
        time.sleep(1)

        # F6: a second source defers to the lower name
        two = fleet.panels[1]
        two.cmd("fire source " + url, r"fire: ", 5)
        time.sleep(5)
        st = fire_status(fleet)
        check(st[two.name].get("notpoll") is not None and st[one.name].get("polling") is not None
              and all(st[p.name].get("following", ("",))[0] == one.name for p in fleet.panels),
              "F6 a second source (Two) defers to One: one panel polls (%s / %s)" %
              (st[one.name].get("polling"), st[two.name].get("notpoll")))
        two.cmd("fire source off", r"fire: ", 5)

        # F7: the daemon down -> embers once 20 s pass without an answer
        # (fire.c STALE_US); back -> fire
        ctl("/ctl/down", {"down": True})
        time.sleep(15)
        st = fire_status(fleet)              # asked at ~15 s down
        check(all(st[p.name].get("torrent") for p in fleet.panels),
              "F7 Transmission down 15 s: the fire holds - not 20 s yet (%s)" %
              {p.name: st[p.name].get("torrent") for p in fleet.panels})
        time.sleep(7)
        st = fire_status(fleet)              # ~25 s down (+2.5 s the answers)
        check(all(st[p.name].get("embers") for p in fleet.panels),
              "F7 Transmission down 25 s: every panel embers (%s)" %
              {p.name: bool(st[p.name].get("embers")) for p in fleet.panels})
        shot("embers")
        ctl("/ctl/down", {"down": False})
        time.sleep(5)
        st = fire_status(fleet)
        check(all(st[p.name].get("torrent") for p in fleet.panels),
              "F7 Transmission back: the fire again (%s)" %
              [st[p.name].get("torrent") for p in fleet.panels])

        # F8: her server gone, then her original server (no /api/torrents)
        srv.terminate()
        srv.wait()
        time.sleep(25)
        st = fire_status(fleet)
        check(all(st[p.name].get("embers") for p in fleet.panels),
              "F8 Naomi's server gone 25 s: embers (%s)" %
              {p.name: bool(st[p.name].get("embers")) for p in fleet.panels})
        srv = server("srv-758f0c0")
        _wait_port("127.0.0.1", sport)
        time.sleep(5)
        same, st = fire_same(fleet)
        check(st[one.name].get("older") is not None and
              all(st[p.name].get("following") == (one.name, "1") for p in fleet.panels) and same,
              "F8 her original server: /api/progress, one torrent, on every panel (%s)" %
              {p.name: st[p.name].get("following") for p in fleet.panels})
        shot("older-server")
        srv.terminate()
        srv.wait()
        srv = server("srv-api-torrents")
        _wait_port("127.0.0.1", sport)
        t_new = time.time()
        time.sleep(5)

        # F9: the demo, no server needed
        one.cmd("fleet fire demo", r"fire: ", 5)
        time.sleep(4)
        st = fire_status(fleet)
        check(all(st[p.name].get("demo") for p in fleet.panels),
              "F9 'fire demo': Naomi's scenarios on every panel")
        shot("demo")
        one.cmd("fleet fire demo off", r"fire: ", 5)

        # F10: hers again - the older server's /api/progress is asked for a
        # minute after its 404 (fire.c OLD_SRV_US), then /api/torrents
        s1, back = {}, None
        while time.time() - t_new < 80:
            s1 = fire_status(fleet)[one.name]
            if s1.get("polling") == (str(FIRE_LIVE),) and not s1.get("older"):
                back = time.time() - t_new
                break
            time.sleep(4)
        check(back is not None and back <= 75,
              "F10 her server with /api/torrents again: asked for it after the "
              "older one's minute (%s s; %s live)" %
              ("%.0f" % back if back is not None else "never",
               (s1.get("polling") or ("none",))[0]))

        # F11: a daemon slow to answer - 5 s, every answer, for 30 s (a busy
        # disk: answers of 6.6 s were recorded) - the fire holds everywhere
        ctl("/ctl/slow", {"s": 5.0})
        held, worst = [], 0.0
        t_slow = time.time()
        while time.time() - t_slow < 30:
            time.sleep(3)
            st = fire_status(fleet)
            held.append(all(st[p.name].get("torrent") and not st[p.name].get("embers")
                            for p in fleet.panels))
            ago = st[one.name].get("answered")
            worst = max(worst, float(ago[0]) if ago else 99.0)
        ctl("/ctl/slow", {"s": 0})
        check(held and all(held) and worst < 15,
              "F11 Transmission answering 5 s late for 30 s: the fire holds on every "
              "panel (%d/%d looks), One's answers at most %.1f s old" %
              (sum(held), len(held), worst))
        time.sleep(3)

        # F12 (0.76.0-rc2): the source off and on again - its numbering goes
        # on: every panel's ring, oldest to newest, never goes back (rc1
        # began again at 1, and the bench read 'seq=20-8')
        st0 = fire_status(fleet)
        hi0 = max(int(st0[p.name]["holding"][1]) for p in fleet.panels
                  if st0[p.name].get("holding"))
        one.cmd("fire source off", r"fire: ", 5)
        time.sleep(4)
        one.cmd("fire source " + url, r"fire: ", 5)
        time.sleep(8)
        st = fire_status(fleet)
        rng = {p.name: st[p.name].get("holding") for p in fleet.panels}
        check(all(r and int(r[0]) <= int(r[1]) and int(r[1]) > hi0 for r in rng.values()),
              "F12 the source off and on: its numbers go on past %d, oldest to newest on "
              "every panel (%s)" % (hi0, {k: "%s-%s" % (v[0], v[1]) if v else "none"
                                          for k, v in rng.items()}))
        # F13 (rc2): where a frame goes, each panel ('fire time': one line,
        # every stage) - read, and the stages within the frame
        one.cmd("fleet fire one", r"fire: ", 5)
        time.sleep(4)
        marks = {p.name: p.mark() for p in fleet.panels}
        one.send("fleet fire time")
        time.sleep(2.5)
        tl = {}
        for p in fleet.panels:
            for t in p.since(marks[p.name]):
                h = re.search(r"fire time: n=(\d+) ms all ([\d.]+)/([\d.]+)((?: \w+ [\d.]+/[\d.]+){8})$",
                              t.strip())
                if h:
                    tl[p.name] = h
        ok = len(tl) == len(fleet.panels)
        for h in tl.values():
            parts = re.findall(r" \w+ ([\d.]+)/[\d.]+", h.group(4))
            ok = ok and int(h.group(1)) > 0 and sum(float(x) for x in parts) <= float(h.group(2)) + 0.45
        check(ok, "F13 'fleet fire time': every panel, eight stages, their means within the "
              "frame's (%s)" % {k: v.group(0)[:60] for k, v in tl.items()})
        one.cmd("fleet fire each", r"fire: ", 5)

        # K: nothing crashed
        bad = []
        for p in fleet.panels:
            with p.lk:
                for _, t in p.lines:
                    if re.search(r"Guru Meditation|abort\(\)|panic|Task watchdog|"
                                 r"stack overflow|assert failed", t):
                        bad.append("%s: %s" % (p.name, t.strip()[:120]))
        check(not bad and all(not p.resets for p in fleet.panels),
              "K no crash, panic or watchdog on any panel; no resets (%s)" % (bad[:3] or "none"))
    finally:
        for pr in procs:
            if pr.poll() is None:
                pr.terminate()
                try:
                    pr.wait(5)
                except subprocess.TimeoutExpired:
                    pr.kill()
        fleet.stop()
    say("the run: %s - %s" % (fleet.run_dir, "ALL PASS" if not fails else "%d FAIL" % len(fails)))
    sys.exit(1 if fails else 0)


def snapshot_one(panel, path):
    """one panel's glass alone"""
    g = panel.glass()
    if g is None:
        return False
    png(path, 64, 64, bytes(g[3]))
    return True


GALLERY_SCREENS = ["home", "clock", "timer", "stopwatch", "music", "level", "env", "net",
                   "sys", "sd", "vu", "life", "oracle"]


def cmd_gallery(a):
    """THE GALLERY (0.76.0): what the panels show, drawn by this release on
    the virtual fleet - each screen on One, then the strip: the walker,
    wander, and the fire (Naomi's demo; then live, from her server over the
    stand-in Transmission: each, one, rotation, frame off, embers) - PNGs
    into --out (docs/img: the README's)"""
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    fleet = start_fleet("gallery")
    ok_ready, got = fleet_ready(fleet, 60)
    if not ok_ready:
        say("the fleet is not ready: %s" % got)
    procs = []
    made = []
    one = fleet.panels[0]
    n = len(fleet.panels)

    def strip(name, settle):
        time.sleep(settle)
        path = os.path.join(out, "%s.png" % name)
        if snapshot(fleet, path):
            made.append(path)

    def strip_named(name, secs):
        """the moment the names show most (they scroll at a turn): the
        strip every 0.5 s for secs, the one with the most of the names'
        cream in the top rows"""
        best, best_n = None, -1
        end = time.time() + secs
        while time.time() < end:
            gl = [p.glass() for p in fleet.panels]
            if all(gl):
                n_px = 0
                for g in gl:
                    px = g[3]
                    for y in range(2, 14):
                        for x in range(64):
                            r, gg, b = px[(y * 64 + x) * 3:(y * 64 + x) * 3 + 3]
                            if r > 200 and gg > 150 and b > 90:
                                n_px += 1
                if n_px > best_n:
                    best_n, best = n_px, gl
            time.sleep(0.5)
        if best:
            w, gap = 64, 2
            W = w * len(best) + gap * (len(best) - 1)
            buf = bytearray()
            for y in range(64):
                for k, g in enumerate(best):
                    if k:
                        buf += bytes((40, 40, 46)) * gap
                    buf += g[3][y * w * 3:(y + 1) * w * 3]
            path = os.path.join(out, "%s.png" % name)
            png(path, W, 64, bytes(buf))
            made.append(path)

    try:
        for i, p in enumerate(fleet.panels):
            p.cmd("wander %d %d" % (i, n), r"wander", 5)
        one.cmd("fleet text clear", r"", 3)
        for sc in (a.screens.split(",") if a.screens else GALLERY_SCREENS):
            one.cmd("fleet screen %s" % sc, r"", 5)
            time.sleep(3.0)
            path = os.path.join(out, "screen-%s.png" % sc)
            if snapshot_one(one, path):
                made.append(path)
        if a.screens:                        # the screens named, nothing else
            one.cmd("fleet pattern walker", r"pattern", 5)
            return
        one.cmd("fleet pattern walker", r"pattern", 5)
        strip("pattern-walker", 12)
        one.cmd("fleet pattern wander", r"pattern", 5)
        strip("pattern-wander", 6)
        for line in ("fire each", "fire span on", "fire frame on", "fire names on",
                     "fire rotate off", "fire maxrate 5", "fire demo all"):
            one.cmd("fleet " + line, r"fire: ", 5)
            time.sleep(0.4)
        one.cmd("fleet pattern fire", r"pattern", 5)
        strip("fire-demo-each", 10)
        one.cmd("fleet fire one", r"fire: ", 5)
        strip("fire-demo-one", 6)
        for key, settle in (("healthy", 14), ("flash", 25), ("rare", 14), ("dyinglight", 14)):
            one.cmd("fleet fire demo %s" % key, r"fire: ", 5)
            strip("fire-demo-%s" % key, settle)
        one.cmd("fleet fire demo off", r"fire: ", 5)
        strip("fire-embers", 4)
        # live: her server over the stand-in Transmission
        tport, sport = _free_port(), 8673
        cred = ("vfleet", "test-only-%d" % os.getpid())
        tj = os.path.join(fleet.run_dir, "torrents.json")
        with open(tj, "w") as f:
            json.dump(FIRE_TORRENTS, f)
        procs.append(subprocess.Popen([sys.executable, "-I", os.path.join(FIRE_DIR, "fake_transmission.py"),
                                       "--port", str(tport), "--user", cred[0], "--password", cred[1],
                                       "--torrents", tj], stdout=subprocess.DEVNULL,
                                      stderr=subprocess.STDOUT))
        if not _wait_port("127.0.0.1", tport):
            die("the stand-in Transmission did not start", 1)
        env = dict(os.environ, TR_HOST="127.0.0.1", TR_PORT=str(tport), TR_RPC_USER=cred[0],
                   TR_RPC_PASS=cred[1], FIREPLACE_HOST="0.0.0.0", FIREPLACE_PORT=str(sport))
        env.pop("TR_TORRENT", None)
        procs.append(subprocess.Popen([sys.executable, "-I", os.path.join(
            FIRE_DIR, "naomi", "srv-api-torrents", "server", "server.py")], env=env, cwd="/",
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        if not _wait_port("127.0.0.1", sport):
            die("Naomi's server did not start", 1)
        one.cmd("fire source http://%s.2:%d" % (SUBNET, sport), r"fire: ", 5)
        one.cmd("fleet fire each", r"fire: ", 5)
        strip("fire-live-each", 30)          # alpha's ramp: 30-40 MB/s from 20 s
        one.cmd("fleet fire one", r"fire: ", 5)
        strip("fire-live-one", 5)
        one.cmd("fleet fire frame off", r"fire: ", 5)
        strip("fire-live-one-noframe", 4)
        one.cmd("fleet fire frame on", r"fire: ", 5)
        one.cmd("fleet fire span off", r"fire: ", 5)
        strip("fire-live-one-nospan", 4)
        one.cmd("fleet fire span on", r"fire: ", 5)
        one.cmd("fleet fire rotate 6", r"fire: ", 5)
        strip_named("fire-live-one-rotate", 7)
        one.cmd("fleet fire rotate off", r"fire: ", 5)
        one.cmd("fleet fire each", r"fire: ", 5)
        one.cmd("fire source off", r"fire: ", 5)
        one.cmd("fleet pattern walker", r"pattern", 5)
    finally:
        for pr in procs:
            if pr.poll() is None:
                pr.terminate()
                try:
                    pr.wait(5)
                except subprocess.TimeoutExpired:
                    pr.kill()
        fleet.stop()
    say("the gallery: %d pictures in %s" % (len(made), out))
    sys.exit(0 if made else 1)


def cmd_cover(a):
    coverage(os.path.join(STATE, "coverage"))


def _tone_amp(x, f, rate):
    """the amplitude of f Hz in the samples x (Goertzel)"""
    import math
    if not x:
        return 0.0
    w = 2 * math.cos(2 * math.pi * f / rate)
    s1 = s2 = 0.0
    for v in x:
        s1, s2 = v + w * s1 - s2, s1
    return 2.0 * math.sqrt(max(0.0, s1 * s1 + s2 * s2 - w * s1 * s2)) / len(x)


def _tone_med(x, f, rate):
    """the amplitude of f Hz in x as the median over its 50 ms stretches (a
    whole number of cycles of 440 and 880 Hz at 44.1 kHz): a break in the
    stream - an underrun's silence - spoils one stretch, not the figure"""
    w = rate // 20
    v = sorted(_tone_amp(x[k:k + w], f, rate) for k in range(0, len(x) - w + 1, w))
    return v[len(v) // 2] if v else 0.0


def cmd_music(a):
    """(0.76.0-rc15) THE MUSIC'S TWO CHANNELS, end to end on the firmware's
    own player: a track with 440 Hz on the left and 880 Hz on the right on
    every panel's card, played solo and as a show (Mode A: One conducts, Two
    and Three follow through the engine), and what each panel WRITES TO ITS
    CODEC recorded (the virtual speaker: both slots, as written). Off: both
    tones at half in both slots, on every panel. On: each panel's share by
    its place - One the left alone, Two both, Three the right alone."""
    import array
    need_tools(["ffmpeg"])
    rate, amp, n = 44100, 4096.0, len(PANELS)
    src = os.path.join(STATE, "lr-440-880.mp3")
    os.makedirs(STATE, exist_ok=True)
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i",
                    "sine=f=440:sample_rate=%d" % rate, "-f", "lavfi", "-i", "sine=f=880:sample_rate=%d" % rate,
                    "-filter_complex", "[0:a][1:a]join=inputs=2:channel_layout=stereo[a]", "-map", "[a]",
                    "-t", "40", "-c:a", "libmp3lame", "-b:a", "192k", "-joint_stereo", "0", src], check=True)
    for name in PANELS:                     # on every card, before the panels look
        d = os.path.join(STATE, "panels", name, "sd", "media")
        os.makedirs(d, exist_ok=True)
        shutil.copy(src, os.path.join(d, "lr-440-880.mp3"))
    fleet = start_fleet("music")
    ok_ready, got = fleet_ready(fleet, 60)
    if not ok_ready:
        say("the fleet is not ready: %s" % got)
    fails = []

    def check(ok, what):
        say(("PASS  " if ok else "FAIL  ") + what)
        if not ok:
            fails.append(what)

    def record(secs):
        """every panel's speaker for secs: {name: (440 Hz, 880 Hz in slot 0; the same in slot 1;
        samples where the slots differ; seconds recorded)}"""
        for p in fleet.panels:
            try:
                os.remove(os.path.join(p.dir, "speaker.s16"))
            except OSError:
                pass
            open(os.path.join(p.dir, "speaker.on"), "w").close()
        time.sleep(secs)
        out = {}
        for p in fleet.panels:
            os.remove(os.path.join(p.dir, "speaker.on"))
        time.sleep(0.3)
        for p in fleet.panels:
            try:
                raw = open(os.path.join(p.dir, "speaker.s16"), "rb").read()
            except OSError:
                raw = b""
            x = array.array("h")
            x.frombytes(raw[:len(raw) // 4 * 4])
            l, r = x[0::2], x[1::2]
            k0 = rate // 2                  # past the first half second
            ls, rs = l[k0:k0 + 2 * rate], r[k0:k0 + 2 * rate]
            out[p.name] = (_tone_med(ls, 440, rate), _tone_med(ls, 880, rate), _tone_med(rs, 440, rate),
                           _tone_med(rs, 880, rate), sum(1 for u, v in zip(l, r) if u != v), len(l) / rate)
        return out

    def near(v, w):
        return abs(v - w) < 0.06 * amp

    def fmt(res):
        return ", ".join("%s %.0f/%.0f" % (p.name, res[p.name][0], res[p.name][1]) for p in fleet.panels)
    one = fleet.panels[0]
    try:
        for i, p in enumerate(fleet.panels):
            p.cmd("wander %d %d" % (i, n), r"wander", 5)
        idx = {}
        for p in fleet.panels:
            m = p.cmd("mp3 scan", r"(?m)^\s*(\d+): lr-440-880", 10)
            idx[p.name] = int(m.group(1)) if m else -1
        check(all(v >= 0 for v in idx.values()), "every panel's card has the track ('mp3 scan': %s)" % idx)
        # ---- off: solo on each panel
        for p in fleet.panels:
            p.cmd("mp3 spread off", r"mp3 spread: off", 5)
            p.cmd("mp3 play %d" % idx[p.name], r"playing \[", 8)
        time.sleep(1.0)
        off = record(3.2)
        for p in fleet.panels:
            p.cmd("mp3 stop", r"mp3", 5)
        check(all(off[p.name][5] > 2.6 and off[p.name][4] == 0 and near(off[p.name][0], amp / 2) and
                  near(off[p.name][1], amp / 2) for p in fleet.panels),
              "(rc15) off (the default), each panel playing alone: what it writes to its codec is both "
              "channels mixed - 440 and 880 Hz each at half, the same in both slots (440/880 Hz: %s; a "
              "tone alone is %d)" % (fmt(off), amp))
        # ---- on: the show - One conducts, Two and Three follow through the engine
        one.cmd("mp3 fleet spread on", r"mp3 fleet spread: on on every unit", 6)
        time.sleep(1.5)
        one.cmd("mp3 fleet play %d" % idx[one.name], r"conducting", 10)
        time.sleep(5.0)                     # the downbeat, the followers settled
        on = record(3.2)
        fol = []
        for p in fleet.panels[1:]:          # the followers' own word on their sync
            with p.lk:
                e = [x for _, x in p.lines if "[A] F err=" in x]
            m = re.search(r"err=([+-][\d.]+)ms", e[-1]) if e else None
            fol.append(float(m.group(1)) if m else None)
        want = [(amp * (n - 1 - i) / (n - 1), amp * i / (n - 1)) for i in range(n)]
        check(all(on[p.name][5] > 2.6 and on[p.name][4] == 0 and near(on[p.name][0], want[i][0]) and
                  near(on[p.name][1], want[i][1]) for i, p in enumerate(fleet.panels)),
              "(rc15) 'mp3 fleet spread on' and a show ('mp3 fleet play'): each panel writes its share "
              "by its place in the strip - One the left (440 Hz) alone, Three the right (880 Hz) alone, "
              "Two both at half - in both slots (440/880 Hz: %s)" % fmt(on))
        check(all(x is not None and abs(x) < 2.0 for x in fol),
              "(rc15) ...the show in step all the same: the followers' own error %s ms (the engine "
              "sees sample counts, not the mix)" % ", ".join("%+.2f" % x if x is not None else "?"
                                                             for x in fol))
        one.cmd("mp3 fleet stop", r"mp3", 6)
        time.sleep(1.0)
        # ---- off again, the show: every panel the mix
        one.cmd("mp3 fleet spread off", r"mp3 fleet spread: off on every unit", 6)
        time.sleep(1.5)
        one.cmd("mp3 fleet play %d" % idx[one.name], r"conducting", 10)
        time.sleep(5.0)
        off2 = record(3.2)
        one.cmd("mp3 fleet stop", r"mp3", 6)
        check(all(off2[p.name][5] > 2.6 and off2[p.name][4] == 0 and near(off2[p.name][0], amp / 2) and
                  near(off2[p.name][1], amp / 2) for p in fleet.panels),
              "(rc15) off again, the same show: every panel both channels mixed (440/880 Hz: %s)" % fmt(off2))
        # ---- on, a DJ's set (Mode B): One decodes and streams the two
        # channels; Two and Three, idle, tune in and each mixes its own share
        one.cmd("mp3 fleet spread on", r"mp3 fleet spread: on on every unit", 6)
        time.sleep(1.5)
        one.cmd("mp3 dj %d" % idx[one.name], r"dj|playing", 10)
        time.sleep(6.0)
        dj = record(3.2)
        one.cmd("mp3 dj stop", r"dj: stopped", 6)
        time.sleep(1.0)
        one.cmd("mp3 fleet spread off", r"mp3 fleet spread: off on every unit", 6)
        time.sleep(1.5)
        check(all(dj[p.name][5] > 2.6 and dj[p.name][4] == 0 and near(dj[p.name][0], want[i][0]) and
                  near(dj[p.name][1], want[i][1]) for i, p in enumerate(fleet.panels)),
              "(rc15) on, a DJ's set ('mp3 dj': One streams what it decodes, the others tune in): the "
              "stream carries the two channels and each follower mixes its own share - Two both at "
              "half, Three the right alone; One, the DJ, the left alone (440/880 Hz: %s)" % fmt(dj))
    finally:
        snapshot(fleet, os.path.join(fleet.run_dir, "end.png"))
        fleet.stop()
    say("the run: %s - %s" % (fleet.run_dir, "ALL PASS" if not fails else "%d FAIL" % len(fails)))
    sys.exit(1 if fails else 0)


def cmd_reset(a):
    for d in ("panels", "gcov", "cov-work"):
        shutil.rmtree(os.path.join(STATE, d), ignore_errors=True)
    try:
        os.unlink(provisioned_path())
    except OSError:
        pass
    say("the panels are forgotten (NVS, SD cards, flash, clocks, coverage); runs/ kept")


# ---------------------------------------------------------------------------
# (0.76.0-rc7) THE DIRECT LANE ON THE VIRTUAL FLEET: tools/whmcast.py, as the
# owner runs it, casts a clip with its sound to One over this LAN's real
# sockets and the firmware's own HTTP server - first on the direct lane (One
# stamps, whmcast sends every panel its copy), then relayed (--relay, rc6's
# way); each panel's own 'media status' says what it took. No radio timing
# here: what it proves is the path, not the bench's frame rate.
# ---------------------------------------------------------------------------
def _media_counts(p):
    m = p.mark()
    p.send("media status")
    p.wait(r"^upload: PUT /media", m, 6)
    t = "\n".join(p.since(m))
    r = re.search(r"frames ready (\d+) shown (\d+) skipped (\d+)", t)
    pk = re.search(r"packets: (\d+) in, (\d+) played, (\d+) concealed, \d+ late, \d+ twice, (\d+) refused", t)
    dn = re.search(r"direct: (\d+) of them stamped here", t)
    di = re.search(r"direct: (\d+) of them sent here", t)
    fan = re.search(r"^fan-out: (\d+) sent", t, re.M)
    ln = re.search(r"lines: (\d+) decoded ahead of their line, (\d+) on it", t)   # (rc11)
    return {"shown": int(r.group(2)) if r else -1, "pk_in": int(pk.group(1)) if pk else 0,
            # (rc14) the sound played, concealed, refused
            "pk_played": int(pk.group(2)) if pk else 0, "pk_plc": int(pk.group(3)) if pk else 0,
            "pk_ref": int(pk.group(4)) if pk else 0,
            "dn": int(dn.group(1)) if dn else 0, "di": int(di.group(1)) if di else 0,
            "fan": int(fan.group(1)) if fan else 0,
            "ahead": int(ln.group(1)) if ln else 0, "online": int(ln.group(2)) if ln else 0}


def cmd_cast(a):
    fleet = start_fleet("cast")
    ok_ready, got = fleet_ready(fleet, 60)
    if not ok_ready:
        say("the fleet is not ready: %s" % got)
    fails = []

    def check(ok, what):
        say(("PASS  " if ok else "FAIL  ") + what)
        if not ok:
            fails.append(what)

    one = fleet.panels[0]
    n = len(fleet.panels)
    for i, p in enumerate(fleet.panels):  # (rc8) each panel its strip, as the bench's
        p.cmd("wander %d %d" % (i, n), r"wander", 5)
    t = one.cmd("http token", r"\b([0-9a-f]{24})\b", 6)
    clip = os.path.join(fleet.run_dir, "cast-busy.mkv")
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i",
                    "testsrc2=size=192x64:rate=30:duration=%d,noise=alls=12:allf=t" % a.secs,
                    "-f", "lavfi", "-i", "sine=f=440:sample_rate=48000:duration=%d" % a.secs,
                    "-c:v", "ffv1", "-c:a", "flac", clip], check=True)
    env = dict(os.environ, WHM_TOKEN=t.group(1) if t else "")
    try:
        check(t is not None, "One gives its write token ('http token'; not shown)")
        # (rc9) strips and direct: stamped by whmcast (the fleet's clock, every
        # panel sent its own - One too); ingest: rc8's way (--clock ingest);
        # relayed: --relay
        # (rc14) spread: the stereo across the panels - a one-channel stream a
        # panel, taken and played by the firmware's own sound code
        snd_by = {}
        for mode in ("strips", "spread", "direct", "ingest", "relayed"):
            before = {p.name: _media_counts(p) for p in fleet.panels}
            cmd = [sys.executable, "-I", os.path.join(REPO, "tools", "whmcast.py"), "--host",
                   one.ip, "--file", clip, "--size", "192x64", "--fps", str(a.fps)]
            if mode == "relayed":
                cmd.append("--relay")
            elif mode == "spread":
                cmd.append("--spread")
            elif mode == "direct":
                cmd.append("--whole")           # (rc8) rc7's way: every panel the whole frame
            elif mode == "ingest":
                cmd += ["--clock", "ingest"]    # (rc9) rc8's way: One stamps
            wj = os.path.join(fleet.run_dir, "watch-%s.json" % mode)
            watch = None
            if mode == "strips":                # (rc9) tools/whm_watch.py beside it, as the bench
                watch = subprocess.Popen(
                    [sys.executable, "-I", os.path.join(REPO, "tools", "whm_watch.py"), "--hosts",
                     ",".join(p.ip for p in fleet.panels), "--names",
                     ",".join(p.name for p in fleet.panels), "--duration", str(a.secs + 8), "--json",
                     wj, "--quiet"], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                time.sleep(1.5)
            r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=a.secs + 60)
            out = r.stdout + r.stderr
            if watch:
                wo = watch.communicate(timeout=a.secs + 30)[0]
                with open(os.path.join(fleet.run_dir, "watch-%s.txt" % mode), "w") as f:
                    f.write(wo)
            with open(os.path.join(fleet.run_dir, "whmcast-%s.txt" % mode), "w") as f:
                f.write(out)
            time.sleep(4)                 # the last frame's due, the lane idle
            after = {p.name: _media_counts(p) for p in fleet.panels}
            d = {n: {k: after[n][k] - before[n][k] for k in after[n]} for n in after}
            m = re.search(r"done - (\d+) sent, (\d+) accepted", out)
            acc = int(m.group(2)) if m else 0
            say("%s: whmcast exit %d - %s" % (mode, r.returncode, (out.strip().splitlines() or ["-"])[-1][:240]))
            for p in fleet.panels:
                say("   %-6s shown %d, sound packets in %d; direct stamped %d, sent here %d; fanned out %d" %
                    (p.name, d[p.name]["shown"], d[p.name]["pk_in"], d[p.name]["dn"], d[p.name]["di"],
                     d[p.name]["fan"]))
            mem = fleet.panels[1:]
            check(r.returncode == 0 and acc >= a.fps * a.secs * 0.8,
                  "%s: whmcast took %d of %d frames" % (mode, acc, a.fps * a.secs))
            check(all(d[p.name]["shown"] >= acc * 0.9 for p in fleet.panels),
                  "%s: every panel drew at least 90%% of them (%s)" % (
                      mode, ", ".join("%s %d" % (p.name, d[p.name]["shown"]) for p in fleet.panels)))
            check(all(d[p.name]["pk_in"] > 0 for p in fleet.panels),
                  "%s: every panel took the sound" % mode)
            snd_by[mode] = d
            if mode == "spread":                 # (rc14)
                st_, sp_ = snd_by.get("strips", {}), d
                check("the stereo across the panels: One 100% L + 0% R, Two 50% L + 50% R, Three 0% L + 100% R"
                      in out and all(
                          sp_[p.name]["pk_ref"] == 0 and sp_[p.name]["pk_in"] >= 0.95 * st_[p.name]["pk_in"] and
                          sp_[p.name]["pk_played"] >= 0.95 * sp_[p.name]["pk_in"] and
                          sp_[p.name]["pk_plc"] <= st_[p.name]["pk_plc"] + 5 for p in fleet.panels),
                      "(rc14) the stereo across the panels, on the firmware's own sound code: each panel "
                      "its own one-channel stream (One the left, Two both, Three the right) - taken, none "
                      "refused, and played as the two-channel stream was (packets in/played/concealed: "
                      "%s; the two-channel cast before it: %s)" % (
                          ", ".join("%s %d/%d/%d" % (p.name, sp_[p.name]["pk_in"], sp_[p.name]["pk_played"],
                                                     sp_[p.name]["pk_plc"]) for p in fleet.panels),
                          ", ".join("%s %d/%d/%d" % (p.name, st_[p.name]["pk_in"], st_[p.name]["pk_played"],
                                                     st_[p.name]["pk_plc"]) for p in fleet.panels)))
            if watch:                            # (rc9) what the watcher saw
                try:
                    wjs = json.load(open(wj))
                except (OSError, ValueError):
                    wjs = {}
                check(len(wjs) == len(fleet.panels) and all(
                    v["drew"] >= acc * 0.9 and v["cut_s"] == 0 and v["unanswered"] == 0 and
                    v.get("ram_least") for v in wjs.values()),
                      "strips: tools/whm_watch.py, beside it, saw every panel draw them, no second cut, "
                      "every panel answering, its RAM said (%s)" % ", ".join(
                          "%s %s" % (k, v.get("drew")) for k, v in wjs.items()))
            if mode == "strips":                 # (rc10) the panels say their ring; the lead fits it
                lw = min(1300, 1300, (34 - 4) * 1000 // a.fps)
                check("lead %d ms, the sound's 1300 - the panels' ring 34 frames, 1500 ms ahead" % lw
                      in out and "1500 ms ahead (rc9's" not in out,
                      "strips: (rc10) every panel said its ring (34 frames, 1500 ms ahead) and "
                      "whmcast's lead fits it: %d ms at %d fps" % (lw, a.fps))
            if mode in ("direct", "strips", "spread"):     # (rc9) stamped by whmcast
                # (rc11) THE STREAM: one upload a panel; its last record ends
                # the cast on every panel at one TSF; frames decoded ahead
                ends = []
                for p in fleet.panels:
                    with p.lk:
                        e = [t for t, x in p.lines if "cast ended (its sender said when)" in x]
                    ends.append(e[-1] if e else None)
                spread = max(ends) - min(ends) if all(x is not None for x in ends) else None
                check("streams (one upload a panel, no reply waited for)" in out and
                      len(re.findall(r"streamed - \d+ records in 1 stream;", out)) == len(fleet.panels),
                      "%s: (rc11) whmcast streams - one upload a panel, and each panel's line "
                      "says its stream's figures" % mode)
                check(spread is not None and spread < 0.06,
                      "%s: (rc11) the cast ended on every panel at the sender's word, together "
                      "(their consoles said so within %s ms of each other)" % (
                          mode, "?" if spread is None else "%.0f" % (spread * 1000)))
                tot_sh = sum(d[p.name]["shown"] for p in fleet.panels)
                tot_ah = sum(d[p.name]["ahead"] for p in fleet.panels)
                tot_on = sum(d[p.name]["online"] for p in fleet.panels)
                check(tot_ah + tot_on == tot_sh and tot_ah >= 0.8 * tot_sh,
                      "%s: (rc11) the frames were decoded ahead of their line (%d of %d shown; %d "
                      "on their line)" % (mode, tot_ah, tot_sh, tot_on))
                check("stamped: whmcast keeps the clock" in out and "sent to One" in out and
                      (("each its own strip (One 0, Two 1, Three 2)" in out) == (mode in ("strips", "spread"))),
                      "%s: whmcast says so%s, and what each panel took" % (
                          mode, " - each panel its own strip" if mode in ("strips", "spread") else ""))
                check(d[one.name]["dn"] == 0 and d[one.name]["fan"] == 0 and
                      all(d[p.name]["di"] >= acc * 0.9 for p in fleet.panels),
                      "%s: stamped by whmcast - every panel, One too, was sent its frames (%s); One "
                      "stamped and fanned out none" % (mode, ", ".join(
                          "%s %d" % (p.name, d[p.name]["di"]) for p in fleet.panels)))
            elif mode == "ingest":
                check("the cast goes direct: One stamps" in out and "direct to Two" in out and
                      "each its own strip (One 0, Two 1, Three 2)" in out,
                      "ingest: --clock ingest is rc8's way - One stamps, each panel its own strip")
                check(d[one.name]["dn"] >= acc and d[one.name]["fan"] == 0 and
                      all(d[p.name]["di"] >= acc * 0.9 for p in mem),
                      "ingest: One stamped every one and fanned none out; Two and Three were sent "
                      "theirs by whmcast (%s)" % ", ".join("%s %d" % (p.name, d[p.name]["di"])
                                                           for p in mem))
            else:
                check("relayed (--relay" in out and d[one.name]["fan"] >= acc * 0.9 and
                      d[one.name]["dn"] == 0 and all(d[p.name]["di"] == 0 for p in mem),
                      "relayed: One fanned them out, nothing direct")
        # ---- (rc11) THE STALL, REPRODUCED. The owner's bench: of a panel's
        # packets to the computer 10-25% were lost in a bad run, and what a
        # panel sent and lost it sent again only when lwIP's timer fired,
        # 1.0-1.5 s later. Here every panel's network drops 15% of its TCP
        # packets to the computer and resends on a timer no shorter than
        # 1.5 s (no tail-loss probe, no RACK: lwIP has neither). A request a
        # frame (rc10's way) loses the frames behind each held reply; the
        # stream, on the same link, brings every one.
        def pns(p, *cmd):
            return subprocess.run(["nsenter", "--net=/proc/%d/ns/net" % p.holder.pid, "--"] +
                                  list(cmd), capture_output=True, text=True)

        def lossy(on, up=False):
            ok = True
            for p in fleet.panels:
                pns(p, "iptables", "-F", "OUTPUT")
                pns(p, "iptables", "-F", "INPUT")
                if on and up:                 # ...and 3% of what the computer sends it
                    ok &= pns(p, "iptables", "-A", "INPUT", "-p", "tcp", "-m", "statistic",
                              "--mode", "random", "--probability", "0.03", "-j", "DROP").returncode == 0
                if on:
                    ok &= pns(p, "iptables", "-A", "OUTPUT", "-p", "tcp", "-m", "statistic",
                              "--mode", "random", "--probability", "0.15", "-j", "DROP").returncode == 0
                    ok &= pns(p, "ip", "route", "change", SUBNET + ".0/24", "dev", "wlan0",
                              "rto_min", "1500ms").returncode == 0
                    pns(p, "sysctl", "-qw", "net.ipv4.tcp_early_retrans=0", "net.ipv4.tcp_recovery=0")
                else:
                    pns(p, "ip", "route", "change", SUBNET + ".0/24", "dev", "wlan0")
                    pns(p, "sysctl", "-qw", "net.ipv4.tcp_early_retrans=3", "net.ipv4.tcp_recovery=1")
            return ok
        if shutil.which("iptables") is None or not lossy(True):
            lossy(False)
            say("SKIP  the stall, reproduced: this machine cannot drop a share of a panel's packets "
                "(iptables with the statistic match, ip route rto_min) - not run")
        else:
            drew = {}
            try:
                for tr in ("request", "stream", "stream-up"):
                    if tr == "stream-up" and not lossy(True, up=True):
                        say("SKIP  the upload's own loss: no INPUT rule here - not run")
                        break
                    before = {p.name: _media_counts(p) for p in fleet.panels}
                    cmd = [sys.executable, "-I", os.path.join(REPO, "tools", "whmcast.py"), "--host",
                           one.ip, "--file", clip, "--size", "192x64", "--fps", str(a.fps),
                           "--transport", tr.split("-")[0]]
                    r = subprocess.run(cmd, env=env, capture_output=True, text=True,
                                       timeout=a.secs + 90)
                    with open(os.path.join(fleet.run_dir, "whmcast-lossy-%s.txt" % tr), "w") as f:
                        f.write(r.stdout + r.stderr)
                    time.sleep(5)
                    after = {p.name: _media_counts(p) for p in fleet.panels}
                    drew[tr] = {p.name: after[p.name]["shown"] - before[p.name]["shown"]
                                for p in fleet.panels}
                    m = re.search(r"done - (\d+) sent", r.stdout + r.stderr)
                    drew[tr]["sent"] = int(m.group(1)) if m else 0
                    say("lossy, --transport %s: sent %d; drew %s" % (tr, drew[tr]["sent"], ", ".join(
                        "%s %d" % (p.name, drew[tr][p.name]) for p in fleet.panels)))
            finally:
                lossy(False)
            n = a.fps * a.secs
            rq, st = drew.get("request", {}), drew.get("stream", {})
            check(rq.get("sent", 0) >= 0.9 * n and
                  min(rq.get(p.name, n) for p in fleet.panels) <= 0.85 * n,
                  "(rc11) the stall, reproduced: every panel loses 15%% of its packets back and "
                  "resends after 1.5 s - a request a frame (rc10's way) loses the frames behind "
                  "each held reply (drew %s of %d)" % (", ".join(
                      "%s %d" % (p.name, rq.get(p.name, -1)) for p in fleet.panels), n))
            check(st.get("sent", 0) >= 0.9 * n and
                  all(st.get(p.name, 0) >= 0.97 * st["sent"] for p in fleet.panels),
                  "(rc11) ...and the stream, on the same link, brings every frame to every panel "
                  "(drew %s of %d sent)" % (", ".join(
                      "%s %d" % (p.name, st.get(p.name, -1)) for p in fleet.panels), st.get("sent", 0)))
            su = drew.get("stream-up")
            if su:
                # (the review of 2026-12-01, F9: only the panels' packets were
                # dropped - the upload's own loss, which the stream leans on
                # this computer's TCP to repair, was never exercised)
                check(su.get("sent", 0) >= 0.9 * n and
                      all(su.get(p.name, 0) >= 0.95 * su["sent"] for p in fleet.panels),
                      "(rc11) ...and with 3%% of the upload lost as well (this computer's packets "
                      "to the panels: its TCP resends in tens of ms), the stream still brings the "
                      "frames (drew %s of %d sent)" % (", ".join(
                          "%s %d" % (p.name, su.get(p.name, -1)) for p in fleet.panels),
                          su.get("sent", 0)))
        # (0.76.0-rc12) THE PANELS' OWN SPEAKER LEVEL over HTTP, the firmware's
        # own code: POST /stream/volume?v= on One is the signed fleet line
        # 'mp3 vol <n>' - every panel takes it and saves it; GET reads it;
        # the token guards both. And the air: line says the channel's width
        # (20 MHz asked for: the bridge has no radio - the driver's stub
        # says what was asked)
        import urllib.error
        import urllib.request

        def vol_http(method, path, tok=True):
            rq = urllib.request.Request("http://%s%s" % (one.ip, path), method=method, headers={
                "Authorization": "Bearer " + env["WHM_TOKEN"]} if tok else {})
            try:
                with urllib.request.urlopen(rq, timeout=5) as r:
                    return r.status, r.read().decode("utf-8", "replace").strip()
            except urllib.error.HTTPError as e:
                return e.code, ""
            except OSError as e:
                return 0, type(e).__name__

        def vols():
            out = []
            for p in fleet.panels:
                m = p.cmd("mp3 fleet vol", r"this unit: (\d+)", 5)
                out.append(int(m.group(1)) if m else -1)
            return out
        v_was = vols()
        v_new = 37 if v_was[0] != 37 else 41
        g0 = vol_http("GET", "/stream/volume")
        refused = [vol_http("POST", "/stream/volume?v=%d" % v_new, tok=False)[0],
                   vol_http("GET", "/stream/volume", tok=False)[0],
                   vol_http("POST", "/stream/volume?v=101")[0], vol_http("POST", "/stream/volume")[0],
                   vol_http("DELETE", "/stream/volume")[0]]
        v_mid = vols()
        p1 = vol_http("POST", "/stream/volume?v=%d" % v_new)
        time.sleep(2.0)                   # the fleet line's deadline, and each panel's save
        v_now, g1 = vols(), vol_http("GET", "/stream/volume")
        check(g0 == (200, "vol %d" % v_was[0]) and refused == [401, 401, 400, 400, 405] and
              v_mid == v_was and p1 == (200, "vol %d fleet" % v_new) and
              v_now == [v_new] * len(fleet.panels) and g1 == (200, "vol %d" % v_new),
              "(rc12) the panels' own speaker level over HTTP: GET /stream/volume reads One's (%s); "
              "POST ?v=%d on One sets every panel (%s -> %s, the signed fleet line); without the "
              "token, out of range, with no v or by another method nothing changes (%s)" % (
                  g0[1], v_new, v_was, v_now, refused))
        # (0.76.0-rc15) the stereo across the panels for the music: 'mp3 fleet
        # spread on' on One is every panel's 'mp3 spread on' (the signed
        # fleet line), each saying its own share by its place in the strip
        def spread_says():
            out = []
            for p in fleet.panels:
                m = p.cmd("mp3 spread", r"mp3 spread: [^\r\n]*", 5)
                out.append(m.group(0) if m else "")
            return out
        sp0 = spread_says()
        one.cmd("mp3 fleet spread on", r"mp3 fleet spread: on on every unit", 6)
        time.sleep(2.0)
        sp1 = spread_says()
        one.cmd("mp3 fleet spread off", r"mp3 fleet spread: off on every unit", 6)
        time.sleep(2.0)
        sp2 = spread_says()
        want = ["mp3 spread: on - this unit, %d of 3 in the strip, plays %d%% of the left and %d%% of the right"
                % (i + 1, l, r) for i, (l, r) in enumerate(((100, 0), (50, 50), (0, 100)))]
        check(len(fleet.panels) == 3 and all("off - every unit plays both channels mixed" in x for x in sp0 + sp2)
              and sp1 == want,
              "(rc15) the music's stereo across the panels: off, every panel says both channels mixed; "
              "'mp3 fleet spread on' on One and each says its share by its place - One 100%% of the "
              "left, Two half of each, Three 100%% of the right; off again, all mixed (%s)" % (
                  "; ".join(x[x.find("plays"):] for x in sp1)))
        vol_http("POST", "/stream/volume?v=%d" % v_was[0])      # as it was
        time.sleep(1.5)
        airs = []
        for p in fleet.panels:
            m = p.cmd("wifi air", r"air: [^\r\n]*", 5)
            airs.append(m.group(0) if m else "")
        st1 = vol_http("GET", "/stream/status")[1]
        check(all(re.search(r"; 20 MHz \(ch \d+\), 0 channel changes, 0 beacon timeouts$", x) for x in airs)
              and re.search(r"air: [^\n]*; 20 MHz \(ch \d+\)", st1) is not None,
              "(rc12) every panel asks for a 20 MHz channel, and its air: line says the width in use "
              "('wifi air', GET /stream/status): %s" % (airs[0][airs[0].find("rssi"):] if airs[0] else "-"))
    finally:
        snapshot(fleet, os.path.join(fleet.run_dir, "end.png"))
        fleet.stop()
    say("the run: %s - %s" % (fleet.run_dir, "ALL PASS" if not fails else "%d FAIL" % len(fails)))
    sys.exit(1 if fails else 0)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="\n\n".join(__doc__.split("\n\n")[1:]))
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="compile the virtual panel")
    b.add_argument("-j", "--jobs", type=int, default=None)
    b.set_defaults(fn=cmd_build)
    u = sub.add_parser("up", help="run the fleet until Ctrl-C")
    u.add_argument("--no-provision", action="store_true", help="a new fleet stays as it boots (SoftAP, unnamed)")
    u.set_defaults(fn=cmd_up)
    be = sub.add_parser("bench", help="run tools/bench/whm_bench.py against the fleet")
    be.add_argument("--only", default="A,B,C,D", help="the bench's sections (slice 1: A-D)")
    be.add_argument("rest", nargs=argparse.REMAINDER, help="-- then the bench's own options")
    be.set_defaults(fn=cmd_bench)
    rb = sub.add_parser("reboot", help="a panel reboots alone: is the fleet whole after? (rc13)")
    rb.add_argument("--holds", default="0,2,4,6,8,10,12",
                    help="seconds its link stays down after the restart, one run each")
    rb.add_argument("--panel", default="anchor", help="the panel to reboot (default: the anchor)")
    rb.add_argument("--watch", type=float, default=60.0, help="seconds watched after the reboot")
    rb.set_defaults(fn=cmd_reboot)
    sp = sub.add_parser("split", help="one network, two access points: the panels come to "
                        "the best-ranked panel's (rc16)")
    sp.set_defaults(fn=cmd_split)
    fi = sub.add_parser("fire", help="the fire end to end: Naomi's server, a stand-in "
                        "Transmission, the fleet (0.76.0)")
    fi.set_defaults(fn=cmd_fire)
    ca = sub.add_parser("cast", help="whmcast to the fleet with sound, direct and relayed: "
                        "what each panel took (0.76.0-rc7)")
    ca.add_argument("--fps", type=int, default=15)
    ca.add_argument("--secs", type=int, default=8)
    ca.set_defaults(fn=cmd_cast)
    mu = sub.add_parser("music", help="the music's two channels: a left/right track played solo and "
                        "as a show, each panel's speaker recorded (0.76.0-rc15)")
    mu.set_defaults(fn=cmd_music)
    ga = sub.add_parser("gallery", help="what the panels show, as PNGs: the screens, the "
                        "walker, wander, the fire's modes (0.76.0)")
    ga.add_argument("--out", default="docs/img", help="the folder (default: docs/img)")
    ga.add_argument("--screens", default="", help="only these screens, e.g. oracle,clock")
    ga.set_defaults(fn=cmd_gallery)
    pr = sub.add_parser("provision", help="set up a new fleet (names, Wi-Fi, keys) and stop")
    pr.set_defaults(fn=cmd_provision)
    c = sub.add_parser("cover", help="coverage of the runs so far")
    c.set_defaults(fn=cmd_cover)
    r = sub.add_parser("reset", help="forget the panels")
    r.set_defaults(fn=cmd_reset)
    a = ap.parse_args()
    if getattr(a, "rest", None) and a.rest[:1] == ["--"]:
        a.rest = a.rest[1:]
    a.fn(a)


if __name__ == "__main__":
    main()
