#!/bin/sh
# run_lane_test.sh (0.76.0-rc11) - the live lane's draw and its end on the
# host: main/whm_media.c unmodified beside tools/video/lane_test.c (read its
# head). Run from the repo root.   exit 0 = all held
SRC=${1:-main}
H=tools/video
for d in cc; do command -v "$d" > /dev/null 2>&1 || { echo "need $d"; exit 2; }; done
[ -f "$SRC/whm_media.c" ] && [ -f $H/lane_test.c ] || { echo "run from the repo root"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
CF="-std=gnu11 -O1 -g -w -fno-builtin -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -DWHM_VERSION_STR=\"host\""
cc $CF -I $H -I $H/stubinc -I "$SRC" -c "$SRC/whm_media.c" -o "$OUT/wm.o" || { echo "LANE: build failed (whm_media.c)"; exit 2; }
cc $CF -I $H -I $H/stubinc -I "$SRC" -c $H/lane_test.c -o "$OUT/lt.o" || { echo "LANE: build failed (lane_test.c)"; exit 2; }
cc -o "$OUT/lane_test" "$OUT/wm.o" "$OUT/lt.o" || { echo "LANE: link failed"; exit 2; }
"$OUT/lane_test"
