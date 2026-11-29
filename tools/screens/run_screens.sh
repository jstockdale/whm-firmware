#!/bin/sh
# THE SCREEN SIMULATOR (0.74.2-rc10) - the home and music screens and the
# text line, drawn by the REAL main/ui.c and main/gfx5x7.c (unmodified)
# on the host, pixel for pixel (the video and walker harnesses draw no
# text: they stand in for gfx_text), and console.c's own 'mp3' verb
# (extracted at build time) that sets the music screen's look. check.py runs one panel per process,
# up to three side by side on one fleet clock, and checks what they drew.
#   usage (repo root): sh tools/screens/run_screens.sh [srcdir] [outdir]
#   srcdir: the firmware's main/ (default main) - point it at an older tree
#           (a 'git archive' copy) to watch the new checks fail there.
#   outdir: keep the PNGs there (default: a temporary directory, removed).
# Exit 0 = every check passed; 1 = a check failed; 2 = build/deps.
SRC=${1:-main}
KEEP=${2:-}
for d in python3 cc nm objcopy; do
    command -v "$d" > /dev/null 2>&1 || { echo "need $d"; exit 2; }
done
for f in ui.c gfx5x7.c ui.h mp3_player.h; do
    [ -f "$SRC/$f" ] || { echo "run from the repo root; no $SRC/$f"; exit 2; }
done
H=tools/screens
[ -f $H/unit.c ] && [ -d tools/walker/stubinc ] || {
    echo "run from the repo root; no $H/unit.c or tools/walker/stubinc"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
# what the tree has (an older one draws its own way; the checks say which
# they need)
EPOCH=0                   # rc10: the show's downbeat and 'here' in whm_mp3_show_t
grep -q "bool     here;" "$SRC/mp3_player.h" && EPOCH=1
SPAN=0                    # rc10: 'mp3 span'
grep -q "whm_ui_music_span" "$SRC/ui.h" && SPAN=1
CF="-std=gnu11 -O1 -g -w -fno-builtin -fno-stack-protector -fno-common \
    -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -DSX_SHOW_EPOCH=$EPOCH -DSX_SPAN=$SPAN"
INC="-I $H -I tools/walker/stubinc -I $SRC"
cc $CF $INC -c $H/unit.c -o "$OUT/unit.o" || { echo "build: ui.c failed"; exit 2; }
# ui.c's log and wall clock go to the stand-ins (the driver's replies own
# stdout)
objcopy --redefine-sym printf=sx_printf --redefine-sym puts=sx_puts \
    --redefine-sym putchar=sx_putchar --redefine-sym gettimeofday=sx_gettimeofday \
    --redefine-sym time=sx_time "$OUT/unit.o" || { echo "build: objcopy failed"; exit 2; }
[ -f "$SRC/console.c" ] || { echo "run from the repo root; no $SRC/console.c"; exit 2; }
python3 -I $H/extract_mp3.py "$SRC/console.c" > "$OUT/gen_console.c" ||
    { echo "build: extracting cmd_mp3 failed"; exit 2; }
cc $CF $INC -c "$OUT/gen_console.c" -o "$OUT/con.o" || { echo "build: cmd_mp3 failed"; exit 2; }
objcopy --redefine-sym printf=sx_printf --redefine-sym puts=sx_puts \
    --redefine-sym putchar=sx_putchar "$OUT/con.o" || { echo "build: objcopy failed"; exit 2; }
cc $CF $INC -c "$SRC/gfx5x7.c" -o "$OUT/gfx.o" &&
cc $CF $INC -c $H/stubs.c -o "$OUT/stubs.o" &&
cc $CF $INC -c $H/driver.c -o "$OUT/driver.o" || { echo "build: stubs/driver failed"; exit 2; }
LIBC=$(cc -print-file-name=libc.so.6)
LIBM=$(cc -print-file-name=libm.so.6)
# everything else ui.c references: a loud stand-in (a frame that calls one
# fails: the world would not be the firmware's)
python3 -I - "$OUT" "$LIBC" "$LIBM" << 'PY' || { echo "build: symbol map failed"; exit 2; }
import subprocess, sys
out, libc, libm = sys.argv[1:4]
def nm(args):
    return subprocess.run(["nm"] + args, capture_output=True, text=True,
                          check=True).stdout.split("\n")
undef = []
for o in ("unit.o", "con.o"):
    for l in nm([out + "/" + o]):
        p = l.split()
        if len(p) == 2 and p[0] == "U":
            undef.append(p[1])
have = set()
for o in ("gfx.o", "stubs.o", "driver.o", "unit.o", "con.o"):
    for l in nm([out + "/" + o]):
        p = l.split()
        if len(p) == 3 and p[1] in "TDBRCGS":
            have.add(p[2])
lib = set()
for so in (libc, libm):
    r = subprocess.run(["nm", "-D", "--defined-only", so], capture_output=True,
                       text=True)
    for l in r.stdout.split("\n"):
        p = l.split()
        if len(p) >= 3:
            lib.add(p[2].split("@")[0])
with open(out + "/gen.c", "w") as f:
    f.write("void sx_unexpected(const char *s);\n")
    for s in sorted(set(undef)):
        if s in have or s in lib or s.startswith("_GLOBAL_OFFSET"):
            continue
        f.write("long %s(void) { sx_unexpected(\"%s\"); return 0; }\n" % (s, s))
PY
cc $CF -c "$OUT/gen.c" -o "$OUT/gen.o" &&
cc -o "$OUT/sx" "$OUT/driver.o" "$OUT/unit.o" "$OUT/con.o" "$OUT/gfx.o" \
    "$OUT/stubs.o" "$OUT/gen.o" -lm || { echo "build: link failed"; exit 2; }
echo "screen simulator: $SRC/ui.c + $SRC/gfx5x7.c (show epoch $EPOCH, span $SPAN)"
[ -n "$SX_KEEP" ] && cp "$OUT/sx" "$SX_KEEP"
if [ -n "$KEEP" ]; then mkdir -p "$KEEP" || exit 2; PNG="$KEEP"; else PNG="$OUT/png"; mkdir -p "$PNG"; fi
TZ=UTC python3 -I $H/check.py "$OUT/sx" "$PNG" "$EPOCH" "$SPAN" "$SRC"
