#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""THE VIRTUAL PANEL'S SMOKE RUN (0.74.2-rc11, a release gate).

One virtual panel - the release's own main/*.c on this computer
(tools/vfleet) - from a fresh flash: it boots through app_main, its
console answers, and it is watched at its screens:

  * every verb of 'help' is listed, 'status', 'mem tasks', 'sysinfo',
    'wifi status', 'sd info', 'tsf', 'keys' answer as on the panel;
  * the home, clock, net and auto screens draw (the glass changes) - first,
    with no setting touched since the boot;
  * 'ntp off|on' and 'ntp interval' then change what 'ntp' says (rc11
    keeps those settings in RAM: a setter that forgot to update it shows);
  * no setting is read from NVS every frame: over the run no key is read
    more than the clock screen's 3-second refresh allows (until rc11 the
    status bar asked for 'ntp_en' on every frame - ~75 times a second; a
    cache only the setters fill would show the same, as the screens run
    before any setter);
  * nothing crashes, the runtime reports no error, and it powers off clean.

Then the same panel boots again, NTP off and a 45-minute interval saved,
and the first read of each of those settings fails (an error other than
'no such key', as a broker timeout or a flash error gives -
VFLEET_NVS_FAIL): 'ntp' must still come to say disabled and 45 minutes
(rc11 keeps a setting only when NVS answered: one failed read is not kept
until the next boot).

No namespaces, no root: one panel alone is a SoftAP with no stations.

  python3 tools/vfleet/smoke.py [--keep DIR] [--seconds N]
Exit 0: every check passed; 1: a check failed; 2: the build or the setup.
"""
import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import vfleet  # noqa: E402

CRASH = re.compile(r"Guru Meditation|abort\(\) was called|Backtrace:|\*\*\*ERROR\*\*\* A stack overflow|"
                   r"task_wdt: Task watchdog got triggered|assert failed|vfleet: FATAL")
FAULTS = ("whm/ntp_en", "whm/ntp_ivl_l")


class Boot:
    """one power-on of the panel: its console (stdin, stdout) and stderr"""

    def __init__(self, vp, d, tag, fails, extra_env=None):
        self.fails = fails
        self.d = d
        self.out_p = os.path.join(d, "console%s.txt" % tag)
        self.err_p = os.path.join(d, "stderr%s.txt" % tag)
        self.out, self.err = open(self.out_p, "wb"), open(self.err_p, "wb")
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "TZ": "UTC0", "LANG": "C",
               "GCOV_PREFIX": os.path.join(d, "gcov"), "GCOV_PREFIX_STRIP": "0"}
        env.update(extra_env or {})
        self.p = subprocess.Popen([vp, "--dir", os.path.join(d, "panel"), "--name", "Smoke", "--index", "0",
                                   "--mac", "02:57:48:4d:00:7e", "--tsf-epoch-ns", str(time.monotonic_ns()),
                                   "--fw-image", vfleet.FW_IMAGE, "--partitions", vfleet.PARTITIONS],
                                  stdin=subprocess.PIPE, stdout=self.out, stderr=self.err, env=env)

    def text(self):
        with open(self.out_p, "rb") as f:
            return f.read().decode("utf-8", "replace")

    def stderr(self):
        with open(self.err_p, "rb") as f:
            return f.read().decode("utf-8", "replace")

    def wait_for(self, rx, since, timeout):
        end = time.time() + timeout
        while time.time() < end:
            m = re.search(rx, self.text()[since:], re.M)
            if m:
                return m
            if self.p.poll() is not None:
                return None
            time.sleep(0.05)
        return None

    def send(self, line, rx, timeout=5.0, what=None):
        since = len(self.text())
        try:
            self.p.stdin.write(line.encode() + b"\r")
            self.p.stdin.flush()
        except OSError:
            self.fails.append("'%s': the panel's console is closed" % line)
            return None
        m = self.wait_for(rx, since, timeout)
        if not m:
            self.fails.append("'%s': no %s" % (line, what or repr(rx)))
        return m

    def booted(self):
        if not self.wait_for(r"WHM console - up/down for history", 0, 20):
            self.fails.append("the console never started")
            return False
        if not self.wait_for(r"main: internal heap after bring-up", 0, 20):
            self.fails.append("app_main did not finish its bring-up")
        return True

    def power_off(self, what):
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGTERM)
            try:
                rc = self.p.wait(10)
            except subprocess.TimeoutExpired:
                self.p.kill()
                rc = -9
        else:
            rc = self.p.returncode
        self.out.close()
        self.err.close()
        if rc != 0:
            self.fails.append("%s: it did not power off clean (exit %s)" % (what, rc))
        con, se = self.text(), self.stderr()
        for m in CRASH.finditer(con + "\n" + se):
            both = con + "\n" + se
            self.fails.append("%s: a crash line: %s" %
                              (what, both[max(0, m.start() - 40):m.end() + 80].strip().splitlines()[0][:120]))
            break
        return se


def glass(d):
    try:
        with open(os.path.join(d, "panel", "glass.bin"), "rb") as f:
            b = f.read()
        return b[20:24], b[64:]
    except OSError:
        return None, None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--keep", help="keep the panel's folder here")
    ap.add_argument("--seconds", type=float, default=14.0, help="how long it runs on its screens")
    a = ap.parse_args()
    vp = vfleet.build(quiet=True)
    d = a.keep or tempfile.mkdtemp(prefix="vsmoke-")
    if a.keep:
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
    fails = []
    flips = []
    reads = {}

    # ---- the first boot, from a fresh flash
    b = Boot(vp, d, "", fails)
    if b.booted():
        h = b.send("help", r"^\s+reboot\s+restart the board", 5, "end of 'help'")
        if h:
            listed = set(re.findall(r"^  (\w+)", b.text(), re.M))
            want = {"wifi", "tsf", "sensors", "rtc", "ntp", "tz", "sysinfo", "sd", "screen", "pattern", "name",
                    "fleet", "media", "http", "secure", "keys", "status", "walk", "sync", "mem", "ssh", "ble",
                    "mp3", "timer", "stopwatch", "text", "log", "reboot"}
            if want - listed:
                fails.append("'help' does not list: %s" % ", ".join(sorted(want - listed)))
            if not re.search(r"mp3 \[status\|list\|scan\|play \[n\].*layout full\|art\|info\|wall\|span on\|off",
                             b.text()):
                fails.append("'help' has rc10's mp3 line (no layout/span)")
        b.send("status", r"^status: \S+ \| fw %s " % re.escape(vfleet.version()), 5, "status line of this version")
        b.send("status brief", r"^brief: fw=%s " % re.escape(vfleet.version()), 5, "brief line")
        b.send("mem tasks", r"^mem: \d+ tasks", 5, "task list")
        b.send("sysinfo", r"^whm: ", 5, "sysinfo")
        b.send("wifi status", r"^mode: ", 5, "wifi status")
        b.send("sd info", r"^sd: mounted at /sdcard", 5, "a mounted card")
        b.send("tsf", r"^tsf: ", 5, "tsf")
        b.send("keys", r"^me: \S+ fp [0-9a-f]{16}", 5, "this panel's fingerprint")
        # the screens first, with no setting touched since the boot: a cache
        # the reader never fills (only the setters would) shows as reads
        f0, g0 = glass(d)
        per = max(2.0, a.seconds / 4)
        frames = []
        for scr in ("home", "clock", "net", "auto"):
            b.send("screen %s" % scr, r"screen|auto", 4, "the screen change")
            time.sleep(per)
            f1, g1 = glass(d)
            frames.append((scr, f1, g1))
        flips = [int.from_bytes(f, "little") for _, f, _ in frames if f]
        if len(flips) < 4 or flips != sorted(flips) or flips[-1] - (int.from_bytes(f0, "little") if f0 else 0) < 20:
            fails.append("the glass did not keep flipping: %s" % flips)
        if len({g for _, _, g in frames if g}) < 3:
            fails.append("the screens drew the same picture")
        # the NTP settings: saved, and what the panel then says it is (rc11
        # keeps them in RAM - a setter that forgot its cache shows here)
        b.send("ntp off", r"ntp|NTP", 4, "an answer to 'ntp off'")
        b.send("ntp", r"^ntp:\s+disabled", 4, "'ntp: disabled' after 'ntp off'")
        b.send("ntp interval 30", r"interval|ntp", 4, "an answer to 'ntp interval 30'")
        b.send("ntp", r"^interval: 30 min", 4, "'interval: 30 min' after 'ntp interval 30'")
        b.send("ntp on", r"ntp|NTP", 4, "an answer to 'ntp on'")
        b.send("ntp", r"^ntp:\s+enabled", 4, "'ntp: enabled' after 'ntp on'")
        # what the second boot must find
        b.send("ntp off", r"ntp|NTP", 4, "an answer to 'ntp off'")
        b.send("ntp interval 45", r"interval|ntp", 4, "an answer to 'ntp interval 45'")
        # the NVS read counts, from the runtime's own dump
        b.p.send_signal(signal.SIGUSR1)
        time.sleep(0.6)
    se = b.power_off("the first boot")
    reads = {k: int(n) for k, n in re.findall(r"vfleet: nvs (\S+): (\d+) reads", se)}
    budget = 4 + int(a.seconds / 3)
    hot = {k: n for k, n in reads.items() if n > budget}
    if not reads:
        fails.append("no NVS statistics from the runtime")
    elif hot:
        fails.append("settings read from NVS over and over (more than %d reads in the run): %s" % (budget, hot))
    over = [ln for ln in se.splitlines() if "overdrawn" in ln]
    if over:
        fails.append("the heap model was overdrawn: %s" % over[0])

    # ---- the second boot: the first read of each NTP setting fails
    if not fails:
        b2 = Boot(vp, d, "-2", fails, {"VFLEET_NVS_FAIL": ",".join("%s:1" % k for k in FAULTS)})
        if b2.booted():
            b2.send("ntp", r"^last:", 4, "the end of 'ntp'")
            since = len(b2.text())
            if b2.send("ntp", r"^last:", 4, "the end of the second 'ntp'"):
                said = b2.text()[since:]
                if not re.search(r"^ntp:\s+disabled", said, re.M):
                    fails.append("second boot, a failed first read of ntp_en: 'ntp' does not say disabled (saved "
                                 "off) - a failed read was kept")
                if not re.search(r"^interval: 45 min", said, re.M):
                    fails.append("second boot, a failed first read of ntp_ivl_l: 'ntp' does not say 45 min "
                                 "(saved) - a failed read was kept")
        se2 = b2.power_off("the second boot")
        for k in FAULTS:
            if not re.search(r"^vfleet: nvs %s: read failed on purpose" % re.escape(k), se2, re.M):
                fails.append("second boot: %s was never read, so its failed read proved nothing" % k)

    print("vsmoke: %s - %d NVS keys read, the most %s; %d glass flips; heap model %s" %
          (d, len(reads), max(reads.items(), key=lambda kv: kv[1]) if reads else "-",
           flips[-1] if flips else 0, "OVERDRAWN" if over else "within the board's"))
    for f in fails:
        print("FAIL  " + f)
    if not fails:
        print("vsmoke: PASS")
        if not a.keep:
            shutil.rmtree(d, ignore_errors=True)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
