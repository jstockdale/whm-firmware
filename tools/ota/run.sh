#!/bin/sh
# OTA CLIENT (0.74.2-rc6): main/ota.c, unmodified, against a scripted source
# and a fake update slot (tools/ota/ota_test.c). From the repo root:
#     sh tools/ota/run.sh [srcdir]
# srcdir: the firmware's main/ (default main) - point it at an older tree to
# watch it fail. Exit 0 = every case passes; 1 = a case failed; 2 = build.
SRC=${1:-main}
H=tools/ota
command -v cc > /dev/null 2>&1 || { echo "need cc"; exit 2; }
[ -f "$SRC/ota.c" ] && [ -f "$H/ota_test.c" ] || { echo "run from the repo root"; exit 2; }
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
cc -std=gnu11 -O1 -g -Wall -Wno-unused-function -I "$H/stubinc" -I "$SRC" \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -o "$OUT/ota_test" "$H/ota_test.c" "$SRC/ota.c" > "$OUT/build.txt" 2>&1 ||
    { cat "$OUT/build.txt"; echo "build failed"; exit 2; }
grep -v '^$' "$OUT/build.txt" | head -5
"$OUT/ota_test"
