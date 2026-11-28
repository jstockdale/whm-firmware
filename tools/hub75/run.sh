#!/bin/sh
# HUB75 FAST PATHS (0.74.2-rc5) - the words the walker's driver writes are the
# words the published driver writes. From the repo root:
#     sh tools/hub75/run.sh [calls]
# 1. rebuilds esp-hub75 0.3.6 as published by reversing
#    components/esp-hub75/whm-fastpath.diff on a copy of the vendored driver,
#    and checks every file against the registry's checksums - so the vendored
#    driver is exactly 0.3.6 plus that diff;
# 2. compiles both drivers' GDMA drawing code on the host (extract.py: the
#    hardware set-up left out, the drawing copied as written) with the walker's
#    own direct write (main/display_hal.h), and compares every word of both DMA
#    buffers after every call (test.cpp);
# 3. plants a bug in a third copy and requires the comparison to catch it.
# Exit 0 = the same words; 1 = different words (or a check failed); 2 = setup.
V=0.3.6
CALLS=${1:-40000}
H=tools/hub75
C=components/esp-hub75
for d in python3 g++ patch sha256sum; do
    command -v "$d" > /dev/null 2>&1 || { echo "need $d (apt install python3 g++ patch coreutils)"; exit 2; }
done
[ -f "$C/whm-fastpath.diff" ] && [ -f "$H/test.cpp" ] && [ -f main/display_hal.h ] || {
    echo "run from the repo root (no $C/whm-fastpath.diff or $H/test.cpp)"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT

# 1. the published driver, rebuilt and checked
mkdir -p "$OUT/up" "$OUT/pt"
cp -r "$C/." "$OUT/up/" && cp -r "$C/." "$OUT/pt/" || exit 2
rm -f "$OUT/up/WHM-PATCH.md" "$OUT/up/whm-fastpath.diff"
( cd "$OUT/up" && patch -R -p1 -s --no-backup-if-mismatch < "$OLDPWD/$C/whm-fastpath.diff" ) ||
    { echo "whm-fastpath.diff does not reverse cleanly on $C"; exit 1; }
python3 -I - "$OUT/up" "$H/CHECKSUMS-esp-hub75-$V.json" << 'PY' || exit 1
import hashlib, json, os, sys
root, ck = sys.argv[1], sys.argv[2]
d = json.load(open(ck))
listed = {f["path"]: f for f in d["files"]}
have = set()
for dp, dn, fn in os.walk(root):
    for x in fn:
        have.add(os.path.relpath(os.path.join(dp, x), root))
bad = []
for p, f in sorted(listed.items()):
    if p not in have:
        bad.append("missing " + p)
        continue
    b = open(os.path.join(root, p), "rb").read()
    if len(b) != f["size"] or hashlib.sha256(b).hexdigest() != f["hash"]:
        bad.append("differs " + p)
bad += ["extra " + p for p in sorted(have - set(listed))]
if bad:
    print("the vendored driver less the diff is NOT esp-hub75 as published:")
    for x in bad:
        print("  " + x)
    sys.exit(1)
print("esp-hub75: components/esp-hub75 = the published %d files + "
      "whm-fastpath.diff (registry checksums)" % len(listed))
PY

# 2. both drivers on the host
build() {   # $1 = the copy's prefix, $2 its tree, $3 PATCHED (0/1), $4 out dir
    CXX="g++ -std=gnu++20 -O2 -w -fno-strict-aliasing -I $H/stubs -I main"
    python3 -I "$H/extract.py" "$2" > "$4/ex_$1.inc" || return 2
    $CXX -I "$2" -I "$2/include" -I "$2/src" -I "$2/src/platforms" -Dhub75=hub75_$1 -DPFX=$1 \
        -DPATCHED=$3 -DEXTRACT="\"$4/ex_$1.inc\"" -c "$H/tu.cpp" -o "$4/tu_$1.o" &&
    $CXX -I "$2" -I "$2/include" -I "$2/src" -Dhub75=hub75_$1 \
        -c "$2/src/platforms/platform_dma.cpp" -o "$4/pd_$1.o" &&
    $CXX -I "$2" -I "$2/include" -I "$2/src" -Dhub75=hub75_$1 \
        -c "$2/src/color/color_lut.cpp" -o "$4/cl_$1.o"
}
build up "$OUT/up" 0 "$OUT" && build pt "$OUT/pt" 1 "$OUT" &&
g++ -std=gnu++20 -O2 -w -c "$H/test.cpp" -o "$OUT/test.o" &&
g++ -o "$OUT/hub75_same" "$OUT/test.o" "$OUT/tu_up.o" "$OUT/tu_pt.o" "$OUT/pd_up.o" \
    "$OUT/pd_pt.o" "$OUT/cl_up.o" "$OUT/cl_pt.o" || { echo "host build failed"; exit 2; }
"$OUT/hub75_same" "$CALLS"
R=$?

# 3. the comparison has teeth: one planted bug (the single-pixel path clears
#    the other half's colour bits too) must be caught
mkdir -p "$OUT/neg" "$OUT/nb"
cp -r "$OUT/pt/." "$OUT/neg/"
python3 -I - "$OUT/neg/src/platforms/gdma/gdma_dma.cpp" << 'PY' || exit 2
import sys
p = sys.argv[1]
s = open(p).read()
old = "const uint16_t keep = lower ? (uint16_t) ~RGB_LOWER_MASK : (uint16_t) ~RGB_UPPER_MASK;"
if s.count(old) != 1:
    sys.exit("the planted bug's anchor moved")
open(p, "w").write(s.replace(old, "const uint16_t keep = (uint16_t) ~RGB_MASK;"))
PY
build pt "$OUT/neg" 1 "$OUT/nb" &&
g++ -o "$OUT/nb/hub75_neg" "$OUT/test.o" "$OUT/tu_up.o" "$OUT/nb/tu_pt.o" "$OUT/pd_up.o" \
    "$OUT/nb/pd_pt.o" "$OUT/cl_up.o" "$OUT/nb/cl_pt.o" || { echo "host build (planted bug) failed"; exit 2; }
if "$OUT/nb/hub75_neg" 2000 > "$OUT/nb/out.txt" 2>&1; then
    echo "SELF-CHECK FAILED: a planted bug went unnoticed"; exit 1
fi
echo "self-check: a planted bug is caught ($(grep -m1 '^DIFFER' "$OUT/nb/out.txt" | cut -c1-60)...)"
exit $R
