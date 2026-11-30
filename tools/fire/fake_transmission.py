#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
"""A stand-in Transmission daemon for the fire's tests: the RPC's session-id
handshake (409 + X-Transmission-Session-Id), HTTP Basic auth, torrent-get
(only the fields asked for) and torrent-start. No third-party modules.

The torrents come from a JSON file (--torrents) - a list of objects with
Transmission's own field names - and can move with time: a "script" key on a
torrent holds {field: [[t_s, value], ...]} breakpoints, linearly interpolated
on the seconds since the daemon started (held after the last). Control:
  GET  /ctl/stats          -> {"torrent_get": N, "torrent_start": N, "auth_fail": N}
  POST /ctl/torrents       -> replace the list (the JSON body)
  POST /ctl/down           -> {"down": true|false}: answer 503 while down
  POST /ctl/slow           -> {"s": seconds}: each torrent-get answers that late
                              (a daemon busy on its disk)
usage: fake_transmission.py --port P --user U --password W [--torrents f.json]
"""
import argparse
import base64
import json
import secrets
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOCK = threading.Lock()
STATE = {"torrents": [], "t0": time.monotonic(), "down": False, "slow": 0.0,
         "stats": {"torrent_get": 0, "torrent_start": 0, "auth_fail": 0,
                   "handshake": 0}}
SID = secrets.token_hex(12)


def value_at(t, pts):
    """linear between breakpoints [[t, v], ...]; held before/after"""
    if t <= pts[0][0]:
        return pts[0][1]
    for (t0, v0), (t1, v1) in zip(pts, pts[1:]):
        if t <= t1:
            if t1 == t0:
                return v1
            return v0 + (v1 - v0) * (t - t0) / (t1 - t0)
    return pts[-1][1]


def torrents_now():
    t = time.monotonic() - STATE["t0"]
    wall = time.time()
    out = []
    for src in STATE["torrents"]:
        tor = {k: v for k, v in src.items() if k != "script"}
        for field, pts in (src.get("script") or {}).items():
            v = value_at(t, pts)
            if field in ("status", "peersSendingToUs", "peersGettingFromUs",
                         "webseedsSendingToUs", "peersConnected"):
                v = int(round(v))
            if field == "activityAgo":          # seconds ago -> activityDate
                tor["activityDate"] = int(wall - v) if v >= 0 else 0
                continue
            tor[field] = v
        if "activityAgo" in tor:
            ago = tor.pop("activityAgo")
            tor["activityDate"] = int(wall - ago) if ago >= 0 else 0
        out.append(tor)
    return out


class H(BaseHTTPRequestHandler):
    def _send(self, code, obj, extra=None):
        body = json.dumps(obj).encode()
        self.send_response(code)
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _body(self):
        n = int(self.headers.get("Content-Length") or 0)
        return json.loads(self.rfile.read(n) or b"{}")

    def do_GET(self):  # noqa: N802
        if self.path == "/ctl/stats":
            with LOCK:
                return self._send(200, dict(STATE["stats"]))
        self._send(404, {"error": "no"})

    def do_POST(self):  # noqa: N802
        if self.path == "/ctl/torrents":
            body = self._body()
            with LOCK:
                STATE["torrents"] = body
                STATE["t0"] = time.monotonic()
            return self._send(200, {"ok": True, "n": len(body)})
        if self.path == "/ctl/down":
            with LOCK:
                STATE["down"] = bool(self._body().get("down"))
            return self._send(200, {"ok": True})
        if self.path == "/ctl/slow":
            with LOCK:
                STATE["slow"] = max(0.0, float(self._body().get("s") or 0))
            return self._send(200, {"ok": True})
        if self.path != "/transmission/rpc":
            return self._send(404, {"error": "no"})
        with LOCK:
            if STATE["down"]:
                return self._send(503, {"error": "down"})
        auth = self.headers.get("Authorization", "")
        want = "Basic " + base64.b64encode(
            ("%s:%s" % (ARGS.user, ARGS.password)).encode()).decode()
        if auth != want:
            with LOCK:
                STATE["stats"]["auth_fail"] += 1
            return self._send(401, {"error": "unauthorized"})
        if self.headers.get("X-Transmission-Session-Id", "") != SID:
            with LOCK:
                STATE["stats"]["handshake"] += 1
            return self._send(409, {"error": "session"},
                              {"X-Transmission-Session-Id": SID})
        req = self._body()
        m = req.get("method")
        if m == "torrent-get":
            with LOCK:
                slow = STATE["slow"]
            if slow:
                time.sleep(slow)
        with LOCK:
            if m == "torrent-get":
                STATE["stats"]["torrent_get"] += 1
                fields = req.get("arguments", {}).get("fields") or []
                tors = [{f: t.get(f, 0) for f in fields} for t in torrents_now()]
                return self._send(200, {"arguments": {"torrents": tors},
                                        "result": "success"})
            if m == "torrent-start":
                STATE["stats"]["torrent_start"] += 1
                return self._send(200, {"arguments": {}, "result": "success"})
        self._send(200, {"arguments": {}, "result": "method not recognized"})

    def log_message(self, *a):
        pass


def main():
    global ARGS
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--user", required=True)
    ap.add_argument("--password", required=True)
    ap.add_argument("--torrents")
    ARGS = ap.parse_args()
    if ARGS.torrents:
        with open(ARGS.torrents) as f:
            STATE["torrents"] = json.load(f)
    srv = ThreadingHTTPServer((ARGS.host, ARGS.port), H)
    print("fake transmission on %s:%d (%d torrents)" % (ARGS.host, ARGS.port,
          len(STATE["torrents"])), flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
