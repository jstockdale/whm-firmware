#!/bin/sh
# THE HASH CACHE (0.74.2 review #6) - release gate: http_svc.c's sidecar
# functions on the host (cut out unmodified; the card a scratch dir).
#   usage (repo root): sh tools/gates/hashcache_test.sh [srcdir]
SRC=${1:-main}
for d in cc python3; do command -v "$d" > /dev/null 2>&1 || { echo "need $d"; exit 2; }; done
T=$(mktemp -d) || exit 2
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/card"
python3 -I tools/gates/hashcache/extract.py "$SRC/http_svc.c" "$T/card" > "$T/hc_cut.c" || exit 1
cc -O1 -g -fsanitize=address,undefined -I "$T" -o "$T/t" tools/gates/hashcache/hc_test.c ||
    { echo "HASHCACHE: build failed"; exit 2; }
"$T/t"
