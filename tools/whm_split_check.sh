( # paste-safe: everything runs inside these parentheses; nothing here closes your shell
# whm_split_check.sh - ONE ANCHOR, OR TWO? Each panel's own word on who it
# follows, whether the panels hold ONE fleet key, and whether they are on
# ONE access point's clock (the Wi-Fi TSF the fleet is synced on). It reads
# and prints; it changes NOTHING on the panels (no reboot, no setting).
#   1. ssh each panel: status brief, sync status, wifi air
#   2. each panel's write token over ssh, COMPARED, never shown or kept
#      (a panel derives it from its fleet key: the same token = the same key)
#   3. each panel's clock (GET /stream/clock), against this computer's
#   4. this network's access points, as this computer hears them (nmcli, if
#      here; the network's name is not printed or kept)
#   5. One's USB console for LISTEN seconds, if One is on USB (its SEAL:,
#      FLEET: and election lines)
# Everything lands in ~/Downloads/whm-split-<time>/ (split.txt is the summary).
# ==================== EDIT IF NEEDED ====================
DL="$HOME/Downloads"                 # where whm_serial.py is, and where the folder goes
ONE_MAC="9C:CC:01:FB:84:B8"          # One, on USB (optional: step 5 only)
ONE_PORT=""                          # One's USB console (empty: found by ONE_MAC)
HOSTS="one.local two.local three.local"   # every panel's address, One first (or their IPs)
NAMES="One Two Three"                #   and its name, in the same order
LISTEN=70                            # seconds of One's console (a SEAL: line comes once a minute)
# ========================================================
stop() { echo; echo "STOP: $*"; exit 1; }   # ends this ( ... ) only, not your shell
# ---- everything checked before anything runs ----
for c in python3 ssh grep sed awk cut tr tee; do
  command -v "$c" > /dev/null 2>&1 || stop "$c missing (sudo apt install $c; ssh: openssh-client)"
done
[ -d "$DL" ] || stop "DL=$DL is not a folder"
set -- $HOSTS; NH=$#
set -- $NAMES
[ "$NH" -eq "$#" ] && [ "$NH" -ge 2 ] || stop "HOSTS and NAMES: one of each per panel, at least two"
case "$LISTEN" in ''|*[!0-9]*) stop "LISTEN=$LISTEN is not a number of seconds";; esac
[ -n "$ONE_PORT" ] || ONE_PORT=$(ls -d /dev/serial/by-id/* 2> /dev/null | grep -i "$ONE_MAC" | head -1)
USB=no; WHYUSB=""
if [ -z "$ONE_PORT" ] || [ ! -e "$ONE_PORT" ]; then WHYUSB="One ($ONE_MAC) is not on USB"
elif [ ! -f "$DL/whm_serial.py" ]; then WHYUSB="$DL/whm_serial.py not found"
elif ! python3 -c "import serial" 2> /dev/null; then WHYUSB="pyserial missing (sudo apt install python3-serial)"
elif pgrep -f "whm_bench.py|whm_serial.py" > /dev/null; then WHYUSB="the bench (or whm_serial) has One's console"
else USB=yes; fi
IPS=""                               # each name looked up once, the address kept
for h in $HOSTS; do
  ip=$(python3 -I -c '
import socket, sys, time
for i in range(4):
    try:
        print(socket.gethostbyname(sys.argv[1])); break
    except OSError:
        time.sleep(1.5)' "$h")
  [ -n "$ip" ] || stop "$h: no address (mDNS did not answer 4 times) - put its IP in HOSTS"
  IPS="$IPS $ip"
done
IPS=$(echo $IPS)
W="$DL/whm-split-$(date +%H%M%S)"; mkdir -p "$W" || stop "cannot make $W"
R="$W/split.txt"; KH="$W/whm-known_hosts"
sshp() { ssh -n -o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new \
           -o UserKnownHostsFile="$KH" "$@"; }   # this run's own known_hosts, not ~/.ssh's
say() { echo "$@" | tee -a "$R"; }
say "== whm_split_check $(date '+%Y-%m-%d %H:%M:%S %Z') - everything here: $W"
say "== the panels: $(i=0; for h in $HOSTS; do i=$((i + 1)); printf "%s %s  " "$h" "$(echo $IPS | cut -d' ' -f$i)"; done)"
[ "$USB" = yes ] || say "   (step 5, One's console, is skipped: $WHYUSB)"

# ---- 1, 2. each panel's own word, and its token (compared below, never shown) ----
say "== 1. each panel's own word (ssh)"
TOKS=""
i=0
for ip in $IPS; do
  i=$((i + 1)); nm=$(echo $NAMES | cut -d' ' -f$i); F="$W/ssh-$nm.txt"; : > "$F"
  for cmd in "status brief" "sync status" "wifi air"; do
    echo "### $cmd" >> "$F"
    # the network's name is not kept: 'sync status' prints it on its ssid: line
    if sshp "$ip" $cmd 2>> "$W/ssh-$nm.err" | tr -d '\r' | grep -vi 'ssid' >> "$F"; then :; fi
  done
  T=$(sshp "$ip" http token 2>> "$W/ssh-$nm.err" | tr -d '\r' | grep -Eo '\b[0-9a-f]{24}\b' | head -1)
  TOKS="$TOKS ${T:--}"
  if grep -q "brief: fw=" "$F"; then
    say "   $(printf '%-6s' "$nm") $(grep -m1 'brief: fw=' "$F" | sed 's/^ *//' | cut -c1-150)"
    grep -E "^(anchor|role|prio|tsf|ap|elsewhere|peers):|^  [A-Za-z0-9_-]+ +[a-z]+ +fw " "$F" | \
      sed 's/^/          /' | cut -c1-120 | tee -a "$R"
    grep -m1 "air:" "$F" | sed -e 's/^ */          /' | cut -c1-150 | tee -a "$R"
  else
    say "   $(printf '%-6s' "$nm") ssh FAILS: $(grep -v -i 'warning\|vulnerable\|upgraded\|^debug' "$W/ssh-$nm.err" 2> /dev/null | tail -1 | cut -c1-120)"
  fi
done

# ---- 2, 3. one key? one clock? ----
say "== 2. the fleet key (each panel's token compared; not shown)   3. the clock (GET /stream/clock)"
WHM_SPLIT_TOKS="$TOKS" python3 -I - "$W" "$(echo $NAMES | tr ' ' ',')" "$(echo $IPS | tr ' ' ',')" <<'PY' | tee -a "$R"
import http.client, os, re, sys, time
w, names, ips = sys.argv[1], sys.argv[2].split(","), sys.argv[3].split(",")
toks = os.environ.get("WHM_SPLIT_TOKS", "").split()
toks += ["-"] * (len(names) - len(toks))


def brief(n):
    try:
        t = open(os.path.join(w, "ssh-%s.txt" % n), errors="replace").read()
    except OSError:
        return {}
    m = re.search(r"brief: (.*)", t)
    return dict(x.split("=", 1) for x in m.group(1).split() if "=" in x) if m else {}


B = {n: brief(n) for n in names}
anch = [n for n in names if B[n].get("role") == "anchor"]
print("   ANCHORS  %s" % (", ".join("%s (its fleet: %s)" % (a, "+".join(
    n for n in names if B[n].get("anchor") == a)) for a in anch) or "none says it is the anchor"))
if len(anch) > 1:
    print("            -> A SPLIT: %d panels each say they are the anchor" % len(anch))
nokey = [n for n in names if B[n].get("key") == "0"]
if nokey:
    print("   KEY      %s hold(s) NO fleet key (key=0)" % ", ".join(nokey))
grp = {}
for n, t in zip(names, toks):
    grp.setdefault(t, []).append(n)
miss = grp.pop("-", [])
keyed = {t: g for t, g in grp.items()}
if miss:
    print("   KEY      no token from %s (ssh 'http token' gave none)" % ", ".join(miss))
if len(keyed) == 1 and not miss and not nokey:
    print("   KEY      ONE KEY: every panel gives the same token - they hold one fleet key")
elif len(keyed) > 1:
    print("   KEY      %d DIFFERENT TOKENS: %s" % (len(keyed), "  |  ".join("+".join(g) for g in keyed.values())))
    print("            -> panels in different groups hold different fleet keys (or one has none):")
    print("               neither side can check the other's claim to be the anchor")


def clock(ip, tok):
    best, err = None, ""
    for _ in range(12):
        try:
            c = http.client.HTTPConnection(ip, 80, timeout=3)
            c.connect()
            t0 = time.monotonic()
            c.request("GET", "/stream/clock", headers={"Authorization": "Bearer " + tok})
            r = c.getresponse()
            b = r.read().decode("utf-8", "replace")
            t1 = time.monotonic()
            c.close()
        except OSError as e:
            err = str(e)[:60]
            time.sleep(0.2)
            continue
        m = re.match(r"tsf (\d+)", b) if r.status == 200 else None
        if not m:
            err = "%d %s" % (r.status, " ".join(b.split())[:60])
            time.sleep(0.2)
            continue
        if best is None or t1 - t0 < best[0]:
            best = (t1 - t0, int(m.group(1)) - (t0 + t1) / 2 * 1e6, int(m.group(1)))
        time.sleep(0.05)
    return best, err


C = {}
for n, ip, t in zip(names, ips, toks):
    if t == "-":
        print("   CLOCK    %-6s not asked (no token)" % n)
        continue
    b, err = clock(ip, t)
    if not b:
        print("   CLOCK    %-6s no answer: %s" % (n, err))
        continue
    C[n] = b
ref = next((n for n in names if n in C), None)
for n in names:
    if n not in C:
        continue
    rtt, off, tsf = C[n]
    d = (off - C[ref][1]) / 1000.0
    up = tsf / 1e6
    age = "%.1f days" % (up / 86400) if up > 172800 else "%.1f h" % (up / 3600) if up > 7200 else "%.0f s" % up
    print("   CLOCK    %-6s %s (round trip %.0f ms); its access point's clock has run %s" % (
        n, "the reference" if n == ref else "%+.1f ms from %s's" % (d, ref), rtt * 1000, age))
if len(C) >= 2:
    tol = 50 + max(c[0] for c in C.values()) * 500
    sets = []
    for n in names:
        if n not in C:
            continue
        for s in sets:
            if abs(C[n][1] - C[s[0]][1]) / 1000.0 <= tol:
                s.append(n)
                break
        else:
            sets.append([n])
    if len(sets) == 1:
        print("            -> ONE CLOCK: these panels share one access point's clock (within %.0f ms)" % tol)
    else:
        print("            -> %d CLOCKS: %s" % (len(sets), "  |  ".join("+".join(s) for s in sets)))
        print("               panels in different groups are on DIFFERENT ACCESS POINTS (one network name,")
        print("               two radios): a panel uses another's announce only if its clock is within 2 s of")
        print("               its own, so each group elects its own anchor")
PY

# ---- 4. this network's access points, as this computer hears them ----
if command -v nmcli > /dev/null 2>&1; then
  say "== 4. this network's access points as this computer hears them (channels 1-14 are 2.4 GHz)"
  MYNET=$(nmcli -t -e no -f ACTIVE,SSID dev wifi list 2> /dev/null | grep '^yes:' | head -1 | cut -d: -f2-)
  if [ -n "$MYNET" ]; then
    # only the last two bytes of each access point's address, its channel and signal; never the name
    MYNET="$MYNET" nmcli -t -e no -f BSSID,CHAN,SIGNAL,SSID dev wifi list 2> /dev/null | MYNET="$MYNET" awk '
      { b = substr($0, 1, 17); r = substr($0, 19); n = split(r, a, ":")
        if (n < 3) next
        s = substr(r, length(a[1]) + length(a[2]) + 3)
        if (s == ENVIRON["MYNET"]) printf "   access point ..:%s  channel %-3s signal %s%%\n", substr(b, 13), a[1], a[2] }' | \
      sort -u | tee -a "$R"
  else
    say "   (this computer is not on Wi-Fi, or nmcli does not say which network)"
  fi
  MYNET=""
else
  say "== 4. skipped: no nmcli here (it only lists the access points this computer hears)"
fi

# ---- 5. One's console ----
if [ "$USB" = yes ]; then
  say "== 5. One's console for $LISTEN s (its SEAL:, FLEET: and election lines) ..."
  python3 "$DL/whm_serial.py" "$ONE_PORT" "$W/.one.raw" "sync status" "@$LISTEN" > /dev/null < /dev/null
  grep -vi 'ssid\|joining' "$W/.one.raw" > "$W/one.log" 2> /dev/null; rm -f "$W/.one.raw"
  N=$(grep -c "SEAL:\|FLEET:\|stepping down\|promoted to anchor\|taking over\|no anchor heard\|election held\|election in\|anchor: '" "$W/one.log")
  if [ "$N" -gt 0 ]; then
    grep "SEAL:\|FLEET:\|stepping down\|promoted to anchor\|taking over\|no anchor heard\|election held\|election in\|anchor: '" "$W/one.log" | \
      sed 's/^[^|]*| //' | sed 's/^/   /' | cut -c1-200 | tail -12 | tee -a "$R"
  else
    say "   no SEAL: or election line in $LISTEN s (the whole console: $W/one.log)"
  fi
fi
say "== done. Nothing was changed. Tell Claude: split check run ($W)"
)
