#!/bin/sh
# THE PIN STORE (0.74.2-rc9): see pinstore_test.c. From the repo root:
#     sh tools/pinstore/run.sh [srcdir]      (srcdir: main)
# Builds the panel's real crypto_id.c and monocypher.c for the host twice -
# ASan + UBSan for the store's rules, ThreadSanitizer for its lock - and
# runs both. A tree before rc9 has no approved pins: it fails to build here.
# Exit 0 = every case passes; 1 = a case failed; 2 = a dependency or build.
SRC=${1:-main}
H=tools/pinstore
for d in cc; do
    command -v "$d" > /dev/null 2>&1 || { echo "need $d"; exit 2; }
done
[ -f "$SRC/crypto_id.c" ] && [ -f "$H/pinstore_test.c" ] || { echo "run from the repo root"; exit 2; }
echo "source: $SRC"
OUT=$(mktemp -d) || exit 2
trap 'rm -rf "$OUT"' EXIT
CF="-std=gnu11 -O1 -g -Wall -Wno-unused-function -I $H/stubinc -I $SRC"
build() {   # build <name> <sanitizer flags>
    # shellcheck disable=SC2086
    cc $CF $2 -fno-omit-frame-pointer -o "$OUT/$1" "$H/pinstore_test.c" \
        "$SRC/crypto_id.c" "$SRC/monocypher.c" -lpthread > "$OUT/$1.b" 2>&1 ||
        { cat "$OUT/$1.b"; echo "build failed ($1)"; exit 2; }
}
build races "-fsanitize=address,undefined -fno-sanitize-recover=all"
build threads "-fsanitize=thread"
R=0
"$OUT/races" || R=1
TSAN_OPTIONS="halt_on_error=1 exitcode=66" "$OUT/threads" threads > "$OUT/t.txt" 2>&1
T=$?
grep -v '^    |' "$OUT/t.txt" | head -60
if [ $T -eq 66 ]; then
    echo "  FAIL  ThreadSanitizer: the pin store's tables used by two threads unguarded"
    R=1
elif [ $T -ne 0 ]; then
    R=1
fi
[ $R = 0 ] && echo "PIN STORE TESTS: ALL PASS" || echo "PIN STORE TESTS: FAILURES"
exit $R
