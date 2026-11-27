#!/bin/sh
# Runs the REAL Mode A engine (extracted verbatim from main/mp3_player.c)
# through tools/modea/engine_harness.c. Exit status: 0 = all scenarios pass.
# usage (from the repo root): sh tools/modea/run_engine_harness.sh [-v]
command -v python3 >/dev/null 2>&1 || { echo "need python3"; exit 2; }
command -v cc >/dev/null 2>&1 || { echo "need a C compiler (cc)"; exit 2; }
[ -f main/mp3_player.c ] || { echo "run from the repo root"; exit 2; }
OUT=$(mktemp -d) || exit 2
python3 -I tools/modea/extract_engine.py main/mp3_player.c > "$OUT/engine_extract.inc" || { echo "extract failed"; exit 2; }
cc -O2 -std=gnu11 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
   -I"$OUT" -o "$OUT/harness" tools/modea/engine_harness.c -lm || { echo "harness compile failed"; exit 2; }
"$OUT/harness" "$@"
RC=$?
rm -rf "$OUT"
exit $RC
