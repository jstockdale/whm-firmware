#!/bin/sh
# Mode A FAULT SUITE (0.73.3 release gate) - see driver.c. Every scenario x
# 3 seeds, then the expectations:
#   must PASS (truth < 1 ms AND readout within 1 ms of truth, settled):
#     A0 A1 B1 B2 B3 T4 F1 F2 J1 K1 L1 R1 R2 L2
#   must END THE SHOW within 100 ms of the injected clock fault:
#     T1 (TSF +5 s @300 s)  T2 (TSF -5 s @300 s)  T3 (AP reboot, TSF back @303 s)
#   reported only (out of spec or transient by design): C1 C2 S1 S2 D1 D2
# usage (repo root): sh tools/modea/faults/run_fault_suite.sh
command -v python3 >/dev/null 2>&1 || { echo "need python3"; exit 2; }
command -v cc >/dev/null 2>&1 || { echo "need a C compiler (cc)"; exit 2; }
[ -f main/mp3_player.c ] || { echo "run from the repo root"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
python3 -I tools/modea/extract_engine.py main/mp3_player.c > "$OUT/engine_extract.inc" || { echo "extract (engine) failed"; exit 2; }
python3 -I tools/modea/faults/extract_beacon.py main/mp3_player.c > "$OUT/beacon_extract.inc" || { echo "extract (beacon) failed"; exit 2; }
W="-O2 -std=gnu11 -w"
cc $W -I"$OUT" -DUNIT_ID=0 -DUP=F -c tools/modea/faults/unit.c -o "$OUT/unitF.o" &&
cc $W -I"$OUT" -DUNIT_ID=1 -DUP=M -c tools/modea/faults/unit.c -o "$OUT/unitM.o" &&
cc $W -c tools/modea/faults/driver.c -o "$OUT/driver.o" &&
cc -o "$OUT/faults" "$OUT/driver.o" "$OUT/unitF.o" "$OUT/unitM.o" -lm || { echo "fault suite compile failed"; exit 2; }
"$OUT/faults" > "$OUT/out.txt" 2>&1
python3 -I - "$OUT/out.txt" << 'PY'
import re, sys
lines = [l for l in open(sys.argv[1]) if re.match(r"^[A-Z][0-9] ", l)]
must_pass = "A0 A1 B1 B2 B3 T4 F1 F2 J1 K1 L1 R1 R2 L2".split()
must_end = {"T1": 300.0, "T2": 300.0, "T3": 303.0}
report = "C1 C2 S1 S2 D1 D2".split()
bad, seen = [], {}
for l in lines:
    k = l[:2]
    seen[k] = seen.get(k, 0) + 1
    if k in must_pass and not l.rstrip().endswith("PASS"):
        bad.append("expected PASS: " + l.strip()[:150])
    if k in must_end:
        m = re.search(r"SHOW ENDED by \w+ fault at TSF-true \+([0-9.]+) s", l)
        if not m or not (must_end[k] <= float(m.group(1)) <= must_end[k] + 0.1):
            bad.append("expected the show to end within 100 ms: " + l.strip()[:150])
    if k in report:
        print("  (report) " + re.sub(r" +\|", " |", l.strip())[:150])
for k in must_pass + list(must_end):
    if seen.get(k, 0) != 3:
        bad.append(f"{k}: ran {seen.get(k, 0)} seed(s), want 3")
for b in bad:
    print("  " + b)
n = sum(seen.get(k, 0) for k in must_pass + list(must_end))
print(f"FAULTS: {n - len(bad)}/{n} as expected" + (" - ALL PASS" if not bad else f" - {len(bad)} FAILURE(S)"))
sys.exit(1 if bad else 0)
PY
