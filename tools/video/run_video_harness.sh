#!/bin/sh
# VIDEO HARNESS (0.74.1 release gate) - tools/video/sim.c + scen.c.
# Builds up to three panels from the REAL main/whm_media.c, sync.c,
# http_svc.c, ui.c, crypto_id.c and monocypher.c (unmodified; console.c's
# 'media' verb extracted mechanically), runs them on one TSF timeline over
# a simulated Wi-Fi, and checks what every panel DREW on every grid line.
# A second build under AddressSanitizer runs the parser, race and hostile
# scenarios again.
#   usage (repo root): sh tools/video/run_video_harness.sh [srcdir] [scenario ...]
#   srcdir: the firmware's main/ (default main) - point it at an older tree
#           (e.g. a 'git archive d78c73d' copy) to watch it fail.
#   scenarios: default all; 'list' prints them.
# Exit 0 = every scenario passed; 1 = a scenario failed; 2 = build/deps.
SRC=${1:-main}
[ $# -gt 0 ] && shift
for d in python3 cc ld nm objcopy; do
    command -v "$d" > /dev/null 2>&1 || { echo "need $d"; exit 2; }
done
H=tools/video
for f in whm_media.c sync.c http_svc.c ui.c console.c crypto_id.c monocypher.c; do
    [ -f "$SRC/$f" ] || { echo "run from the repo root; no $SRC/$f"; exit 2; }
done
[ -f $H/sim.c ] || { echo "run from the repo root; no $H/sim.c"; exit 2; }
# (rc9) the harness's own Monocypher (the tree's monocypher.c, unrenamed):
# the identities it gives the panels, and what a forger signs and seals
# the console's argv splitter is ESP-IDF's own (quotes, escapes)
SPLIT="${IDF_PATH:-}/components/console/split_argv.c"
[ -f "$SPLIT" ] || { echo "need IDF_PATH (for components/console/split_argv.c; source export.sh)"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
OLD=0
grep -q "^void whm_media_poll(void)" "$SRC/whm_media.c" || OLD=1
WKQ=0                   # 0.74.2: the walker's input queue (walker-in)
grep -q "static uint8_t s_wkq_w, s_wkq_n;" "$SRC/ui.c" && WKQ=1
DXA=0                   # 0.74.2-rc5: the walker's direct write
grep -q "^bool     whm_display_direct(void);" "$SRC/display_hal.h" && DXA=1
LVL=0                   # 0.76.0-rc3: JPEG frames, the dither, the levels
grep -q "^bool     whm_display_levels(uint8_t out\[256\]);" "$SRC/display_hal.h" && LVL=1
SND=0                   # 0.76.0-rc4: the live lane's sound (POST /stream/audio, type 20)
[ -f "$SRC/whm_la_pkt.c" ] && SND=1
LIBC=$(cc -print-file-name=libc.so.6)
LIBM=$(cc -print-file-name=libm.so.6)

build() {   # $1 = suffix, $2 = extra compile+link flags
    S=$1
    CF="-std=gnu11 -O1 -g -w -fno-builtin -fno-stack-protector -fno-common \
        -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -DHV_OLD=$OLD -DHV_WKQ=$WKQ -DHV_DXA=$DXA -DHV_LVL=$LVL -DHV_SND=$SND \
        -DWHM_VERSION_STR=\"host\" $2"
    INC="-I $H -I $H/stubinc -I $SRC"
    python3 -I $H/extract_cmd.py "$SRC/console.c" > "$OUT/gen_console.c" || return 2
    for f in vx_media vx_sync vx_http vx_ui; do
        cc $CF $INC -c $H/$f.c -o "$OUT/$f$S.o" || { echo "build: $f failed"; return 2; }
    done
    cc $CF $INC -c "$OUT/gen_console.c" -o "$OUT/gen_console$S.o" &&
    cc $CF $INC -c "$SRC/crypto_id.c" -o "$OUT/crypto_id$S.o" &&
    cc $CF $INC -c "$SRC/monocypher.c" -o "$OUT/monocypher$S.o" &&
    ld -r -o "$OUT/unit$S.o" "$OUT/vx_media$S.o" "$OUT/vx_sync$S.o" \
        "$OUT/vx_http$S.o" "$OUT/vx_ui$S.o" "$OUT/gen_console$S.o" \
        "$OUT/crypto_id$S.o" "$OUT/monocypher$S.o" || { echo "build: unit failed"; return 2; }
    python3 -I - "$OUT" "$S" "$LIBC" "$LIBM" << 'PY' || { echo "build: symbol map failed"; return 2; }
import subprocess, sys
out, s, libc, libm = sys.argv[1:5]
nm = subprocess.run(["nm", "%s/unit%s.o" % (out, s)], capture_output=True,
                    text=True, check=True).stdout.split("\n")
libsyms = set()
for lib in (libc, libm):
    r = subprocess.run(["nm", "-D", "--defined-only", lib], capture_output=True, text=True)
    for l in r.stdout.split("\n"):
        p = l.split()
        if len(p) >= 3:
            libsyms.add(p[2].split("@")[0])
# libc calls each panel makes on its own simulated clock, card and network
FORCE = {"printf", "puts", "putchar", "fopen", "fseek", "fread", "stat", "mkdir",
         "opendir", "rename", "unlink", "gettimeofday", "settimeofday", "time",
         "socket", "bind", "setsockopt", "sendto", "recvfrom", "getpeername",
         "stdout"}   # rc6: the panel's own stdout (a fleet line tees it)
ren, undef = [], []
for l in nm:
    p = l.split()
    if len(p) == 2 and p[0] == "U":
        x = p[1]
        if x.startswith(("__asan", "__sanitizer", "__ubsan", "_GLOBAL_OFFSET")):
            continue
        if x in libsyms and x not in FORCE:
            continue
        ren.append(x); undef.append(x)
    elif len(p) == 3 and p[1] in "TDBRCGSVW":
        ren.append(p[2])
for u in (0, 1, 2):
    with open("%s/map%s_%d" % (out, s, u), "w") as f:
        for x in ren:
            f.write("%s u%d_%s\n" % (x, u, x))
open("%s/undef%s" % (out, s), "w").write("\n".join(undef) + "\n")
PY
    OBJS=""
    for U in 0 1 2; do
        objcopy --redefine-syms="$OUT/map${S}_$U" "$OUT/unit$S.o" "$OUT/unit${S}_$U.o" &&
        cc $CF $INC -DUNIT=$U -c $H/stubs.c -o "$OUT/stubs${S}_$U.o" &&
        cc $CF $INC -DUNIT=$U -c $H/stub_json.c -o "$OUT/json${S}_$U.o" ||
            { echo "build: stubs for unit $U failed"; return 2; }
        nm "$OUT/stubs${S}_$U.o" "$OUT/json${S}_$U.o" | awk '$2 ~ /^[TDBW]$/ {print $3}' \
            > "$OUT/have${S}_$U"
        python3 -I - "$OUT" "$S" "$U" << 'PY' || return 2
import sys
out, s, u = sys.argv[1], sys.argv[2], int(sys.argv[3])
have = set(open("%s/have%s_%d" % (out, s, u)).read().split())
with open("%s/gen%s_%d.c" % (out, s, u), "w") as f:
    f.write("void hv_unexpected(int u, const char *s);\n")
    for x in open("%s/undef%s" % (out, s)).read().split():
        n = "u%d_%s" % (u, x)
        if n not in have:
            f.write("long %s(void) { hv_unexpected(%d, \"%s\"); return 0; }\n" % (n, u, x))
PY
        cc $CF -c "$OUT/gen${S}_$U.c" -o "$OUT/gen${S}_$U.o" || return 2
        OBJS="$OBJS $OUT/unit${S}_$U.o $OUT/stubs${S}_$U.o $OUT/json${S}_$U.o $OUT/gen${S}_$U.o"
    done
    cc $CF -Desp_console_split_argv=hv_split_argv -c "$SPLIT" -o "$OUT/split$S.o" &&
    cc $CF -I $H -I $H/stubinc -I $SRC -c $H/sim.c -o "$OUT/sim$S.o" &&
    cc $CF -I $H -I $H/stubinc -I $SRC -c $H/scen.c -o "$OUT/scen$S.o" &&
    cc $CF -I $SRC -c "$SRC/monocypher.c" -o "$OUT/mono$S.o" || return 2
    XO=""                    # (rc3) the harness's own decoder and dither, for
    if [ "$LVL" = 1 ]; then  # the frames each panel should show, and the
        cc $CF -I $SRC -c "$SRC/whm_jpeg.c" -o "$OUT/hjpeg$S.o" &&   # page's
        cc $CF -I $SRC -c "$SRC/whm_color.c" -o "$OUT/hcolor$S.o" && # encoder
        cc $CF -I $H -c $H/jpeg_enc.c -o "$OUT/henc$S.o" || return 2
        XO="$OUT/hjpeg$S.o $OUT/hcolor$S.o $OUT/henc$S.o"
    fi
    cc $2 -o "$OUT/vh$S" "$OUT/sim$S.o" "$OUT/scen$S.o" "$OUT/split$S.o" \
        "$OUT/mono$S.o" $XO $OBJS -lm ||
        { echo "build: link failed"; return 2; }
}

build "" "" || exit 2
build "_asan" "-fsanitize=address -fno-omit-frame-pointer" || exit 2
[ "$OLD" = 1 ] && echo "video harness: $SRC is a pre-0.74.1 tree (legacy media API)"
mkdir -p "$OUT/sd"
if [ "${1:-}" = list ]; then "$OUT/vh" list; exit 0; fi
echo "video harness: $SRC (3 panels max), scenarios: ${*:-all}"
R=0
HV_SD="$OUT/sd" TZ=UTC "$OUT/vh" "$@" || R=1
echo "--- the same scenarios under AddressSanitizer (parser, races, hostile)"
HV_SD="$OUT/sd_asan" TZ=UTC ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:exitcode=86 \
    "$OUT/vh_asan" ${*:-asan} || R=1
[ $R = 0 ] && echo "VIDEO HARNESS: ALL PASS" || echo "VIDEO HARNESS: FAILURES"
exit $R
