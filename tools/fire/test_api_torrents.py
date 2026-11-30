#!/usr/bin/env python3
"""Checks Naomi's server with the /api/torrents patch against the stand-in
Transmission. usage: test_api_torrents.py <fireplace checkout> <fake_transmission.py>
[<original checkout for the unchanged-/api/progress comparison>]"""
import json
import os
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

REPO, FAKE = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
ORIG = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 else None   # (the servers run in /)
U, W = "tester", "test-only-pass"
fails = 0


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def check(ok, what):
    global fails
    print(("PASS  " if ok else "FAIL  ") + what)
    if not ok:
        fails += 1


def get(url):
    try:
        with urllib.request.urlopen(url, timeout=10) as r:
            return r.status, json.loads(r.read())
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"{}")


def post(url, obj):
    req = urllib.request.Request(url, data=json.dumps(obj).encode(),
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=10) as r:
        return json.loads(r.read())


def wait_port(p):
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", p), 0.2).close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


T = [  # Transmission's own fields; activityAgo -> activityDate
    {"id": 1, "name": "alpha.iso", "percentDone": 0.25, "rateDownload": 1000,
     "sizeWhenDone": 4000000, "peersSendingToUs": 6, "webseedsSendingToUs": 1,
     "peersConnected": 9, "status": 4, "peersGettingFromUs": 2, "rateUpload": 300,
     "pieceSize": 262144, "activityAgo": 1},
    {"id": 2, "name": "beta.mkv", "percentDone": 1.0, "rateDownload": 0,
     "sizeWhenDone": 9000000, "peersSendingToUs": 0, "webseedsSendingToUs": 0,
     "peersConnected": 3, "status": 6, "peersGettingFromUs": 3, "rateUpload": 5000,
     "pieceSize": 1048576, "activityAgo": 2},
    {"id": 3, "name": "gamma.flac", "percentDone": 0.5, "rateDownload": 0,
     "sizeWhenDone": 1000000, "peersSendingToUs": 0, "webseedsSendingToUs": 0,
     "peersConnected": 0, "status": 0, "peersGettingFromUs": 0, "rateUpload": 0,
     "pieceSize": 65536, "activityAgo": 600},
    {"id": 4, "name": "delta.txt", "percentDone": 0.1, "rateDownload": 0,
     "sizeWhenDone": 500, "peersSendingToUs": 0, "webseedsSendingToUs": 0,
     "peersConnected": 0, "status": 4, "peersGettingFromUs": 0, "rateUpload": 0,
     "pieceSize": 16384, "activityAgo": -1},
    {"id": 5, "name": "eps.zip", "percentDone": 0.9, "rateDownload": 50,
     "sizeWhenDone": 7000, "peersSendingToUs": 1, "webseedsSendingToUs": 0,
     "peersConnected": 1, "status": 4, "peersGettingFromUs": 0, "rateUpload": 0,
     "pieceSize": 16384, "activityAgo": 900},
]


def start(repo, tport, port):
    env = dict(os.environ, TR_HOST="127.0.0.1", TR_PORT=str(tport), TR_RPC_USER=U,
               TR_RPC_PASS=W, FIREPLACE_HOST="127.0.0.1", FIREPLACE_PORT=str(port))
    env.pop("TR_TORRENT", None)
    p = subprocess.Popen([sys.executable, "-I", os.path.join(repo, "server", "server.py")],
                         env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                         cwd="/")
    if not wait_port(port):
        print(p.stderr.read().decode())
        raise SystemExit("server did not start")
    return p


tport, port = free_port(), free_port()
fake = subprocess.Popen([sys.executable, "-I", FAKE, "--port", str(tport), "--user", U,
                         "--password", W], stdout=subprocess.DEVNULL)
assert wait_port(tport)
CTL = "http://127.0.0.1:%d" % tport
post(CTL + "/ctl/torrents", T)
srv = start(REPO, tport, port)
API = "http://127.0.0.1:%d" % port
try:
    def stats():
        return get(CTL + "/ctl/stats")[1]

    code, d = get(API + "/api/torrents")
    check(code == 200 and d.get("count") == 5 and len(d["torrents"]) == 5,
          "/api/torrents: every torrent (%s, count %s)" % (code, d.get("count")))
    rows = {r["id"]: r for r in d["torrents"]}
    keys = {"id", "name", "fraction", "rate_bps", "downloaded", "total", "peers", "state",
            "done", "up_peers", "up_rate_bps", "piece_bytes", "active_s", "moving"}
    check(all(set(r) == keys for r in rows.values()), "each row: the fields of /api/progress + active_s, moving")
    a = rows[1]
    check(a["name"] == "alpha.iso" and a["fraction"] == 0.25 and a["rate_bps"] == 1000
          and a["peers"] == 7 and a["state"] == "active" and not a["done"]
          and a["up_peers"] == 2 and a["up_rate_bps"] == 300 and a["total"] == 4000000
          and a["downloaded"] == 1000000 and a["piece_bytes"] == 262144 and a["moving"],
          "a downloading torrent: first sight raw, peers = seeders + webseeds (%r)" % a)
    b = rows[2]
    check(b["state"] == "done" and b["done"] and b["rate_bps"] == 0 and b["peers"] == 0
          and b["up_peers"] == 3 and b["moving"], "a seeding torrent: done, smoke numbers kept")
    check(rows[3]["state"] == "paused" and not rows[3]["moving"], "a paused torrent")
    check(rows[4]["state"] == "stalled" and rows[4]["active_s"] is None,
          "status 4 with no rate: stalled; never active: active_s null")
    check(abs(rows[1]["active_s"] - 1) <= 1.5 and abs(rows[3]["active_s"] - 600) <= 1.5,
          "active_s = seconds since activityDate (%s, %s)" % (rows[1]["active_s"], rows[3]["active_s"]))

    code, d = get(API + "/api/torrents?active=60")
    ids = sorted(r["id"] for r in d.get("torrents", []))
    check(code == 200 and ids == [1, 2, 5] and d["count"] == 3,
          "?active=60: moving now or active within 60 s (%s)" % ids)
    code, d = get(API + "/api/torrents?active=0")
    ids = sorted(r["id"] for r in d.get("torrents", []))
    check(code == 200 and ids == [1, 2, 5], "?active=0: moving now (%s)" % ids)
    for bad in ("abc", "-1", "nan", "inf", "1e999"):
        code, d = get(API + "/api/torrents?active=" + bad)
        check(code == 400 and "error" in d, "?active=%s refused (400)" % bad)

    # the smoothing advances once per fetch, however many ask
    time.sleep(1.1)
    T2 = json.loads(json.dumps(T))
    T2[0]["rateDownload"] = 2000
    T2[0]["peersSendingToUs"] = 16
    post(CTL + "/ctl/torrents", T2)
    s0 = stats()["torrent_get"]
    vals = []
    for _ in range(6):
        code, d = get(API + "/api/torrents")
        vals.append({r["id"]: r for r in d["torrents"]}[1])
    s1 = stats()["torrent_get"]
    check(abs(vals[0]["rate_bps"] - 1400) < 1e-6 and all(v["rate_bps"] == vals[0]["rate_bps"] for v in vals),
          "rate EMA 0.6/0.4 once per fetch: 1400 six times (%s)" % [v["rate_bps"] for v in vals])
    check(vals[0]["peers"] == round(0.7 * 7 + 0.3 * 17), "peers EMA 0.7/0.3 (%s)" % vals[0]["peers"])
    check(s1 - s0 == 1, "six requests in a second: one torrent-get (%d)" % (s1 - s0))

    # one fetch shared by /api/progress (any id) and /api/torrents
    time.sleep(1.1)
    s0 = stats()["torrent_get"]
    c1, p1 = get(API + "/api/progress?id=1")
    c2, p2 = get(API + "/api/progress?id=2")
    c3, d3 = get(API + "/api/torrents")
    c4, p4 = get(API + "/api/progress?id=3")
    s1 = stats()["torrent_get"]
    check(c1 == c2 == c3 == c4 == 200 and p1["id"] == 1 and p2["id"] == 2 and p4["id"] == 3,
          "/api/progress?id= still selects (1, 2, 3)")
    check(s1 - s0 == 1, "three ids and /api/torrents in a second: one torrent-get (%d)" % (s1 - s0))

    # a daemon slow to answer: callers meanwhile wait for the one call out
    time.sleep(1.1)
    post(CTL + "/ctl/slow", {"s": 2.0})
    s0 = stats()["torrent_get"]
    got = []

    def one(q):
        got.append(get(API + q)[0])

    ths = [threading.Thread(target=one, args=(q,)) for q in
           ("/api/torrents", "/api/torrents?active=60", "/api/progress", "/api/torrents")]
    t_0 = time.monotonic()
    for th in ths:
        th.start()
        time.sleep(0.1)
    for th in ths:
        th.join()
    took = time.monotonic() - t_0
    s1 = stats()["torrent_get"]
    post(CTL + "/ctl/slow", {"s": 0})
    check(got == [200] * 4 and s1 - s0 == 1 and took < 3.5,
          "a daemon 2 s slow, four requests at once: one torrent-get, all answered "
          "in %.1f s (%d calls, %s)" % (took, s1 - s0, got))

    # /api/torrents leaves the mirrored torrent alone
    get(API + "/api/progress?id=2")
    get(API + "/api/torrents")
    get(API + "/api/torrents?active=60")
    c, p = get(API + "/api/progress")
    check(c == 200 and p["id"] == 2 and p["name"] == "beta.mkv",
          "/api/torrents does not move /api/progress's torrent (still %s)" % p.get("id"))

    # the daemon down: 503 with an error, then back
    time.sleep(1.1)
    post(CTL + "/ctl/down", {"down": True})
    c, d = get(API + "/api/torrents")
    check(c == 503 and "error" in d, "daemon down: 503 + error (%s)" % c)
    post(CTL + "/ctl/down", {"down": False})
    time.sleep(1.1)
    c, d = get(API + "/api/torrents")
    check(c == 200 and d["count"] == 5, "daemon back: 200 (%s)" % c)

    # a torrent removed from the daemon drops out
    time.sleep(1.1)
    post(CTL + "/ctl/torrents", [t for t in T2 if t["id"] != 3])
    time.sleep(1.1)
    c, d = get(API + "/api/torrents")
    check(sorted(r["id"] for r in d["torrents"]) == [1, 2, 4, 5], "a removed torrent drops out")
    check(stats()["auth_fail"] == 0, "Basic auth from the environment, never refused")
finally:
    srv.terminate()
    srv.wait()

# /api/progress unchanged: the same answer from the original server and the patched one
if ORIG:
    post(CTL + "/ctl/torrents", T)
    outs = []
    for repo in (ORIG, REPO):
        port = free_port()
        s = start(repo, tport, port)
        try:
            seq = []
            for q in ("", "?id=2", "", "?id=5", "?id=1"):
                c, p = get("http://127.0.0.1:%d/api/progress%s" % (port, q))
                seq.append((c, p))
                time.sleep(0.05)
            outs.append(seq)
        finally:
            s.terminate()
            s.wait()
    check(outs[0] == outs[1], "/api/progress: the original server's answers, five requests, word for word")
fake.terminate()
fake.wait()
print("API-TORRENTS:", "ALL PASS" if not fails else "%d FAIL" % fails)
sys.exit(1 if fails else 0)
