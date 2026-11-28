#!/bin/sh
# WALKER TWO-PANEL HARNESS (0.74.0 release gate) - see driver.c.
# Builds three panels from the REAL main/ui.c (unmodified) for the host and
# runs two (or three: THREE-*, rc7) side by side on one TSF timeline over a
# simulated Wi-Fi.
#   usage (repo root): sh tools/walker/run_walker_harness.sh [srcdir] [secs]
#   srcdir: the firmware's main/ (default main) - point it at an older
#           tree to watch an older walker fall out of step.
# Exit 0 = every scenario drew in lockstep; 1 = out of step; 2 = build.
SRC=${1:-main}
SECS=${2:-400}
for d in python3 cc nm objcopy; do
    command -v "$d" > /dev/null 2>&1 || { echo "need $d"; exit 2; }
done
[ -f "$SRC/ui.c" ] && [ -f tools/walker/driver.c ] || {
    echo "run from the repo root; no $SRC/ui.c"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
CAM_V2=0
grep -q "void whm_ui_cam_set(int64_t anchor, uint32_t step, float c)" \
    "$SRC/ui.c" && CAM_V2=1
WK_V3=0                 # 0.74.2: windowed inputs, WORLD, rollback
grep -q "^void whm_ui_walk_input_rx2" "$SRC/ui.c" && WK_V3=1
FS5=0                   # 0.74.2: the flip at the line (FS-5)
grep -q "^static void ui_line_wait(int64_t tf)" "$SRC/ui.c" && FS5=1
DXA=0                   # 0.74.2-rc5: the direct write (display_hal.h)
grep -q "^bool     whm_display_direct(void);" "$SRC/display_hal.h" && DXA=1
TXH=0                   # 0.74.2-rc7: the sender (sync.h)
grep -q "whm_sync_tx_here(void);" "$SRC/sync.h" && TXH=1
CF="-std=gnu11 -O1 -w -fno-builtin -fno-stack-protector -fno-common \
    -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0"
INC="-I tools/walker -I tools/walker/stubinc -I $SRC"
cc $CF $INC -DWK_V3=$WK_V3 -DHX_FS5=$FS5 -c tools/walker/unit.c -o "$OUT/unit.o" ||
    { echo "panel build failed"; exit 2; }
LIBC=$(cc -print-file-name=libc.so.6)
LIBM=$(cc -print-file-name=libm.so.6)
python3 -I - "$OUT" "$LIBC" "$LIBM" << 'PY' || { echo "symbol map failed"; exit 2; }
import subprocess, sys
out, libc, libm = sys.argv[1:4]
nm = subprocess.run(["nm", out + "/unit.o"], capture_output=True,
                    text=True, check=True).stdout.split("\n")
libsyms = set()
for lib in (libc, libm):
    r = subprocess.run(["nm", "-D", "--defined-only", lib],
                       capture_output=True, text=True)
    for l in r.stdout.split("\n"):
        p = l.split()
        if len(p) >= 3:
            libsyms.add(p[2].split("@")[0])
FORCE = {"printf", "puts", "putchar", "gettimeofday", "time"}
ren, undef = [], []
for l in nm:
    p = l.split()
    if len(p) == 2 and p[0] == "U":
        s = p[1]
        if s in libsyms and s not in FORCE:
            continue
        ren.append(s)
        undef.append(s)
    elif len(p) == 3 and p[1] in "TDBRCGSV":
        ren.append(p[2])
for u in (0, 1, 2):
    with open("%s/map%d" % (out, u), "w") as f:
        for s in ren:
            f.write("%s u%d_%s\n" % (s, u, s))
open(out + "/undef", "w").write("\n".join(undef) + "\n")
PY
for U in 0 1 2; do
    objcopy --redefine-syms="$OUT/map$U" "$OUT/unit.o" "$OUT/unit$U.o" &&
    cc $CF $INC -DUNIT=$U -DCAM_V2=$CAM_V2 -DWK_V3=$WK_V3 -DHX_DXA=$DXA -DHX_TXH=$TXH -c tools/walker/stubs.c \
        -o "$OUT/stubs$U.o" || { echo "stub build failed"; exit 2; }
    # everything else the panel references: a loud zero (the driver
    # reports any that the walker path actually calls)
    nm "$OUT/stubs$U.o" | awk '$2 ~ /^[TDB]$/ {print $3}' > "$OUT/have$U"
    python3 -I - "$OUT" "$U" << 'PY' || exit 2
import sys
out, u = sys.argv[1], int(sys.argv[2])
have = set(open("%s/have%d" % (out, u)).read().split())
with open("%s/gen%d.c" % (out, u), "w") as f:
    f.write("void hx_unexpected(int u, const char *s);\n")
    for s in open(out + "/undef").read().split():
        n = "u%d_%s" % (u, s)
        if n in have:
            continue
        f.write("long %s(void) { hx_unexpected(%d, \"%s\"); return 0; }\n"
                % (n, u, s))
PY
    cc $CF -c "$OUT/gen$U.c" -o "$OUT/gen$U.o" || { echo "gen failed"; exit 2; }
done
cc $CF -I tools/walker -DCAM_V2=$CAM_V2 -DWK_V3=$WK_V3 -DHX_FS5=$FS5 -c tools/walker/driver.c \
    -o "$OUT/driver.o" &&
cc -o "$OUT/walker" "$OUT/driver.o" "$OUT/unit0.o" "$OUT/unit1.o" \
    "$OUT/unit2.o" "$OUT/stubs0.o" "$OUT/stubs1.o" "$OUT/stubs2.o" \
    "$OUT/gen0.o" "$OUT/gen1.o" "$OUT/gen2.o" -lm ||
    { echo "harness link failed"; exit 2; }
if [ "$WK_V3" = 1 ]; then API="world v3: windowed inputs, WORLD, rollback"
else API="camera belt v$((CAM_V2 + 1))"; fi
echo "walker harness: $SRC/ui.c ($API), ${SECS} s per run"
# HX_KEEP=<path>: keep the built harness there too (the DIRECT gate runs it
# several times without rebuilding)
[ -n "$HX_KEEP" ] && cp "$OUT/walker" "$HX_KEEP"
TZ=UTC "$OUT/walker" "$SECS"
